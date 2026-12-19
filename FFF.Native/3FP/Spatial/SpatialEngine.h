#pragma once

#include "3FP/Spatial/SpatialTypes.h"
#include "3FP/Spatial/LoudnessMeter.h"

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace FFFPlayer::Spatial {

class SofaRenderer;

// Called synchronously on the session worker after each accepted reference has
// advanced Programme. Metadata describes only newly measured source samples;
// endpoint resampling never changes the reference rate, interval or channel map.
using ProgrammeFrameCallback = std::function<void(std::int64_t pts100ns,
    std::uint32_t frames, std::uint32_t sampleRate, std::uint32_t channels,
    const LoudnessSnapshot& snapshot)>;

// The single 3FP spatial renderer. All inputs (native PCM, IAMF, ADM, licensed
// input modules) produce SpatialFrame; this class owns the only render graph.
class SpatialEngine {
public:
    SpatialEngine();
    ~SpatialEngine();
    SpatialEngine(const SpatialEngine&) = delete;
    SpatialEngine& operator=(const SpatialEngine&) = delete;

    bool Configure(const SpatialRenderConfig& config, std::string& error);
    // Session worker only, serialized with Process/Reset/batch operations. Build
    // a replacement before publication; a failed Prepare keeps the old graph.
    bool PrepareSofa(const std::wstring& absoluteFile, std::string& error);
    void DisableSofa() noexcept;
    SofaNodeStatus SofaStatus() const; // thread-safe snapshot; never dereferences the graph
    bool SetMonitorRotation(float yawDegrees, float pitchDegrees, float rollDegrees,
        std::string& error);
    ListenerState MonitorRotation() const;
    // Worker-only: the device processor owns physical bass/calibration when
    // enabled. Retain legacy settings so disabling it restores the old path.
    void SetDeviceProcessingEnabled(bool enabled) noexcept;
    bool Process(const SpatialFrame& frame, SpatialRenderBuffer& output, std::string& error,
        bool measureProgramme = true);
    void SetProgrammeEnabled(bool enabled) noexcept;
    bool ProgrammeEnabled() const noexcept { return programmeEnabled_; }
    // Pure source-domain reference shared with offline scanning; no configured
    // engine or monitor state is required. Normal input uses authored placement
    // on fixed 7.1.4 with Auto bed policy; pre-spatialized input keeps source
    // channel order (binaural is stereo). Never resamples or applies monitor DSP.
    static constexpr std::uint32_t ProgrammeReferenceVersion = 1;
    static bool RenderProgrammeReference(const SpatialFrame& sourceFrame,
        SpatialRenderBuffer& reference, std::string& error,
        bool requireAuthoredGainComplete = false);
    // Source-domain tap, independent of this engine's endpoint configuration.
    // Fixed 7.1.4 authored placement; pre-spatialized PCM keeps its source map.
    bool MeasureSpatialProgramme(const SpatialFrame& sourceFrame, std::string& error,
        const ProgrammeFrameCallback& onReference = {});
    void MeasurePcm(const SpatialRenderBuffer& pcm, std::uint32_t rate,
        const std::vector<float>& weights, bool layoutChanged);
    bool MeasurePcm(const SpatialRenderBuffer& pcm, std::uint32_t rate,
        const std::vector<float>& weights, bool layoutChanged, std::int64_t sourcePts100ns,
        const ProgrammeFrameCallback& onReference = {});
    LoudnessSnapshot ProgrammeMeters() const;
    std::uint32_t ProgrammeSampleRate() const;
    // Worker-only source identity; accepted rate/layout/map/weights/presentation,
    // reference kind and timed/untimed transitions split it. Recovery preserves it.
    std::uint64_t ProgrammeRevision() const noexcept { return programmeRevision_; }
    // A reset or accepted untimed -> timed transition starts a new logical group.
    // Read after capture without resetting the reference that was just measured.
    std::uint64_t ProgrammeEpoch() const noexcept { return programmeEpoch_; }
    // Worker-only consume-once snapshot of a timed source's prior FIR cutoff.
    // The revision belongs to the drained source, not its successor. Untimed
    // snapshots are never exported as tails. Drain in each reference callback.
    bool TakeProgrammeTail(LoudnessSnapshot& tail, std::uint64_t& sourceRevision) noexcept;
    bool TakeProgrammeTail(LoudnessSnapshot& tail) noexcept;
    void ResetProgramme() noexcept;
    void FlushTruePeak() noexcept;
    void BeginSpatialBatch();
    void CommitSpatialBatch();
    // Runs once per measured reference, in submission order; no batch or a
    // discarded batch produces no callback. Runs without the snapshot mutex.
    void CommitSpatialBatch(const ProgrammeFrameCallback& onReference);
    void DiscardSpatialBatch() noexcept;
    // Invalidate the published scene and instantaneous meters on route loss.
    // Call between batches. Programme, monitor controls and DSP history survive.
    void ClearSpatialScene() noexcept;
    void Reset(bool preserveProgramme = false) noexcept;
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
    // Worker-only, serialized with Process/batch operations. Detailed per-element
    // LUFS/true peak is opt-in (default false); transitions clear its history and
    // pending PCM, so enabling starts a partial measurement at that point.
    // Repeating the current setting preserves history. Peak/RMS is independent.
    void SetElementLoudnessEnabled(bool enabled) noexcept;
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
    bool ProcessFrame(const SpatialFrame& frame, SpatialRenderBuffer& output,
        std::string& error, bool measureProgramme);
    LayoutId RenderLayout() const noexcept;
    bool RenderPreSpatialized(const SpatialFrame& frame, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    static bool RenderElement(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error, const SpatialRenderConfig& target,
        const ListenerState& listener = {}) noexcept;
    static bool RenderBed(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error, const SpatialRenderConfig& config,
        const ListenerState& listener) noexcept;
    static bool RenderObject(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error, const SpatialRenderConfig& config,
        const ListenerState& listener) noexcept;
    static bool RenderHoa(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error, const SpatialRenderConfig& config,
        const ListenerState& listener) noexcept;
    enum class ProgrammeReferenceKind : std::uint8_t { None, Pcm, Spatial };
    bool CaptureProgramme(const SpatialRenderBuffer& buffer, ProgrammeReferenceKind kind, LayoutId layout,
        const PresentationState& presentation, std::int64_t pts100ns,
        std::uint32_t sampleRate, const std::vector<float>& weights,
        bool layoutChanged, const ProgrammeFrameCallback& onReference,
        const std::vector<SpeakerId>& channelMap = {});
    bool RenderBinaural(const SpatialRenderBuffer& bus, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    void PublishSofaBlockStatus(bool active, const char* reason = nullptr);
    void InvalidateSofa(const char* reason) noexcept;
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
    SpatialRenderBuffer programmeBus_;
    LoudnessMeter programme_;
    mutable std::mutex programmeMutex_;
    LoudnessSnapshot programmeSnapshot_{};
    std::uint32_t programmeRate_ = 0;
    bool programmeEnabled_ = true;
    ProgrammeReferenceKind programmeKind_ = ProgrammeReferenceKind::None;
    LayoutId programmeLayout_ = LayoutId::Unknown;
    PresentationState programmePresentation_{};
    // The worker visits accepted source PCM monotonically within a Programme
    // segment. Keep a source-sample watermark, not an endpoint time estimate.
    std::uint64_t programmeRevision_ = 0;
    std::uint64_t programmeEpoch_ = 0;
    LoudnessSnapshot programmeTail_{};
    std::uint64_t programmeTailRevision_ = 0;
    bool programmeHasTail_ = false;
    bool programmeTimed_ = false;
    std::uint32_t programmeSourceRate_ = 0;
    std::vector<float> programmeWeights_;
    std::vector<SpeakerId> programmeChannelMap_;
    bool programmeHasCoverage_ = false;
    std::int64_t programmeOriginPts_ = 0;
    std::int64_t programmeCoveredEnd_ = 0;
    struct SpatialBatch;
    std::unique_ptr<SpatialBatch> batch_;
    void ResetMonitor() noexcept;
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
    std::atomic<bool> elementLoudnessEnabled_{false};
    mutable std::mutex elementLoudnessMutex_;
    LoudnessMeter loudness_;
    mutable std::mutex loudnessMutex_;
    LoudnessSnapshot loudnessSnapshot_{};
    struct BinauralState;
    std::unique_ptr<BinauralState> binaural_;
    std::unique_ptr<SofaRenderer> sofa_;
    mutable std::mutex sofaStatusMutex_;
    SofaNodeStatus sofaStatus_{};
    mutable std::mutex listenerMutex_;
    ListenerState monitorListener_{};
    bool deviceProcessingEnabled_ = false; // worker owns the physical processor
    mutable std::mutex sceneMutex_;
    SpatialScene scene_{};
    mutable std::mutex meterMutex_;
    SpatialMeter meter_{};
};

} // namespace FFFPlayer::Spatial
