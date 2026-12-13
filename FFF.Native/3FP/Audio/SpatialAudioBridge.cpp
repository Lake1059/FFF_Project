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
#include <limits>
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

AVChannel AvChannelFromSpeaker(const SpeakerId id) noexcept {
    switch (id) {
        case SpeakerId::FrontLeft: return AV_CHAN_FRONT_LEFT;
        case SpeakerId::FrontRight: return AV_CHAN_FRONT_RIGHT;
        case SpeakerId::FrontCenter: return AV_CHAN_FRONT_CENTER;
        case SpeakerId::LowFrequency: return AV_CHAN_LOW_FREQUENCY;
        case SpeakerId::BackLeft: return AV_CHAN_BACK_LEFT;
        case SpeakerId::BackRight: return AV_CHAN_BACK_RIGHT;
        case SpeakerId::FrontLeftOfCenter: return AV_CHAN_FRONT_LEFT_OF_CENTER;
        case SpeakerId::FrontRightOfCenter: return AV_CHAN_FRONT_RIGHT_OF_CENTER;
        case SpeakerId::BackCenter: return AV_CHAN_BACK_CENTER;
        case SpeakerId::SideLeft: return AV_CHAN_SIDE_LEFT;
        case SpeakerId::SideRight: return AV_CHAN_SIDE_RIGHT;
        case SpeakerId::TopFrontLeft: return AV_CHAN_TOP_FRONT_LEFT;
        case SpeakerId::TopFrontCenter: return AV_CHAN_TOP_FRONT_CENTER;
        case SpeakerId::TopFrontRight: return AV_CHAN_TOP_FRONT_RIGHT;
        case SpeakerId::TopBackLeft: return AV_CHAN_TOP_BACK_LEFT;
        case SpeakerId::TopBackCenter: return AV_CHAN_TOP_BACK_CENTER;
        case SpeakerId::TopBackRight: return AV_CHAN_TOP_BACK_RIGHT;
        case SpeakerId::TopSideLeft: return AV_CHAN_TOP_SIDE_LEFT;
        case SpeakerId::TopSideRight: return AV_CHAN_TOP_SIDE_RIGHT;
        case SpeakerId::WideLeft: return AV_CHAN_WIDE_LEFT;
        case SpeakerId::WideRight: return AV_CHAN_WIDE_RIGHT;
        case SpeakerId::LowFrequency2: return AV_CHAN_LOW_FREQUENCY_2;
        default: return AV_CHAN_NONE;
    }
}

// FFmpeg's default 10/12/16-channel layouts are 5.1.4/5.1.6/9.1.6, not the
// kernel's 5.1.4 (BL/BR bed) / 7.1.4 (BL/BR+SL/SR) / 9.1.6 (wide) order. Label
// the rendered planes explicitly so a 12-channel AVFrame cannot be mistaken for
// 5.1.6 after the bridge (and so swresample/WASAPI folds the right speakers).
AVChannelLayout OutputChannelLayout(const std::uint32_t channels) noexcept {
    AVChannelLayout layout{};
    const auto layoutId = LayoutForChannels(channels);
    if (layoutId == LayoutId::Unknown) {
        av_channel_layout_default(&layout, static_cast<int>(channels));
        return layout;
    }
    const auto& definition = GetLayout(layoutId);
    av_channel_layout_custom_init(&layout, static_cast<int>(channels));
    for (std::uint32_t index = 0; index < definition.channels && index < channels; ++index) {
        layout.u.map[index].id = AvChannelFromSpeaker(definition.speakers[index]);
    }
    return layout;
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
    SpatialRenderBuffer pcm;
    std::vector<AVChannel> pcmLayout;
    std::vector<float> pcmWeights;
    bool trial = false;
    bool touchedResamplers = false;
    std::vector<AVChannel> savedPcmLayout;
    std::vector<float> savedPcmWeights;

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

    void BeginTrial() {
        DiscardTrial();
        // A discarded equal-weight channel map must not become the identity of
        // the next PCM reference. Snapshot the bridge cache with the engine trial.
        auto layout = pcmLayout;
        auto weights = pcmWeights;
        engine.BeginSpatialBatch();
        savedPcmLayout = std::move(layout);
        savedPcmWeights = std::move(weights);
        trial = true;
        touchedResamplers = false;
    }

    void CommitTrial(const ProgrammeFrameCallback& onReference = {}) {
        engine.CommitSpatialBatch(onReference);
        savedPcmLayout.clear();
        savedPcmWeights.clear();
        trial = false;
        touchedResamplers = false;
    }

    void DiscardTrial() noexcept {
        if (!trial) return;
        engine.DiscardSpatialBatch();
        pcmLayout.swap(savedPcmLayout);
        pcmWeights.swap(savedPcmWeights);
        savedPcmLayout.clear();
        savedPcmWeights.clear();
        // Swr cannot be snapshotted. A rejected frame is a discontinuity;
        // clear every touched converter so rejected PCM cannot reappear.
        if (touchedResamplers) ResetConverter();
        trial = false;
        touchedResamplers = false;
    }

    // A normal bridge call must adopt only after both output allocation and
    // source-reference validation succeed. An explicit decoder batch keeps its
    // existing caller-owned commit/discard boundary instead.
    struct FrameTrial {
        Impl& owner;
        const bool owns;
        bool accepted = false;

        explicit FrameTrial(Impl& target) : owner(target), owns(!target.trial) {
            if (owns) owner.BeginTrial();
        }
        ~FrameTrial() {
            if (owns && !accepted) owner.DiscardTrial();
        }
        void Accept() {
            if (owns) owner.CommitTrial();
            accepted = true;
        }
    };
};

SpatialAudioBridge::SpatialAudioBridge() : impl_(std::make_unique<Impl>()) {}
SpatialAudioBridge::~SpatialAudioBridge() = default;

bool SpatialAudioBridge::Configure(const std::uint32_t sampleRate,
    const std::uint32_t outputChannels, std::string& error) {
    return Configure(sampleRate, outputChannels, error, outputChannels == 2);
}

bool SpatialAudioBridge::Configure(const std::uint32_t sampleRate,
    const std::uint32_t outputChannels, std::string& error, const bool headphone) {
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
    config.headphone = headphone;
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

namespace {

// AVFrame audio is native-endian. Convert only the observation copy, without
// channel remapping, resampling, quantization or writing to shared decoder data.
template<class T>
void CopyPcm(const AVFrame& frame, SpatialRenderBuffer& pcm, const bool planar,
    const double scale, const double bias = 0.0) noexcept {
    const auto stride = planar ? 1u : pcm.Channels();
    for (std::uint32_t channel = 0; channel < pcm.Channels(); ++channel) {
        const auto* source = frame.extended_data[planar ? channel : 0];
        auto* dest = pcm.Plane(channel);
        std::size_t offset = planar ? 0 : channel;
        for (std::uint32_t i = 0; i < pcm.Frames(); ++i, offset += stride) {
            T sample;
            std::memcpy(&sample, source + offset * sizeof(T), sizeof(T));
            dest[i] = static_cast<float>((static_cast<double>(sample) - bias) * scale);
        }
    }
}

float PcmWeight(const AVChannel channel) noexcept {
    switch (channel) {
        case AV_CHAN_LOW_FREQUENCY:
        case AV_CHAN_LOW_FREQUENCY_2: return 0.0f;
        case AV_CHAN_SIDE_LEFT:
        case AV_CHAN_SIDE_RIGHT:
        case AV_CHAN_BACK_LEFT:
        case AV_CHAN_BACK_RIGHT:
        case AV_CHAN_BACK_CENTER: return 1.41f;
        default: return 1.0f;
    }
}

} // namespace

bool SpatialAudioBridge::MeasurePcm(const AVFrame* const frame) noexcept {
    return MeasurePcm(frame, std::numeric_limits<std::int64_t>::min());
}

bool SpatialAudioBridge::MeasurePcm(const AVFrame* const frame, const std::int64_t sourcePts100ns,
    const ProgrammeFrameCallback& onReference) noexcept {
    if (!impl_->engine.ProgrammeEnabled() || !frame || frame->sample_rate <= 0 ||
        frame->nb_samples <= 0 || !frame->extended_data || frame->ch_layout.nb_channels <= 0 ||
        av_dict_get(frame->metadata, kSpatialProcessedMetadata, nullptr, 0)) return false;
    const int channels = frame->ch_layout.nb_channels;
    const auto format = static_cast<AVSampleFormat>(frame->format);
    const bool planar = av_sample_fmt_is_planar(format) != 0;
    if (av_get_bytes_per_sample(format) <= 0) return false;
    for (int i = 0; i < (planar ? channels : 1); ++i)
        if (!frame->extended_data[i]) return false;
    try {
        auto& pcm = impl_->pcm;
        pcm.Resize(static_cast<std::uint32_t>(channels), static_cast<std::uint32_t>(frame->nb_samples));
        switch (av_get_packed_sample_fmt(format)) {
            case AV_SAMPLE_FMT_U8: CopyPcm<std::uint8_t>(*frame, pcm, planar, 0x1p-7, 128); break;
            case AV_SAMPLE_FMT_S16: CopyPcm<std::int16_t>(*frame, pcm, planar, 0x1p-15); break;
            case AV_SAMPLE_FMT_S32: CopyPcm<std::int32_t>(*frame, pcm, planar, 0x1p-31); break;
            case AV_SAMPLE_FMT_S64: CopyPcm<std::int64_t>(*frame, pcm, planar, 0x1p-63); break;
            case AV_SAMPLE_FMT_FLT: CopyPcm<float>(*frame, pcm, planar, 1.0); break;
            case AV_SAMPLE_FMT_DBL: CopyPcm<double>(*frame, pcm, planar, 1.0); break;
            default: return false;
        }
        const auto count = static_cast<std::size_t>(channels);
        bool changed = impl_->pcmLayout.size() != count;
        impl_->pcmLayout.resize(count);
        impl_->pcmWeights.resize(count);
        // Do not invent a mask for unspecified input. Track channel identity,
        // not just weights: switching between two equal-weight maps still splits.
        for (unsigned i = 0; i < count; ++i) {
            const auto channel = av_channel_layout_channel_from_index(&frame->ch_layout, i);
            changed |= impl_->pcmLayout[i] != channel;
            impl_->pcmLayout[i] = channel;
            impl_->pcmWeights[i] = PcmWeight(channel);
        }
        return impl_->engine.MeasurePcm(pcm, static_cast<std::uint32_t>(frame->sample_rate),
            impl_->pcmWeights, changed, sourcePts100ns, onReference);
    } catch (...) {
        // An optional meter must not break transparent playback.
        ResetProgramme();
        return false;
    }
}

void SpatialAudioBridge::SetProgrammeEnabled(const bool enabled) noexcept {
    impl_->engine.SetProgrammeEnabled(enabled);
}

LoudnessSnapshot SpatialAudioBridge::ProgrammeMeters() const {
    return impl_->engine.ProgrammeMeters();
}

std::uint32_t SpatialAudioBridge::ProgrammeChannels() const {
    return ProgrammeMeters().channelCount;
}

std::uint32_t SpatialAudioBridge::ProgrammeSampleRate() const {
    return impl_->engine.ProgrammeSampleRate();
}

std::uint64_t SpatialAudioBridge::ProgrammeRevision() const noexcept {
    return impl_->engine.ProgrammeRevision();
}

std::uint64_t SpatialAudioBridge::ProgrammeEpoch() const noexcept {
    return impl_->engine.ProgrammeEpoch();
}

bool SpatialAudioBridge::TakeProgrammeTail(LoudnessSnapshot& tail,
    std::uint64_t& sourceRevision) noexcept {
    return impl_->engine.TakeProgrammeTail(tail, sourceRevision);
}

bool SpatialAudioBridge::TakeProgrammeTail(LoudnessSnapshot& tail) noexcept {
    return impl_->engine.TakeProgrammeTail(tail);
}

void SpatialAudioBridge::ResetProgramme() noexcept {
    impl_->engine.ResetProgramme();
    impl_->pcmLayout.clear();
    impl_->pcmWeights.clear();
}

void SpatialAudioBridge::FlushTruePeak() noexcept {
    impl_->engine.FlushTruePeak();
}

void SpatialAudioBridge::BeginSpatialBatch() {
    impl_->BeginTrial();
}

void SpatialAudioBridge::CommitSpatialBatch() {
    CommitSpatialBatch({});
}

void SpatialAudioBridge::CommitSpatialBatch(const ProgrammeFrameCallback& onReference) {
    impl_->CommitTrial(onReference);
}

void SpatialAudioBridge::DiscardSpatialBatch() noexcept {
    impl_->DiscardTrial();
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

    Impl::FrameTrial trial(*impl_);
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
        impl_->touchedResamplers = true;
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
    // The original PCM tap owns programme measurement, never the downmix.
    if (!impl_->engine.Process(spatialFrame, rendered, error, false)) return nullptr;

    AVFrame* output = av_frame_alloc();
    if (output == nullptr) {
        error = "SpatialAudioBridge: cannot allocate the rendered frame";
        return nullptr;
    }
    output->format = AV_SAMPLE_FMT_FLTP;
    output->sample_rate = static_cast<int>(impl_->config.sampleRate);
    output->ch_layout = OutputChannelLayout(impl_->config.outputChannels);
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
    trial.Accept();
    return output;
}

AVFrame* SpatialAudioBridge::ProcessSpatialFrame(const SpatialFrame& frame,
    std::string& error, const ProgrammeFrameCallback& onReference) noexcept {
    if (impl_->config.sampleRate == 0 || impl_->config.outputChannels == 0) {
        error = "SpatialAudioBridge: not configured";
        return nullptr;
    }

    // Validate the source before touching endpoint resamplers or monitor DSP.
    // Resampling can turn a short source element into a valid endpoint-sized
    // block; rejecting its Programme reference afterward would already have
    // advanced listening histories and published an unaccepted scene.
    if (!frame.elements.empty()) {
        if (frame.sampleRate == 0) {
            error = "SpatialAudioBridge: spatial frame has no sample rate";
            return nullptr;
        }
        for (const auto& element : frame.elements) {
            if (element.frames < frame.frames) {
                error = "SpatialAudioBridge: spatial element is shorter than the source frame";
                return nullptr;
            }
            if (!frame.frames) continue;
            if (!element.planar || !element.channels) {
                error = "SpatialAudioBridge: spatial element has no source PCM";
                return nullptr;
            }
            for (std::uint32_t channel = 0; channel < element.channels; ++channel) {
                if (!element.planar[channel]) {
                    error = "SpatialAudioBridge: spatial element has a missing source plane";
                    return nullptr;
                }
            }
        }
    }

    Impl::FrameTrial trial(*impl_);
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
            impl_->touchedResamplers = true;
            auto& state = impl_->elementResamplers[key];
            const bool recreate = state.converter == nullptr ||
                state.channels != static_cast<int>(source.channels) ||
                state.inputRate != static_cast<int>(frame.sampleRate) ||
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
    if (!impl_->engine.Process(*input, rendered, error, false)) return nullptr;

    AVFrame* output = av_frame_alloc();
    if (output == nullptr) {
        error = "SpatialAudioBridge: cannot allocate the rendered frame";
        return nullptr;
    }
    output->format = AV_SAMPLE_FMT_FLTP;
    output->sample_rate = static_cast<int>(impl_->config.sampleRate);
    output->ch_layout = OutputChannelLayout(impl_->config.outputChannels);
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
    // Adopt the original source only after a listening frame can be returned.
    // In a trial the source PCM is copied now, while coverage/meter/history are
    // advanced only by CommitSpatialBatch. Endpoint Swr delay is never source time.
    if (!impl_->engine.MeasureSpatialProgramme(frame, error, onReference)) {
        av_frame_free(&output);
        return nullptr;
    }
    trial.Accept();
    return output;
}

bool SpatialAudioBridge::PrepareSofa(const std::wstring& absoluteFile, std::string& error) {
    return impl_->engine.PrepareSofa(absoluteFile, error);
}

void SpatialAudioBridge::DisableSofa() noexcept {
    impl_->engine.DisableSofa();
}

SofaNodeStatus SpatialAudioBridge::SofaStatus() const {
    return impl_->engine.SofaStatus();
}

bool SpatialAudioBridge::SetMonitorRotation(const float yawDegrees, const float pitchDegrees,
    const float rollDegrees, std::string& error) {
    return impl_->engine.SetMonitorRotation(yawDegrees, pitchDegrees, rollDegrees, error);
}

ListenerState SpatialAudioBridge::MonitorRotation() const {
    return impl_->engine.MonitorRotation();
}

void SpatialAudioBridge::SetDeviceProcessingEnabled(const bool enabled) noexcept {
    impl_->engine.SetDeviceProcessingEnabled(enabled);
}

void SpatialAudioBridge::Reset(const bool preserveProgramme) noexcept {
    // Recovery can interrupt an unadopted decoder pump. Restore its source-map
    // cache before preserving Programme, otherwise the first replay could look
    // like an accepted layout change and erase the coverage watermark.
    impl_->DiscardTrial();
    impl_->engine.Reset(preserveProgramme);
    impl_->ResetConverter();
    if (!preserveProgramme) {
        impl_->pcmLayout.clear();
        impl_->pcmWeights.clear();
    }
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

void SpatialAudioBridge::SetElementLoudnessEnabled(const bool enabled) noexcept {
    impl_->engine.SetElementLoudnessEnabled(enabled);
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
