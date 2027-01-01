#pragma once

#include "MonitorAnalysis.h"
#include "../Api/FFF.Player.MonitorAnalysis.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

// One device producer, one analysis worker. Control and readers may run on
// other threads. Stop the producer and control calls before destroying this
// object. No wakeups, locks, conversion or allocations in Prepare/Commit.
class MonitorAnalyzer final {
public:
    MonitorAnalyzer() = default;
    MonitorAnalyzer(const MonitorAnalyzer&) = delete;
    MonitorAnalyzer& operator=(const MonitorAnalyzer&) = delete;
    ~MonitorAnalyzer() { SetEnabled(false); }

    bool Enabled() const noexcept {
        return epoch_.load(std::memory_order_acquire) != 0;
    }

    void SetEnabled(bool enabled) {
        std::lock_guard control(control_);
        if (enabled == (epoch_.load() != 0)) return;
        if (!enabled) {
            epoch_.store(0);
            worker_.request_stop();
            worker_.join();
            std::lock_guard lock(publication_);
            snapshot_ = {};
            return;
        }
        // Retain slots until destruction: the device may still own a prepared
        // block when the page closes. Epoch tagging rejects late commits.
        if (!slots_) slots_ = std::make_unique<Block[]>(Capacity);
        auto state = std::make_unique<State>();
        // No consumer is running. Reclaim committed slots from the old page
        // before allowing the next subscription to prepare its first block.
        read_.store(write_.load(std::memory_order_acquire), std::memory_order_release);
        const auto id = ++nextEpoch_;
        worker_ = std::jthread([this, id, state = std::move(state)](std::stop_token stop) {
            Work(stop, id, *state);
        });
        epoch_.store(id);
    }

    void Prepare(const void* samples, unsigned frames, unsigned channels, unsigned rate,
                 unsigned bits, bool isFloat, unsigned generation) noexcept {
        prepared_ = nullptr;
        const auto id = epoch_.load(std::memory_order_acquire);
        pendingEpoch_ = id;
        if (!id) return;
        pendingGeneration_ = generation;
        pendingFrames_ = frames;
        pendingRate_ = rate;
        if (!samples || !frames || !channels || channels > MonitorAnalysis::MaxChannels ||
            rate < 8000 || rate > 768000 || frames > MaxSamples / channels ||
            !(bits == 32 || (!isFloat && bits == 16))) return;
        const auto w = write_.load(std::memory_order_relaxed);
        if (w - read_.load(std::memory_order_acquire) >= Capacity) return;
        auto& b = slots_[w % Capacity];
        b.epoch = id;
        b.generation = generation;
        b.frames = frames;
        b.channels = channels;
        b.rate = rate;
        b.bits = bits;
        b.isFloat = isFloat;
        std::memcpy(b.bytes.data(), samples, frames * channels * (bits / 8));
        prepared_ = &b;
    }

    void Commit(bool success) noexcept {
        const auto id = pendingEpoch_;
        pendingEpoch_ = 0;
        if (!success || !id || epoch_.load(std::memory_order_acquire) != id) return;
        if (producerEpoch_ != id || producerGeneration_ != pendingGeneration_) {
            producerEpoch_ = id;
            producerGeneration_ = pendingGeneration_;
            outputTime_ = 0;
            remainder_ = 0;
            dropped_.store(0);
            generation_.store(pendingGeneration_);
        }
        const auto start = outputTime_;
        if (pendingRate_ != lastRate_) remainder_ = 0;
        lastRate_ = pendingRate_;
        if (pendingRate_) {
            const auto ticks = pendingFrames_ * MonitorAnalysis::Second + remainder_;
            outputTime_ += ticks / pendingRate_;
            remainder_ = ticks % pendingRate_;
        }
        if (!prepared_) {
            dropped_.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        prepared_->start = start;
        prepared_->drops = dropped_.load(std::memory_order_relaxed);
        write_.fetch_add(1, std::memory_order_release);
    }

    bool Read(FFF3FPMonitorAnalysis& snapshot) noexcept {
        std::lock_guard lock(publication_);
        if (!epoch_.load() || !snapshot_.sequence || snapshot_.generation != generation_.load()) return false;
        snapshot = snapshot_;
        snapshot.droppedBlocks += dropped_.load();
        return true;
    }

private:
    static constexpr unsigned Capacity = 16, MaxSamples = 65536;
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
    struct Block {
        std::uint64_t epoch, drops;
        std::int64_t start;
        unsigned generation, frames, channels, rate, bits;
        bool isFloat;
        std::array<std::byte, MaxSamples * sizeof(float)> bytes;
    };
    struct State {
        MonitorAnalysis analysis;
        std::array<float, MaxSamples> pcm;
        std::uint64_t invalid{}, drops{};
        unsigned generation{};
        bool started{};
    };

    static void Decode(const Block& b, float* dst) noexcept {
        const unsigned count = b.frames * b.channels;
        if (b.isFloat) {
            std::memcpy(dst, b.bytes.data(), count * sizeof(float));
            return;
        }
        for (unsigned i = 0; i < count; ++i) {
            if (b.bits == 16) {
                std::int16_t v;
                std::memcpy(&v, b.bytes.data() + i * 2, 2);
                dst[i] = static_cast<float>(v) / 32768.0f;
            } else {
                std::int32_t v;
                std::memcpy(&v, b.bytes.data() + i * 4, 4);
                dst[i] = static_cast<float>(v) / 2147483648.0f;
            }
        }
    }

    void Work(std::stop_token stop, std::uint64_t id, State& s) noexcept {
        while (!stop.stop_requested()) {
            const auto r = read_.load(std::memory_order_relaxed);
            if (r == write_.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }
            const auto& b = slots_[r % Capacity];
            if (b.epoch == id && b.generation == generation_.load()) {
                if (!s.started || s.generation != b.generation) {
                    s.analysis.Reset();
                    s.started = true;
                    s.generation = b.generation;
                    s.invalid = 0;
                } else if (s.drops != b.drops) s.analysis.StartSegment();
                s.drops = b.drops;
                Decode(b, s.pcm.data());
                if (s.analysis.Process(s.pcm.data(), b.frames, b.channels, b.rate, b.start)) {
                    Publish(s);
                } else {
                    ++s.invalid;
                    s.analysis.StartSegment();
                    std::lock_guard lock(publication_);
                    snapshot_.droppedBlocks = s.invalid;
                }
            }
            read_.store(r + 1, std::memory_order_release);
        }
    }

    void Publish(const State& s) noexcept {
        const auto& a = s.analysis.Latest();
        FFF3FPMonitorAnalysis result{};
        result.size = sizeof(result);
        result.version = FFF3FP_MONITOR_ANALYSIS_API_VERSION;
        result.generation = s.generation;
        result.channels = a.channels;
        result.rate = a.rate;
        result.sequence = a.sequence;
        result.droppedBlocks = s.invalid;
        result.outputEnd100ns = a.end100ns;
        result.windowEnd100ns = a.windowEnd100ns;
        result.correlation = static_cast<float>(a.correlation);
        result.correlationValid = a.correlationValid ? 1u : 0u;
        result.binHz = static_cast<float>(a.binHz);
        for (unsigned c = 0; c < a.channels; ++c) {
            result.rms[c] = static_cast<float>(std::sqrt(a.meanSquare[c]));
            result.peakHold[c] = a.peakHold[c];
        }
        result.bins = a.windows ? MonitorAnalysis::Bins : 0;
        for (unsigned k = 0; k < result.bins; ++k) {
            result.amplitude[k] = static_cast<float>(a.amplitude[k]);
            result.amplitudeHold[k] = static_cast<float>(a.amplitudeHold[k]);
        }
        result.pointCount = a.pointCount;
        for (unsigned i = 0; i < a.pointCount; ++i) {
            result.phase[2*i] = a.points[i].left;
            result.phase[2*i+1] = a.points[i].right;
        }
        const auto total = s.analysis.HistorySize();
        result.historyCount = static_cast<unsigned>((std::min)(total, std::size_t{300}));
        for (unsigned i = 0; i < result.historyCount; ++i) {
            const auto index = total - result.historyCount + i;
            const auto& b = *s.analysis.HistoryAt(index);
            result.historyPeak[i] = b.peak;
            result.historyStart100ns[i] = b.start100ns;
            const bool gap = index && s.analysis.HistoryAt(index - 1)->segment != b.segment;
            result.historyFlags[i] = (b.over ? 1u : 0u) | (b.silenceCandidate ? 2u : 0u) | (gap ? 4u : 0u);
        }
        std::lock_guard lock(publication_);
        snapshot_ = result;
    }

    std::mutex control_, publication_;
    std::jthread worker_;
    std::unique_ptr<Block[]> slots_;
    FFF3FPMonitorAnalysis snapshot_{};
    std::atomic<std::uint64_t> epoch_{}, read_{}, write_{}, dropped_{};
    std::atomic<unsigned> generation_{};
    std::uint64_t nextEpoch_{};
    // Producer only (including a possible late Commit after unsubscribe).
    Block* prepared_{};
    std::uint64_t pendingEpoch_{}, producerEpoch_{};
    unsigned pendingGeneration_{}, producerGeneration_{}, pendingFrames_{}, pendingRate_{}, lastRate_{};
    std::int64_t outputTime_{}, remainder_{};
};
