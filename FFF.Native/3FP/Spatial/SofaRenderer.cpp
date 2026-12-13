#include "pch.h"
#include "3FP/Spatial/SofaRenderer.h"

#include <cmath>
#include <filesystem>
#include <iterator>
#include <type_traits>
extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/opt.h>
}

namespace FFFPlayer::Spatial {
namespace {
constexpr AVChannelLayout kBus = AV_CHANNEL_LAYOUT_7POINT1POINT4_BACK;
constexpr AVChannelLayout kStereo = AV_CHANNEL_LAYOUT_STEREO;
constexpr SpeakerId kOrder[] = {
    SpeakerId::FrontLeft, SpeakerId::FrontRight, SpeakerId::FrontCenter, SpeakerId::LowFrequency,
    SpeakerId::BackLeft, SpeakerId::BackRight, SpeakerId::SideLeft, SpeakerId::SideRight,
    SpeakerId::TopFrontLeft, SpeakerId::TopFrontRight, SpeakerId::TopBackLeft, SpeakerId::TopBackRight
};
static_assert(std::size(kOrder) == kBus.nb_channels);

void Require(bool condition, const char* why) {
    if (!condition) throw std::runtime_error(why);
}
void Check(int rc, const char* step) {
    if (rc >= 0) return;
    char text[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(rc, text, sizeof(text));
    throw std::runtime_error(std::string(step) + ": " + text + " (" + std::to_string(rc) + ")");
}
const AVFilter* Filter(const char* name) {
    auto* f = avfilter_get_by_name(name);
    if (!f) throw std::runtime_error(std::string("Unavailable FFmpeg filter: ") + name);
    return f;
}
// Keep a read-only handle through both builds; don't accept a changed asset
// between the validation graph and the clean graph used for playback.
struct Asset {
    HANDLE handle;
    explicit Asset(const wchar_t* name) : handle(CreateFileW(name, GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    ~Asset() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
} // namespace

struct SofaRenderer::State {
    AVFilterGraph* graph = nullptr;
    AVFilterContext *source = nullptr, *sink = nullptr;
    AVFrame *input = nullptr, *output = nullptr;
    std::int64_t position = 0;
    std::uint32_t rate = 0;
    // SOFA datasets are authored at one rate (44.1 kHz for the common MIT KEMAR
    // set). The graph may therefore run sofalizer at its native rate and let
    // FFmpeg resample on both sides of the node. Resampling makes the sink
    // produce a variable number of frames per input block, so the renderer
    // keeps a short stereo FIFO and still hands the caller exactly N frames.
    std::vector<float> fifo;
    std::uint32_t fifoFrames = 0;
    std::uint32_t fifoOffset = 0;
    std::atomic<bool> failed{false};

    ~State() {
        if (input) av_frame_free(&input);
        if (output) av_frame_free(&output);
        if (graph) avfilter_graph_free(&graph);
    }

    AVFilterContext* Add(const char* name, const std::string& args) {
        AVFilterContext* node = nullptr;
        Check(avfilter_graph_create_filter(&node, Filter(name), name, args.c_str(), nullptr, graph), name);
        return node;
    }

    void Build(const char* path, std::uint32_t hz) {
        rate = hz;
        graph = avfilter_graph_alloc();
        Require(graph != nullptr, "Cannot allocate SOFA filter graph");
        graph->nb_threads = 1;
        avfilter_graph_set_auto_convert(graph,
            static_cast<unsigned>(AVFILTER_AUTO_CONVERT_ALL));
        const auto frequency = std::to_string(rate);
        char layout[128]{};
        Check(av_channel_layout_describe(&kBus, layout, sizeof(layout)), "Describe 7.1.4");
        source = Add("abuffer", "time_base=1/" + frequency + ":sample_rate=" + frequency +
            ":sample_fmt=flt:channel_layout=" + layout);
        auto* sofa = avfilter_graph_alloc_filter(graph, Filter("sofalizer"), "sofalizer");
        Require(sofa != nullptr, "Cannot allocate sofalizer");
        Check(av_opt_set(sofa, "sofa", path, AV_OPT_SEARCH_CHILDREN), "Set SOFA path");
        Check(av_opt_set(sofa, "type", "time", AV_OPT_SEARCH_CHILDREN), "SOFA time mode");
        Check(avfilter_init_str(sofa, nullptr), "Open SOFA asset");
        auto* format = Add("aformat", "sample_fmts=flt:channel_layouts=stereo:sample_rates=" + frequency);
        sink = Add("abuffersink", "");
        Check(avfilter_link(source, 0, sofa, 0), "Link 7.1.4 input");
        Check(avfilter_link(sofa, 0, format, 0), "Link stereo output");
        Check(avfilter_link(format, 0, sink, 0), "Link output sink");
        // FFmpeg inserts the two resamplers around sofalizer; source and sink
        // remain exactly engine-rate packed 7.1.4 / stereo float.
        Check(avfilter_graph_config(graph, nullptr), "SOFA native sample rate / layout negotiation");
        const auto* in = source->outputs[0];
        const auto* out = sink->inputs[0];
        Require(in->format == AV_SAMPLE_FMT_FLT && out->format == AV_SAMPLE_FMT_FLT &&
            in->sample_rate == static_cast<int>(rate) && out->sample_rate == static_cast<int>(rate) &&
            av_channel_layout_compare(&in->ch_layout, &kBus) == 0 && av_channel_layout_compare(&out->ch_layout, &kStereo) == 0,
            "SOFA requires engine-rate packed float 7.1.4 -> stereo");
        input = av_frame_alloc();
        output = av_frame_alloc();
        Require(input && output, "Cannot allocate SOFA frames");
        input->format = AV_SAMPLE_FMT_FLT;
        input->sample_rate = static_cast<int>(rate);
        input->ch_layout = kBus;
        input->nb_samples = static_cast<int>(MaxFrames);
        Check(av_frame_get_buffer(input, 0), "Allocate SOFA input buffer");
    }

    const char* Render(const SpatialRenderBuffer& bus, SpatialRenderBuffer& stereo) noexcept {
        const auto frames = bus.Frames();
        if (!av_frame_is_writable(input)) return "SOFA retained input beyond block";
        input->nb_samples = static_cast<int>(frames);
        input->pts = position;
        auto* packed = reinterpret_cast<float*>(input->data[0]);
        for (std::uint32_t c = 0; c < bus.Channels(); ++c) {
            const auto* plane = bus.Plane(c);
            for (std::uint32_t i = 0; i < frames; ++i) {
                if (!std::isfinite(plane[i])) return "Non-finite SOFA input";
                packed[i * bus.Channels() + c] = plane[i];
            }
        }
        if (av_buffersrc_add_frame_flags(source, input, AV_BUFFERSRC_FLAG_KEEP_REF) < 0)
            return "SOFA rejected input block";
        // Resamplers around sofalizer may emit zero, one or several frames per
        // submitted block. Drain what is ready and carry the remainder.
        for (int guard = 0; guard < 8; ++guard) {
            const int rc = av_buffersink_get_frame(sink, output);
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) break;
            if (rc < 0) return "SOFA filter failed";
            if (output->sample_rate != static_cast<int>(rate) ||
                output->format != AV_SAMPLE_FMT_FLT ||
                av_channel_layout_compare(&output->ch_layout, &kStereo) != 0 || !output->data[0]) {
                av_frame_unref(output);
                return "SOFA changed sample rate or stereo layout";
            }
            Append(reinterpret_cast<const float*>(output->data[0]),
                static_cast<std::uint32_t>(output->nb_samples));
            av_frame_unref(output);
        }
        const auto available = (std::min)(frames, fifoFrames);
        auto* left = stereo.Plane(0);
        auto* right = stereo.Plane(1);
        for (std::uint32_t i = 0; i < available; ++i) {
            const auto index = (fifoOffset + i) * 2u;
            left[i] = fifo[index];
            right[i] = fifo[index + 1];
        }
        // Startup latency is silence, not a failed take: keep the caller's
        // fixed block width and let the FIFO fill on the next blocks.
        for (std::uint32_t i = available; i < frames; ++i) {
            left[i] = 0.0f;
            right[i] = 0.0f;
        }
        fifoOffset += available;
        fifoFrames -= available;
        if (fifoFrames == 0) {
            fifo.clear();
            fifoOffset = 0;
        }
        position += frames;
        return nullptr;
    }

    void Append(const float* data, std::uint32_t frames) {
        if (frames == 0) return;
        if (fifoOffset != 0) {
            fifo.erase(fifo.begin(), fifo.begin() + static_cast<std::ptrdiff_t>(fifoOffset) * 2);
            fifoOffset = 0;
        }
        const auto oldFrames = fifoFrames;
        fifo.resize((static_cast<std::size_t>(oldFrames) + frames) * 2);
        std::copy_n(data, static_cast<std::size_t>(frames) * 2,
            fifo.begin() + static_cast<std::ptrdiff_t>(oldFrames) * 2);
        fifoFrames += frames;
    }

    // Offline only: reject missing LFE, silent ears, aliased directions and
    // long tails outside this node's supported response window. Not a claim
    // of perceptual accuracy or zero acoustic delay.
    void Validate() {
        SpatialRenderBuffer bus, stereo;
        constexpr std::uint32_t window = 4096;
        std::vector<std::vector<float>> responses;
        for (std::uint32_t frames : {256u, 1024u, window}) {
            bus.Resize(12, frames);
            stereo.Resize(2, frames);
            bus.Clear();
            if (const char* reason = Render(bus, stereo)) throw std::runtime_error(reason);
        }
        for (std::uint32_t c = 0; c < 12; ++c) {
            bus.Clear();
            bus.Plane(c)[0] = 0.5f;
            if (const char* reason = Render(bus, stereo)) throw std::runtime_error(reason);
            std::vector<float> response;
            for (std::uint32_t ear = 0; ear < 2; ++ear) {
                const auto* p = stereo.Plane(ear);
                if (std::none_of(p, p + window, [](float v) { return std::abs(v) >= 1e-6f; }))
                    throw std::runtime_error(std::string("Silent SOFA response: ") + SpeakerName(kOrder[c]));
                response.insert(response.end(), p, p + window);
            }
            for (const auto& prior : responses) {
                if (std::equal(prior.begin(), prior.end(), response.begin(),
                    [](float a, float b) { return std::abs(a-b) < 1e-7f; }))
                    throw std::runtime_error(std::string("Duplicate SOFA response: ") + SpeakerName(kOrder[c]));
            }
            responses.push_back(std::move(response));
            bus.Clear();
            if (const char* reason = Render(bus, stereo)) throw std::runtime_error(reason);
            for (std::uint32_t ear = 0; ear < 2; ++ear) {
                const auto* p = stereo.Plane(ear);
                Require(std::none_of(p, p + window, [](float v) { return std::abs(v) >= 1e-6f; }),
                    "SOFA response exceeds supported 4096-frame window");
            }
        }
    }
};

SofaRenderer::~SofaRenderer() {
    Disable();
    CollectRetired();
}

bool SofaRenderer::Prepare(const std::wstring& absoluteFile, std::uint32_t sampleRate, std::string& error) {
    error.clear();
    CollectRetired();
    try {
        Require(sampleRate == 44100 || sampleRate == 48000 || sampleRate == 96000,
            "SOFA supports 44100, 48000 or 96000 Hz only");
        const auto& layout = GetLayout(LayoutId::Layout7_1_4);
        Require(layout.channels == std::size(kOrder) && std::equal(std::begin(kOrder), std::end(kOrder), layout.speakers.begin()),
            "Unsupported 7.1.4 channel order");
        const std::filesystem::path path(absoluteFile);
        Require(absoluteFile.find(L'\0') == std::wstring::npos && path.is_absolute() &&
            path.root_name().native().size() == 2 && _wcsicmp(path.extension().c_str(), L".sofa") == 0,
            "Expected an absolute local drive path to a .sofa file");
        Asset asset(absoluteFile.c_str());
        LARGE_INTEGER length{};
        Require(asset.handle != INVALID_HANDLE_VALUE && GetFileType(asset.handle) == FILE_TYPE_DISK &&
            GetFileSizeEx(asset.handle, &length) && length.QuadPart > 0 && length.QuadPart <= 128ll * 1024 * 1024,
            "SOFA asset missing, inaccessible, empty or larger than 128 MiB");
        // 3FP delay-loads both libraries; check availability on this worker first.
        const auto load = [](const wchar_t* dll) { return LoadLibraryW(dll); };
        std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> util(load(L"avutil-61.dll"), FreeLibrary);
        std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> filter(load(L"avfilter-12.dll"), FreeLibrary);
        Require(util && filter, "Missing FFmpeg SOFA runtime or its dependencies");
        const auto utf8 = path.u8string();
        const auto* name = reinterpret_cast<const char*>(utf8.c_str());
        {
            State probe;
            probe.Build(name, sampleRate);
            probe.Validate();
        }
        auto next = std::make_unique<State>();
        next->Build(name, sampleRate);
        Publish(next.release());
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

void SofaRenderer::Publish(State* next) noexcept {
    // Single-reader hazard pointer. Seq-cst order ensures the reader either
    // protects old before our scan, or observes the replacement on recheck.
    auto* old = current_.exchange(next);
    const auto* active = inUse_.load();
    if (retired_ != active) {
        delete retired_;
        retired_ = nullptr;
    }
    if (old && old == active) retired_ = old;
    else delete old;
}

void SofaRenderer::CollectRetired() noexcept {
    if (retired_ && retired_ != inUse_.load()) {
        delete retired_;
        retired_ = nullptr;
    }
}

void SofaRenderer::Disable() noexcept { Publish(nullptr); }

bool SofaRenderer::Ready() const noexcept {
    const auto* state = current_.load();
    return state && !state->failed.load();
}

bool SofaRenderer::Process(const SpatialRenderBuffer& bus, LayoutId layout, std::uint32_t sampleRate,
    SpatialRenderBuffer& stereo) noexcept {
    auto* state = current_.load();
    inUse_.store(state);
    const char* reason = nullptr;
    if (!state) reason = "SOFA not configured";
    else if (state != current_.load()) reason = "SOFA graph changed during block acquisition";
    else if (state->failed.load()) reason = "SOFA graph invalid; reprepare required";
    else {
        if (layout != LayoutId::Layout7_1_4 || bus.Channels() != 12 || stereo.Channels() != 2)
            reason = "SOFA requires 7.1.4 input and stereo destination";
        else if (sampleRate != state->rate) reason = "SOFA sample rate changed";
        else if (!bus.Frames() || bus.Frames() > MaxFrames || bus.Frames() != stereo.Frames())
            reason = "Unsupported SOFA frame count";
        else reason = state->Render(bus, stereo);
        if (reason) state->failed.store(true);
    }
    inUse_.store(nullptr);
    lastError_.store(reason ? reason : "");
    return reason == nullptr;
}

} // namespace FFFPlayer::Spatial
