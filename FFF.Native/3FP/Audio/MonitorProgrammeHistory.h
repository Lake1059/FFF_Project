#pragma once
#include "../Api/FFF.Player.MonitorHistory.h"
#include "../Spatial/LoudnessMeter.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>

// One analysis-worker producer; API readers may run concurrently. Construct and
// destroy off audio/device callbacks, stop all calls before destruction. Exactly
// two fixed allocations at construction; Append never allocates/sorts/scans history.
// Chart history keeps 9000 aggregated 100 ms buckets. Playback snapshots use a
// separate 65536-source ring so a future revision within the same bucket cannot
// overwrite the already-played source cutoff. At 20 ms per source this covers
// 21.8 minutes; at 1 ms it covers 65.5 s, well above normal decode look-ahead.
// Extreme predecode/tiny blocks can exhaust it and set SourceTruncated explicitly.
// Append is O(min(overlapped buckets, Capacity)), usually O(1); snapshots are
// O(log SourceCapacity), paging O(log Capacity + PageLimit). Never call these
// mutex-protected analysis-worker methods from a device callback.
class MonitorProgrammeHistory final {
public:
    using Entry = FFF3FPMonitorHistoryEntry;
    static constexpr std::uint32_t Capacity = FFF3FP_MONITOR_HISTORY_CAPACITY;
    static constexpr std::uint32_t SourceCapacity = 65536;
    static constexpr std::int64_t Bucket = FFF3FP_MONITOR_HISTORY_BUCKET_100NS;
    static constexpr std::int64_t Second = 10000000;

    explicit MonitorProgrammeHistory(std::uint32_t generation = 0)
        : entries_(std::make_unique<Entry[]>(Capacity)),
          sources_(std::make_unique<SourceSlot[]>(SourceCapacity)), generation_(generation) {}
    MonitorProgrammeHistory(const MonitorProgrammeHistory&) = delete;
    MonitorProgrammeHistory& operator=(const MonitorProgrammeHistory&) = delete;

    // New media/session only. Seek/loop/track/reference changes use a NEW strictly
    // increasing nonzero segment ID instead, so the old history remains readable.
    void Clear(std::uint32_t generation = 0) noexcept {
        std::lock_guard lock(mutex_);
        first_ = count_ = sourceFirst_ = sourceCount_ = 0;
        nextSequence_ = 1;
        generation_ = generation;
        lastSegment_ = terminalSegment_ = droppedBlocks_ = invalidBlocks_ = evictedEntries_ = gapCount_ = sourceEvictions_ = 0;
        lastRate_ = lastChannels_ = pendingFlags_ = 0;
        lastEnd_ = lastSegmentFirstPts_ = continuous100ns_ = 0;
    }

    // Call ONLY for adopted Programme PCM, after measuring the entire source
    // block. PTS/frames/rate describe that block before tempo. droppedBlocks is a
    // monotonic cumulative source-queue counter within this store generation.
    // Missing intermediate snapshots (e.g. an IAMF batch with only its last
    // measurement available): append ONLY that final block and pass GapBefore |
    // Partial. Never backfill its M/S into earlier blocks. sourceFlags accepts
    // GapBefore/Partial/Invalid/Coarse/Dropped; all other bits are ignored.
    // Every Append attempt revokes a prior EOS seal, including rejected input.
    bool Append(std::int64_t pts100ns, std::uint32_t frames, std::uint32_t rate,
        std::uint32_t channels, std::uint64_t segment,
        const FFFPlayer::Spatial::LoudnessSnapshot& snapshot,
        std::uint64_t droppedBlocks = 0, std::uint32_t sourceFlags = 0) noexcept {
        std::lock_guard lock(mutex_);
        terminalSegment_ = 0;
        constexpr auto maxTime = (std::numeric_limits<std::int64_t>::max)();
        constexpr auto minTime = (std::numeric_limits<std::int64_t>::min)();
        if (!frames || rate < 8000 || rate > 768000 || !channels || channels > 64 || !segment ||
            pts100ns < minTime + 2 * Bucket || pts100ns > maxTime - 2 * Bucket ||
            (lastSegment_ && segment < lastSegment_)) return Reject();
        // Ceiling keeps a snapshot unavailable until ALL of its source block
        // has elapsed, also at sample rates not integral in 100 ns units.
        const auto duration = (static_cast<std::int64_t>(frames) * Second + rate - 1) / rate;
        if (pts100ns > maxTime - Bucket - duration) return Reject();
        const auto end = pts100ns + duration;
        const bool newSegment = segment != lastSegment_;
        const bool formatChanged = !newSegment && (lastRate_ != rate || lastChannels_ != channels);
        const auto tolerance = (Second + rate - 1) / rate; // one source sample
        if (!newSegment && pts100ns + tolerance < lastEnd_) return Reject();
        const bool ptsGap = !newSegment && pts100ns > lastEnd_ + tolerance;
        const bool drops = droppedBlocks > droppedBlocks_;
        // Regressing the drop counter would silently hide lost coverage.
        if (droppedBlocks < droppedBlocks_) return Reject();
        droppedBlocks_ = droppedBlocks;
        const auto acceptedFlags = FFF3FPHistoryGapBefore | FFF3FPHistoryPartial |
            FFF3FPHistoryInvalid | FFF3FPHistoryCoarse | FFF3FPHistoryDropped;
        auto flags = (sourceFlags & acceptedFlags) | pendingFlags_;
        pendingFlags_ = 0;
        if (drops) flags |= FFF3FPHistoryDropped | FFF3FPHistoryGapBefore;
        if (ptsGap || formatChanged) flags |= FFF3FPHistoryGapBefore;
        if (formatChanged) flags |= FFF3FPHistoryFormatChanged;
        if (flags & FFF3FPHistoryGapBefore) ++gapCount_;
        const bool bad = (sourceFlags & FFF3FPHistoryInvalid) || snapshot.channelCount != channels ||
            !std::isfinite(snapshot.momentaryLufs) || !std::isfinite(snapshot.shortTermLufs) ||
            !std::isfinite(snapshot.truePeakDbtp);
        if (bad) {
            ++invalidBlocks_;
            flags |= FFF3FPHistoryInvalid;
        }
        if (newSegment || formatChanged || bad || (flags & FFF3FPHistoryGapBefore)) continuous100ns_ = 0;
        const auto observedStart = !newSegment && !ptsGap && !formatChanged
            ? (std::max)(pts100ns, lastEnd_) : pts100ns;
        if (!bad) continuous100ns_ = (std::min)(3 * Second,
            continuous100ns_ + (std::max)(std::int64_t{0}, end - observedStart));
        std::uint32_t valid = 0;
        if (!bad) {
            valid |= FFF3FPHistoryTruePeakValid;
            if (snapshot.valid && continuous100ns_ >= 4 * Bucket) valid |= FFF3FPHistoryMomentaryValid;
            if (snapshot.valid && continuous100ns_ >= 3 * Second) valid |= FFF3FPHistoryShortTermValid;
        }

        auto bucketStart = FloorBucket(pts100ns);
        const auto lastBucket = FloorBucket(end - 1);
        const bool coarse = bucketStart != lastBucket || (flags & FFF3FPHistoryCoarse);
        if (coarse) flags |= FFF3FPHistoryCoarse;
        const auto buckets = static_cast<std::uint64_t>((lastBucket - bucketStart) / Bucket) + 1;
        // Pathological multi-hour source blocks must still do bounded work.
        if (buckets > Capacity) {
            evictedEntries_ += count_ + buckets - Capacity;
            first_ = count_ = 0;
            bucketStart = lastBucket - static_cast<std::int64_t>(Capacity - 1) * Bucket;
            flags |= FFF3FPHistoryEntryTruncated;
        }
        for (; bucketStart <= lastBucket; bucketStart += Bucket) {
            const auto begin = (std::max)(pts100ns, bucketStart);
            const auto coveredEnd = (std::min)(end, bucketStart + Bucket);
            Entry* entry = nullptr;
            if (count_) {
                auto& tail = At(count_ - 1);
                if (tail.segment == segment && tail.bucketStart100ns == bucketStart) entry = &tail;
            }
            if (!entry) {
                if (count_ == Capacity) {
                    first_ = (first_ + 1) % Capacity;
                    --count_;
                    ++evictedEntries_;
                }
                entry = &At(count_++);
                *entry = {};
                entry->size = sizeof(Entry);
                entry->version = FFF3FP_MONITOR_HISTORY_API_VERSION;
                entry->sequence = nextSequence_++;
                entry->segment = segment;
                entry->bucketStart100ns = bucketStart;
                entry->firstPts100ns = begin;
                entry->momentaryLufs = entry->shortTermLufs = entry->truePeakDbtp = -120.0f;
            }
            // No double counting from <= one-sample timestamp quantization.
            const auto coverStart = (std::max)(begin, observedStart);
            const auto covered = (std::max)(std::int64_t{0}, coveredEnd - coverStart);
            entry->covered100ns = static_cast<std::uint32_t>((std::min)(Bucket,
                static_cast<std::int64_t>(entry->covered100ns) + covered));
            entry->flags |= flags & ~FFF3FPHistoryPartial;
            // Explicit source partial persists even after the nominal bucket is full.
            if (sourceFlags & FFF3FPHistoryPartial) entry->reserved = 1;
            entry->flags &= ~FFF3FPHistoryPartial;
            if (entry->covered100ns < Bucket || entry->reserved) entry->flags |= FFF3FPHistoryPartial;
            entry->end100ns = (std::max)(entry->end100ns == 0 ? end : entry->end100ns, end);
            entry->droppedBlocks = droppedBlocks_;
            entry->sampleRate = rate;
            entry->channels = channels;
            entry->momentaryLufs = valid & FFF3FPHistoryMomentaryValid ? snapshot.momentaryLufs : -120.0f;
            entry->shortTermLufs = valid & FFF3FPHistoryShortTermValid ? snapshot.shortTermLufs : -120.0f;
            if (valid & FFF3FPHistoryTruePeakValid) {
                entry->truePeakDbtp = entry->valid & FFF3FPHistoryTruePeakValid
                    ? (std::max)(entry->truePeakDbtp, snapshot.truePeakDbtp) : snapshot.truePeakDbtp;
            }
            entry->valid = valid | (entry->valid & FFF3FPHistoryTruePeakValid);
            if (bad) entry->valid = 0;
        }
        // One immutable record per accepted source block, independent of later
        // chart-bucket revisions. Its sequence identifies the final overlapping
        // chart bucket; several exact source cutoffs may share that identity.
        if (sourceCount_ == SourceCapacity) {
            sourceFirst_ = (sourceFirst_ + 1) % SourceCapacity;
            --sourceCount_;
            ++sourceEvictions_;
        }
        auto& source = SourceAt(sourceCount_++);
        if (newSegment) lastSegmentFirstPts_ = pts100ns;
        source.segmentFirstPts100ns = lastSegmentFirstPts_;
        source.entry = At(count_ - 1);
        source.entry.firstPts100ns = pts100ns;
        source.entry.end100ns = end;
        source.entry.flags = flags | (source.entry.flags & FFF3FPHistoryPartial);
        source.entry.valid = valid;
        source.entry.reserved = source.entry.reserved2 = 0;
        source.entry.momentaryLufs = valid & FFF3FPHistoryMomentaryValid ? snapshot.momentaryLufs : -120.0f;
        source.entry.shortTermLufs = valid & FFF3FPHistoryShortTermValid ? snapshot.shortTermLufs : -120.0f;
        source.entry.truePeakDbtp = valid & FFF3FPHistoryTruePeakValid ? snapshot.truePeakDbtp : -120.0f;
        source.loudness = snapshot;
        source.loudness.valid = (valid & FFF3FPHistoryMomentaryValid) != 0;
        source.loudness.momentaryLufs = source.entry.momentaryLufs;
        source.loudness.shortTermLufs = source.entry.shortTermLufs;
        source.loudness.truePeakDbtp = source.entry.truePeakDbtp;
        if (!source.loudness.valid) {
            source.loudness.blockCount = 0;
            source.loudness.integratedLufs = -120.0f;
            source.loudness.loudnessRangeLu = 0.0f;
        }
        lastSegment_ = segment;
        lastEnd_ = end;
        lastRate_ = rate;
        lastChannels_ = channels;
        return true;
    }

    // After the meter's EOS/segment FIR flush: revise only the existing final
    // measured bucket and exact source record's TP. Do not append zeros, extend
    // coverage/PTS, change M/S or invent another source block. Pass truePeakDbtp
    // (last block + FIR tail), never maxTruePeakDbtp (could be an earlier bucket).
    bool UpdateTailPeak(std::uint64_t segment,
        const FFFPlayer::Spatial::LoudnessSnapshot& snapshot) noexcept {
        std::lock_guard lock(mutex_);
        if (!count_ || !sourceCount_ || segment != lastSegment_ ||
            !std::isfinite(snapshot.truePeakDbtp)) return false;
        auto& tail = At(count_ - 1);
        auto& source = SourceAt(sourceCount_ - 1);
        if (tail.segment != segment || tail.channels != snapshot.channelCount ||
            !(tail.valid & FFF3FPHistoryTruePeakValid) || source.entry.segment != segment ||
            source.entry.channels != snapshot.channelCount ||
            !(source.entry.valid & FFF3FPHistoryTruePeakValid)) return false;
        tail.truePeakDbtp = (std::max)(tail.truePeakDbtp, snapshot.truePeakDbtp);
        source.entry.truePeakDbtp = (std::max)(source.entry.truePeakDbtp, snapshot.truePeakDbtp);
        source.loudness.truePeakDbtp = source.entry.truePeakDbtp;
        if (std::isfinite(snapshot.maxTruePeakDbtp))
            source.loudness.maxTruePeakDbtp = (std::max)(source.loudness.maxTruePeakDbtp, snapshot.maxTruePeakDbtp);
        return true;
    }

    // Call ONLY at real source EOS, after accepting all PCM and applying any FIR
    // tail update. Seal only the latest retained segment; a stale/missing ID is
    // rejected without changing a valid seal. This never advances its cutoff,
    // appends coverage or makes future/invalid measurements valid. Snapshot may
    // hold that final source after its end; internal gaps remain explicit.
    // Append (even rejected input) and new-media Clear revoke the seal.
    bool MarkTerminal(std::uint64_t segment) noexcept {
        std::lock_guard lock(mutex_);
        if (!segment || segment != lastSegment_ || !sourceCount_ ||
            SourceAt(sourceCount_ - 1).entry.segment != segment) return false;
        terminalSegment_ = segment;
        return true;
    }

    // Resolve implicit format/identity changes within ONE logical continuity
    // group. Segment IDs and their first PTS must increase (equal PTS is allowed)
    // within [firstSegment, lastSegment]; seek/track/explicit-reset starts a new
    // group at the caller. Unknown clock/no eligible retained segment returns
    // firstSegment for an empty/warming Snapshot, never a decoded future segment.
    // Each retained source keeps the segment's original start, so evicting a
    // segment's prefix does not move its playback boundary. O(log SourceCapacity).
    std::uint64_t ResolveSegment(std::uint64_t firstSegment,
        std::uint64_t lastSegment, std::int64_t playbackPts) const noexcept {
        std::lock_guard lock(mutex_);
        if (!firstSegment || firstSegment > lastSegment ||
            playbackPts == FFF3FP_MONITOR_HISTORY_NO_PTS) return firstSegment;
        const auto begin = LowerSourceSegment(firstSegment);
        const auto end = UpperSourceSegment(lastSegment);
        auto lo = begin, hi = end;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (SourceAt(mid).segmentFirstPts100ns <= playbackPts) lo = mid + 1;
            else hi = mid;
        }
        return lo == begin ? firstSegment : SourceAt(lo - 1).entry.segment;
    }

    // Internal bridge for the original MonitorSnapshot's I/LRA/peak-hold fields.
    // Same segment and source cutoff as Snapshot, never the decoded latest.
    // false clears out and means warmup/no measurement/clock/gap at playhead.
    bool SnapshotLoudness(std::uint64_t currentSegment, std::int64_t playbackPts100ns,
        FFFPlayer::Spatial::LoudnessSnapshot& out) const noexcept {
        FFF3FPMonitorProgrammeSnapshot metadata{};
        Snapshot(currentSegment, playbackPts100ns, metadata, &out);
        if (!out.valid || !(metadata.flags & FFF3FPProgrammeHasValue) ||
            (metadata.flags & (FFF3FPProgrammeGapAtPlayhead | FFF3FPProgrammeInvalidClock))) {
            out = {};
            return false;
        }
        return true;
    }

    // Always fills a small v1 snapshot. Never substitutes another segment, and
    // NEVER returns a block whose measurement cutoff is after playbackPts100ns.
    void Snapshot(std::uint64_t currentSegment, std::int64_t playbackPts100ns,
        FFF3FPMonitorProgrammeSnapshot& out,
        FFFPlayer::Spatial::LoudnessSnapshot* full = nullptr) const noexcept {
        std::lock_guard lock(mutex_);
        out = {};
        if (full) *full = {};
        out.size = sizeof(out);
        out.version = FFF3FP_MONITOR_HISTORY_API_VERSION;
        out.generation = generation_;
        out.currentSegment = currentSegment;
        out.playbackPts100ns = playbackPts100ns;
        out.capacity = Capacity;
        out.retainedEntries = count_;
        out.oldestSequence = count_ ? At(0).sequence : 0;
        out.newestSequence = count_ ? At(count_ - 1).sequence : 0;
        out.droppedBlocks = droppedBlocks_;
        out.invalidBlocks = invalidBlocks_;
        out.evictedEntries = evictedEntries_;
        out.gapCount = gapCount_;
        if (evictedEntries_) out.flags |= FFF3FPProgrammeTruncated;
        if (sourceEvictions_) out.flags |= FFF3FPProgrammeSourceTruncated;
        if (droppedBlocks_ || invalidBlocks_ || gapCount_) out.flags |= FFF3FPProgrammeIncomplete;
        if (!currentSegment || playbackPts100ns == FFF3FP_MONITOR_HISTORY_NO_PTS) {
            out.flags |= FFF3FPProgrammeInvalidClock;
            return;
        }
        const auto begin = LowerSourceSegment(currentSegment);
        const auto end = UpperSourceSegment(currentSegment);
        if (begin == end) {
            out.flags |= FFF3FPProgrammeSegmentMissing;
            return;
        }
        auto lo = begin, hi = end;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (SourceAt(mid).entry.end100ns <= playbackPts100ns) lo = mid + 1;
            else hi = mid;
        }
        if (lo < end) out.flags |= FFF3FPProgrammeFuturePending;
        if (lo == begin) return;
        const auto& source = SourceAt(lo - 1);
        out.value = source.entry;
        if (full) *full = source.loudness;
        out.flags |= FFF3FPProgrammeHasValue;
        // A real uncovered interval is distinct from an ordinary meter hold
        // between successive complete source-block cutoffs. Only an EOS-sealed
        // final source may hold beyond its end; the cutoff search above still
        // withholds future sources and the first clause preserves internal gaps.
        if ((lo < end && playbackPts100ns < SourceAt(lo).entry.firstPts100ns &&
             out.value.end100ns < SourceAt(lo).entry.firstPts100ns) ||
            (lo == end && currentSegment != terminalSegment_ &&
             playbackPts100ns > out.value.end100ns + Second / out.value.sampleRate))
            out.flags |= FFF3FPProgrammeGapAtPlayhead;
    }

    // Validates the caller-owned page BEFORE writing anything. false means bad
    // size/version/capacity or null storage. Metadata-only capacity=0 is valid.
    // Paging is ascending append order, optionally restricted to one segment.
    bool Read(FFF3FPMonitorHistoryPage& page, Entry* entries) const noexcept {
        if (page.size != sizeof(page) || page.version != FFF3FP_MONITOR_HISTORY_API_VERSION ||
            page.capacity > FFF3FP_MONITOR_HISTORY_PAGE_LIMIT || (page.capacity && !entries)) return false;
        std::lock_guard lock(mutex_);
        const auto cursor = page.afterSequence;
        const auto segment = page.segment;
        const auto requestedThrough = page.throughSequence;
        page.count = page.flags = 0;
        page.generation = generation_;
        page.oldestSequence = count_ ? At(0).sequence : 0;
        page.newestSequence = count_ ? At(count_ - 1).sequence : 0;
        page.throughSequence = requestedThrough ? (std::min)(requestedThrough, page.newestSequence) : page.newestSequence;
        page.nextCursor = cursor;
        page.droppedBlocks = droppedBlocks_;
        page.invalidBlocks = invalidBlocks_;
        page.evictedEntries = evictedEntries_;
        page.gapCount = gapCount_;
        if (evictedEntries_) page.flags |= FFF3FPHistoryPageTruncated;
        if (droppedBlocks_ || invalidBlocks_ || gapCount_) page.flags |= FFF3FPHistoryPageIncomplete;
        if (cursor && count_ && cursor < page.oldestSequence - 1) page.flags |= FFF3FPHistoryCursorLost;
        auto lo = segment ? LowerSegment(segment) : 0u;
        const auto limit = segment ? UpperSegment(segment) : count_;
        auto hi = limit;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (At(mid).sequence <= cursor) lo = mid + 1;
            else hi = mid;
        }
        for (; lo < limit && At(lo).sequence <= page.throughSequence && page.count < page.capacity; ++lo) {
            entries[page.count] = At(lo);
            entries[page.count].reserved = 0;
            page.nextCursor = entries[page.count++].sequence;
        }
        if (lo < limit && At(lo).sequence <= page.throughSequence) page.flags |= FFF3FPHistoryPageMore;
        return true;
    }

private:
    struct SourceSlot {
        Entry entry{};
        FFFPlayer::Spatial::LoudnessSnapshot loudness{};
        std::int64_t segmentFirstPts100ns{};
    };
    bool Reject() noexcept { // mutex already held
        ++invalidBlocks_;
        pendingFlags_ |= FFF3FPHistoryGapBefore | FFF3FPHistoryInvalid;
        continuous100ns_ = 0;
        return false;
    }
    static std::int64_t FloorBucket(std::int64_t pts) noexcept {
        const auto quotient = pts / Bucket;
        return (quotient - (pts % Bucket < 0 ? 1 : 0)) * Bucket;
    }
    Entry& At(std::uint32_t offset) noexcept { return entries_[(first_ + offset) % Capacity]; }
    const Entry& At(std::uint32_t offset) const noexcept { return entries_[(first_ + offset) % Capacity]; }
    SourceSlot& SourceAt(std::uint32_t offset) noexcept {
        return sources_[(sourceFirst_ + offset) % SourceCapacity];
    }
    const SourceSlot& SourceAt(std::uint32_t offset) const noexcept {
        return sources_[(sourceFirst_ + offset) % SourceCapacity];
    }
    std::uint32_t LowerSegment(std::uint64_t segment) const noexcept {
        std::uint32_t lo = 0, hi = count_;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (At(mid).segment < segment) lo = mid + 1; else hi = mid;
        }
        return lo;
    }
    std::uint32_t UpperSegment(std::uint64_t segment) const noexcept {
        std::uint32_t lo = 0, hi = count_;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (At(mid).segment <= segment) lo = mid + 1; else hi = mid;
        }
        return lo;
    }
    std::uint32_t LowerSourceSegment(std::uint64_t segment) const noexcept {
        std::uint32_t lo = 0, hi = sourceCount_;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (SourceAt(mid).entry.segment < segment) lo = mid + 1; else hi = mid;
        }
        return lo;
    }
    std::uint32_t UpperSourceSegment(std::uint64_t segment) const noexcept {
        std::uint32_t lo = 0, hi = sourceCount_;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (SourceAt(mid).entry.segment <= segment) lo = mid + 1; else hi = mid;
        }
        return lo;
    }
    std::unique_ptr<Entry[]> entries_;
    std::unique_ptr<SourceSlot[]> sources_;
    mutable std::mutex mutex_;
    std::uint32_t first_{}, count_{}, sourceFirst_{}, sourceCount_{}, generation_{}, lastRate_{}, lastChannels_{}, pendingFlags_{};
    std::uint64_t nextSequence_{1}, lastSegment_{}, terminalSegment_{}, droppedBlocks_{}, invalidBlocks_{}, evictedEntries_{}, gapCount_{}, sourceEvictions_{};
    std::int64_t lastEnd_{}, lastSegmentFirstPts_{}, continuous100ns_{};
};
