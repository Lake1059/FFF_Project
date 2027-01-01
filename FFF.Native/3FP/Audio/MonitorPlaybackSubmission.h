#pragma once

#include "3FP/Audio/MonitorPlaybackClock.h"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

// One WASAPI packet's frame-domain graph boundaries. Prepare runs before Start;
// recording and committing never allocate. A failed ReleaseBuffer publishes no
// latency boundary and cannot advance the programme end with its discarded PCM.
class MonitorPlaybackSubmission final {
public:
    bool Prepare(const std::size_t maximumFrames) noexcept {
        if (maximumFrames == (std::numeric_limits<std::size_t>::max)()) return false;
        try {
            std::vector<MonitorPlaybackClock::Boundary> prepared(maximumFrames + 1);
            boundaries_.swap(prepared);
            maximumFrames_ = maximumFrames;
            Reset();
            return true;
        } catch (...) { return false; }
    }
    void Reset() noexcept {
        count_ = frames_ = programmeFrames_ = 0;
        lastProgrammeCommon_ = 0;
        hasProgramme_ = false;
    }
    // Logical gaps are programme frames with zero latency. Zero-input DSP tail
    // frames use programme=false, preserving the last real programme boundary.
    bool Append(const std::size_t frames, const std::uint32_t commonFrames,
        const bool programme) noexcept {
        if (frames == 0) return true;
        if (frames > maximumFrames_ - frames_) return false;
        if (count_ == 0 || boundaries_[count_ - 1].commonFrames != commonFrames) {
            if (count_ == boundaries_.size()) return false;
            boundaries_[count_++] = {frames_, commonFrames};
        }
        frames_ += frames;
        if (programme) {
            programmeFrames_ = frames_;
            lastProgrammeCommon_ = commonFrames;
            hasProgramme_ = true;
        }
        return true;
    }
    std::size_t Frames() const noexcept { return frames_; }
    std::size_t Size() const noexcept { return count_; }
    bool Commit(const bool releaseSucceeded, MonitorPlaybackClock& clock,
        const std::uint64_t firstFrame, std::uint64_t& programmeEnd,
        std::uint32_t& lastProgrammeCommon) const noexcept {
        if (!releaseSucceeded) return true;
        if (frames_ > (std::numeric_limits<std::uint64_t>::max)() - firstFrame ||
            count_ > clock.RemainingCapacity()) return false;
        for (std::size_t index = 0; index < count_; ++index) {
            const auto& boundary = boundaries_[index];
            if (!clock.Add(firstFrame + boundary.firstFrame, boundary.commonFrames)) return false;
        }
        if (hasProgramme_) {
            programmeEnd = firstFrame + programmeFrames_;
            lastProgrammeCommon = lastProgrammeCommon_;
        }
        return true;
    }

private:
    std::vector<MonitorPlaybackClock::Boundary> boundaries_;
    std::size_t maximumFrames_{}, count_{}, frames_{}, programmeFrames_{};
    std::uint32_t lastProgrammeCommon_{};
    bool hasProgramme_{};
};
