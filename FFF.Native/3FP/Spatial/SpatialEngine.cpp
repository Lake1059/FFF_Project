#include "pch.h"

#include "3FP/Spatial/SpatialEngine.h"

#include <cmath>

namespace FFFPlayer::Spatial {
namespace {

float DbToLinear(const float db) noexcept {
    if (db <= -120.0f) return 0.0f;
    return std::pow(10.0f, db / 20.0f);
}

Vec3 Normalized(const Vec3 value) noexcept {
    const auto length = std::sqrt(value.x * value.x + value.y * value.y + value.z * value.z);
    if (length <= 1.0e-6f) return {0.0f, 0.0f, 1.0f};
    return {value.x / length, value.y / length, value.z / length};
}

int FindSpeaker(const LayoutDefinition& layout, const SpeakerId id) noexcept {
    if (id == SpeakerId::Unknown) return -1;
    for (std::uint32_t index = 0; index < layout.channels; ++index) {
        if (layout.speakers[index] == id) return static_cast<int>(index);
    }
    return -1;
}

bool IsTopSpeaker(const SpeakerId id) noexcept {
    switch (id) {
        case SpeakerId::TopFrontLeft:
        case SpeakerId::TopFrontCenter:
        case SpeakerId::TopFrontRight:
        case SpeakerId::TopBackLeft:
        case SpeakerId::TopBackCenter:
        case SpeakerId::TopBackRight:
        case SpeakerId::TopSideLeft:
        case SpeakerId::TopSideRight:
            return true;
        default:
            return false;
    }
}

void AddChannel(SpatialRenderBuffer& output, const std::uint32_t target,
    const float* source, const std::uint32_t frames, const float gain) noexcept {
    if (target >= output.Channels() || source == nullptr || gain == 0.0f) return;
    auto* destination = output.Plane(target);
    if (destination == nullptr) return;
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        destination[frame] += source[frame] * gain;
    }
}

void AddToSpeaker(SpatialRenderBuffer& output, const LayoutDefinition& target,
    const SpeakerId speaker, const float* source, const std::uint32_t frames,
    const float gain) noexcept {
    const auto index = FindSpeaker(target, speaker);
    if (index >= 0) AddChannel(output, static_cast<std::uint32_t>(index), source, frames, gain);
}

int FindNearest(const LayoutDefinition& target, const SpeakerId speaker) noexcept {
    const auto wanted = SpeakerPosition(speaker);
    int best = -1;
    float bestDot = -2.0f;
    for (std::uint32_t index = 0; index < target.channels; ++index) {
        const auto candidate = target.speakers[index];
        if (candidate == SpeakerId::LowFrequency || candidate == SpeakerId::LowFrequency2) continue;
        const auto position = SpeakerPosition(candidate);
        const auto dot = wanted.x * position.x + wanted.y * position.y + wanted.z * position.z;
        if (dot > bestDot) {
            bestDot = dot;
            best = static_cast<int>(index);
        }
    }
    return best;
}

void AddPairs(SpatialRenderBuffer& output, const LayoutDefinition& target,
    const SpeakerId left, const SpeakerId right, const float* source,
    const std::uint32_t frames, const float gain) noexcept {
    const auto leftIndex = FindSpeaker(target, left);
    const auto rightIndex = FindSpeaker(target, right);
    if (leftIndex >= 0 && rightIndex >= 0) {
        const auto pairGain = gain * 0.70710678f;
        AddChannel(output, static_cast<std::uint32_t>(leftIndex), source, frames, pairGain);
        AddChannel(output, static_cast<std::uint32_t>(rightIndex), source, frames, pairGain);
        return;
    }
    if (leftIndex >= 0) AddChannel(output, static_cast<std::uint32_t>(leftIndex), source, frames, gain);
    else if (rightIndex >= 0) AddChannel(output, static_cast<std::uint32_t>(rightIndex), source, frames, gain);
    else if (target.channels > 0) AddChannel(output, 0, source, frames, gain);
}

void DownmixSpeaker(SpatialRenderBuffer& output, const LayoutDefinition& target,
    const SpeakerId speaker, const float* source, const std::uint32_t frames,
    const float gain) noexcept {
    switch (speaker) {
        case SpeakerId::LowFrequency:
        case SpeakerId::LowFrequency2:
            // LFE has no direct target: fold it into the front pair at -6 dB.
            if (FindSpeaker(target, SpeakerId::LowFrequency) >= 0) {
                AddToSpeaker(output, target, speaker, source, frames, gain);
            } else {
                AddPairs(output, target, SpeakerId::FrontLeft, SpeakerId::FrontRight,
                    source, frames, gain * 0.5f);
            }
            return;
        case SpeakerId::FrontCenter:
        case SpeakerId::TopFrontCenter:
        case SpeakerId::TopBackCenter:
            AddPairs(output, target, SpeakerId::FrontLeft, SpeakerId::FrontRight,
                source, frames, gain * 0.70710678f);
            return;
        case SpeakerId::FrontLeft:
        case SpeakerId::FrontLeftOfCenter:
        case SpeakerId::WideLeft:
            AddToSpeaker(output, target, SpeakerId::FrontLeft, source, frames, gain);
            return;
        case SpeakerId::FrontRight:
        case SpeakerId::FrontRightOfCenter:
        case SpeakerId::WideRight:
            AddToSpeaker(output, target, SpeakerId::FrontRight, source, frames, gain);
            return;
        case SpeakerId::BackLeft:
            if (FindSpeaker(target, SpeakerId::BackLeft) >= 0)
                AddToSpeaker(output, target, SpeakerId::BackLeft, source, frames, gain);
            else if (FindSpeaker(target, SpeakerId::SideLeft) >= 0)
                AddToSpeaker(output, target, SpeakerId::SideLeft, source, frames, gain);
            else
                AddToSpeaker(output, target, SpeakerId::FrontLeft, source, frames, gain * 0.70710678f);
            return;
        case SpeakerId::BackRight:
            if (FindSpeaker(target, SpeakerId::BackRight) >= 0)
                AddToSpeaker(output, target, SpeakerId::BackRight, source, frames, gain);
            else if (FindSpeaker(target, SpeakerId::SideRight) >= 0)
                AddToSpeaker(output, target, SpeakerId::SideRight, source, frames, gain);
            else
                AddToSpeaker(output, target, SpeakerId::FrontRight, source, frames, gain * 0.70710678f);
            return;
        case SpeakerId::SideLeft:
            if (FindSpeaker(target, SpeakerId::SideLeft) >= 0)
                AddToSpeaker(output, target, SpeakerId::SideLeft, source, frames, gain);
            else if (FindSpeaker(target, SpeakerId::BackLeft) >= 0)
                AddToSpeaker(output, target, SpeakerId::BackLeft, source, frames, gain);
            else
                AddToSpeaker(output, target, SpeakerId::FrontLeft, source, frames, gain * 0.70710678f);
            return;
        case SpeakerId::SideRight:
            if (FindSpeaker(target, SpeakerId::SideRight) >= 0)
                AddToSpeaker(output, target, SpeakerId::SideRight, source, frames, gain);
            else if (FindSpeaker(target, SpeakerId::BackRight) >= 0)
                AddToSpeaker(output, target, SpeakerId::BackRight, source, frames, gain);
            else
                AddToSpeaker(output, target, SpeakerId::FrontRight, source, frames, gain * 0.70710678f);
            return;
        default:
            break;
    }

    if (IsTopSpeaker(speaker)) {
        // Prefer a top speaker on the same side; otherwise fold to the front pair.
        if (target.channels > 0) {
            const auto nearest = FindNearest(target, speaker);
            if (nearest >= 0 && IsTopSpeaker(target.speakers[nearest])) {
                AddChannel(output, static_cast<std::uint32_t>(nearest), source, frames, gain);
                return;
            }
        }
        AddPairs(output, target, SpeakerId::FrontLeft, SpeakerId::FrontRight,
            source, frames, gain * 0.5f);
        return;
    }

    const auto nearest = FindNearest(target, speaker);
    if (nearest >= 0) AddChannel(output, static_cast<std::uint32_t>(nearest), source, frames, gain);
}

} // namespace

bool SpatialEngine::Configure(const SpatialRenderConfig& config, std::string& error) {
    if (config.sampleRate == 0 || config.outputChannels == 0) {
        error = "SpatialEngine: sample rate and output channels are required";
        return false;
    }
    auto layout = config.outputLayout;
    if (layout == LayoutId::Unknown) layout = LayoutForChannels(config.outputChannels);
    if (layout == LayoutId::Unknown || GetLayout(layout).channels != config.outputChannels) {
        error = "SpatialEngine: output layout does not match channel count";
        return false;
    }
    if (config_.sampleRate != config.sampleRate ||
        config_.outputChannels != config.outputChannels ||
        config_.outputLayout != layout ||
        config_.headphone != config.headphone) {
        Reset();
    }
    config_ = config;
    config_.outputLayout = layout;
    return true;
}

bool SpatialEngine::Process(const SpatialFrame& frame, SpatialRenderBuffer& output,
    std::string& error) {
    if (config_.sampleRate == 0 || config_.outputChannels == 0) {
        error = "SpatialEngine: not configured";
        return false;
    }
    if (frame.sampleRate != config_.sampleRate) {
        error = "SpatialEngine: frame sample rate does not match engine";
        return false;
    }
    output.Resize(config_.outputChannels, frame.frames);
    output.Clear();
    if (frame.frames == 0) {
        PublishScene(frame, Route::Native);
        return true;
    }

    if (frame.preSpatialized != PreSpatializedMode::None) {
        if (!RenderPreSpatialized(frame, output, error)) return false;
        ApplyMasterGain(output);
        PublishScene(frame, Route::ModulePreSpatialized);
        return true;
    }

    for (const auto& element : frame.elements) {
        if (!RenderElement(element, output, error)) return false;
    }
    ApplyMasterGain(output);
    PublishScene(frame, Route::Native);
    return true;
}

void SpatialEngine::Reset() noexcept {
    std::lock_guard lock(sceneMutex_);
    scene_ = {};
}

void SpatialEngine::Flush() noexcept {
    // The bed path is stateless today. Keep the entry point so Render Graph
    // nodes with delay lines (BRIR/room/limiter) can implement it later.
}

SpatialScene SpatialEngine::Snapshot() const {
    std::lock_guard lock(sceneMutex_);
    return scene_;
}

bool SpatialEngine::RenderPreSpatialized(const SpatialFrame& frame,
    SpatialRenderBuffer& output, std::string& error) noexcept {
    if (frame.elements.empty() || frame.elements[0].planar == nullptr) {
        error = "SpatialEngine: pre-spatialized frame has no PCM";
        return false;
    }
    const auto& element = frame.elements[0];
    if (frame.preSpatialized == PreSpatializedMode::Binaural) {
        if (output.Channels() != 2 || element.channels < 2) {
            error = "SpatialEngine: pre-spatialized binaural requires stereo output";
            return false;
        }
        AddChannel(output, 0, element.planar[0], frame.frames, 1.0f);
        AddChannel(output, 1, element.planar[1], frame.frames, 1.0f);
        return true;
    }
    if (element.channels != output.Channels()) {
        error = "SpatialEngine: pre-spatialized bed channel count mismatch";
        return false;
    }
    for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
        AddChannel(output, channel, element.planar[channel], frame.frames, 1.0f);
    }
    return true;
}

bool SpatialEngine::RenderElement(const SpatialElement& element,
    SpatialRenderBuffer& output, std::string& error) noexcept {
    switch (element.type) {
        case ElementType::Bed:
            return RenderBed(element, output, error);
        case ElementType::Object:
            return RenderObject(element, output, error);
        case ElementType::Hoa:
            error = "SpatialEngine: HOA node is not implemented yet";
            return false;
        case ElementType::Binaural:
            error = "SpatialEngine: binaural element must be marked pre-spatialized";
            return false;
        default:
            error = "SpatialEngine: unknown element type";
            return false;
    }
}

bool SpatialEngine::RenderBed(const SpatialElement& element, SpatialRenderBuffer& output,
    std::string& error) noexcept {
    if (element.planar == nullptr || element.channels == 0) {
        error = "SpatialEngine: bed element has no PCM";
        return false;
    }
    if (element.frames < output.Frames()) {
        error = "SpatialEngine: bed element is shorter than the frame";
        return false;
    }

    const auto sourceLayout = element.layout == LayoutId::Unknown
        ? LayoutForChannels(element.channels) : element.layout;
    const auto target = GetLayout(config_.outputLayout);
    auto policy = element.bedPolicy;
    if (policy == BedPolicy::Auto) {
        if (sourceLayout == config_.outputLayout) policy = BedPolicy::Direct;
        else if (target.channels < element.channels) policy = BedPolicy::Downmix;
        else if (target.channels > element.channels) policy = BedPolicy::Upmix;
        else policy = BedPolicy::Direct;
    }
    if (policy == BedPolicy::Binauralize) {
        error = "SpatialEngine: Binauralize is not available until BinauralNode lands";
        return false;
    }

    if (policy == BedPolicy::Off) {
        if (element.channels != output.Channels()) {
            error = "SpatialEngine: BedPolicy::Off requires identical channel count";
            return false;
        }
        for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
            AddChannel(output, channel, element.planar[channel], output.Frames(), 1.0f);
        }
        return true;
    }

    std::array<SpeakerId, 24> sourceSpeakers{};
    if (!element.channelMap.empty()) {
        for (const auto& entry : element.channelMap) {
            if (entry.srcChannel < sourceSpeakers.size()) sourceSpeakers[entry.srcChannel] = entry.speaker;
        }
    } else {
        const auto source = GetLayout(sourceLayout);
        for (std::uint32_t channel = 0; channel < source.channels && channel < sourceSpeakers.size(); ++channel) {
            sourceSpeakers[channel] = source.speakers[channel];
        }
    }

    const auto elementGain = DbToLinear(element.gainDb);
    for (std::uint32_t channel = 0; channel < element.channels; ++channel) {
        const auto* source = element.planar[channel];
        if (source == nullptr) continue;
        auto gain = elementGain;
        if (!element.channelMap.empty()) {
            for (const auto& entry : element.channelMap) {
                if (entry.srcChannel == channel) { gain *= entry.gain; break; }
            }
        }
        const auto speaker = channel < sourceSpeakers.size() ? sourceSpeakers[channel] : SpeakerId::Unknown;
        const auto targetIndex = FindSpeaker(target, speaker);
        if (targetIndex >= 0) {
            AddChannel(output, static_cast<std::uint32_t>(targetIndex), source, output.Frames(), gain);
        } else if (policy == BedPolicy::Downmix || policy == BedPolicy::Auto) {
            DownmixSpeaker(output, target, speaker, source, output.Frames(), gain);
        } else if (policy == BedPolicy::Direct) {
            const auto nearest = FindNearest(target, speaker);
            if (nearest >= 0) AddChannel(output, static_cast<std::uint32_t>(nearest), source, output.Frames(), gain);
        }
        // Upmix: existing speakers are copied; missing speakers stay silent.
        // A real ambience synthesizer belongs in UpmixNode, not in this mapper.
    }
    return true;
}

bool SpatialEngine::RenderObject(const SpatialElement& element, SpatialRenderBuffer& output,
    std::string& error) noexcept {
    if (element.planar == nullptr || element.channels == 0 || element.planar[0] == nullptr) {
        error = "SpatialEngine: object element has no PCM";
        return false;
    }
    if (element.frames < output.Frames()) {
        error = "SpatialEngine: object element is shorter than the frame";
        return false;
    }
    const auto target = GetLayout(config_.outputLayout);
    if (target.channels == 0) {
        error = "SpatialEngine: object output layout is unknown";
        return false;
    }

    auto direction = Normalized(element.position);
    const auto spread = std::clamp(element.divergence + element.width * 0.5f, 0.0f, 1.0f);
    const auto exponent = 8.0f - 6.0f * spread;
    std::array<float, 24> weights{};
    float sum = 0.0f;
    for (std::uint32_t channel = 0; channel < target.channels && channel < weights.size(); ++channel) {
        const auto speaker = target.speakers[channel];
        if (speaker == SpeakerId::LowFrequency || speaker == SpeakerId::LowFrequency2) continue;
        const auto position = SpeakerPosition(speaker);
        const auto dot = direction.x * position.x + direction.y * position.y + direction.z * position.z;
        if (dot <= 0.0f) continue;
        const auto weight = std::pow(dot, exponent);
        weights[channel] = weight;
        sum += weight;
    }
    if (sum <= 1.0e-6f) {
        // Degenerate direction: use the nearest non-LFE speaker.
        const auto nearest = FindNearest(target, SpeakerId::FrontCenter);
        if (nearest < 0) {
            error = "SpatialEngine: no speaker can receive the object";
            return false;
        }
        weights[static_cast<std::size_t>(nearest)] = 1.0f;
        sum = 1.0f;
    }

    const auto gain = DbToLinear(element.gainDb) / sum;
    for (std::uint32_t channel = 0; channel < target.channels && channel < weights.size(); ++channel) {
        if (weights[channel] <= 0.0f) continue;
        AddChannel(output, channel, element.planar[0], output.Frames(), weights[channel] * gain);
    }
    return true;
}

void SpatialEngine::ApplyMasterGain(SpatialRenderBuffer& output) const noexcept {
    if (config_.masterGainDb == 0.0f) return;
    const auto gain = DbToLinear(config_.masterGainDb);
    for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
        auto* plane = output.Plane(channel);
        if (plane == nullptr) continue;
        for (std::uint32_t frame = 0; frame < output.Frames(); ++frame) plane[frame] *= gain;
    }
}

void SpatialEngine::PublishScene(const SpatialFrame& frame, const Route route) noexcept {
    SpatialScene scene;
    scene.version = 1;
    scene.route = route;
    scene.preSpatialized = frame.preSpatialized != PreSpatializedMode::None;
    scene.inputName = scene.preSpatialized ? "Pre-spatialized" : "Native";
    scene.outputLayout = config_.outputLayout;
    scene.outputChannels = config_.outputChannels;
    scene.sampleRate = config_.sampleRate;
    scene.latency.engineFrames = 0;
    scene.latency.outputFrames = 0;

    const auto layout = GetLayout(config_.outputLayout);
    for (std::uint32_t channel = 0; channel < layout.channels; ++channel) {
        SpeakerInfo speaker;
        speaker.id = layout.speakers[channel];
        speaker.position = SpeakerPosition(speaker.id);
        scene.speakers.push_back(speaker);
    }

    for (const auto& element : frame.elements) {
        SpatialElementInfo info;
        info.id = element.id;
        info.type = element.type;
        info.channels = element.channels;
        info.layout = element.layout;
        info.gainDb = element.gainDb;
        info.position = element.position;
        info.width = element.width;
        info.divergence = element.divergence;
        info.editablePosition = element.editablePosition;
        info.editableGain = element.editableGain;
        scene.elements.push_back(info);
    }

    scene.capabilities.objectPosition = true;
    scene.capabilities.objectWidth = true;
    scene.capabilities.objectDivergence = true;
    scene.capabilities.channelLock = true;
    scene.capabilities.bedUpmix = true;
    scene.capabilities.preSpatialized = scene.preSpatialized;
    // HOA, binaural, room, bass, loudness and limiter are deliberately false
    // until their nodes exist; the GUI must not offer dead controls.

    std::lock_guard lock(sceneMutex_);
    scene_ = std::move(scene);
}

} // namespace FFFPlayer::Spatial
