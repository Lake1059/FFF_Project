#pragma once
#include "3FP/Api/FFF.Player.Monitor.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

// Owned by PlayerSession, not by a particular window or WASAPI client. Only
// one rendering device is a producer; UI calls never dereference a renderer.
class MonitorSession final {
public:
    using U = std::uint32_t;
    static constexpr U Max = FFF3FP_MONITOR_CHANNELS;
    void Attach(U channels, U rate, U mask, bool encoded, bool supported, std::uint64_t endpoint) noexcept;
    void Detach() noexcept;
    void Pause(bool paused) noexcept;
    void SetProcessingActive(bool active) noexcept;
    void Discontinuity() noexcept;
    bool Apply(const FFF3FPMonitorCommand& command) noexcept;
    void Read(FFF3FPMonitorSnapshot& out) const noexcept;
    static constexpr U PeakHistoryCapacity = 256;
    static constexpr U SinceGap = 1, SinceBaseline = 2, SinceNoNew = 4;
    static constexpr float NoIntervalPeak = -120.f;
    // Each reader owns an opaque cursor/segment pair; zero requests a baseline.
    // A baseline delivers only the current segment's latest measured commit.
    // Otherwise peak is the linear maximum over unread successful commits.
    // Gap keeps the verified retained suffix; NoNew sets every peak to the
    // negative sentinel (other meter values retain their original units).
    // RMS is the latest measured block even while paused. Read is unaffected.
    // True includes an empty interval. False leaves cursor/segment untouched
    // after bounded publication retries and returns Gap|NoNew with no peak.
    bool ReadSince(std::uint64_t& cursor, U& segment, FFF3FPMonitorSnapshot& out, U& flags) const noexcept;
    void ReadBypass(FFF3FPMonitorBypassState& out) const noexcept;
    bool Subscribed() const noexcept { return subscribed_.load(); }
    bool DesiredBypassed() const noexcept { return bypass_.load() != 0; }
    U Generation() const noexcept { return generation_.load(); }
    U Target() const noexcept { return target_.load(); }
    U Segment() const noexcept { return segment_.load(); }
    bool Test(U speaker, U mode, float levelDb, float trimDb, float delayMs) noexcept;
    // Copies exactly one second of interleaved L/R on the control thread.
    bool PreviewHrtf(U generation, U rate, const float* stereo, U frames) noexcept;
    U PreviewStatus() const noexcept; // 0 idle/canceled, 1 active, 2 fully submitted
    void StopTest() noexcept { deadline_.store(0); preview_.store(0); }
    void Prepare(void* pcm, U frames, U bits, bool floating, float volume) noexcept;
    // The renderer fixes this value before processing a complete device packet.
    // A newer UI request cannot make audition disagree with its graph/clock.
    void Prepare(void* pcm, U frames, U bits, bool floating, float volume, bool packetBypassed) noexcept;
    void Commit(bool success) noexcept;
private:
    using Word = std::atomic<U>;
    static_assert(Word::is_always_lock_free && std::atomic<std::uint64_t>::is_always_lock_free &&
        std::atomic<float>::is_always_lock_free, "Monitor publication requires lock-free atomics");
    struct Settings { U mode{}, solo{}, mute{}, request{}, bypassed{}; float dimDb{}; };
    struct Meters { std::array<float, Max> peak{}, rms{}; U clips{}; };
    // Atomic payloads make overwriting a slot legal under the C++ memory model.
    // Zero stamp marks a writer in flight. Only Commit writes these slots.
    struct PeakCommit {
        std::atomic<std::uint64_t> stamp{}, first{};
        Word segment{}, sequence{}, clips{};
        std::array<std::atomic<float>, Max> peak{}, rms{}, hold{};
    };
    struct PeakReading {
        Meters meters{};
        std::array<float, Max> hold{};
        std::uint64_t first{};
        U segment{}, sequence{};
    };
    bool LoadPeakCommit(std::uint64_t serial, PeakReading& out) const noexcept;
    void PublishPeakCommit() noexcept;
    void PrepareBlock(void* pcm, U frames, U bits, bool floating, float volume,
        bool packetScoped, bool packetBypassed) noexcept;
    template<class T> void Process(T* pcm, U frames, float volume) noexcept;
    bool ProcessingActive() const noexcept { return processingActive_.load(std::memory_order_acquire) != 0; }
    bool CanTest() const noexcept;
    bool CanPreview() const noexcept;
    void ClearLocked() noexcept;
    mutable std::mutex control_;
    Word confirmed_{};
    Word generation_{1}, segment_{1}, route_{}, channels_{}, rate_{}, mask_{}, target_{};
    std::uint64_t endpoint_{};
    Word revision_{}, request_{}, mode_{}, solo_{}, mute_{}, cut_{}, subscribed_{}, paused_{1};
    Word processingActive_{}, bypass_{};
    // One device producer publishes an atomic request/bypass pair and segment.
    // ReadBypass may retry; Prepare/Commit never retry or take a shared lock.
    Word bypassAppliedRevision_{}, bypassAppliedSegment_{};
    std::atomic<std::uint64_t> bypassApplied_{};
    std::atomic<float> dim_{};
    Word sequence_{}, applied_{}, clips_{}, testChannel_{}, testMode_{}, testDelay_{};
    std::atomic<float> testGain_{};
    std::atomic<std::int64_t> deadline_{}, lastBlock_{};
    // Control owns the copy. A canceled packet may still be reading it, so
    // the writer checks the reader flag after reserving a fresh serial.
    static constexpr U Playing=1, Submitted=2, Copying=3;
    std::unique_ptr<float[]> previewPcm_;
    std::uint64_t previewSerial_{};
    mutable std::atomic<std::uint64_t> preview_{};
    std::atomic<std::int64_t> previewDeadline_{};
    Word previewReading_{}, audible_{};
    std::array<std::atomic<float>, Max> peak_{}, rms_{}, hold_{};
    std::array<PeakCommit, PeakHistoryCapacity> peakHistory_{};
    // One is the nonzero empty baseline; real commits start at two. These
    // serials never reset on segment changes and are opaque to callers.
    std::atomic<std::uint64_t> publishedPeak_{1};
    // Device thread only. No allocation, retries, or shared locks in Prepare/Commit.
    std::uint64_t producerPeakSerial_{1}, producerPeakFirst_{};
    U producerPeakSegment_{};
    std::array<float, Max> producerPeakHold_{};
    Settings current_{};
    std::uint64_t blockPreview_{};
    U previewOffset_{};
    bool blockAudible_{};
    Meters block_{};
    U random_{0x4ad1b53u}, elapsed_{}, blockSegment_{}, blockRequest_{}, blockBypassed_{};
    std::int64_t lastTest_{};
    float pink_[3]{}, gain_{1};
    bool pending_{}, blockMeasured_{};
};
