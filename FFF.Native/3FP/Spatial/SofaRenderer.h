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
    bool Ready() const noexcept; // atomic snapshot; a concurrent publish may change the next block

    // Spatial processing thread only. The FIR matrix and its scratch storage are
    // preallocated. Output must already be 2 x bus.Frames(). On false output is
    // untouched: use the existing parametric renderer for this entire block.
    // A stream/format failure invalidates this graph until Prepare succeeds again.
    bool Process(const SpatialRenderBuffer& bus, LayoutId layout, std::uint32_t sampleRate,
        SpatialRenderBuffer& stereo) noexcept;
    const char* LastError() const noexcept { return lastError_.load(); } // last Process, static storage

private:
    struct State;
    void Publish(State* next) noexcept;
    std::atomic<State*> current_{nullptr};
    // Identity only: Ready never dereferences this pointer. Publishing the next
    // identity before swapping current prevents an old render failure from
    // clearing the readiness of a newly prepared graph.
    std::atomic<State*> ready_{nullptr};
    // Even values are stable publication snapshots; odd means that the worker
    // is swapping current_ and scanning the single reader's hazard pointer.
    std::atomic<std::uint64_t> publicationEpoch_{0};
    std::atomic<State*> inUse_{nullptr};
    State* retired_ = nullptr; // worker-owned
    std::atomic<const char*> lastError_{"SOFA not yet rendered"};
};

} // namespace FFFPlayer::Spatial
