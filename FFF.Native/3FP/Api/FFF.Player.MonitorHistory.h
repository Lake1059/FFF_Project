#pragma once
#include <cstddef>
#include <cstdint>

// Optional v1 ABI, independent of both the spatial snapshot and Output analysis.
// Programme media PTS in 100 ns units, before tempo and user monitoring controls.
// The player owns the media clock/segment and must reject stale session handles.
#define FFF3FP_MONITOR_HISTORY_API_VERSION 1u
#define FFF3FP_MONITOR_HISTORY_CAPACITY 9000u // 15 minutes of 100 ms measured buckets
#define FFF3FP_MONITOR_HISTORY_PAGE_LIMIT 512u

inline constexpr std::int64_t FFF3FP_MONITOR_HISTORY_BUCKET_100NS = 1000000;
inline constexpr std::int64_t FFF3FP_MONITOR_HISTORY_NO_PTS = INT64_MIN;

enum FFF3FPMonitorHistoryValidity : std::uint32_t {
    FFF3FPHistoryMomentaryValid = 1u,
    FFF3FPHistoryShortTermValid = 2u,
    FFF3FPHistoryTruePeakValid = 4u,
};
enum FFF3FPMonitorHistoryEntryFlags : std::uint32_t {
    FFF3FPHistoryGapBefore = 1u,
    FFF3FPHistoryPartial = 2u,       // less than a full bucket of observed PCM
    FFF3FPHistoryInvalid = 4u,       // invalid measurement/previous rejected input
    FFF3FPHistoryCoarse = 8u,        // a source block crosses a bucket boundary
    FFF3FPHistoryDropped = 16u,      // the cumulative producer drop count increased
    FFF3FPHistoryFormatChanged = 32u,
    FFF3FPHistoryEntryTruncated = 64u,
};
enum FFF3FPMonitorProgrammeFlags : std::uint32_t {
    FFF3FPProgrammeHasValue = 1u,
    FFF3FPProgrammeFuturePending = 2u,
    FFF3FPProgrammeIncomplete = 4u, // gaps/drops/invalid input anywhere in this store
    FFF3FPProgrammeTruncated = 8u,
    FFF3FPProgrammeSegmentMissing = 16u,
    FFF3FPProgrammeGapAtPlayhead = 32u,
    FFF3FPProgrammeInvalidClock = 64u,
    FFF3FPProgrammeSourceTruncated = 128u, // bounded exact-source snapshot ring evicted old cutoffs
};
enum FFF3FPMonitorHistoryPageFlags : std::uint32_t {
    FFF3FPHistoryPageMore = 1u,
    FFF3FPHistoryCursorLost = 2u,
    FFF3FPHistoryPageTruncated = 4u,
    FFF3FPHistoryPageIncomplete = 8u,
};

#pragma pack(push, 8)
struct FFF3FPMonitorHistoryEntry {
    std::uint32_t size, version, flags, valid;
    std::uint64_t sequence, segment; // stable bucket identity, not a PCM block ID
    std::int64_t bucketStart100ns, firstPts100ns, end100ns;
    // end100ns is the actual source snapshot cutoff, including a whole block
    // crossing the nominal bucket end. NEVER select this value before end100ns.
    std::uint64_t droppedBlocks;
    std::uint32_t sampleRate, channels, covered100ns, reserved;
    float momentaryLufs, shortTermLufs, truePeakDbtp;
    std::uint32_t reserved2;
};

struct FFF3FPMonitorProgrammeSnapshot {
    std::uint32_t size, version, generation, flags;
    std::uint64_t currentSegment;
    std::int64_t playbackPts100ns;
    std::uint64_t oldestSequence, newestSequence, droppedBlocks, invalidBlocks;
    std::uint64_t evictedEntries, gapCount;
    std::uint32_t retainedEntries, capacity;
    FFF3FPMonitorHistoryEntry value; // all-zero/valid=0 unless HasValue is set
};

struct FFF3FPMonitorHistoryPage {
    std::uint32_t size, version, capacity, count;
    // Inputs: afterSequence is exclusive (0 starts at oldest), segment=0 reads
    // all segments, throughSequence=0 captures the current newest sequence.
    std::uint64_t afterSequence, segment, throughSequence, nextCursor;
    std::uint64_t oldestSequence, newestSequence, droppedBlocks, invalidBlocks;
    std::uint64_t evictedEntries, gapCount;
    std::uint32_t flags, generation;
};
#pragma pack(pop)

static_assert(sizeof(FFF3FPMonitorHistoryEntry) == 96);
static_assert(offsetof(FFF3FPMonitorHistoryEntry, end100ns) == 48);
static_assert(sizeof(FFF3FPMonitorProgrammeSnapshot) == 184);
static_assert(offsetof(FFF3FPMonitorProgrammeSnapshot, value) == 88);
static_assert(sizeof(FFF3FPMonitorHistoryPage) == 104);

// Export contracts (implemented alongside the player API by the session owner):
// FFFResult FFF3FP_GetMonitorProgrammeSnapshot(FFF3FPHandle,
//     FFF3FPMonitorProgrammeSnapshot*) noexcept;
// FFFResult FFF3FP_ReadMonitorHistory(FFF3FPHandle,
//     FFF3FPMonitorHistoryPage*, FFF3FPMonitorHistoryEntry*) noexcept;
// Validate size/version before touching caller memory. A page capacity of zero
// permits a null entry pointer and returns metadata only. Capacity <= 512;
// caller owns capacity entries. Success may have count=0/no HasValue. Missing
// exports mean an older kernel, not a reason to reuse Output as Programme.
// A page cursor is an append identity, not an immutable snapshot: ONLY the tail
// bucket may be revised as more PCM arrives. For live refresh reread the tail
// with afterSequence=lastSequence-1; for a stable traversal retain the returned
// throughSequence across pages. CursorLost makes overwritten coverage explicit.
// M/S are samples at the source-block cutoff; TP is the maximum of overlapping
// source-block peaks. Coarse explicitly marks the resulting conservative TP
// envelope, not a claim of a sample-exact per-bucket peak. Valid bits distinguish
// silence (-120) from warmup/unmeasured. These are continuous-segment statistics,
// not certified whole-programme measurement or post-DAC/device observations.
