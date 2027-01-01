#include "pch.h"
#include "3FP/Core/PlayerSession.h"

#include <algorithm>
#include <cmath>
#include <limits>

// This file owns the Programme side of monitoring. Only the session worker
// touches the bridge. API readers use the published media clock and the bounded
// history; they never sample the decoder's current loudness or the device clock.
std::int64_t PlayerSession::ReadProgrammeClock() const noexcept {
    try {
        std::int64_t position = 0;
        std::int64_t sampledQpc = 0;
        std::int64_t limit = 0;
        std::int64_t identityUntil = 0;
        double rate = 1.0;
        for (;;) {
            const auto first = playbackClockSequence_.load(std::memory_order_acquire);
            if (first & 1u) continue;
            position = playbackPosition100ns_.load(std::memory_order_relaxed);
            sampledQpc = playbackClockSampleQpc_.load(std::memory_order_relaxed);
            limit = playbackClockLimit100ns_.load(std::memory_order_relaxed);
            identityUntil = playbackClockIdentityUntil_.load(std::memory_order_relaxed);
            rate = playbackClockRate_.load(std::memory_order_relaxed);
            if (first == playbackClockSequence_.load(std::memory_order_acquire)) break;
        }
        if (position == FFF3FP_MONITOR_HISTORY_NO_PTS) return position;
        // Pause/seek clock resets are published before newly adopted PCM. Using
        // this same sample avoids the older video-published snapshot position.
        if (state_.load(std::memory_order_acquire) != FFF3FPState::Playing ||
            sampledQpc <= 0 || qpcFrequency_ <= 0 || limit <= position)
            return position;
        LARGE_INTEGER now{};
        if (!QueryPerformanceCounter(&now) || now.QuadPart <= sampledQpc) return position;
        if (!std::isfinite(rate) || rate <= 0.0) return FFF3FP_MONITOR_HISTORY_NO_PTS;
        // The session has already applied the committed device/common-delay
        // ledger before publishing this sample. Do not subtract it here again.
        const auto elapsed = (static_cast<long double>(now.QuadPart) - sampledQpc) *
            10000000.0L / qpcFrequency_;
        const auto identity = (std::min)(elapsed, (std::max)(0.0L,
            static_cast<long double>(identityUntil) - position));
        const auto advance = identity + (elapsed - identity) * rate;
        const auto remaining = static_cast<long double>(limit) - position;
        if (advance >= remaining) return limit;
        const auto result = static_cast<long double>(position) + advance;
        if (result >= static_cast<long double>(limit)) return limit;
        return static_cast<std::int64_t>(result);
    } catch (...) {
        return FFF3FP_MONITOR_HISTORY_NO_PTS;
    }
}

namespace {
// The caller holds programmeMutex_ and samples the media clock once. Only
// Programme fields are filled; device interval meters must remain untouched.
void FillProgrammeSnapshot(FFF3FPMonitorSnapshot& out, bool subscribed,
    const MonitorProgrammeHistory& history, std::uint64_t firstSegment,
    std::uint64_t currentSegment, std::int64_t clock) noexcept {
    out.programmeChannels = out.programmeRate = 0;
    out.momentary = out.shortTerm = out.integrated = out.maxTruePeak = -120.0f;
    out.rangeLu = 0.0f;
    if (!out.subscribed || !subscribed) return;
    const auto segment = history.ResolveSegment(firstSegment, currentSegment, clock);
    FFF3FPMonitorProgrammeSnapshot metadata{};
    FFFPlayer::Spatial::LoudnessSnapshot loudness{};
    history.Snapshot(segment, clock, metadata, &loudness);
    if (!(metadata.flags & FFF3FPProgrammeHasValue) ||
        (metadata.flags & (FFF3FPProgrammeGapAtPlayhead | FFF3FPProgrammeInvalidClock)))
        return;
    out.programmeChannels = metadata.value.channels;
    out.programmeRate = metadata.value.sampleRate;
    if (metadata.value.valid & FFF3FPHistoryTruePeakValid)
        out.maxTruePeak = loudness.maxTruePeakDbtp;
    if (metadata.value.valid & FFF3FPHistoryMomentaryValid) {
        out.momentary = loudness.momentaryLufs;
        out.integrated = loudness.integratedLufs;
        out.rangeLu = loudness.loudnessRangeLu;
    }
    if (metadata.value.valid & FFF3FPHistoryShortTermValid)
        out.shortTerm = loudness.shortTermLufs;
}
}

FFFResult PlayerSession::GetMonitorSnapshot(FFF3FPMonitorSnapshot* out) noexcept {
    if (!out || out->size < sizeof(*out) || out->version != FFF3FP_MONITOR_VERSION)
        return FFFResult::InvalidArgument;
    try {
        audioRuntimeState_.monitor.Read(*out);
        std::lock_guard lock(programmeMutex_);
        FillProgrammeSnapshot(*out, programmeSubscribed_, programmeHistory_,
            programmeGroupFirstSegment_, programmeSegment_, ReadProgrammeClock());
        return FFFResult::Success;
    } catch (...) {
        return FFFResult::NativeFailure;
    }
}

FFFResult PlayerSession::GetMonitorSnapshotSince(std::uint64_t* cursor,
    std::uint32_t* segment, FFF3FPMonitorSnapshot* out, std::uint32_t* flags) noexcept {
    if (!cursor || !segment || !out || !flags || out->size < sizeof(*out) ||
        out->version != FFF3FP_MONITOR_VERSION)
        return FFFResult::InvalidArgument;
    try {
        auto nextCursor = *cursor;
        auto nextSegment = *segment;
        std::uint32_t readFlags = 0;
        const bool read = audioRuntimeState_.monitor.ReadSince(
            nextCursor, nextSegment, *out, readFlags);
        if (!read) {
            // Bounded publication contention is an empty interval, not a
            // session failure. Preserve this reader's tokens for its next call.
            readFlags = MonitorSession::SinceGap | MonitorSession::SinceNoNew;
            std::fill_n(out->peak, FFF3FP_MONITOR_CHANNELS, MonitorSession::NoIntervalPeak);
        }
        {
            std::lock_guard lock(programmeMutex_);
            FillProgrammeSnapshot(*out, programmeSubscribed_, programmeHistory_,
                programmeGroupFirstSegment_, programmeSegment_, ReadProgrammeClock());
        }
        if (read) {
            *cursor = nextCursor;
            *segment = nextSegment;
        }
        *flags = readFlags;
        return FFFResult::Success;
    } catch (...) {
        return FFFResult::NativeFailure;
    }
}

FFFResult PlayerSession::GetMonitorProgrammeSnapshot(
    FFF3FPMonitorProgrammeSnapshot* out) noexcept {
    if (!out || out->size < sizeof(*out) || out->version != FFF3FP_MONITOR_HISTORY_API_VERSION)
        return FFFResult::InvalidArgument;
    try {
        std::lock_guard lock(programmeMutex_);
        const auto clock = ReadProgrammeClock();
        const auto segment = programmeHistory_.ResolveSegment(
            programmeGroupFirstSegment_, programmeSegment_, clock);
        programmeHistory_.Snapshot(segment, clock, *out);
        return FFFResult::Success;
    } catch (...) {
        return FFFResult::NativeFailure;
    }
}

FFFResult PlayerSession::ReadMonitorHistory(FFF3FPMonitorHistoryPage* page,
    FFF3FPMonitorHistoryEntry* entries) noexcept {
    if (!page) return FFFResult::InvalidArgument;
    try {
        std::lock_guard lock(programmeMutex_);
        return programmeHistory_.Read(*page, entries)
            ? FFFResult::Success : FFFResult::InvalidArgument;
    } catch (...) {
        return FFFResult::NativeFailure;
    }
}

void PlayerSession::SyncProgrammeSubscription() noexcept {
    try {
        const bool subscribed = audioRuntimeState_.monitor.Subscribed();
        const auto resetRevision = programmeResetRevision_.load(std::memory_order_acquire);
        bool changed = false;
        {
            std::lock_guard lock(programmeMutex_);
            changed = programmeSubscribed_ != subscribed;
        }
        if (changed || programmeResetWorkerRevision_ != resetRevision) {
            // Subscription and explicit Reset share one boundary when observed
            // together. Flush the old reference before resetting the meter;
            // retain its chart entries in a new continuity group.
            BeginProgrammeGroup();
        }
        if (changed) {
            std::lock_guard lock(programmeMutex_);
            programmeSubscribed_ = subscribed;
        }
        // A bridge may have been created after the last subscription edge.
        // The bridge setter is idempotent and does not reset an unchanged state.
        if (spatialAudioBridge_) {
            spatialAudioBridge_->SetProgrammeEnabled(subscribed);
            spatialAudioBridge_->SetElementLoudnessEnabled(subscribed);
        }
        // Keep the sampled revision so a concurrent Reset remains pending for
        // the next worker pass instead of being silently acknowledged here.
        programmeResetWorkerRevision_ = resetRevision;
    } catch (...) {}
}

void PlayerSession::BeginProgrammeGroup(const bool clearHistory) noexcept {
    try {
        FinalizeProgramme();
        if (spatialAudioBridge_) spatialAudioBridge_->ResetProgramme();
        const auto revision = spatialAudioBridge_ ? spatialAudioBridge_->ProgrammeRevision() : 0;
        const auto epoch = spatialAudioBridge_ ? spatialAudioBridge_->ProgrammeEpoch() : 0;
        std::lock_guard lock(programmeMutex_);
        const bool wrapped = programmeSegment_ == (std::numeric_limits<std::uint64_t>::max)();
        if (clearHistory || wrapped) {
            if (++programmeGeneration_ == 0) ++programmeGeneration_;
            programmeHistory_.Clear(programmeGeneration_);
        }
        programmeSegment_ = wrapped ? 1 : programmeSegment_ + 1;
        programmeGroupFirstSegment_ = programmeSegment_;
        programmeBridgeRevision_ = revision;
        programmeBridgeEpoch_ = epoch;
        programmeAcceptance_.Reset();
    } catch (...) {}
}

void PlayerSession::SplitProgrammeSegment() noexcept {
    try {
        std::lock_guard lock(programmeMutex_);
        if (programmeSegment_ == (std::numeric_limits<std::uint64_t>::max)()) {
            if (++programmeGeneration_ == 0) ++programmeGeneration_;
            programmeHistory_.Clear(programmeGeneration_);
            programmeSegment_ = programmeGroupFirstSegment_ = 1;
        } else {
            ++programmeSegment_;
        }
        programmeAcceptance_.Reset();
        // No meter reset/flush here: an adopted identity change has already
        // measured the new block and supplied the old identity's pending tail.
    } catch (...) {}
}

void PlayerSession::AppendProgrammeReference(const std::int64_t pts100ns,
    const std::uint32_t frames, const std::uint32_t rate, const std::uint32_t channels,
    const FFFPlayer::Spatial::LoudnessSnapshot& value) noexcept {
    try {
        if (!spatialAudioBridge_) return;
        {
            std::lock_guard lock(programmeMutex_);
            if (!programmeSubscribed_) return;
        }
        const auto revision = spatialAudioBridge_->ProgrammeRevision();
        const auto epoch = spatialAudioBridge_->ProgrammeEpoch();
        FFFPlayer::Spatial::LoudnessSnapshot previousTail;
        std::uint64_t tailRevision = 0;
        if (spatialAudioBridge_->TakeProgrammeTail(previousTail, tailRevision)) {
            std::lock_guard lock(programmeMutex_);
            if (programmeAcceptance_.Accepts(tailRevision, programmeSegment_))
                programmeHistory_.UpdateTailPeak(programmeSegment_, previousTail);
        }
        bool changed = false;
        bool newGroup = false;
        {
            std::lock_guard lock(programmeMutex_);
            changed = programmeBridgeRevision_ != revision;
            newGroup = programmeBridgeEpoch_ != epoch;
        }
        if (changed || newGroup) SplitProgrammeSegment();
        std::lock_guard lock(programmeMutex_);
        if (newGroup) {
            // The first timed reference after untimed PCM may resume at any
            // PTS. Adopt it as a new logical group without resetting the meter:
            // this block has already been measured and must remain intact.
            programmeGroupFirstSegment_ = programmeSegment_;
        }
        programmeBridgeRevision_ = revision;
        programmeBridgeEpoch_ = epoch;
        // Callback metadata is the adopted source block before tempo. A whole
        // IAMF batch must call this once for each committed reference snapshot.
        // Rejected (including unknown-PTS) references revoke both tail and EOS
        // ownership, even if history still retains an older timed source.
        programmeAcceptance_.Observe(programmeHistory_.Append(
            pts100ns, frames, rate, channels, programmeSegment_, value), revision, programmeSegment_);
    } catch (...) {}
}

void PlayerSession::FinalizeProgramme(const bool terminal) noexcept {
    try {
        if (!spatialAudioBridge_) return;
        // A pending old identity's tail carries its actual source revision.
        // Only the latest accepted reference may own it; an untimed/rejected
        // reference must never revise the older timed source still in history.
        FFFPlayer::Spatial::LoudnessSnapshot previousTail;
        std::uint64_t tailRevision = 0;
        if (spatialAudioBridge_->TakeProgrammeTail(previousTail, tailRevision)) {
            std::lock_guard lock(programmeMutex_);
            if (programmeAcceptance_.Accepts(tailRevision, programmeSegment_))
                programmeHistory_.UpdateTailPeak(programmeSegment_, previousTail);
        }
        spatialAudioBridge_->FlushTruePeak();
        const auto revision = spatialAudioBridge_->ProgrammeRevision();
        const auto tail = spatialAudioBridge_->ProgrammeMeters();
        std::lock_guard lock(programmeMutex_);
        if (!programmeAcceptance_.Accepts(revision, programmeSegment_)) return;
        programmeHistory_.UpdateTailPeak(programmeSegment_, tail);
        if (terminal) {
            // Call only at genuine source EOS after all decoder output has been
            // adopted AND accepted by history under this meter revision. Sealing
            // adds no coverage and never advances the accepted source cutoff.
            programmeHistory_.MarkTerminal(programmeSegment_);
        }
    } catch (...) {}
}
