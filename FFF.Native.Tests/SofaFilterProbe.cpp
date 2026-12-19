// Offline only. Run build_sofa_probe.ps1 [-Sofa @('a.sofa','b.sofa')].
// Each impulse starts with an empty graph: no state leaks between directions.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/opt.h>
}

namespace {
using Clock = std::chrono::steady_clock;
constexpr AVChannelLayout bus = AV_CHANNEL_LAYOUT_7POINT1POINT4_BACK;
constexpr AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
constexpr int block = 256, impulse = 2048, samples = 65536;
constexpr float amplitude = 0.5f;
constexpr const char* channels[] = {"FL","FR","FC","LFE","BL","BR","SL","SR","TFL","TFR","TBL","TBR"};
static_assert(std::size(channels) == bus.nb_channels);

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}
void check(int rc, const char* step) {
    if (rc >= 0) return;
    char text[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(rc, text, sizeof(text));
    throw std::runtime_error(std::string(step) + ": " + text + " (" + std::to_string(rc) + ")");
}
const AVFilter* lookup(const char* name) {
    auto f = avfilter_get_by_name(name);
    require(f != nullptr, std::string("missing filter ") + name);
    return f;
}
struct Graph {
    AVFilterGraph* graph = avfilter_graph_alloc();
    AVFilterContext *src{}, *filter{}, *sink{};
    Graph() { require(graph != nullptr, "alloc graph"); graph->nb_threads = 1; }
    Graph(const Graph&) = delete;
    ~Graph() { avfilter_graph_free(&graph); }

    AVFilterContext* add(const char* name, const std::string& args) {
        AVFilterContext* ctx{};
        check(avfilter_graph_create_filter(&ctx, lookup(name), name, args.c_str(), nullptr, graph), name);
        return ctx;
    }
    void initSofa(const std::string& file) {
        filter = avfilter_graph_alloc_filter(graph, lookup("sofalizer"), "sofalizer");
        require(filter != nullptr, "alloc sofalizer");
        // Pass the literal path, not a filter expression (Windows drive letters, quotes).
        check(av_opt_set(filter, "sofa", file.c_str(), AV_OPT_SEARCH_CHILDREN), "set sofa");
        check(avfilter_init_str(filter, nullptr), "init sofalizer");
    }
    void build(int rate, int channel, const std::string& file, bool automatic) {
        if (!automatic) avfilter_graph_set_auto_convert(graph, static_cast<unsigned>(AVFILTER_AUTO_CONVERT_NONE));
        const auto hz = std::to_string(rate);
        char layout[128]{};
        check(av_channel_layout_describe(&bus, layout, sizeof(layout)), "describe layout");
        src = add("abuffer", "time_base=1/" + hz + ":sample_rate=" + hz + ":sample_fmt=flt:channel_layout=" + layout);
        if (file.empty()) {
            // Control only: route the named FFmpeg channel to both ears without gain.
            const std::string name = channels[channel];
            filter = add("pan", "stereo|FL=" + name + "|FR=" + name);
        } else initSofa(file);
        auto fmt = add("aformat", "sample_fmts=flt:channel_layouts=stereo:sample_rates=" + hz);
        sink = add("abuffersink", "");
        check(avfilter_link(src, 0, filter, 0), "link input");
        check(avfilter_link(filter, 0, fmt, 0), "link output");
        check(avfilter_link(fmt, 0, sink, 0), "link sink");
        check(avfilter_graph_config(graph, nullptr), "configure graph");
        require(av_channel_layout_compare(&filter->inputs[0]->ch_layout, &bus) == 0, "7.1.4 lost before filter");
        require(av_channel_layout_compare(&filter->outputs[0]->ch_layout, &stereo) == 0, "not native stereo");
    }
};

struct Response {
    std::vector<float> pcm;
    int firstPull = -1;
    void measure(Graph& g, int rate, int channel) {
        auto release = [](AVFrame* f) { av_frame_free(&f); };
        std::unique_ptr<AVFrame, decltype(release)> f(av_frame_alloc(), release);
        require(f != nullptr, "alloc frame");
        for (int pos = 0; pos <= samples; pos += block) {
            if (pos == samples) check(av_buffersrc_close(g.src, pos, 0), "close");
            else {
                f->format = AV_SAMPLE_FMT_FLT;
                f->sample_rate = rate;
                f->ch_layout = bus;
                f->nb_samples = block;
                f->pts = pos;
                check(av_frame_get_buffer(f.get(), 0), "input buffer");
                auto p = reinterpret_cast<float*>(f->data[0]);
                std::fill_n(p, block * bus.nb_channels, 0.f);
                if (pos == impulse) p[channel] = amplitude;
                check(av_buffersrc_add_frame(g.src, f.get()), "push");
            }
            for (;;) {
                int rc = av_buffersink_get_frame(g.sink, f.get());
                if (rc == AVERROR_EOF && pos == samples) return;
                if (rc == AVERROR(EAGAIN) && pos < samples) break;
                check(rc, "pull/drain");
                require(f->format == AV_SAMPLE_FMT_FLT && f->sample_rate == rate &&
                    av_channel_layout_compare(&f->ch_layout, &stereo) == 0, "unexpected sink format");
                require(f->nb_samples > 0 && pcm.size()/2 + f->nb_samples <= samples * 2, "unexpected output length");
                if (firstPull < 0) firstPull = std::min(samples, pos + block);
                auto p = reinterpret_cast<const float*>(f->data[0]);
                pcm.insert(pcm.end(), p, p + 2 * f->nb_samples);
                av_frame_unref(f.get());
            }
        }
    }
    bool report(bool control) const {
        std::cout << " first_pull_after=" << firstPull << " output_frames=" << pcm.size()/2;
        bool ok = !pcm.empty() && (!control || pcm.size() == samples * 2);
        for (int ear : {0,1}) {
            double peak = 0, energy = 0;
            int onset = -1, at = -1;
            for (int i = 0; i < static_cast<int>(pcm.size()/2); ++i) {
                double v = pcm[2*i + ear];
                require(std::isfinite(v), "nonfinite PCM");
                if (control && v != (i == impulse ? amplitude : 0)) ok = false;
                energy += v*v;
                if (onset < 0 && std::abs(v) >= 1e-6) onset = i;
                if (std::abs(v) > peak) { peak = std::abs(v); at = i; }
            }
            std::cout << (ear ? " R" : " L") << "_peak=" << peak << " energy=" << energy;
            if (onset < 0) ok = false;
            else std::cout << " onset_delta=" << onset-impulse << " peak_delta=" << at-impulse
                           << " peak_dBFS=" << 20*std::log10(peak);
        }
        return ok;
    }
};

bool run(int rate, const std::string& file, bool automatic) {
    bool ok = true;
    std::array<Response, bus.nb_channels> results;
    for (int c = 0; c < bus.nb_channels; ++c) {
        std::cout << (file.empty() ? "PAN_CONTROL" : "SOFA") << " rate=" << rate
                  << " mode=" << (automatic ? "auto" : "strict") << " channel=" << channels[c];
        try {
            auto start = Clock::now();
            Graph g;
            g.build(rate, c, file, automatic);
            auto ms = std::chrono::duration<double, std::milli>(Clock::now()-start).count();
            std::cout << " build_ms=" << ms << " native_hz=" << g.filter->inputs[0]->sample_rate
                      << '/' << g.filter->outputs[0]->sample_rate << " extra_filters=" << g.graph->nb_filters-4;
            results[c].measure(g, rate, c);
            bool pass = results[c].report(file.empty());
            if (!file.empty()) {
                for (int prev = 0; prev < c; ++prev) {
                    if (results[prev].pcm == results[c].pcm) {
                        std::cout << " duplicate=" << channels[prev];
                        pass = false;
                    }
                }
            }
            std::cout << (pass ? " OK\n" : " CHECK\n");
            ok &= pass;
        } catch (const std::exception& ex) {
            std::cout << " ERROR " << ex.what() << '\n';
            // Configuration does not depend on the impulse channel for SOFA.
            if (!file.empty() && results[c].firstPull < 0) return false;
            ok = false;
        }
    }
    return ok;
}
} // namespace

int wmain(int argc, wchar_t** argv) try {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    // Pin both public DLLs from the configured dependency root even if the
    // developer PATH contains another FFmpeg. Keep loaded until process exit.
    const DWORD dependencyRootSize = GetEnvironmentVariableW(L"FFF_NATIVE_DEPENDENCY_ROOT", nullptr, 0);
    if (dependencyRootSize == 0) {
        std::cout << "LOAD ERROR FFF_NATIVE_DEPENDENCY_ROOT is not set\n";
        return 2;
    }
    std::wstring dependencyRoot(dependencyRootSize, L'\0');
    const DWORD dependencyRootLength = GetEnvironmentVariableW(
        L"FFF_NATIVE_DEPENDENCY_ROOT", dependencyRoot.data(), dependencyRootSize);
    if (dependencyRootLength == 0 || dependencyRootLength >= dependencyRootSize) {
        std::cout << "LOAD ERROR could not read FFF_NATIVE_DEPENDENCY_ROOT\n";
        return 2;
    }
    dependencyRoot.resize(dependencyRootLength);
    const auto ffmpegBin = std::filesystem::path(dependencyRoot) / L"ffmpeg" / L"bin" / L"x64";
    for (auto dll : {"avutil-61.dll", "avfilter-12.dll"}) {
        auto path = ffmpegBin / dll;
        auto module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!module) {
            auto error = GetLastError();
            std::cout << "LOAD ERROR " << dll << " Win32=" << error << " (check transitive DLLs)\n";
            return 2;
        }
        std::cout << "loaded=" << path.string() << '\n';
    }
    av_log_set_level(AV_LOG_ERROR);
    std::cout << "avfilter=" << avfilter_version() << " avutil=" << avutil_version()
              << " block=" << block << " impulse_index=" << impulse << " amplitude=" << amplitude
              << " input_frames=" << samples << " onset_threshold=1e-6 deltas=output_sample_index-input_index\n";
    bool ok = true;
    for (int rate : {44100,48000,96000}) ok &= run(rate, {}, false);
    lookup("sofalizer");
    std::cout << "sofalizer registered\n";
    Graph missing;
    const std::string absent = "__missing_probe_asset__.sofa";
    require(!std::filesystem::exists(absent), "missing asset sentinel already exists");
    try {
        missing.initSofa(absent);
        std::cout << "missing file accepted at initialization; check deferred loading\n";
        ok = false;
    } catch (const std::exception& ex) {
        std::cout << "missing asset: " << ex.what() << '\n';
        if (!std::string(ex.what()).starts_with("init sofalizer:")) throw;
    }
    if (argc == 1) std::cout << "SKIP SOFA impulse, rates, latency, LFE, gain and rebuild: no local asset supplied. PAN is NOT SOFA.\n";
    std::string previous;
    for (int i = 1; i < argc; ++i) {
        auto file = std::filesystem::path(argv[i]).u8string();
        std::string utf8(reinterpret_cast<const char*>(file.data()), file.size());
        require(!utf8.empty(), "empty SOFA path");
        std::cout << "asset=" << utf8 << '\n';
        for (int rate : {44100,48000,96000}) {
            // Time only construction while an old graph is still alive, not a
            // real-time crossfade. One supplied asset exercises same-file reload.
            try {
                Graph old;
                old.build(rate, 0, previous.empty() ? utf8 : previous, true);
                auto start = Clock::now();
                Graph replacement;
                replacement.build(rate, 0, utf8, true);
                auto ms = std::chrono::duration<double, std::milli>(Clock::now()-start).count();
                std::cout << "REBUILD rate=" << rate << " from=" << (previous.empty() ? utf8 : previous)
                          << " to=" << utf8 << " auto_build_ms=" << ms << '\n';
            } catch (const std::exception& ex) {
                std::cout << "REBUILD rate=" << rate << " ERROR " << ex.what() << '\n';
                ok = false;
            }
            if (!run(rate, utf8, false)) {
                std::cout << "strict failed; retry with automatic conversions\n";
                ok &= run(rate, utf8, true);
            }
        }
        previous = utf8;
    }
    return ok ? 0 : 1;
} catch (const std::exception& ex) {
    std::cerr << "Probe failed: " << ex.what() << '\n';
    return 1;
}
