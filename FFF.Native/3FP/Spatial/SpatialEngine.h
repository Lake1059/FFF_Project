#pragma once

#include "3FP/Spatial/SpatialTypes.h"
#include "3FP/Spatial/LoudnessMeter.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace FFFPlayer::Spatial {

// The single 3FP spatial renderer. All inputs (native PCM, IAMF, ADM, licensed
// input modules) produce SpatialFrame; this class owns the only render graph.
class SpatialEngine {
public:
    SpatialEngine();
    ~SpatialEngine();
    SpatialEngine(const SpatialEngine&) = delete;
    SpatialEngine& operator=(const SpatialEngine&) = delete;

    bool Configure(const SpatialRenderConfig& config, std::string& error);
    bool Process(const SpatialFrame& frame, SpatialRenderBuffer& output, std::string& error);
    void Reset() noexcept;
    void Flush() noexcept;

    SpatialScene Snapshot() const;
    const SpatialRenderConfig& Config() const noexcept { return config_; }
    SpatialMeter Meters() const;
    void ResetMeters() noexcept;
    void SetElementGain(std::uint32_t id, float gainDb) noexcept;
    void ClearElementGains() noexcept;
    // Per-speaker monitor calibration; id-keyed. Disabled mutes the speaker,
    // delay is millisecond-aligned at the render sample rate.
    void SetSpeakerCalibration(const SpeakerCalibration& calibration) noexcept;
    void ClearSpeakerCalibration() noexcept;
    std::vector<SpeakerCalibration> SpeakerCalibrations() const;
    // Monitor test noise. While active the engine replaces the programme bus
    // with white/pink noise on one speaker; calibration still applies.
    void SetTestSignal(SpeakerId speaker, std::uint32_t mode, float levelDb,
        bool enabled) noexcept;
    bool TestSignalActive() const noexcept;
    // Monitor solo/mute. Mute always wins; while any solo is active, only
    // soloed elements reach the bus. Both are keyed by SpatialElement::id.
    void SetElementMute(std::uint32_t id, bool mute) noexcept;
    void SetElementSolo(std::uint32_t id, bool solo) noexcept;
    void ClearElementSolo() noexcept;
    std::vector<SpatialElementMeter> ElementMeters() const;
    std::vector<SpatialElementLoudness> ElementLoudness() const;
    LoudnessSnapshot LoudnessMeters() const;
    void ResetLoudness() noexcept;
    // Loudness-normalisation trim derived from IAMF's declared loudness
    // metadata. Applied with the master gain, before mono/limiter/metering, so
    // the limiter and the meters see what actually leaves the engine. Zero when
    // normalisation is off or the stream declared no loudness.
    void SetNormalizationGainDb(float gainDb) noexcept;
    float NormalizationGainDb() const noexcept { return normalizationGainDb_.load(); }

private:
    LayoutId RenderLayout() const noexcept;
    bool RenderPreSpatialized(const SpatialFrame& frame, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    bool RenderElement(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    bool RenderBed(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    bool RenderObject(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    bool RenderHoa(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    bool RenderBinaural(const SpatialRenderBuffer& bus, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    void ApplyBassManagement(SpatialRenderBuffer& bus) noexcept;
    void ApplySpeakerCalibration(SpatialRenderBuffer& bus) noexcept;
    bool GetSpeakerCalibration(SpeakerId id, SpeakerCalibration& out) const noexcept;
    bool ApplyTestSignal(SpatialRenderBuffer& bus) noexcept;
    float ApplyLimiter(SpatialRenderBuffer& output) noexcept;
    void ApplyMasterGain(SpatialRenderBuffer& output) const noexcept;
    void ApplyMonoMonitor(SpatialRenderBuffer& output) noexcept;
    void CaptureMeter(const SpatialFrame& frame, const SpatialRenderBuffer& output,
        float inputPeak, float lfePeak, float limiterGainDb) noexcept;
    void CaptureElementMeter(const SpatialElement& element, const SpatialRenderBuffer& buffer,
        std::vector<SpatialElementMeter>& meters) noexcept;
    void CaptureElementLoudness(const SpatialElement& element,
        const SpatialRenderBuffer& buffer) noexcept;
    void PublishElementMeters(std::vector<SpatialElementMeter> meters) noexcept;
    void CaptureLoudness(const SpatialRenderBuffer& output) noexcept;
    bool IsElementAudible(std::uint32_t id) const noexcept;
    bool AnySolo() const noexcept;
    void PublishScene(const SpatialFrame& frame, Route route) noexcept;

    SpatialRenderConfig config_{};
    SpatialRenderBuffer bus_;
    SpatialRenderBuffer elementBus_;
    std::vector<float> bassLowState_;
    std::vector<std::vector<float>> speakerDelayLines_;
    std::vector<std::uint32_t> speakerDelayWrite_;
    std::vector<std::uint32_t> speakerDelayLength_;
    mutable std::mutex calibrationMutex_;
    std::vector<SpeakerCalibration> calibration_;
    struct TestSignalState {
        SpeakerId speaker = SpeakerId::Unknown;
        std::uint32_t mode = 1;
        float levelDb = -20.0f;
        bool enabled = false;
    };
    mutable std::mutex testSignalMutex_;
    TestSignalState testSignal_{};
    std::vector<std::array<float, 7>> pinkState_;
    std::uint32_t testRngState_ = 0x9e3779b9u;
    float limiterEnvelope_ = 0.0f;
    std::atomic<float> normalizationGainDb_{0.0f};
    mutable std::mutex gainMutex_;
    std::unordered_map<std::uint32_t, float> gainOverrides_;
    struct ElementMonitorState {
        bool mute = false;
        bool solo = false;
    };
    mutable std::mutex monitorMutex_;
    std::unordered_map<std::uint32_t, ElementMonitorState> monitorState_;
    std::uint32_t soloCount_ = 0;
    mutable std::mutex elementMeterMutex_;
    std::vector<SpatialElementMeter> elementMeters_;
    struct ElementLoudnessState {
        LoudnessMeter meter;
        std::uint32_t sampleRate = 0;
        std::uint32_t channels = 0;
    };
    std::unordered_map<std::uint32_t, ElementLoudnessState> elementLoudness_;
    mutable std::mutex elementLoudnessMutex_;
    LoudnessMeter loudness_;
    mutable std::mutex loudnessMutex_;
    LoudnessSnapshot loudnessSnapshot_{};
    struct BinauralState;
    std::unique_ptr<BinauralState> binaural_;
    mutable std::mutex sceneMutex_;
    SpatialScene scene_{};
    mutable std::mutex meterMutex_;
    SpatialMeter meter_{};
};

} // namespace FFFPlayer::Spatial
