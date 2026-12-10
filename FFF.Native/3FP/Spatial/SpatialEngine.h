#pragma once

#include "3FP/Spatial/SpatialTypes.h"

#include <mutex>
#include <string>

namespace FFFPlayer::Spatial {

// The single 3FP spatial renderer. All inputs (native PCM, IAMF, ADM, licensed
// input modules) produce SpatialFrame; this class owns the only render graph.
class SpatialEngine {
public:
    SpatialEngine() = default;
    ~SpatialEngine() = default;
    SpatialEngine(const SpatialEngine&) = delete;
    SpatialEngine& operator=(const SpatialEngine&) = delete;

    bool Configure(const SpatialRenderConfig& config, std::string& error);
    bool Process(const SpatialFrame& frame, SpatialRenderBuffer& output, std::string& error);
    void Reset() noexcept;
    void Flush() noexcept;

    SpatialScene Snapshot() const;
    const SpatialRenderConfig& Config() const noexcept { return config_; }

private:
    bool RenderPreSpatialized(const SpatialFrame& frame, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    bool RenderElement(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    bool RenderBed(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    bool RenderObject(const SpatialElement& element, SpatialRenderBuffer& output,
        std::string& error) noexcept;
    void ApplyMasterGain(SpatialRenderBuffer& output) const noexcept;
    void PublishScene(const SpatialFrame& frame, Route route) noexcept;

    SpatialRenderConfig config_{};
    mutable std::mutex sceneMutex_;
    SpatialScene scene_{};
};

} // namespace FFFPlayer::Spatial
