#pragma once

#include "3FP/Spatial/SpatialTypes.h"
#include <atomic>

namespace FFFPlayer::Spatial {

// Optional 7.1.4 -> stereo node. Exactly one control worker and one serial
// render caller. Keep the instance alive until both callers have stopped.
class SofaRenderer final {
public:
    static constexpr std::uint32_t MaxFrames = 8192;
    SofaRenderer() noexcept = default;
    ~SofaRenderer();
    SofaRenderer(const SofaRenderer&) = delete;
    SofaRenderer& operator=(const SofaRenderer&) = delete;

    // Worker only. Prepare publishes only after strict negotiation and offline
    // per-speaker impulse checks; failure leaves any prior graph in place.
    // Disable before a discontinuity/seek; Prepare a fresh graph to restart.
    bool Prepare(const std::wstring& absoluteFile, std::uint32_t sampleRate, std::string& error);
    void Disable() noexcept;
    void CollectRetired() noexcept;
    bool Ready() const noexcept; // worker snapshot, not a promise about the next block

    // Spatial processing thread only, NOT the WASAPI callback: FFmpeg may allocate
    // internally. Output must already be 2 x bus.Frames(). On false output is
    // untouched: use the existing parametric renderer for this entire block.
    // A stream/format failure invalidates this graph until Prepare succeeds again.
    bool Process(const SpatialRenderBuffer& bus, LayoutId layout, std::uint32_t sampleRate,
        SpatialRenderBuffer& stereo) noexcept;
    const char* LastError() const noexcept { return lastError_.load(); } // last Process, static storage

private:
    struct State;
    void Publish(State* next) noexcept;
    std::atomic<State*> current_{nullptr};
    std::atomic<State*> inUse_{nullptr};
    State* retired_ = nullptr; // worker-owned
    std::atomic<const char*> lastError_{"SOFA not yet rendered"};
};

} // namespace FFFPlayer::Spatial
