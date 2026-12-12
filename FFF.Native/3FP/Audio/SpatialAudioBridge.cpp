#include "pch.h"

#include "3FP/Audio/SpatialAudioBridge.h"

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <cstring>
#include <map>

namespace FFFPlayer::Spatial {
namespace {

constexpr const char* kSpatialProcessedMetadata = "FFF3FP_SPATIAL_PROCESSED";

bool HasChannel(const AVChannelLayout& layout, const AVChannel channel) noexcept {
    for (int index = 0; index < layout.nb_channels; ++index) {
        if (av_channel_layout_channel_from_index(&layout, static_cast<unsigned int>(index)) == channel)
            return true;
    }
    return false;
}

SpeakerId SpeakerFromAvChannel(const AVChannel channel) noexcept {
    switch (channel) {
        case AV_CHAN_FRONT_LEFT: return SpeakerId::FrontLeft;
        case AV_CHAN_FRONT_RIGHT: return SpeakerId::FrontRight;
        case AV_CHAN_FRONT_CENTER: return SpeakerId::FrontCenter;
        case AV_CHAN_LOW_FREQUENCY: return SpeakerId::LowFrequency;
        case AV_CHAN_BACK_LEFT: return SpeakerId::BackLeft;
        case AV_CHAN_BACK_RIGHT: return SpeakerId::BackRight;
        case AV_CHAN_FRONT_LEFT_OF_CENTER: return SpeakerId::FrontLeftOfCenter;
        case AV_CHAN_FRONT_RIGHT_OF_CENTER: return SpeakerId::FrontRightOfCenter;
        case AV_CHAN_BACK_CENTER: return SpeakerId::BackCenter;
        case AV_CHAN_SIDE_LEFT: return SpeakerId::SideLeft;
        case AV_CHAN_SIDE_RIGHT: return SpeakerId::SideRight;
        case AV_CHAN_TOP_FRONT_LEFT: return SpeakerId::TopFrontLeft;
        case AV_CHAN_TOP_FRONT_CENTER: return SpeakerId::TopFrontCenter;
        case AV_CHAN_TOP_FRONT_RIGHT: return SpeakerId::TopFrontRight;
        case AV_CHAN_TOP_BACK_LEFT: return SpeakerId::TopBackLeft;
        case AV_CHAN_TOP_BACK_CENTER: return SpeakerId::TopBackCenter;
        case AV_CHAN_TOP_BACK_RIGHT: return SpeakerId::TopBackRight;
        case AV_CHAN_TOP_SIDE_LEFT: return SpeakerId::TopSideLeft;
        case AV_CHAN_TOP_SIDE_RIGHT: return SpeakerId::TopSideRight;
        case AV_CHAN_WIDE_LEFT: return SpeakerId::WideLeft;
        case AV_CHAN_WIDE_RIGHT: return SpeakerId::WideRight;
        default: return SpeakerId::Unknown;
    }
}

LayoutId LayoutFromAvLayout(const AVChannelLayout& layout) noexcept {
    const auto channels = layout.nb_channels;
    if (channels == 1) return LayoutId::Mono;
    if (channels == 2) return LayoutId::Stereo;
    if (channels == 6) return LayoutId::Layout5_1;
    if (channels == 8) {
        const auto hasTop = HasChannel(layout, AV_CHAN_TOP_FRONT_LEFT) ||
            HasChannel(layout, AV_CHAN_TOP_FRONT_RIGHT);
        return hasTop ? LayoutId::Layout5_1_2 : LayoutId::Layout7_1;
    }
    if (channels == 10) {
        const auto hasTopBack = HasChannel(layout, AV_CHAN_TOP_BACK_LEFT) ||
            HasChannel(layout, AV_CHAN_TOP_BACK_RIGHT);
        return hasTopBack ? LayoutId::Layout5_1_4 : LayoutId::Layout7_1_2;
    }
    if (channels == 12) return LayoutId::Layout7_1_4;
    if (channels == 16) return LayoutId::Layout9_1_6;
    return LayoutForChannels(channels);
}

struct ChannelLayoutGuard {
    AVChannelLayout layout{};
    bool owns = false;

    ~ChannelLayoutGuard() {
        if (owns) av_channel_layout_uninit(&layout);
    }

    const AVChannelLayout* Resolve(const AVFrame* frame) noexcept {
        if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
            av_channel_layout_default(&layout, frame->ch_layout.nb_channels);
            owns = true;
            return &layout;
        }
        return &frame->ch_layout;
    }
};

} // namespace

struct SpatialAudioBridge::Impl {
    SpatialEngine engine;
    SpatialRenderConfig config{};
    // Guards `config` for the host's read-back on the UI thread. Mutations stay
    // on the session worker, which is also the only thread calling Process().
    mutable std::mutex configMutex;
    SwrContext* swr = nullptr;
    AVChannelLayout swrInputLayout{};
    int swrInputFormat = -1;
    int swrInputRate = 0;
    std::vector<std::vector<float>> converted;
    std::vector<const float*> planes;
    SpatialFrame frame;

    // Per-element resamplers for the IAMF / module path. A fresh SwrContext per
    // frame would discard the filter delay at every boundary (audible clicks on
    // 44.1 kHz content routed to a 48 kHz endpoint), so each element keeps its
    // own state for as long as its id/channel count stays the same.
    struct ElementResampler {
        SwrContext* converter = nullptr;
        AVChannelLayout layout{};
        int channels = 0;
        int inputRate = 0;
        int outputRate = 0;

        ~ElementResampler() {
            if (converter != nullptr) swr_free(&converter);
            av_channel_layout_uninit(&layout);
        }
    };
    std::map<std::uint64_t, ElementResampler> elementResamplers;

    ~Impl() {
        if (swr != nullptr) swr_free(&swr);
        av_channel_layout_uninit(&swrInputLayout);
    }

    void ResetConverter() noexcept {
        if (swr != nullptr) swr_free(&swr);
        av_channel_layout_uninit(&swrInputLayout);
        swrInputFormat = -1;
        swrInputRate = 0;
        converted.clear();
        planes.clear();
        elementResamplers.clear();
    }
};

SpatialAudioBridge::SpatialAudioBridge() : impl_(std::make_unique<Impl>()) {}
SpatialAudioBridge::~SpatialAudioBridge() = default;

bool SpatialAudioBridge::Configure(const std::uint32_t sampleRate,
    const std::uint32_t outputChannels, std::string& error) {
    if (sampleRate == 0 || outputChannels == 0) {
        error = "SpatialAudioBridge: sample rate and output channels are required";
        return false;
    }
    const auto layout = LayoutForChannels(outputChannels);
    if (layout == LayoutId::Unknown || GetLayout(layout).channels != outputChannels) {
        error = "SpatialAudioBridge: unsupported output channel count";
        return false;
    }
    SpatialRenderConfig config;
    config.sampleRate = sampleRate;
    config.outputChannels = outputChannels;
    config.outputLayout = layout;
    config.headphone = outputChannels == 2;
    if (!impl_->engine.Configure(config, error)) return false;
    bool changed = false;
    {
        std::lock_guard lock(impl_->configMutex);
        changed = impl_->config.sampleRate != sampleRate ||
            impl_->config.outputChannels != outputChannels ||
            impl_->config.outputLayout != layout;
        impl_->config = config;
    }
    if (changed) impl_->ResetConverter();
    return true;
}

bool SpatialAudioBridge::ApplyTuning(const SpatialRenderConfig& tuning,
    std::string& error) {
    SpatialRenderConfig config;
    {
        std::lock_guard lock(impl_->configMutex);
        config = impl_->config;
    }
    if (config.sampleRate == 0 || config.outputChannels == 0) {
        error = "SpatialAudioBridge: not configured";
        return false;
    }
    // Endpoint geometry stays as the session derived it; only the post-stage
    // fields the host owns are replaced.
    config.masterGainDb = tuning.masterGainDb;
    config.bedPolicy = tuning.bedPolicy;
    config.hoaMaxOrder = tuning.hoaMaxOrder;
    config.monoMonitor = tuning.monoMonitor;
    config.objectWidthScale = tuning.objectWidthScale;
    config.objectDivergenceScale = tuning.objectDivergenceScale;
    config.hrtfHeadWidthScale = tuning.hrtfHeadWidthScale;
    config.hrtfEarHeight = tuning.hrtfEarHeight;
    config.hrtfItdScale = tuning.hrtfItdScale;
    config.hrtfBrightnessDb = tuning.hrtfBrightnessDb;
    config.hrtfCrossfeed = tuning.hrtfCrossfeed;
    config.bassManagement = tuning.bassManagement;
    config.bassCrossoverHz = tuning.bassCrossoverHz;
    config.bassGainDb = tuning.bassGainDb;
    config.limiter = tuning.limiter;
    config.limiterThresholdDb = tuning.limiterThresholdDb;
    config.limiterReleaseMs = tuning.limiterReleaseMs;
    if (!impl_->engine.Configure(config, error)) return false;
    {
        std::lock_guard lock(impl_->configMutex);
        impl_->config = config;
    }
    return true;
}

bool SpatialAudioBridge::ShouldProcess(const AVFrame* const frame) const noexcept {
    if (frame == nullptr || frame->nb_samples <= 0) return false;
    if (impl_->config.sampleRate == 0 || impl_->config.outputChannels == 0) return false;
    if (frame->ch_layout.nb_channels <= 2) return false;
    if (frame->metadata != nullptr &&
        av_dict_get(frame->metadata, kSpatialProcessedMetadata, nullptr, 0) != nullptr)
        return false;
    return true;
}

AVFrame* SpatialAudioBridge::Process(const AVFrame* const frame,
    const std::int64_t position100ns, std::string& error) noexcept {
    if (!ShouldProcess(frame)) {
        error = "SpatialAudioBridge: frame is outside the spatial bridge";
        return nullptr;
    }

    const auto channels = frame->ch_layout.nb_channels;
    ChannelLayoutGuard layoutGuard;
    const AVChannelLayout* sourceLayout = layoutGuard.Resolve(frame);
    const auto sourceLayoutId = LayoutFromAvLayout(*sourceLayout);
    std::vector<ChannelMapEntry> sourceMap;
    sourceMap.reserve(static_cast<std::size_t>(channels));
    for (int channel = 0; channel < channels; ++channel) {
        ChannelMapEntry entry;
        entry.srcChannel = static_cast<std::uint32_t>(channel);
        entry.speaker = SpeakerFromAvChannel(av_channel_layout_channel_from_index(
            sourceLayout, static_cast<unsigned int>(channel)));
        sourceMap.push_back(entry);
    }

    const bool direct = frame->format == AV_SAMPLE_FMT_FLTP &&
        frame->sample_rate == static_cast<int>(impl_->config.sampleRate);
    std::uint32_t frames = static_cast<std::uint32_t>(frame->nb_samples);

    if (direct) {
        impl_->planes.resize(static_cast<std::size_t>(channels));
        for (int channel = 0; channel < channels; ++channel) {
            impl_->planes[static_cast<std::size_t>(channel)] =
                reinterpret_cast<const float*>(frame->extended_data[channel]);
        }
    } else {
        if (impl_->swr == nullptr || frame->format != impl_->swrInputFormat ||
            frame->sample_rate != impl_->swrInputRate ||
            av_channel_layout_compare(sourceLayout, &impl_->swrInputLayout) != 0) {
            impl_->ResetConverter();
            AVChannelLayout convertedLayout{};
            if (av_channel_layout_copy(&convertedLayout, sourceLayout) < 0) {
                error = "SpatialAudioBridge: cannot copy the source layout";
                return nullptr;
            }
            const auto result = swr_alloc_set_opts2(&impl_->swr, &convertedLayout,
                AV_SAMPLE_FMT_FLTP, static_cast<int>(impl_->config.sampleRate),
                sourceLayout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate,
                0, nullptr);
            av_channel_layout_uninit(&convertedLayout);
            if (result < 0 || impl_->swr == nullptr || swr_init(impl_->swr) < 0) {
                impl_->ResetConverter();
                error = "SpatialAudioBridge: cannot create the spatial resampler";
                return nullptr;
            }
            if (av_channel_layout_copy(&impl_->swrInputLayout, sourceLayout) < 0) {
                impl_->ResetConverter();
                error = "SpatialAudioBridge: cannot cache the source layout";
                return nullptr;
            }
            impl_->swrInputFormat = frame->format;
            impl_->swrInputRate = frame->sample_rate;
        }

        const auto capacity = swr_get_out_samples(impl_->swr, frame->nb_samples);
        if (capacity <= 0) {
            error = "SpatialAudioBridge: resampler returned no capacity";
            return nullptr;
        }
        impl_->converted.resize(static_cast<std::size_t>(channels));
        for (auto& plane : impl_->converted) plane.resize(static_cast<std::size_t>(capacity));
        // IAMF presentations can carry more than AV_NUM_DATA_POINTERS channels
        // (a 7.1.4 presentation is 12), so the output pointer table must grow
        // with the source. A fixed std::array here overran the stack on the
        // final libiamf PCM whenever the element path was not used.
        std::vector<std::uint8_t*> output(static_cast<std::size_t>(channels));
        for (int channel = 0; channel < channels; ++channel) {
            output[static_cast<std::size_t>(channel)] = reinterpret_cast<std::uint8_t*>(
                impl_->converted[static_cast<std::size_t>(channel)].data());
        }
        const auto produced = swr_convert(impl_->swr, output.data(), capacity,
            const_cast<const std::uint8_t**>(frame->extended_data), frame->nb_samples);
        if (produced < 0) {
            error = "SpatialAudioBridge: spatial resampling failed";
            return nullptr;
        }
        if (produced == 0) {
            error = "SpatialAudioBridge: spatial resampler produced no samples";
            return nullptr;
        }
        frames = static_cast<std::uint32_t>(produced);
        impl_->planes.resize(static_cast<std::size_t>(channels));
        for (int channel = 0; channel < channels; ++channel) {
            impl_->planes[static_cast<std::size_t>(channel)] =
                impl_->converted[static_cast<std::size_t>(channel)].data();
        }
    }

    auto& spatialFrame = impl_->frame;
    spatialFrame = {};
    spatialFrame.pts = position100ns;
    spatialFrame.sampleRate = impl_->config.sampleRate;
    spatialFrame.frames = frames;
    SpatialElement bed;
    bed.id = 0;
    bed.type = ElementType::Bed;
    bed.channels = static_cast<std::uint32_t>(channels);
    bed.frames = frames;
    bed.planar = impl_->planes.data();
    bed.layout = sourceLayoutId;
    bed.bedPolicy = impl_->config.bedPolicy;
    bed.channelMap = sourceMap;
    spatialFrame.elements.push_back(std::move(bed));

    SpatialRenderBuffer rendered;
    if (!impl_->engine.Process(spatialFrame, rendered, error)) return nullptr;

    AVFrame* output = av_frame_alloc();
    if (output == nullptr) {
        error = "SpatialAudioBridge: cannot allocate the rendered frame";
        return nullptr;
    }
    output->format = AV_SAMPLE_FMT_FLTP;
    output->sample_rate = static_cast<int>(impl_->config.sampleRate);
    av_channel_layout_default(&output->ch_layout, static_cast<int>(impl_->config.outputChannels));
    output->nb_samples = static_cast<int>(rendered.Frames());
    if (av_frame_get_buffer(output, 32) < 0) {
        av_frame_free(&output);
        error = "SpatialAudioBridge: cannot allocate rendered planes";
        return nullptr;
    }
    for (std::uint32_t channel = 0; channel < rendered.Channels(); ++channel) {
        std::memcpy(output->extended_data[channel], rendered.Plane(channel),
            static_cast<std::size_t>(rendered.Frames()) * sizeof(float));
    }
    av_dict_set(&output->metadata, kSpatialProcessedMetadata, "1", 0);
    output->pts = AV_NOPTS_VALUE;
    return output;
}

AVFrame* SpatialAudioBridge::ProcessSpatialFrame(const SpatialFrame& frame,
    std::string& error) noexcept {
    if (impl_->config.sampleRate == 0 || impl_->config.outputChannels == 0) {
        error = "SpatialAudioBridge: not configured";
        return nullptr;
    }

    // IAMF and licensed modules can hand us 44.1 kHz content while the endpoint
    // runs at 48 kHz. Resample each element before the engine so the spatial
    // path does not silently fall back to libiamf's final bed on that mismatch.
    SpatialFrame resampled;
    SpatialFrame emptyFrame;
    const SpatialFrame* input = &frame;
    std::vector<std::vector<std::vector<float>>> resampledPlanes;
    std::vector<std::vector<const float*>> resampledPointers;
    if (frame.elements.empty()) {
        // libiamf's final drain can produce one frame after the last access
        // unit; it has no element records but still occupies time. Render it as
        // silence at the endpoint rate so the caller can keep a one-to-one
        // decoded/rendered frame count instead of falling back to final PCM.
        emptyFrame = frame;
        emptyFrame.sampleRate = impl_->config.sampleRate;
        if (frame.sampleRate != 0 && frame.sampleRate != impl_->config.sampleRate) {
            const auto scaled = static_cast<std::uint64_t>(frame.frames) *
                impl_->config.sampleRate;
            emptyFrame.frames = static_cast<std::uint32_t>(
                (scaled + frame.sampleRate - 1) / frame.sampleRate);
        }
        input = &emptyFrame;
    } else if (frame.sampleRate != impl_->config.sampleRate) {
        if (frame.sampleRate == 0) {
            error = "SpatialAudioBridge: spatial frame has no sample rate";
            return nullptr;
        }
        resampled = frame;
        resampled.sampleRate = impl_->config.sampleRate;
        resampled.frames = 0;
        resampledPlanes.resize(frame.elements.size());
        resampledPointers.resize(frame.elements.size());
        std::uint32_t commonFrames = 0;
        for (std::size_t index = 0; index < frame.elements.size(); ++index) {
            const auto& source = frame.elements[index];
            if (source.planar == nullptr || source.channels == 0 || source.frames == 0)
                continue;

            // The key has to distinguish two object elements that share an IAMF
            // element id after the decoder splits them: index is stable for a
            // given presentation and the id keeps a reused index from inheriting
            // another element's filter state.
            const auto key = (static_cast<std::uint64_t>(source.id) << 32) |
                static_cast<std::uint64_t>(index & 0xffffffffu);
            auto& state = impl_->elementResamplers[key];
            const bool recreate = state.converter == nullptr ||
                state.channels != static_cast<int>(source.channels) ||
                state.inputRate != frame.sampleRate ||
                state.outputRate != static_cast<int>(impl_->config.sampleRate);
            if (recreate) {
                if (state.converter != nullptr) swr_free(&state.converter);
                av_channel_layout_uninit(&state.layout);
                av_channel_layout_default(&state.layout,
                    static_cast<int>(source.channels));
                const auto allocated = swr_alloc_set_opts2(&state.converter,
                    &state.layout, AV_SAMPLE_FMT_FLTP,
                    static_cast<int>(impl_->config.sampleRate),
                    &state.layout, AV_SAMPLE_FMT_FLTP, frame.sampleRate, 0, nullptr);
                const auto initialized = allocated >= 0 && state.converter != nullptr
                    ? swr_init(state.converter) : -1;
                if (allocated < 0 || initialized < 0) {
                    if (state.converter != nullptr) swr_free(&state.converter);
                    av_channel_layout_uninit(&state.layout);
                    impl_->elementResamplers.erase(key);
                    error = "SpatialAudioBridge: cannot create element resampler";
                    return nullptr;
                }
                state.channels = static_cast<int>(source.channels);
                state.inputRate = frame.sampleRate;
                state.outputRate = static_cast<int>(impl_->config.sampleRate);
            }

            const auto capacity = swr_get_out_samples(state.converter,
                static_cast<int>(source.frames));
            if (capacity <= 0) {
                error = "SpatialAudioBridge: element resampler returned no capacity";
                return nullptr;
            }
            auto& planes = resampledPlanes[index];
            planes.resize(source.channels);
            std::vector<const std::uint8_t*> inputPlanes(source.channels);
            std::vector<std::uint8_t*> outputPlanes(source.channels);
            for (std::uint32_t channel = 0; channel < source.channels; ++channel) {
                planes[channel].resize(static_cast<std::size_t>(capacity));
                inputPlanes[channel] = reinterpret_cast<const std::uint8_t*>(
                    source.planar[channel]);
                outputPlanes[channel] = reinterpret_cast<std::uint8_t*>(
                    planes[channel].data());
            }
            const auto produced = swr_convert(state.converter, outputPlanes.data(),
                capacity, inputPlanes.data(), static_cast<int>(source.frames));
            if (produced <= 0) {
                error = "SpatialAudioBridge: element resampler produced no samples";
                return nullptr;
            }
            commonFrames = std::max(commonFrames,
                static_cast<std::uint32_t>(produced));
        }
        if (commonFrames == 0) {
            error = "SpatialAudioBridge: every spatial element was empty";
            return nullptr;
        }
        // A converter that has just been created has not accumulated the same
        // filter delay as its older siblings. Pad the tail, not the head, so all
        // elements still describe the same time span before the engine mixes
        // them; the alternative is a hard rejection of the whole frame.
        for (std::size_t index = 0; index < frame.elements.size(); ++index) {
            auto& planes = resampledPlanes[index];
            auto& target = resampled.elements[index];
            target.frames = commonFrames;
            if (planes.empty()) {
                target.planar = nullptr;
                continue;
            }
            auto& pointers = resampledPointers[index];
            pointers.resize(planes.size());
            for (std::size_t channel = 0; channel < planes.size(); ++channel) {
                planes[channel].resize(commonFrames, 0.0f);
                pointers[channel] = planes[channel].data();
            }
            target.planar = pointers.data();
        }
        resampled.frames = commonFrames;
        input = &resampled;
    }

    SpatialRenderBuffer rendered;
    if (!impl_->engine.Process(*input, rendered, error)) return nullptr;

    AVFrame* output = av_frame_alloc();
    if (output == nullptr) {
        error = "SpatialAudioBridge: cannot allocate the rendered frame";
        return nullptr;
    }
    output->format = AV_SAMPLE_FMT_FLTP;
    output->sample_rate = static_cast<int>(impl_->config.sampleRate);
    av_channel_layout_default(&output->ch_layout, static_cast<int>(impl_->config.outputChannels));
    output->nb_samples = static_cast<int>(rendered.Frames());
    if (av_frame_get_buffer(output, 32) < 0) {
        av_frame_free(&output);
        error = "SpatialAudioBridge: cannot allocate rendered planes";
        return nullptr;
    }
    for (std::uint32_t channel = 0; channel < rendered.Channels(); ++channel) {
        std::memcpy(output->extended_data[channel], rendered.Plane(channel),
            static_cast<std::size_t>(rendered.Frames()) * sizeof(float));
    }
    av_dict_set(&output->metadata, kSpatialProcessedMetadata, "1", 0);
    output->pts = AV_NOPTS_VALUE;
    return output;
}

void SpatialAudioBridge::Reset() noexcept {
    impl_->engine.Reset();
    impl_->ResetConverter();
}

SpatialScene SpatialAudioBridge::Snapshot() const {
    return impl_->engine.Snapshot();
}

SpatialRenderConfig SpatialAudioBridge::Config() const {
    std::lock_guard lock(impl_->configMutex);
    return impl_->config;
}

SpatialMeter SpatialAudioBridge::Meters() const {
    return impl_->engine.Meters();
}

std::vector<SpatialElementMeter> SpatialAudioBridge::ElementMeters() const {
    return impl_->engine.ElementMeters();
}

std::vector<SpatialElementLoudness> SpatialAudioBridge::ElementLoudness() const {
    return impl_->engine.ElementLoudness();
}

LoudnessSnapshot SpatialAudioBridge::LoudnessMeters() const {
    return impl_->engine.LoudnessMeters();
}

void SpatialAudioBridge::ResetMeters() noexcept {
    impl_->engine.ResetMeters();
}

void SpatialAudioBridge::ResetLoudness() noexcept {
    impl_->engine.ResetLoudness();
}

void SpatialAudioBridge::SetElementGain(const std::uint32_t id, const float gainDb) noexcept {
    impl_->engine.SetElementGain(id, gainDb);
}

void SpatialAudioBridge::SetElementMute(const std::uint32_t id, const bool mute) noexcept {
    impl_->engine.SetElementMute(id, mute);
}

void SpatialAudioBridge::SetElementSolo(const std::uint32_t id, const bool solo) noexcept {
    impl_->engine.SetElementSolo(id, solo);
}

void SpatialAudioBridge::ClearElementSolo() noexcept {
    impl_->engine.ClearElementSolo();
}

void SpatialAudioBridge::SetSpeakerCalibration(
    const SpeakerCalibration& calibration) noexcept {
    impl_->engine.SetSpeakerCalibration(calibration);
}

void SpatialAudioBridge::ClearSpeakerCalibration() noexcept {
    impl_->engine.ClearSpeakerCalibration();
}

std::vector<SpeakerCalibration> SpatialAudioBridge::SpeakerCalibrations() const {
    return impl_->engine.SpeakerCalibrations();
}

void SpatialAudioBridge::SetTestSignal(const SpeakerId speaker, const std::uint32_t mode,
    const float levelDb, const bool enabled) noexcept {
    impl_->engine.SetTestSignal(speaker, mode, levelDb, enabled);
}

void SpatialAudioBridge::SetNormalizationGainDb(const float gainDb) noexcept {
    impl_->engine.SetNormalizationGainDb(gainDb);
}

} // namespace FFFPlayer::Spatial
