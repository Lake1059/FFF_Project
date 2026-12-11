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
        std::array<std::uint8_t*, AV_NUM_DATA_POINTERS> output{};
        for (int channel = 0; channel < channels; ++channel) {
            output[channel] = reinterpret_cast<std::uint8_t*>(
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
    if (frame.sampleRate != impl_->config.sampleRate) {
        error = "SpatialAudioBridge: spatial frame sample rate does not match the endpoint";
        return nullptr;
    }
    SpatialRenderBuffer rendered;
    if (!impl_->engine.Process(frame, rendered, error)) return nullptr;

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

void SpatialAudioBridge::ResetMeters() noexcept {
    impl_->engine.ResetMeters();
}

void SpatialAudioBridge::SetElementGain(const std::uint32_t id, const float gainDb) noexcept {
    impl_->engine.SetElementGain(id, gainDb);
}

} // namespace FFFPlayer::Spatial
