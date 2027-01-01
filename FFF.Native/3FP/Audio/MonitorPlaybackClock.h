#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

// Frame-domain latency boundaries, protected by the renderer clock mutex. The
// endpoint buffer bounds pending boundaries (at most one per submitted frame).
// Prepare allocates before playback; all producer/reader operations are bounded
// and allocation-free. The covering floor survives retirement until its successor
// is confirmed played, so interpolation always has an authoritative latency.
class MonitorPlaybackClock final {
public:
    struct Boundary final {
        std::uint64_t firstFrame{};
        std::uint32_t commonFrames{};
    };
    struct Sample final {
        std::uint64_t frame{};
        std::uint32_t commonFrames{};
        std::uint64_t linearLimitFrame{};
    };

    bool Prepare(const std::size_t maximumPendingFrames) noexcept {
        if (maximumPendingFrames > std::numeric_limits<std::size_t>::max() - 3) return false;
        try {
            std::vector<Boundary> prepared(maximumPendingFrames + 3);
            entries_.swap(prepared);
            Reset();
            return true;
        } catch (...) { return false; }
    }
    void Reset() noexcept { first_ = count_ = 0; }
    std::size_t RemainingCapacity() const noexcept { return entries_.size() - count_; }
    std::size_t Size() const noexcept { return count_; }

    bool Add(const std::uint64_t firstFrame, const std::uint32_t commonFrames) noexcept {
        if (count_ != 0) {
            auto& last = At(count_ - 1);
            if (firstFrame < last.firstFrame) return false;
            if (firstFrame == last.firstFrame) {
                last.commonFrames = commonFrames;
                if (count_ > 1 && At(count_ - 2).commonFrames == commonFrames) --count_;
                return true;
            }
            if (last.commonFrames == commonFrames) return true;
        }
        if (count_ == entries_.size()) return false;
        entries_[(first_ + count_) % entries_.size()] = {firstFrame, commonFrames};
        ++count_;
        return true;
    }
    void ConfirmPlayed(const std::uint64_t playedFrame) noexcept {
        while (count_ > 1 && At(1).firstFrame <= playedFrame) {
            first_ = (first_ + 1) % entries_.size();
            --count_;
        }
    }
    Sample Read(std::uint64_t frame, const std::uint64_t submittedLimit,
        const bool capProgramme = false, const std::uint64_t programmeEndFrame = 0,
        const std::uint32_t lastRealCommonFrames = 0) const noexcept {
        auto limit = submittedLimit;
        std::uint64_t programmeCap = submittedLimit;
        if (capProgramme) {
            programmeCap = programmeEndFrame > std::numeric_limits<std::uint64_t>::max() - lastRealCommonFrames
                ? std::numeric_limits<std::uint64_t>::max() : programmeEndFrame + lastRealCommonFrames;
            limit = (std::min)(limit, programmeCap);
        }
        frame = (std::min)(frame, limit);
        if (capProgramme && frame >= programmeCap)
            return {frame, lastRealCommonFrames, frame};
        std::uint32_t common = 0;
        // upper_bound in frames: a 48 kHz boundary at frame 1 must not be rounded
        // through 208 ticks and back to frame 0 before choosing its graph.
        std::size_t lower = 0, upper = count_;
        while (lower < upper) {
            const auto middle = lower + (upper - lower) / 2;
            if (At(middle).firstFrame <= frame) lower = middle + 1;
            else upper = middle;
        }
        if (lower != 0) common = At(lower - 1).commonFrames;
        if (lower < count_) limit = (std::min)(limit, At(lower).firstFrame);
        if (frame < common) limit = frame; // compensated startup/seek plateau
        return {frame, common, limit};
    }

private:
    Boundary& At(const std::size_t index) noexcept { return entries_[(first_ + index) % entries_.size()]; }
    const Boundary& At(const std::size_t index) const noexcept { return entries_[(first_ + index) % entries_.size()]; }
    std::vector<Boundary> entries_;
    std::size_t first_{}, count_{};
};
