#include "pch.h"

#include "3FP/Spatial/SpatialEngine.h"

#include <cmath>

namespace FFFPlayer::Spatial {
namespace {

constexpr float kPi = 3.14159265358979323846f;

float DbToLinear(const float db) noexcept {
    if (db <= -120.0f) return 0.0f;
    return std::pow(10.0f, db / 20.0f);
}

float LinearToDb(const float value) noexcept {
    return value <= 1.0e-9f ? -120.0f : 20.0f * std::log10(value);
}

float FrameInputPeak(const SpatialFrame& frame) noexcept {
    float peak = 0.0f;
    for (const auto& element : frame.elements) {
        if (element.planar == nullptr) continue;
        for (std::uint32_t channel = 0; channel < element.channels; ++channel) {
            const auto* plane = element.planar[channel];
            if (plane == nullptr) continue;
            for (std::uint32_t sample = 0; sample < frame.frames; ++sample) {
                peak = std::max(peak, std::fabs(plane[sample]));
            }
        }
    }
    return peak;
}

void HoaBasis(const Vec3 direction, const std::uint32_t order,
    const HoaNormalization normalization, float* basis) noexcept {
    const auto x = direction.x;
    const auto y = direction.y;
    const auto z = direction.z;
    basis[0] = 1.0f;
    if (order >= 1) {
        const auto n = normalization == HoaNormalization::N3D ? std::sqrt(3.0f) : 1.0f;
        basis[1] = n * y;
        basis[2] = n * z;
        basis[3] = n * x;
    }
    if (order >= 2) {
        const auto n = normalization == HoaNormalization::N3D ? std::sqrt(5.0f) : 1.0f;
        basis[4] = n * (0.5f * std::sqrt(3.0f) * (x * x - y * y));
        basis[5] = n * (std::sqrt(3.0f) * x * y);
        basis[6] = n * (0.5f * (3.0f * z * z - 1.0f));
        basis[7] = n * (std::sqrt(3.0f) * y * z);
        basis[8] = n * (std::sqrt(3.0f) * x * z);
    }
}

std::uint32_t HoaOrderForChannels(const std::uint32_t channels) noexcept {
    switch (channels) {
        case 1: return 0;
        case 4: return 1;
        case 9: return 2;
        default: return 0;
    }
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
    const float* source, const std::uint32_t frames, const float gain) noexcept {    if (target >= output.Channels() || source == nullptr || gain == 0.0f) return;
    auto* destination = output.Plane(target);
    if (destination == nullptr) return;
    for (std::uint32_t frame = 0; frame < frames; ++frame) {
        destination[frame] += source[frame] * gain;
    }
}

void AddBuffer(SpatialRenderBuffer& output, const SpatialRenderBuffer& source) noexcept {
    const auto channels = std::min(output.Channels(), source.Channels());
    const auto frames = std::min(output.Frames(), source.Frames());
    for (std::uint32_t channel = 0; channel < channels; ++channel) {
        const auto* input = source.Plane(channel);
        auto* destination = output.Plane(channel);
        if (input == nullptr || destination == nullptr) continue;
        for (std::uint32_t frame = 0; frame < frames; ++frame) destination[frame] += input[frame];
    }
}

std::vector<float> LoudnessWeights(const LayoutId layout, const std::uint32_t channels,
    const bool headphone) {
    std::vector<float> weights(channels, 1.0f);
    if (headphone || layout == LayoutId::Unknown || channels == 0) return weights;
    const auto definition = GetLayout(layout);
    for (std::uint32_t channel = 0; channel < channels && channel < definition.channels; ++channel) {
        switch (definition.speakers[channel]) {
            case SpeakerId::LowFrequency:
            case SpeakerId::LowFrequency2:
                weights[channel] = 0.0f;
                break;
            case SpeakerId::SideLeft:
            case SpeakerId::SideRight:
            case SpeakerId::BackLeft:
            case SpeakerId::BackRight:
            case SpeakerId::BackCenter:
                weights[channel] = 1.41f;
                break;
            default:
                weights[channel] = 1.0f;
                break;
        }
    }
    return weights;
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

struct SpatialEngine::BinauralState {
    struct ChannelState {
        std::vector<float> delayLeft;
        std::vector<float> delayRight;
        std::uint32_t write = 0;
        float shadowLeft = 0.0f;
        float shadowRight = 0.0f;
        float lowLeft = 0.0f;
        float lowRight = 0.0f;
    };

    std::uint32_t sampleRate = 0;
    std::uint32_t channels = 0;
    std::vector<ChannelState> channelState;

    void Reset(const std::uint32_t rate, const std::uint32_t count) {
        sampleRate = rate;
        channels = count;
        channelState.clear();
        if (rate == 0 || count == 0) return;
        const auto maxDelay = static_cast<std::size_t>(rate / 1000 + 4);
        channelState.resize(count);
        for (auto& channel : channelState) {
            channel.delayLeft.assign(maxDelay, 0.0f);
            channel.delayRight.assign(maxDelay, 0.0f);
            channel.write = 0;
            channel.shadowLeft = 0.0f;
            channel.shadowRight = 0.0f;
            channel.lowLeft = 0.0f;
            channel.lowRight = 0.0f;
        }
    }

    void Ensure(const std::uint32_t rate, const std::uint32_t count) {
        if (sampleRate != rate || channels != count) Reset(rate, count);
    }
};

SpatialEngine::SpatialEngine() : binaural_(std::make_unique<BinauralState>()) {}
SpatialEngine::~SpatialEngine() = default;

LayoutId SpatialEngine::RenderLayout() const noexcept {
    // Headphones render through a fixed 7.1.4 virtual bus, then BinauralNode.
    // Speaker endpoints render directly into their own layout.
    return config_.headphone ? LayoutId::Layout7_1_4 : config_.outputLayout;
}

bool SpatialEngine::Configure(const SpatialRenderConfig& config, std::string& error) {
    if (config.sampleRate == 0 || config.outputChannels == 0) {
        error = "SpatialEngine: sample rate and output channels are required";
        return false;
    }
    if (config.headphone && config.outputChannels != 2) {
        error = "SpatialEngine: binaural output requires exactly two channels";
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
    loudness_.Configure(config_.sampleRate,
        LoudnessWeights(layout, config_.outputChannels, config_.headphone));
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
    // An element-less frame is the decoder's end-of-stream timing placeholder.
    // It must produce silence for A/V sync, but it must not overwrite the last
    // real scene/meter snapshot with zeros while queued audio is still playing.
    if (frame.elements.empty()) return true;
    const auto inputPeak = FrameInputPeak(frame);
    if (frame.frames == 0) {
        CaptureMeter(frame, output, inputPeak, 0.0f, 0.0f);
        PublishScene(frame, Route::Native);
        return true;
    }

    if (frame.preSpatialized != PreSpatializedMode::None) {
        if (!RenderPreSpatialized(frame, output, error)) return false;
        ApplySpeakerCalibration(output);
        ApplyMasterGain(output);
        ApplyMonoMonitor(output);
        const auto limiterGain = config_.limiter ? ApplyLimiter(output) : 0.0f;
        CaptureLoudness(output);
        CaptureMeter(frame, output, inputPeak, 0.0f, limiterGain);
        PublishScene(frame, Route::ModulePreSpatialized);
        return true;
    }

    const auto renderLayout = RenderLayout();
    const auto renderChannels = GetLayout(renderLayout).channels;
    if (renderChannels == 0) {
        error = "SpatialEngine: render bus layout is unknown";
        return false;
    }
    bus_.Resize(renderChannels, frame.frames);
    bus_.Clear();
    elementBus_.Resize(renderChannels, frame.frames);
    std::vector<SpatialElementMeter> elementMeters;
    elementMeters.reserve(frame.elements.size());
    for (const auto& element : frame.elements) {
        elementBus_.Clear();
        if (!RenderElement(element, elementBus_, error)) return false;
        CaptureElementMeter(element, elementBus_, elementMeters);
        CaptureElementLoudness(element, elementBus_);
        if (IsElementAudible(element.id)) AddBuffer(bus_, elementBus_);
    }
    PublishElementMeters(std::move(elementMeters));
    const auto testing = ApplyTestSignal(bus_);
    ApplySpeakerCalibration(bus_);
    if (!testing && config_.bassManagement) ApplyBassManagement(bus_);

    float lfePeak = 0.0f;
    const auto busLayout = GetLayout(renderLayout);
    const auto lfeIndex = FindSpeaker(busLayout, SpeakerId::LowFrequency);
    if (lfeIndex >= 0 && static_cast<std::uint32_t>(lfeIndex) < bus_.Channels()) {
        const auto* lfePlane = bus_.Plane(static_cast<std::uint32_t>(lfeIndex));
        if (lfePlane != nullptr) {
            for (std::uint32_t sample = 0; sample < frame.frames; ++sample)
                lfePeak = std::max(lfePeak, std::fabs(lfePlane[sample]));
        }
    }

    if (config_.headphone) {
        if (!RenderBinaural(bus_, output, error)) return false;
    } else {
        if (bus_.Channels() != output.Channels()) {
            error = "SpatialEngine: speaker bus/output channel mismatch";
            return false;
        }
        for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
            std::copy_n(bus_.Plane(channel), frame.frames, output.Plane(channel));
        }
    }
    ApplyMasterGain(output);
    ApplyMonoMonitor(output);
    const auto limiterGain = config_.limiter ? ApplyLimiter(output) : 0.0f;
    CaptureLoudness(output);
    CaptureMeter(frame, output, inputPeak, lfePeak, limiterGain);
    PublishScene(frame, Route::Native);
    return true;
}

void SpatialEngine::Reset() noexcept {
    bus_ = {};
    elementBus_ = {};
    bassLowState_.clear();
    speakerDelayLines_.clear();
    speakerDelayWrite_.clear();
    speakerDelayLength_.clear();
    {
        std::lock_guard lock(testSignalMutex_);
        testSignal_.enabled = false;
        std::fill(pinkState_.begin(), pinkState_.end(), std::array<float, 7>{});
    }
    limiterEnvelope_ = 0.0f;
    ClearElementGains();
    {
        std::lock_guard lock(monitorMutex_);
        monitorState_.clear();
        soloCount_ = 0;
    }
    {
        std::lock_guard lock(elementMeterMutex_);
        elementMeters_.clear();
    }
    {
        std::lock_guard lock(elementLoudnessMutex_);
        elementLoudness_.clear();
    }
    loudness_.Reset();
    {
        std::lock_guard lock(loudnessMutex_);
        loudnessSnapshot_ = {};
    }
    if (binaural_ != nullptr) binaural_->Reset(0, 0);
    {
        std::lock_guard lock(meterMutex_);
        meter_ = {};
    }
    std::lock_guard lock(sceneMutex_);
    scene_ = {};
}

void SpatialEngine::Flush() noexcept {
    std::fill(bassLowState_.begin(), bassLowState_.end(), 0.0f);
    for (auto& line : speakerDelayLines_) std::fill(line.begin(), line.end(), 0.0f);
    std::fill(speakerDelayWrite_.begin(), speakerDelayWrite_.end(), 0U);
    limiterEnvelope_ = 0.0f;
    if (binaural_ == nullptr) return;
    for (auto& channel : binaural_->channelState) {
        std::fill(channel.delayLeft.begin(), channel.delayLeft.end(), 0.0f);
        std::fill(channel.delayRight.begin(), channel.delayRight.end(), 0.0f);
        channel.write = 0;
        channel.shadowLeft = 0.0f;
        channel.shadowRight = 0.0f;
        channel.lowLeft = 0.0f;
        channel.lowRight = 0.0f;
    }
}

SpatialScene SpatialEngine::Snapshot() const {
    std::lock_guard lock(sceneMutex_);
    return scene_;
}

SpatialMeter SpatialEngine::Meters() const {
    std::lock_guard lock(meterMutex_);
    return meter_;
}

void SpatialEngine::ResetMeters() noexcept {
    {
        std::lock_guard lock(meterMutex_);
        meter_ = {};
    }
    loudness_.Reset();
    {
        std::lock_guard lock(loudnessMutex_);
        loudnessSnapshot_ = {};
    }
    {
        std::lock_guard lock(elementMeterMutex_);
        elementMeters_.clear();
    }
    {
        std::lock_guard lock(elementLoudnessMutex_);
        elementLoudness_.clear();
    }
}

void SpatialEngine::SetElementGain(const std::uint32_t id, const float gainDb) noexcept {
    std::lock_guard lock(gainMutex_);
    gainOverrides_[id] = std::clamp(gainDb, -96.0f, 24.0f);
}

void SpatialEngine::ClearElementGains() noexcept {
    std::lock_guard lock(gainMutex_);
    gainOverrides_.clear();
}

void SpatialEngine::SetSpeakerCalibration(const SpeakerCalibration& calibration) noexcept {
    if (calibration.id == SpeakerId::Unknown) return;
    SpeakerCalibration normalized = calibration;
    normalized.trimDb = std::clamp(normalized.trimDb, -24.0f, 12.0f);
    normalized.delayMs = std::clamp(normalized.delayMs, 0.0f, 500.0f);
    normalized.bassSendDb = std::clamp(normalized.bassSendDb, -24.0f, 12.0f);
    std::lock_guard lock(calibrationMutex_);
    for (auto& existing : calibration_) {
        if (existing.id != normalized.id) continue;
        existing = normalized;
        return;
    }
    calibration_.push_back(normalized);
}

void SpatialEngine::ClearSpeakerCalibration() noexcept {
    std::lock_guard lock(calibrationMutex_);
    calibration_.clear();
}

void SpatialEngine::SetTestSignal(const SpeakerId speaker, const std::uint32_t mode,
    const float levelDb, const bool enabled) noexcept {
    std::lock_guard lock(testSignalMutex_);
    testSignal_.speaker = speaker;
    testSignal_.mode = mode;
    testSignal_.levelDb = std::clamp(levelDb, -80.0f, 0.0f);
    testSignal_.enabled = enabled && speaker != SpeakerId::Unknown;
    if (!testSignal_.enabled) {
        std::fill(pinkState_.begin(), pinkState_.end(), std::array<float, 7>{});
    }
}

bool SpatialEngine::TestSignalActive() const noexcept {
    std::lock_guard lock(testSignalMutex_);
    return testSignal_.enabled;
}

bool SpatialEngine::ApplyTestSignal(SpatialRenderBuffer& bus) noexcept {
    TestSignalState state;
    {
        std::lock_guard lock(testSignalMutex_);
        state = testSignal_;
    }
    if (!state.enabled || bus.Frames() == 0 || bus.Channels() == 0) return false;
    const auto layout = GetLayout(RenderLayout());
    std::uint32_t target = bus.Channels();
    for (std::uint32_t channel = 0; channel < bus.Channels() && channel < layout.channels; ++channel) {
        if (layout.speakers[channel] != state.speaker) continue;
        target = channel;
        break;
    }
    if (target >= bus.Channels()) return false;
    for (std::uint32_t channel = 0; channel < bus.Channels(); ++channel) {
        std::fill_n(bus.Plane(channel), bus.Frames(), 0.0f);
    }
    pinkState_.resize(bus.Channels());
    auto& pink = pinkState_[target];
    const auto gain = DbToLinear(state.levelDb);
    auto* plane = bus.Plane(target);
    for (std::uint32_t frame = 0; frame < bus.Frames(); ++frame) {
        testRngState_ ^= testRngState_ << 13;
        testRngState_ ^= testRngState_ >> 17;
        testRngState_ ^= testRngState_ << 5;
        const auto white = static_cast<float>(testRngState_) / 2147483648.0f - 1.0f;
        float sample = white;
        if (state.mode == 2) {
            // Paul Kellet's economical pink filter; stable and close enough for
            // a monitor identification signal.
            pink[0] = 0.99886f * pink[0] + white * 0.0555179f;
            pink[1] = 0.99332f * pink[1] + white * 0.0750759f;
            pink[2] = 0.96900f * pink[2] + white * 0.1538520f;
            pink[3] = 0.86650f * pink[3] + white * 0.3104856f;
            pink[4] = 0.55000f * pink[4] + white * 0.5329522f;
            pink[5] = -0.7616f * pink[5] - white * 0.0168980f;
            sample = (pink[0] + pink[1] + pink[2] + pink[3] + pink[4] + pink[5] +
                pink[6] + white * 0.5362f) * 0.11f;
            pink[6] = white * 0.115926f;
        }
        plane[frame] = sample * gain;
    }
    return true;
}

std::vector<SpeakerCalibration> SpatialEngine::SpeakerCalibrations() const {
    std::lock_guard lock(calibrationMutex_);
    return calibration_;
}

bool SpatialEngine::GetSpeakerCalibration(const SpeakerId id,
    SpeakerCalibration& out) const noexcept {
    std::lock_guard lock(calibrationMutex_);
    for (const auto& item : calibration_) {
        if (item.id != id) continue;
        out = item;
        return true;
    }
    return false;
}

void SpatialEngine::SetElementMute(const std::uint32_t id, const bool mute) noexcept {
    std::lock_guard lock(monitorMutex_);
    monitorState_[id].mute = mute;
}

void SpatialEngine::SetElementSolo(const std::uint32_t id, const bool solo) noexcept {
    std::lock_guard lock(monitorMutex_);
    monitorState_[id].solo = solo;
    soloCount_ = 0;
    for (const auto& entry : monitorState_) {
        if (entry.second.solo) ++soloCount_;
    }
}

void SpatialEngine::ClearElementSolo() noexcept {
    std::lock_guard lock(monitorMutex_);
    for (auto& entry : monitorState_) entry.second.solo = false;
    soloCount_ = 0;
}

std::vector<SpatialElementMeter> SpatialEngine::ElementMeters() const {
    std::lock_guard lock(elementMeterMutex_);
    return elementMeters_;
}

std::vector<SpatialElementLoudness> SpatialEngine::ElementLoudness() const {
    std::lock_guard lock(elementLoudnessMutex_);
    std::vector<SpatialElementLoudness> out;
    out.reserve(elementLoudness_.size());
    for (const auto& entry : elementLoudness_) {
        const auto snapshot = entry.second.meter.Snapshot();
        SpatialElementLoudness value;
        value.id = entry.first;
        value.channels = entry.second.channels;
        value.valid = snapshot.valid;
        value.momentaryLufs = snapshot.momentaryLufs;
        value.integratedLufs = snapshot.integratedLufs;
        value.truePeakDbtp = snapshot.maxTruePeakDbtp;
        value.blockCount = snapshot.blockCount;
        out.push_back(value);
    }
    return out;
}

LoudnessSnapshot SpatialEngine::LoudnessMeters() const {
    std::lock_guard lock(loudnessMutex_);
    return loudnessSnapshot_;
}

void SpatialEngine::ResetLoudness() noexcept {
    loudness_.Reset();
    std::lock_guard lock(loudnessMutex_);
    loudnessSnapshot_ = {};
}

bool SpatialEngine::AnySolo() const noexcept {
    std::lock_guard lock(monitorMutex_);
    return soloCount_ > 0;
}

bool SpatialEngine::IsElementAudible(const std::uint32_t id) const noexcept {
    std::lock_guard lock(monitorMutex_);
    const auto found = monitorState_.find(id);
    if (found != monitorState_.end()) {
        if (found->second.mute) return false;
        if (soloCount_ > 0 && !found->second.solo) return false;
    } else if (soloCount_ > 0) {
        return false;
    }
    return true;
}

void SpatialEngine::SetNormalizationGainDb(const float gainDb) noexcept {
    normalizationGainDb_.store(std::clamp(gainDb, -60.0f, 24.0f));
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
    SpatialElement adjusted = element;
    {
        std::lock_guard lock(gainMutex_);
        const auto found = gainOverrides_.find(element.id);
        if (found != gainOverrides_.end()) adjusted.gainDb = found->second;
    }
    switch (adjusted.type) {
        case ElementType::Bed:
            return RenderBed(adjusted, output, error);
        case ElementType::Object:
            return RenderObject(adjusted, output, error);
        case ElementType::Hoa:
            return RenderHoa(adjusted, output, error);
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
    const auto target = GetLayout(RenderLayout());
    auto policy = element.bedPolicy;
    if (policy == BedPolicy::Auto && config_.bedPolicy != BedPolicy::Auto)
        policy = config_.bedPolicy;
    if (policy == BedPolicy::Auto) {
        if (sourceLayout == RenderLayout()) policy = BedPolicy::Direct;
        else if (target.channels < element.channels) policy = BedPolicy::Downmix;
        else if (target.channels > element.channels) policy = BedPolicy::Upmix;
        else policy = BedPolicy::Direct;
    }
    if (policy == BedPolicy::Binauralize) {
        if (!config_.headphone) {
            error = "SpatialEngine: BedPolicy::Binauralize requires a headphone output";
            return false;
        }
        policy = target.channels == element.channels ? BedPolicy::Direct
            : (target.channels > element.channels ? BedPolicy::Upmix : BedPolicy::Downmix);
    }

    if (policy == BedPolicy::Off) {
        if (config_.headphone || element.channels != output.Channels()) {
            error = "SpatialEngine: BedPolicy::Off requires identical speaker channels";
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
    const auto target = GetLayout(RenderLayout());
    if (target.channels == 0) {
        error = "SpatialEngine: object output layout is unknown";
        return false;
    }

    auto direction = Normalized(element.position);
    const auto width = std::clamp(element.width * config_.objectWidthScale, 0.0f, 1.0f);
    const auto divergence = std::clamp(
        element.divergence * config_.objectDivergenceScale, 0.0f, 1.0f);
    const auto spread = std::clamp(divergence + width * 0.5f, 0.0f, 1.0f);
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

bool SpatialEngine::RenderHoa(const SpatialElement& element, SpatialRenderBuffer& output,
    std::string& error) noexcept {
    if (element.planar == nullptr || element.channels == 0) {
        error = "SpatialEngine: HOA element has no PCM";
        return false;
    }
    if (element.frames < output.Frames()) {
        error = "SpatialEngine: HOA element is shorter than the frame";
        return false;
    }
    auto order = element.hoaOrder;
    if (order == 0) order = HoaOrderForChannels(element.channels);
    order = std::min(order, std::min(config_.hoaMaxOrder, 2u));
    if (order > 2) {
        error = "SpatialEngine: HOA order above 2 is not implemented";
        return false;
    }
    const auto needed = (order + 1) * (order + 1);
    if (element.channels < needed || needed > 9) {
        error = "SpatialEngine: HOA channel count does not match its order";
        return false;
    }
    if (element.hoaNormalization == HoaNormalization::FuMa) {
        error = "SpatialEngine: FuMa HOA normalization is not implemented";
        return false;
    }

    const auto target = GetLayout(RenderLayout());
    if (target.channels == 0) {
        error = "SpatialEngine: HOA output layout is unknown";
        return false;
    }
    std::array<std::array<float, 9>, 24> basis{};
    for (std::uint32_t channel = 0; channel < target.channels && channel < basis.size(); ++channel) {
        const auto speaker = target.speakers[channel];
        if (speaker == SpeakerId::LowFrequency || speaker == SpeakerId::LowFrequency2) continue;
        HoaBasis(Normalized(SpeakerPosition(speaker)), order,
            element.hoaNormalization, basis[channel].data());
    }

    const auto gain = DbToLinear(element.gainDb) /
        static_cast<float>(target.channels);
    for (std::uint32_t frame = 0; frame < output.Frames(); ++frame) {
        for (std::uint32_t channel = 0; channel < target.channels && channel < basis.size(); ++channel) {
            float sample = 0.0f;
            for (std::uint32_t component = 0; component < needed; ++component) {
                const auto* plane = element.planar[component];
                if (plane != nullptr) sample += basis[channel][component] * plane[frame];
            }
            output.Plane(channel)[frame] += sample * gain;
        }
    }
    return true;
}

bool SpatialEngine::RenderBinaural(const SpatialRenderBuffer& bus,
    SpatialRenderBuffer& output, std::string& error) noexcept {
    if (config_.outputChannels != 2) {
        error = "SpatialEngine: binaural output requires exactly two channels";
        return false;
    }
    output.Resize(2, bus.Frames());
    output.Clear();
    if (bus.Frames() == 0) return true;
    if (bus.Channels() == 0) {
        error = "SpatialEngine: binaural bus has no channels";
        return false;
    }

    const auto target = GetLayout(RenderLayout());
    if (target.channels != bus.Channels()) {
        error = "SpatialEngine: binaural bus does not match the virtual layout";
        return false;
    }
    binaural_->Ensure(config_.sampleRate, bus.Channels());

    const auto headWidth = std::clamp(config_.hrtfHeadWidthScale, 0.5f, 2.0f);
    const auto itdScale = std::clamp(config_.hrtfItdScale, 0.5f, 2.0f);
    const auto earHeight = std::clamp(config_.hrtfEarHeight, -1.0f, 1.0f);
    const auto brightness = DbToLinear(config_.hrtfBrightnessDb);
    const auto scale = 0.5f / std::sqrt(static_cast<float>(bus.Channels()));

    for (std::uint32_t channel = 0; channel < bus.Channels(); ++channel) {
        const auto speaker = target.speakers[channel];
        const auto* source = bus.Plane(channel);
        if (source == nullptr) continue;
        if (speaker == SpeakerId::LowFrequency || speaker == SpeakerId::LowFrequency2) {
            const auto lfeGain = 0.35f;
            for (std::uint32_t frame = 0; frame < bus.Frames(); ++frame) {
                const auto value = source[frame] * lfeGain;
                output.Plane(0)[frame] += value;
                output.Plane(1)[frame] += value;
            }
            continue;
        }

        const auto direction = Normalized(SpeakerPosition(speaker));
        const auto azimuth = std::atan2(direction.x, direction.z);
        const auto elevation = std::asin(std::clamp(direction.y, -1.0f, 1.0f));
        const auto lateral = std::clamp(std::sin(azimuth) * std::cos(elevation), -1.0f, 1.0f);
        const auto itdSamples = lateral * 0.00065f * static_cast<float>(config_.sampleRate)
            * headWidth * itdScale;
        auto& state = binaural_->channelState[channel];
        const auto size = state.delayLeft.size();
        if (size == 0) continue;
        const auto delayLeft = static_cast<std::uint32_t>(std::clamp(
            std::lround(std::max(0.0f, itdSamples)), 0L, static_cast<long>(size - 1)));
        const auto delayRight = static_cast<std::uint32_t>(std::clamp(
            std::lround(std::max(0.0f, -itdSamples)), 0L, static_cast<long>(size - 1)));
        const auto gainLeft = std::sqrt(std::clamp((1.0f - 0.7f * lateral) * 0.5f, 0.01f, 1.0f));
        const auto gainRight = std::sqrt(std::clamp((1.0f + 0.7f * lateral) * 0.5f, 0.01f, 1.0f));
        const auto alphaLeft = 0.18f + 0.55f * (1.0f - std::max(0.0f, lateral));
        const auto alphaRight = 0.18f + 0.55f * (1.0f - std::max(0.0f, -lateral));
        const auto elevationGain = 1.0f + 0.1f * earHeight * direction.y;

        for (std::uint32_t frame = 0; frame < bus.Frames(); ++frame) {
            const auto input = source[frame];
            state.delayLeft[state.write] = input;
            state.delayRight[state.write] = input;
            const auto readLeft = (state.write + size - delayLeft) % size;
            const auto readRight = (state.write + size - delayRight) % size;
            auto left = state.delayLeft[readLeft];
            auto right = state.delayRight[readRight];
            state.shadowLeft += alphaLeft * (left - state.shadowLeft);
            state.shadowRight += alphaRight * (right - state.shadowRight);
            left = state.shadowLeft;
            right = state.shadowRight;
            state.lowLeft += 0.1f * (left - state.lowLeft);
            state.lowRight += 0.1f * (right - state.lowRight);
            left = state.lowLeft + (left - state.lowLeft) * brightness;
            right = state.lowRight + (right - state.lowRight) * brightness;
            output.Plane(0)[frame] += left * gainLeft * elevationGain * scale;
            output.Plane(1)[frame] += right * gainRight * elevationGain * scale;
            state.write = (state.write + 1) % size;
        }
    }

    const auto crossfeed = std::clamp(config_.hrtfCrossfeed, 0.0f, 0.5f);
    if (crossfeed > 0.0f) {
        for (std::uint32_t frame = 0; frame < bus.Frames(); ++frame) {
            const auto left = output.Plane(0)[frame];
            const auto right = output.Plane(1)[frame];
            output.Plane(0)[frame] = (1.0f - crossfeed) * left + crossfeed * right;
            output.Plane(1)[frame] = (1.0f - crossfeed) * right + crossfeed * left;
        }
    }
    return true;
}

void SpatialEngine::ApplySpeakerCalibration(SpatialRenderBuffer& bus) noexcept {
    if (bus.Frames() == 0 || bus.Channels() == 0 || config_.sampleRate == 0) return;
    const auto target = GetLayout(RenderLayout());
    speakerDelayLines_.resize(bus.Channels());
    speakerDelayWrite_.resize(bus.Channels(), 0);
    speakerDelayLength_.resize(bus.Channels(), 0);
    for (std::uint32_t channel = 0; channel < bus.Channels(); ++channel) {
        auto* plane = bus.Plane(channel);
        if (plane == nullptr) continue;
        const auto speaker = channel < target.channels
            ? target.speakers[channel] : SpeakerId::Unknown;
        SpeakerCalibration calibration;
        if (!GetSpeakerCalibration(speaker, calibration)) continue;
        if (!calibration.enabled) {
            std::fill_n(plane, bus.Frames(), 0.0f);
            continue;
        }
        const auto gain = DbToLinear(calibration.trimDb);
        const auto delaySamples = static_cast<std::uint32_t>(std::lround(
            calibration.delayMs * 0.001f * static_cast<float>(config_.sampleRate)));
        if (delaySamples == 0) {
            for (std::uint32_t frame = 0; frame < bus.Frames(); ++frame) plane[frame] *= gain;
            speakerDelayLength_[channel] = 0;
            speakerDelayWrite_[channel] = 0;
            continue;
        }
        const auto length = std::max(1U, delaySamples);
        if (speakerDelayLength_[channel] != length) {
            speakerDelayLines_[channel].assign(length, 0.0f);
            speakerDelayWrite_[channel] = 0;
            speakerDelayLength_[channel] = length;
        }
        auto& line = speakerDelayLines_[channel];
        auto position = speakerDelayWrite_[channel];
        for (std::uint32_t frame = 0; frame < bus.Frames(); ++frame) {
            const auto delayed = line[position];
            line[position] = plane[frame] * gain;
            plane[frame] = delayed;
            position = (position + 1) % length;
        }
        speakerDelayWrite_[channel] = position;
    }
}

void SpatialEngine::ApplyBassManagement(SpatialRenderBuffer& bus) noexcept {
    if (bus.Frames() == 0 || bus.Channels() == 0 || config_.sampleRate == 0) return;
    const auto target = GetLayout(RenderLayout());
    const auto lfe = FindSpeaker(target, SpeakerId::LowFrequency);
    if (lfe < 0 || static_cast<std::uint32_t>(lfe) >= bus.Channels()) return;
    auto* lfePlane = bus.Plane(static_cast<std::uint32_t>(lfe));
    if (lfePlane == nullptr) return;
    SpeakerCalibration lfeCalibration;
    const auto lfeSendEnabled =
        !GetSpeakerCalibration(SpeakerId::LowFrequency, lfeCalibration) ||
        lfeCalibration.enabled;

    bassLowState_.resize(bus.Channels(), 0.0f);
    const auto cutoff = std::clamp(config_.bassCrossoverHz, 20.0f,
        static_cast<float>(config_.sampleRate) * 0.45f);
    const auto alpha = 1.0f - std::exp(-2.0f * kPi * cutoff /
        static_cast<float>(config_.sampleRate));
    const auto bassGain = DbToLinear(config_.bassGainDb);
    for (std::uint32_t channel = 0; channel < bus.Channels(); ++channel) {
        if (channel == static_cast<std::uint32_t>(lfe)) continue;
        const auto speaker = channel < target.channels ? target.speakers[channel] : SpeakerId::Unknown;
        if (speaker == SpeakerId::LowFrequency || speaker == SpeakerId::LowFrequency2) continue;
        SpeakerCalibration calibration;
        auto sendGain = bassGain;
        if (GetSpeakerCalibration(speaker, calibration)) {
            if (!calibration.enabled || !calibration.bassSend) continue;
            sendGain *= DbToLinear(calibration.bassSendDb);
        }
        auto* plane = bus.Plane(channel);
        if (plane == nullptr) continue;
        auto state = bassLowState_[channel];
        for (std::uint32_t frame = 0; frame < bus.Frames(); ++frame) {
            const auto input = plane[frame];
            state += alpha * (input - state);
            plane[frame] = input - state;
            if (lfeSendEnabled) lfePlane[frame] += state * sendGain;
        }
        bassLowState_[channel] = state;
    }
}

float SpatialEngine::ApplyLimiter(SpatialRenderBuffer& output) noexcept {
    if (output.Frames() == 0 || output.Channels() == 0 || config_.sampleRate == 0) return 0.0f;
    const auto threshold = DbToLinear(std::clamp(config_.limiterThresholdDb, -60.0f, 0.0f));
    if (threshold <= 0.0f) return 0.0f;
    const auto releaseSeconds = std::max(0.001f, config_.limiterReleaseMs * 0.001f);
    const auto release = std::exp(-1.0f /
        (static_cast<float>(config_.sampleRate) * releaseSeconds));
    float maxReduction = 0.0f;
    for (std::uint32_t frame = 0; frame < output.Frames(); ++frame) {
        float peak = 0.0f;
        for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
            const auto* plane = output.Plane(channel);
            if (plane != nullptr) peak = std::max(peak, std::fabs(plane[frame]));
        }
        limiterEnvelope_ = std::max(peak, limiterEnvelope_ * release);
        const auto gain = limiterEnvelope_ > threshold ? threshold / limiterEnvelope_ : 1.0f;
        if (gain >= 1.0f) continue;
        maxReduction = std::max(maxReduction, -LinearToDb(gain));
        for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
            auto* plane = output.Plane(channel);
            if (plane != nullptr) plane[frame] *= gain;
        }
    }
    return maxReduction;
}

void SpatialEngine::ApplyMonoMonitor(SpatialRenderBuffer& output) noexcept {
    if (!config_.monoMonitor || output.Channels() < 2 || output.Frames() == 0) return;
    const auto target = GetLayout(RenderLayout());
    std::uint32_t contributors = 0;
    for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
        const auto speaker = channel < target.channels ? target.speakers[channel] : SpeakerId::Unknown;
        if (speaker == SpeakerId::LowFrequency || speaker == SpeakerId::LowFrequency2) continue;
        ++contributors;
    }
    if (contributors == 0) return;
    const auto scale = 1.0f / static_cast<float>(contributors);
    for (std::uint32_t frame = 0; frame < output.Frames(); ++frame) {
        float sum = 0.0f;
        for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
            const auto speaker = channel < target.channels ? target.speakers[channel] : SpeakerId::Unknown;
            if (speaker == SpeakerId::LowFrequency || speaker == SpeakerId::LowFrequency2) continue;
            sum += output.Plane(channel)[frame];
        }
        const auto value = sum * scale;
        for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
            const auto speaker = channel < target.channels ? target.speakers[channel] : SpeakerId::Unknown;
            output.Plane(channel)[frame] =
                (speaker == SpeakerId::LowFrequency || speaker == SpeakerId::LowFrequency2)
                    ? 0.0f : value;
        }
    }
}

void SpatialEngine::CaptureMeter(const SpatialFrame& frame, const SpatialRenderBuffer& output,
    const float inputPeak, const float lfePeak, const float limiterGainDb) noexcept {
    SpatialMeter meter;
    meter.inputPeak = inputPeak;
    meter.lfePeak = lfePeak;
    meter.limiterGainDb = limiterGainDb;
    meter.channelCount = std::min<std::uint32_t>(output.Channels(), 24u);
    double sumSquares = 0.0;
    std::uint32_t clipCount = 0;
    for (std::uint32_t channel = 0; channel < output.Channels(); ++channel) {
        const auto* plane = output.Plane(channel);
        float peak = 0.0f;
        if (plane != nullptr) {
            for (std::uint32_t sample = 0; sample < output.Frames(); ++sample) {
                const auto value = plane[sample];
                peak = std::max(peak, std::fabs(value));
                sumSquares += static_cast<double>(value) * value;
                if (std::fabs(value) > 1.0f) ++clipCount;
            }
        }
        if (channel < meter.channelPeak.size()) meter.channelPeak[channel] = peak;
        meter.outputPeak = std::max(meter.outputPeak, peak);
    }
    const auto samples = static_cast<double>(output.Frames()) * output.Channels();
    meter.outputRms = samples > 0.0 ? static_cast<float>(std::sqrt(sumSquares / samples)) : 0.0f;
    meter.clipCount = clipCount;

    std::lock_guard lock(meterMutex_);
    meter_.inputPeak = meter.inputPeak;
    meter_.outputPeak = meter.outputPeak;
    meter_.outputRms = meter.outputRms;
    meter_.limiterGainDb = meter.limiterGainDb;
    meter_.lfePeak = meter.lfePeak;
    meter_.channelPeak = meter.channelPeak;
    meter_.channelCount = meter.channelCount;
    meter_.clipCount += meter.clipCount;
    (void)frame;
}

void SpatialEngine::CaptureElementMeter(const SpatialElement& element,
    const SpatialRenderBuffer& buffer, std::vector<SpatialElementMeter>& meters) noexcept {
    SpatialElementMeter meter;
    meter.id = element.id;
    meter.type = element.type;
    meter.channels = element.channels;
    meter.peak = 0.0f;
    double sumSquares = 0.0;
    std::uint32_t samples = 0;
    for (std::uint32_t channel = 0; channel < buffer.Channels(); ++channel) {
        const auto* plane = buffer.Plane(channel);
        if (plane == nullptr) continue;
        for (std::uint32_t frame = 0; frame < buffer.Frames(); ++frame) {
            const auto value = plane[frame];
            meter.peak = std::max(meter.peak, std::fabs(value));
            sumSquares += static_cast<double>(value) * value;
            ++samples;
        }
    }
    meter.rms = samples > 0
        ? static_cast<float>(std::sqrt(sumSquares / static_cast<double>(samples))) : 0.0f;
    {
        std::lock_guard lock(gainMutex_);
        const auto found = gainOverrides_.find(element.id);
        meter.gainDb = found != gainOverrides_.end() ? found->second : element.gainDb;
    }
    {
        std::lock_guard lock(monitorMutex_);
        const auto found = monitorState_.find(element.id);
        if (found != monitorState_.end()) {
            meter.mute = found->second.mute;
            meter.solo = found->second.solo;
        }
    }
    meters.push_back(meter);
}

void SpatialEngine::PublishElementMeters(std::vector<SpatialElementMeter> meters) noexcept {
    std::lock_guard lock(elementMeterMutex_);
    elementMeters_ = std::move(meters);
}

void SpatialEngine::CaptureElementLoudness(const SpatialElement& element,
    const SpatialRenderBuffer& buffer) noexcept {
    if (config_.sampleRate == 0 || buffer.Empty()) return;
    std::lock_guard lock(elementLoudnessMutex_);
    auto& state = elementLoudness_[element.id];
    if (state.sampleRate != config_.sampleRate || state.channels != buffer.Channels()) {
        state.meter.Configure(config_.sampleRate,
            LoudnessWeights(RenderLayout(), buffer.Channels(), false));
        state.sampleRate = config_.sampleRate;
        state.channels = buffer.Channels();
    }
    state.meter.Process(buffer);
}

void SpatialEngine::CaptureLoudness(const SpatialRenderBuffer& output) noexcept {
    loudness_.Process(output);
    const auto snapshot = loudness_.Snapshot();
    std::lock_guard lock(loudnessMutex_);
    loudnessSnapshot_ = snapshot;
}

void SpatialEngine::ApplyMasterGain(SpatialRenderBuffer& output) const noexcept {
    const auto gainDb = config_.masterGainDb + normalizationGainDb_.load();
    if (gainDb == 0.0f) return;
    const auto gain = DbToLinear(gainDb);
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
    const auto renderLayout = RenderLayout();
    scene.renderLayout = renderLayout;
    scene.renderChannels = GetLayout(renderLayout).channels;
    scene.binaural = config_.headphone;
    scene.sampleRate = config_.sampleRate;
    scene.latency.engineFrames = 0;
    scene.latency.outputFrames = 0;

    const auto layout = GetLayout(renderLayout);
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
        {
            std::lock_guard lock(gainMutex_);
            const auto found = gainOverrides_.find(element.id);
            if (found != gainOverrides_.end()) info.gainDb = found->second;
        }
        scene.elements.push_back(info);
    }

    scene.capabilities.objectPosition = true;
    scene.capabilities.objectWidth = true;
    scene.capabilities.objectDivergence = true;
    scene.capabilities.channelLock = true;
    scene.capabilities.hoa = true;
    scene.capabilities.binaural = config_.headphone;
    scene.capabilities.hrtfPersonalization = config_.headphone;
    scene.capabilities.bedUpmix = true;
    scene.capabilities.bassManagement = true;
    scene.capabilities.loudness = true;
    scene.capabilities.limiter = true;
    scene.capabilities.preSpatialized = scene.preSpatialized;
    // Room, loudness and head tracking are deliberately false until their
    // nodes exist; the GUI must not offer dead controls.

    std::lock_guard lock(sceneMutex_);
    scene_ = std::move(scene);
}

} // namespace FFFPlayer::Spatial
