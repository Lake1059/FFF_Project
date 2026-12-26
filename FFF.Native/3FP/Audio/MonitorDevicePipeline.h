#pragma once

#include "3FP/Audio/MonitorOutputStage.h"
#include "3FP/Audio/MonitorPlaybackSubmission.h"
#include "3FP/Audio/MonitorProcessor.h"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

// Install/Apply/Capture/Collect belong to the session worker; Process and all
// history/tail changes belong to the device. Neither side shares a mutex with
// graph construction or destruction. GraphRefs cross threads only in queue or
// packet slots. A worker pin survives every queued/device reference, so device
// drops never destroy a graph. Published flags/tail counts are atomic; readers
// must not inspect another thread's prepared_ or active_ shared_ptr.
class MonitorDevicePipeline final {
public:
    static constexpr bool ShouldGateMonitorAudition(const bool installPending,
        const bool preparedEnabled, const bool activeEnabled, const std::size_t queuedChunks,
        const bool packetHasEnabledGraph) noexcept {
        return installPending || preparedEnabled || activeEnabled || queuedChunks != 0 || packetHasEnabledGraph;
    }

    struct Graph final {
        explicit Graph(std::shared_ptr<MonitorProcessor> value) noexcept
            : processor(std::move(value)) {
            FFF3FPMonitorProcessingConfig config{};
            processor->GetConfig(config);
            enabled = config.enabled != 0;
        }
        const std::shared_ptr<MonitorProcessor> processor;
        bool enabled{}; // Immutable after preparation.
        // Only the device producer touches the following history markers.
        std::uint32_t segment{};
        std::uint64_t gainEpoch{};
    };
    using GraphRef = std::shared_ptr<Graph>;

    // Prepared at endpoint open. At most one range per endpoint frame is
    // possible, including logical gaps. The queue lock only copies PCM and
    // captures these immutable descriptors; all DSP runs after it is released.
    class Packet final {
    public:
        struct Range final {
            GraphRef graph;
            MonitorOutputStage::Metadata stage{};
            std::size_t offset{}, frames{}, absoluteFrameOffset{};
            std::uint32_t segment{};
            bool gap{};
        };
        bool Prepare(const std::size_t maximumFrames) noexcept {
            try { ranges_.resize(maximumFrames); count_ = 0; return true; }
            catch (...) { return false; }
        }
        void Reset() noexcept {
            for (std::size_t index = 0; index < count_; ++index) ranges_[index].graph.reset();
            count_ = 0;
        }
        bool Append(const GraphRef& graph, const std::uint32_t segment,
            const MonitorOutputStage::Metadata& stage, const std::size_t offset,
            const std::size_t frames, const std::size_t absoluteFrameOffset,
            const bool gap = false) noexcept {
            if (frames == 0) return true;
            if (count_ == ranges_.size()) return false;
            ranges_[count_++] = {graph, stage, offset, frames, absoluteFrameOffset, segment, gap};
            return true;
        }
        std::size_t Size() const noexcept { return count_; }
        // True only when a captured range carries an enabled processing graph.
        // Ordinary PCM ranges capture an empty graph and must not count as
        // device processing (e.g. MonitorSession clears HRTF audition when
        // processing becomes active).
        bool HasEnabledGraph() const noexcept {
            for (std::size_t index = 0; index < count_; ++index) {
                if (ranges_[index].graph && ranges_[index].graph->enabled) return true;
            }
            return false;
        }
        const Range& operator[](const std::size_t index) const noexcept { return ranges_[index]; }
    private:
        std::vector<Range> ranges_;
        std::size_t count_{};
    };

    bool Install(std::shared_ptr<MonitorProcessor> processor, const std::uint32_t rate,
        const std::uint32_t channels, const std::uint32_t channelMask) noexcept {
        if (processor && !processor->HasFormat(rate, channels, channelMask)) return false;
        try {
            GraphRef next;
            if (processor) {
                for (const auto& pin : pins_) {
                    if (pin->processor == processor) { next = pin; break; }
                }
                if (!next) {
                    next = std::make_shared<Graph>(std::move(processor));
                    pins_.push_back(next);
                }
            }
            prepared_ = std::move(next);
            preparedEnabled_.store(prepared_ && prepared_->enabled, std::memory_order_release);
            Collect();
            return true;
        } catch (...) { return false; }
    }
    bool Apply(const FFF3FPMonitorProcessingCommand& command) noexcept {
        return prepared_ && prepared_->processor->Apply(command);
    }
    GraphRef Capture() const noexcept { return prepared_; }
    bool PreparedEnabled() const noexcept { return preparedEnabled_.load(std::memory_order_acquire); }
    bool ActiveEnabled() const noexcept { return activeEnabled_.load(std::memory_order_acquire); }
    std::uint64_t ActiveId() const noexcept {
        return active_ ? static_cast<std::uint64_t>(
            reinterpret_cast<std::uintptr_t>(active_->processor.get())) : 0;
    }
    std::uint32_t ActiveLatencyFrames() const noexcept {
        return ActiveEnabled() ? active_->processor->LatencyFrames() : 0;
    }
    std::uint64_t ActiveGainEpoch() const noexcept { return active_ ? active_->gainEpoch : 0; }
    bool ReadActiveSnapshot(FFF3FPMonitorProcessingSnapshot& snapshot) const noexcept {
        if (!active_) return false;
        active_->processor->Read(snapshot);
        return true;
    }
    std::size_t RetainedGraphs() const noexcept { return pins_.size(); }
    // With no weak/raw borrowers, use_count==1 means only this worker pin is
    // left. Session-level processor pins do not affect the Graph control block.
    void Collect() noexcept {
        pins_.erase(std::remove_if(pins_.begin(), pins_.end(), [&](const GraphRef& graph) {
            return graph != prepared_ && graph.use_count() == 1;
        }), pins_.end());
    }
    // Worker after joining the device. All last-owner destruction stays here.
    void Stop() noexcept {
        active_.reset();
        prepared_.reset();
        preparedEnabled_.store(false, std::memory_order_release);
        activeEnabled_.store(false, std::memory_order_release);
        activeTailFrames_.store(0, std::memory_order_release);
        pins_.clear();
        CancelTail();
        bypassed_ = false;
    }
    // Device packet boundary only. Keep prepared/queued graph references, while
    // discarding pre-bypass history so restoration starts from fresh evidence.
    void SetBypassed(const bool bypassed) noexcept {
        if (bypassed_ == bypassed) return;
        ResetDevice();
        bypassed_ = bypassed;
    }
    bool Bypassed() const noexcept { return bypassed_; }
    // Device only: the first consumed PCM cancels a previously requested EOS tail.
    void CancelTail() noexcept {
        tailStarted_.store(false, std::memory_order_release);
        tailRemaining_.store(0, std::memory_order_release);
        tailOffset_ = 0;
    }
    bool TailStarted() const noexcept { return tailStarted_.load(std::memory_order_acquire); }
    std::uint32_t TailRemaining() const noexcept { return tailRemaining_.load(std::memory_order_acquire); }
    std::uint32_t ActiveTailFrames() const noexcept {
        return activeTailFrames_.load(std::memory_order_acquire);
    }
    static std::uint32_t TailFrames(const GraphRef& graph) noexcept {
        return graph && graph->enabled ? graph->processor->TailFrames() : 0;
    }
    void ResetDevice() noexcept {
        if (active_) {
            active_->processor->Reset();
            active_->segment = 0;
            active_->gainEpoch = 0;
        }
        active_.reset();
        activeEnabled_.store(false, std::memory_order_release);
        activeTailFrames_.store(0, std::memory_order_release);
        tailStage_ = {};
        CancelTail();
    }
    // Logical silence is a discontinuity, not PCM fed through the graph. It
    // must neither consume the startup ramp nor resurrect a pre-gap FIR tail.
    void Gap() noexcept { if (active_) ResetDevice(); }

    void Process(const GraphRef& graph, const std::uint32_t segment,
        const MonitorOutputStage::Metadata& stage, void* pcm, const std::size_t frames,
        const std::size_t channels, const std::uint16_t bits, const bool floating,
        const std::size_t absoluteFrameOffset) noexcept {
        if (frames == 0) return;
        if (bypassed_) {
            // Chunk ownership/configuration survives; this PCM contributes no
            // graph history, command receipt, common latency or DSP tail.
            MonitorOutputStage::Apply(pcm, frames, channels, bits, floating, stage, absoluteFrameOffset);
            return;
        }
        const bool changed = graph != active_;
        if (graph) {
            if (graph->segment != segment || changed) {
                graph->processor->Reset(segment);
                graph->segment = segment;
                graph->gainEpoch = stage.gainEpoch;
            } else if (graph->gainEpoch != stage.gainEpoch) {
                if (graph->enabled) graph->processor->NotifyExternalGainChange();
                graph->gainEpoch = stage.gainEpoch;
            }
        }
        CancelTail();
        active_ = graph;
        activeEnabled_.store(active_ && active_->enabled, std::memory_order_release);
        activeTailFrames_.store(active_ && active_->enabled ? active_->processor->TailFrames() : 0,
            std::memory_order_release);
        // Disabled Process is byte transparent and still acknowledges queued
        // commands/configuration in the snapshot when its first PCM is consumed.
        if (active_) ProcessSamples(*active_->processor, pcm, frames, bits, floating, stage.dynamicGain);
        MonitorOutputStage::Apply(pcm, frames, channels, bits, floating, stage, absoluteFrameOffset);
        tailStage_ = stage;
        // If EOS occurs inside the startup ramp, its zero-input tail continues
        // that same ramp. No logical gap can consume any of these fade frames.
        const auto consumed = absoluteFrameOffset + frames;
        if (stage.fadeFrames > 0 && consumed <= stage.fadeFrames &&
            stage.fadeStart + consumed < stage.fadeTotal) {
            tailStage_.fadeStart += static_cast<std::uint32_t>(consumed);
            tailStage_.fadeFrames = stage.fadeTotal - tailStage_.fadeStart;
        } else { tailStage_.fadeStart = tailStage_.fadeFrames = 0; }
    }
    // All descriptors were captured under queue ownership. Their worker pins
    // keep graphs alive while this complete DSP pass runs without that lock.
    bool ProcessPacket(const Packet& packet, MonitorPlaybackSubmission& submission,
        void* pcm, const std::size_t channels, const std::uint16_t bits,
        const bool floating) noexcept {
        bool valid = true;
        const auto blockAlign = channels * (bits / 8);
        for (std::size_t index = 0; index < packet.Size(); ++index) {
            const auto& range = packet[index];
            if (range.gap) {
                Gap();
                valid = submission.Append(range.frames, 0, true) && valid;
            } else {
                Process(range.graph, range.segment, range.stage,
                    static_cast<std::uint8_t*>(pcm) + range.offset * blockAlign,
                    range.frames, channels, bits, floating, range.absoluteFrameOffset);
                valid = submission.Append(range.frames, ActiveLatencyFrames(), true) && valid;
            }
        }
        return valid;
    }
    void BeginTail() noexcept {
        if (tailStarted_) return;
        tailStarted_ = true;
        tailRemaining_ = ActiveTailFrames();
        tailOffset_ = 0;
    }
    std::size_t ProcessTail(void* pcm, const std::size_t wantedFrames,
        const std::size_t channels, const std::uint16_t bits, const bool floating) noexcept {
        BeginTail();
        const auto frames = (std::min)(wantedFrames, static_cast<std::size_t>(TailRemaining()));
        if (frames == 0) return 0;
        std::memset(pcm, 0, frames * channels * (bits / 8));
        ProcessSamples(*active_->processor, pcm, frames, bits, floating, tailStage_.dynamicGain);
        MonitorOutputStage::Apply(pcm, frames, channels, bits, floating, tailStage_, tailOffset_);
        tailRemaining_ -= static_cast<std::uint32_t>(frames);
        tailOffset_ += static_cast<std::uint32_t>(frames);
        return frames;
    }

private:
    static void ProcessSamples(MonitorProcessor& processor, void* pcm,
        const std::size_t frames, const std::uint16_t bits, const bool floating,
        const bool dynamicGain) noexcept {
        if (floating) processor.Process(static_cast<float*>(pcm), frames, dynamicGain);
        else if (bits == 16) processor.Process(static_cast<std::int16_t*>(pcm), frames, dynamicGain);
        else processor.Process(static_cast<std::int32_t*>(pcm), frames, dynamicGain);
    }
    std::vector<GraphRef> pins_; // Worker only, never observed by the device.
    GraphRef prepared_; // Worker only; queue/packet copies transfer ownership.
    GraphRef active_; // Device only; worker pins prevent device destruction.
    std::atomic<bool> preparedEnabled_{false}, activeEnabled_{false};
    std::atomic<std::uint32_t> activeTailFrames_{0}, tailRemaining_{0};
    std::atomic<bool> tailStarted_{false};
    MonitorOutputStage::Metadata tailStage_{};
    std::uint32_t tailOffset_{};
    bool bypassed_{};
};
