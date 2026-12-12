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
    AVFrame* ProcessSpatialFrame(const SpatialFrame& frame, std::string& error) noexcept;

    void Reset() noexcept;

    SpatialScene Snapshot() const;
    // Returns a copy so a UI-thread read cannot race the worker reconfiguring
    // the bridge.
    SpatialRenderConfig Config() const;
    SpatialMeter Meters() const;
    std::vector<SpatialElementMeter> ElementMeters() const;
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
