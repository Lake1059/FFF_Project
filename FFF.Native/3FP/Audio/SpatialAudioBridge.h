#pragma once

#include "3FP/Spatial/SpatialEngine.h"

#include <cstdint>
#include <memory>
#include <string>

struct AVFrame;

namespace FFFPlayer::Spatial {

// Bridges the existing FFmpeg decode path into the unified SpatialFrame model.
// It is deliberately the only place that knows about AVFrame in the spatial
// core: the engine itself stays plain C++ and unit-testable.
class SpatialAudioBridge {
public:
    SpatialAudioBridge();
    ~SpatialAudioBridge();
    SpatialAudioBridge(const SpatialAudioBridge&) = delete;
    SpatialAudioBridge& operator=(const SpatialAudioBridge&) = delete;

    bool Configure(std::uint32_t sampleRate, std::uint32_t outputChannels,
        std::string& error);
    // Three-argument Configure keeps the legacy stereo => headphones policy.
    bool Configure(std::uint32_t sampleRate, std::uint32_t outputChannels,
        std::string& error, bool headphone);

    // Session worker only, serialized with processing. Uses the current endpoint
    // sample rate; failure leaves a prior SOFA graph intact. After Reset, Flush,
    // endpoint change or a touched discarded trial, reprepare on this worker.
    bool PrepareSofa(const std::wstring& absoluteFile, std::string& error);
    void DisableSofa() noexcept;
    SofaNodeStatus SofaStatus() const;
    bool SetMonitorRotation(float yawDegrees, float pitchDegrees, float rollDegrees,
        std::string& error);
    ListenerState MonitorRotation() const;
    void SetDeviceProcessingEnabled(bool enabled) noexcept;

    // Worker thread: tap the selected original PCM before tempo/render. Neither
    // Process nor a frame marked as already rendered counts this PCM a second time.
    bool MeasurePcm(const AVFrame* frame) noexcept;
    // sourcePts100ns is the selected source's media PTS, before tempo. A replayed
    // prefix is skipped; callback describes only the newly measured sample tail.
    // INT64_MIN means unknown PTS and disables replay suppression for this block.
    bool MeasurePcm(const AVFrame* frame, std::int64_t sourcePts100ns,
        const ProgrammeFrameCallback& onReference = {}) noexcept;
    void SetProgrammeEnabled(bool enabled) noexcept;
    void ResetProgramme() noexcept;
    void FlushTruePeak() noexcept;
    LoudnessSnapshot ProgrammeMeters() const;
    std::uint32_t ProgrammeChannels() const;
    std::uint32_t ProgrammeSampleRate() const;
    // Worker-only accepted-source identity, independent of the endpoint.
    std::uint64_t ProgrammeRevision() const noexcept;
    // Reset or accepted untimed -> timed reference starts a new logical group.
    std::uint64_t ProgrammeEpoch() const noexcept;
    // Worker-only consume-once timed-source FIR cutoff and its source revision.
    // Drain before recording the next reference's logical segment. Unknown-PTS
    // references never export their own tail; the one-argument form is retained.
    bool TakeProgrammeTail(LoudnessSnapshot& tail, std::uint64_t& sourceRevision) noexcept;
    bool TakeProgrammeTail(LoudnessSnapshot& tail) noexcept;

    // One transaction per IAMF pump, not per element. Discard on partial render.
    void BeginSpatialBatch();
    void CommitSpatialBatch();
    void CommitSpatialBatch(const ProgrammeFrameCallback& onReference);
    void DiscardSpatialBatch() noexcept;
    // Worker-only, after discarding a batch on confirmed spatial fallback.
    void ClearSpatialScene() noexcept;

    // Applies the host-tunable post-stage fields (bass / limiter / HRTF / master
    // trim) on top of the current endpoint geometry. Endpoint fields in `tuning`
    // are ignored. Safe to call while a bridge is already rendering: it only
    // reconfigures the engine's post chain and keeps filter state.
    bool ApplyTuning(const SpatialRenderConfig& tuning, std::string& error);
    bool ShouldProcess(const AVFrame* frame) const noexcept;
    AVFrame* Process(const AVFrame* frame, std::int64_t position100ns,
        std::string& error) noexcept;

    // Renders an already-decoded SpatialFrame (for example from a v2 licensed
    // input module) through the same engine and returns a planar-float AVFrame.
    // Programme uses frame's original rate/PTS and authored reference placement.
    // In a spatial batch, callback is deferred until CommitSpatialBatch; a
    // callback passed to Commit overrides the stored per-frame callback.
    AVFrame* ProcessSpatialFrame(const SpatialFrame& frame, std::string& error,
        const ProgrammeFrameCallback& onReference = {}) noexcept;

    // Device recovery keeps Programme's meter and source coverage watermark.
    // Source seeks/track/presentation changes use the default full reset.
    void Reset(bool preserveProgramme = false) noexcept;

    SpatialScene Snapshot() const;
    // Returns a copy so a UI-thread read cannot race the worker reconfiguring
    // the bridge.
    SpatialRenderConfig Config() const;
    SpatialMeter Meters() const;
    std::vector<SpatialElementMeter> ElementMeters() const;
    // Worker-only, serialized with render/batch operations. Default false;
    // transitions clear detailed history and enabling starts a partial run.
    // Repeating the current value preserves history; peak/RMS is independent.
    void SetElementLoudnessEnabled(bool enabled) noexcept;
    std::vector<SpatialElementLoudness> ElementLoudness() const;
    LoudnessSnapshot LoudnessMeters() const;
    void ResetMeters() noexcept;
    void ResetLoudness() noexcept;
    void SetElementGain(std::uint32_t id, float gainDb) noexcept;
    void SetElementMute(std::uint32_t id, bool mute) noexcept;
    void SetElementSolo(std::uint32_t id, bool solo) noexcept;
    void ClearElementSolo() noexcept;
    void SetSpeakerCalibration(const SpeakerCalibration& calibration) noexcept;
    void ClearSpeakerCalibration() noexcept;
    std::vector<SpeakerCalibration> SpeakerCalibrations() const;
    void SetTestSignal(SpeakerId speaker, std::uint32_t mode, float levelDb,
        bool enabled) noexcept;
    // Loudness-normalisation trim applied inside the engine (see SpatialEngine).
    void SetNormalizationGainDb(float gainDb) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace FFFPlayer::Spatial
