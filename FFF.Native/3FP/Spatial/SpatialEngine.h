#pragma once

#include "3FP/Spatial/SpatialTypes.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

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
    float ApplyLimiter(SpatialRenderBuffer& output) noexcept;
    void ApplyMasterGain(SpatialRenderBuffer& output) const noexcept;
    void ApplyMonoMonitor(SpatialRenderBuffer& output) noexcept;
    void CaptureMeter(const SpatialFrame& frame, const SpatialRenderBuffer& output,
        float inputPeak, float lfePeak, float limiterGainDb) noexcept;
    void PublishScene(const SpatialFrame& frame, Route route) noexcept;

    SpatialRenderConfig config_{};
    SpatialRenderBuffer bus_;
    std::vector<float> bassLowState_;
    float limiterEnvelope_ = 0.0f;
    std::atomic<float> normalizationGainDb_{0.0f};
    mutable std::mutex gainMutex_;
    std::unordered_map<std::uint32_t, float> gainOverrides_;
    struct BinauralState;
    std::unique_ptr<BinauralState> binaural_;
    mutable std::mutex sceneMutex_;
    SpatialScene scene_{};
    mutable std::mutex meterMutex_;
    SpatialMeter meter_{};
};

} // namespace FFFPlayer::Spatial
