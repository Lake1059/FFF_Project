// Standalone C++20 algorithm/ABI tests; no FFmpeg, device, product or player.
#include "3FP/Audio/MonitorProgrammeHistory.h"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>
#include <thread>

namespace {
std::atomic<std::uint64_t> allocations{};
int failures = 0;
constexpr auto B = MonitorProgrammeHistory::Bucket;
using Entry = FFF3FPMonitorHistoryEntry;
using Small = FFF3FPMonitorProgrammeSnapshot;
using Page = FFF3FPMonitorHistoryPage;
void Check(bool ok, const char* text) {
    if (!ok) { ++failures; std::fprintf(stderr, "[programme-history] FAIL: %s\n", text); }
}
FFFPlayer::Spatial::LoudnessSnapshot Measurement(float m = -20, float s = -21, float tp = -2) {
    FFFPlayer::Spatial::LoudnessSnapshot result{};
    result.valid = true;
    result.channelCount = 2;
    result.momentaryLufs = m;
    result.shortTermLufs = s;
    result.truePeakDbtp = tp;
    return result;
}
Page Request(std::uint32_t capacity = 16, std::uint64_t segment = 0) {
    Page result{};
    result.size = sizeof(result);
    result.version = 1;
    result.capacity = capacity;
    result.segment = segment;
    return result;
}
bool Append(MonitorProgrammeHistory& h, std::int64_t start, std::uint64_t segment = 1,
    const FFFPlayer::Spatial::LoudnessSnapshot& s = Measurement()) {
    return h.Append(start, 4800, 48000, 2, segment, s);
}

void AlignmentAndWarmup() {
    MonitorProgrammeHistory h(42);
    Small s{};
    h.Snapshot(1, 0, s);
    Check(s.size == 184 && s.version == 1 && s.generation == 42 &&
        s.capacity == 9000 && (s.flags & FFF3FPProgrammeSegmentMissing) && !s.value.valid, "empty ABI snapshot");
    for (int i = 0; i < 30; ++i) Check(Append(h, i * B), "contiguous append");
    h.Snapshot(1, 0, s);
    Check(!(s.flags & FFF3FPProgrammeHasValue) && (s.flags & FFF3FPProgrammeFuturePending), "decode future withheld");
    h.Snapshot(1, B - 1, s);
    Check(!(s.flags & FFF3FPProgrammeHasValue), "snapshot unavailable before exact source cutoff");
    h.Snapshot(1, B, s);
    Check(s.value.sequence == 1 && s.value.end100ns == B && s.value.valid == FFF3FPHistoryTruePeakValid &&
        !(s.value.flags & FFF3FPHistoryPartial), "TP valid while loudness warms up");
    h.Snapshot(1, 4 * B, s);
    Check(s.value.sequence == 4 && s.value.valid == (FFF3FPHistoryMomentaryValid | FFF3FPHistoryTruePeakValid) &&
        s.value.momentaryLufs == -20 && s.value.shortTermLufs == -120, "M needs 400 ms; S needs 3 s");
    h.Snapshot(1, 30 * B, s);
    Check(s.value.sequence == 30 && s.value.valid == 7 && s.value.shortTermLufs == -21 &&
        !(s.flags & FFF3FPProgrammeFuturePending), "full S window becomes valid");
    h.Snapshot(1, FFF3FP_MONITOR_HISTORY_NO_PTS, s);
    Check((s.flags & FFF3FPProgrammeInvalidClock) && !(s.flags & FFF3FPProgrammeHasValue), "unknown playback clock never uses decode latest");
    h.Snapshot(2, 30 * B, s);
    Check((s.flags & FFF3FPProgrammeSegmentMissing) && !(s.flags & FFF3FPProgrammeHasValue), "no fallback to another segment");
}

void PlaybackAlignedLegacyLoudness() {
    MonitorProgrammeHistory h;
    auto measured = Measurement();
    measured.blockCount = 8;
    measured.integratedLufs = -25;
    measured.loudnessRangeLu = 4;
    measured.maxTruePeakDbtp = -1;
    measured.samplePeakDbfs = -2;
    for (int i = 0; i < 4; ++i) Check(Append(h, i * B, 1, measured), "aligned full snapshot seed");
    measured.blockCount = 9;
    measured.integratedLufs = -10;
    measured.loudnessRangeLu = 12;
    measured.maxTruePeakDbtp = 1;
    measured.samplePeakDbfs = 0;
    Check(Append(h, 4 * B, 1, measured), "future full snapshot seed");
    FFFPlayer::Spatial::LoudnessSnapshot full{};
    Check(!h.SnapshotLoudness(1, 3 * B, full) && !full.valid && full.integratedLufs == -120,
        "legacy I/LRA unavailable during local warmup");
    Check(h.SnapshotLoudness(1, 4 * B, full) && full.valid && full.channelCount == 2 && full.blockCount == 8 &&
        full.integratedLufs == -25 && full.loudnessRangeLu == 4 && full.maxTruePeakDbtp == -1 && full.samplePeakDbfs == -2,
        "legacy I/LRA/peak holds use playback cutoff, never decoded future");
    Small small{};
    h.Snapshot(1, 5 * B, small, &full);
    Check(small.value.sequence == 5 && full.integratedLufs == -10 && full.blockCount == 9 &&
        full.truePeakDbtp == small.value.truePeakDbtp, "atomic metadata and full snapshot select one bucket");
    measured.truePeakDbtp = 2;
    measured.maxTruePeakDbtp = 2;
    Check(h.UpdateTailPeak(1, measured) && h.SnapshotLoudness(1, 5 * B, full) &&
        full.truePeakDbtp == 2 && full.maxTruePeakDbtp == 2 && full.integratedLufs == -10,
        "EOS tail revises full peak hold without changing I/LRA");
    Check(!h.SnapshotLoudness(1, 6 * B, full) && !full.valid && full.integratedLufs == -120,
        "uncovered playback time clears legacy measurement instead of stale hold");
    Check(!h.SnapshotLoudness(2, 4 * B, full) && !full.valid &&
        !h.SnapshotLoudness(1, FFF3FP_MONITOR_HISTORY_NO_PTS, full), "legacy read never falls back across segment or unknown clock");
}

void TerminalCutoffsAndHold() {
    MonitorProgrammeHistory h;
    static_assert(noexcept(h.MarkTerminal(1)));
    Check(!h.MarkTerminal(0) && !h.MarkTerminal(1), "empty history cannot be EOS-sealed");
    auto measured = Measurement();
    measured.blockCount = 8;
    measured.integratedLufs = -25;
    measured.loudnessRangeLu = 4;
    measured.maxTruePeakDbtp = -1;
    for (int i = 0; i < 4; ++i) Check(Append(h, i * B, 1, measured), "terminal warmup seed");
    measured.momentaryLufs = -30;
    measured.integratedLufs = -35;
    Check(h.Append(4 * B, 960, 48000, 2, 1, measured), "terminal same-bucket played source");
    measured.momentaryLufs = -10;
    measured.integratedLufs = -15;
    measured.loudnessRangeLu = 6;
    measured.blockCount = 10;
    Check(h.Append(4 * B + B / 5, 3840, 48000, 2, 1, measured), "terminal same-bucket future source");
    measured.truePeakDbtp = measured.maxTruePeakDbtp = 2;
    Check(h.UpdateTailPeak(1, measured), "terminal peak tail applied before seal");
    const auto before = allocations.load();
    Check(h.MarkTerminal(1) && h.MarkTerminal(1) && !h.MarkTerminal(0) && !h.MarkTerminal(2),
        "EOS seal is idempotent and refuses zero or unknown segment without clearing valid seal");
    Small small{};
    FFFPlayer::Spatial::LoudnessSnapshot full{};
    h.Snapshot(1, B - 1, small, &full);
    Check(!(small.flags & FFF3FPProgrammeHasValue) && (small.flags & FFF3FPProgrammeFuturePending) && !full.valid,
        "EOS decode completion cannot expose any unplayed source");
    h.Snapshot(1, 4 * B + B / 5 - 1, small, &full);
    Check((small.flags & FFF3FPProgrammeFuturePending) && small.value.end100ns == 4 * B &&
        small.value.momentaryLufs == -20 && full.integratedLufs == -25,
        "sealed same-bucket source stays withheld one tick before its cutoff");
    h.Snapshot(1, 5 * B - 1, small, &full);
    Check((small.flags & FFF3FPProgrammeFuturePending) && !(small.flags & FFF3FPProgrammeGapAtPlayhead) &&
        small.value.sequence == 5 && small.value.end100ns == 4 * B + B / 5 &&
        small.value.momentaryLufs == -30 && full.integratedLufs == -35 && full.truePeakDbtp == -2,
        "terminal seal preserves played exact source while latest same-bucket revision is future");
    h.Snapshot(1, 5 * B, small, &full);
    Check((small.flags & FFF3FPProgrammeHasValue) &&
        !(small.flags & (FFF3FPProgrammeFuturePending | FFF3FPProgrammeGapAtPlayhead)) &&
        small.value.end100ns == 5 * B && small.value.momentaryLufs == -10 && small.value.truePeakDbtp == 2 &&
        full.integratedLufs == -15 && full.blockCount == 10, "terminal final source appears at exact end with flushed peak");
    h.Snapshot(1, (std::numeric_limits<std::int64_t>::max)(), small, &full);
    Check((small.flags & FFF3FPProgrammeHasValue) &&
        !(small.flags & (FFF3FPProgrammeFuturePending | FFF3FPProgrammeGapAtPlayhead)) &&
        small.value.sequence == 5 && small.value.end100ns == 5 * B && small.retainedEntries == 5 &&
        full.integratedLufs == -15 && full.loudnessRangeLu == 6 && full.maxTruePeakDbtp == 2,
        "true EOS holds final source indefinitely without extending end, coverage or bucket count");
    Check(h.SnapshotLoudness(1, 100 * B, full) && full.integratedLufs == -15 && full.maxTruePeakDbtp == 2,
        "legacy I/LRA/peak survives a longer video or ended playback after real audio EOS");
    h.Snapshot(2, 100 * B, small);
    Check((small.flags & FFF3FPProgrammeSegmentMissing) && !(small.flags & FFF3FPProgrammeHasValue),
        "terminal seal cannot supply another segment");
    h.Snapshot(1, FFF3FP_MONITOR_HISTORY_NO_PTS, small, &full);
    Check((small.flags & FFF3FPProgrammeInvalidClock) && !(small.flags & FFF3FPProgrammeHasValue) && !full.valid,
        "terminal seal cannot substitute for an unknown playback clock");
    Check(allocations.load() == before, "EOS seal and final-source holds allocate nothing");
}

void TerminalGapsAndValidity() {
    MonitorProgrammeHistory h;
    auto measured = Measurement();
    measured.integratedLufs = -25;
    for (int i = 0; i < 4; ++i) Check(Append(h, i * B, 1, measured), "terminal internal-gap seed");
    measured.momentaryLufs = -12;
    measured.integratedLufs = -14;
    Check(h.Append(10 * B, 19200, 48000, 2, 1, measured) && h.MarkTerminal(1),
        "seal after real internal gap and complete final coarse source");
    Small small{};
    FFFPlayer::Spatial::LoudnessSnapshot full{};
    h.Snapshot(1, 6 * B, small, &full);
    Check((small.flags & (FFF3FPProgrammeHasValue | FFF3FPProgrammeFuturePending |
        FFF3FPProgrammeGapAtPlayhead | FFF3FPProgrammeIncomplete)) ==
        (FFF3FPProgrammeHasValue | FFF3FPProgrammeFuturePending | FFF3FPProgrammeGapAtPlayhead | FFF3FPProgrammeIncomplete) &&
        small.value.end100ns == 4 * B && full.integratedLufs == -25 && !h.SnapshotLoudness(1, 6 * B, full),
        "terminal seal does not swallow a real internal uncovered interval or expose its final future value");
    h.Snapshot(1, 14 * B - 1, small);
    Check((small.flags & FFF3FPProgrammeFuturePending) && small.value.end100ns == 4 * B,
        "terminal coarse source remains withheld until its whole actual duration has played");
    h.Snapshot(1, 100 * B, small);
    Check((small.flags & FFF3FPProgrammeIncomplete) && !(small.flags & FFF3FPProgrammeGapAtPlayhead) &&
        small.value.end100ns == 14 * B && h.SnapshotLoudness(1, 100 * B, full) && full.integratedLufs == -14,
        "EOS final hold retains historical incomplete metadata while preserving final valid I");
    h.Clear();
    Check(Append(h, -B, 2) && h.MarkTerminal(2), "short negative-PTS terminal source seed");
    h.Snapshot(2, -1, small);
    Check(!(small.flags & FFF3FPProgrammeHasValue) && (small.flags & FFF3FPProgrammeFuturePending),
        "negative-PTS terminal source still observes exact zero end cutoff");
    h.Snapshot(2, 100 * B, small);
    Check((small.flags & FFF3FPProgrammeHasValue) && !(small.flags & FFF3FPProgrammeGapAtPlayhead) &&
        small.value.end100ns == 0 && small.value.valid == FFF3FPHistoryTruePeakValid &&
        small.value.momentaryLufs == -120 && !h.SnapshotLoudness(2, 100 * B, full),
        "terminal hold never turns a short clip's loudness warmup into valid M/S/I");
    h.Clear();
    measured.momentaryLufs = (std::numeric_limits<float>::quiet_NaN)();
    Check(Append(h, 0, 3, measured) && h.MarkTerminal(3), "invalid terminal measurement keeps its coverage record");
    h.Snapshot(3, 100 * B, small);
    Check((small.flags & FFF3FPProgrammeIncomplete) && (small.value.flags & FFF3FPHistoryInvalid) &&
        !small.value.valid && !h.SnapshotLoudness(3, 100 * B, full), "terminal seal cannot validate an invalid final measurement");
}

void TerminalRevocation() {
    MonitorProgrammeHistory h;
    Small small{};
    for (int i = 0; i < 4; ++i) Check(Append(h, i * B, 10), "terminal revocation seed");
    Check(h.MarkTerminal(10) && Append(h, 4 * B, 10), "more PCM in same segment revokes EOS seal");
    h.Snapshot(10, 100 * B, small);
    Check((small.flags & FFF3FPProgrammeGapAtPlayhead) && small.value.end100ns == 5 * B,
        "unsealed appended source no longer holds indefinitely");
    Check(h.MarkTerminal(10) && !h.Append(5 * B, 0, 48000, 2, 10, Measurement()),
        "rejected Append also revokes EOS seal instead of hiding unknown later coverage");
    h.Snapshot(10, 100 * B, small);
    Check((small.flags & FFF3FPProgrammeGapAtPlayhead) && (small.flags & FFF3FPProgrammeIncomplete),
        "invalid later input remains an explicit trailing gap");
    Check(h.MarkTerminal(10) && Append(h, 0, 20), "new segment revokes previous segment seal");
    h.Snapshot(10, 100 * B, small);
    Check(small.value.segment == 10 && (small.flags & FFF3FPProgrammeGapAtPlayhead),
        "previous segment cannot retain obsolete EOS hold after new identity append");
    Check(!h.MarkTerminal(10) && h.MarkTerminal(20) && !h.MarkTerminal(21),
        "EOS seal accepts latest retained segment only and rejects stale/future IDs");
    h.Snapshot(20, 100 * B, small);
    Check((small.flags & FFF3FPProgrammeHasValue) && !(small.flags & FFF3FPProgrammeGapAtPlayhead),
        "rejected terminal ID does not unseal valid latest segment");
    h.Clear(77);
    Check(!h.MarkTerminal(20), "new media cannot seal a prior retained segment");
    for (int i = 0; i < 4; ++i) Check(Append(h, i * B, 20), "new media reused segment ID seed");
    h.Snapshot(20, 100 * B, small);
    Check(small.generation == 77 && (small.flags & FFF3FPProgrammeGapAtPlayhead) && !small.invalidBlocks && !small.gapCount,
        "new media reused segment ID inherits no EOS seal or old coverage counters");
}

void ContinuityGroupSegmentResolution() {
    MonitorProgrammeHistory h;
    const auto& reader = h;
    static_assert(noexcept(reader.ResolveSegment(1, 2, 0)));
    Check(reader.ResolveSegment(10, 40, 0) == 10 && reader.ResolveSegment(0, 40, 0) == 0 &&
        reader.ResolveSegment(40, 10, 0) == 40, "empty/invalid segment range preserves first warming segment");
    auto measured = Measurement();
    measured.blockCount = 10;
    measured.integratedLufs = -25;
    for (int i = 0; i < 6; ++i) Check(Append(h, i * B, 10, measured), "resolve seed initial format");
    measured.integratedLufs = -15;
    for (int i = 6; i < 12; ++i)
        Check(h.Append(i * B, 4410, 44100, 2, 20, measured), "resolve seed implicit sample-rate segment");
    measured.channelCount = 1;
    measured.integratedLufs = -12;
    for (int i = 12; i < 18; ++i)
        Check(h.Append(i * B, 4800, 48000, 1, 30, measured), "resolve seed implicit channel segment");
    measured.integratedLufs = -8;
    for (int i = 18; i < 24; ++i)
        Check(h.Append(i * B, 4800, 48000, 1, 40, measured), "resolve seed map identity with same rate/channels");
    const auto before = allocations.load();
    Check(reader.ResolveSegment(10, 40, -1) == 10 && reader.ResolveSegment(10, 40, 6 * B - 1) == 10 &&
        reader.ResolveSegment(10, 40, 6 * B) == 20 && reader.ResolveSegment(10, 40, 12 * B - 1) == 20 &&
        reader.ResolveSegment(10, 40, 12 * B) == 30 && reader.ResolveSegment(10, 40, 18 * B) == 40,
        "implicit format boundaries use exact segment start, never decoded future");
    FFFPlayer::Spatial::LoudnessSnapshot full{};
    Check(reader.SnapshotLoudness(reader.ResolveSegment(10, 40, 5 * B), 5 * B, full) &&
        full.integratedLufs == -25, "decode-ahead format segments do not obscure old played I/LRA");
    Check(reader.SnapshotLoudness(reader.ResolveSegment(10, 40, 10 * B), 10 * B, full) &&
        full.integratedLufs == -15 && reader.SnapshotLoudness(reader.ResolveSegment(10, 40, 16 * B), 16 * B, full) &&
        full.channelCount == 1 && full.integratedLufs == -12 &&
        reader.SnapshotLoudness(reader.ResolveSegment(10, 40, 22 * B), 22 * B, full) && full.integratedLufs == -8,
        "resolved rate/channel/map identities select their own playback-aligned full snapshot");
    Small small{};
    reader.Snapshot(reader.ResolveSegment(10, 40, 6 * B), 6 * B, small);
    Check(small.currentSegment == 20 && !(small.flags & FFF3FPProgrammeHasValue) &&
        (small.flags & FFF3FPProgrammeFuturePending) && !reader.SnapshotLoudness(20, 6 * B, full),
        "at new identity start, warming remains empty until source cutoff instead of reusing old meter");
    Check(reader.ResolveSegment(10, 20, 100 * B) == 20 && reader.ResolveSegment(15, 25, 5 * B) == 15 &&
        reader.ResolveSegment(15, 25, 6 * B) == 20 && reader.ResolveSegment(30, 40, 0) == 30 &&
        reader.ResolveSegment(10, 40, FFF3FP_MONITOR_HISTORY_NO_PTS) == 10,
        "range fence, missing first identity and unknown clock never substitute outside group or future");
    Check(allocations.load() == before, "segment resolution and aligned reads never allocate");
    Check(h.Append(24 * B, 48, 48000, 1, 50, measured) &&
        h.Append(24 * B, 48, 48000, 1, 60, measured), "coincident identity start seed");
    Check(reader.ResolveSegment(10, 60, 24 * B - 1) == 40 && reader.ResolveSegment(10, 60, 24 * B) == 60 &&
        reader.ResolveSegment(10, 50, 24 * B) == 50, "equal start PTS chooses latest segment inside last fence");
    measured.channelCount = 2;
    Check(Append(h, -2 * B, 100, measured) && Append(h, B, 110, measured), "explicit seek group seed with PTS regression");
    Check(reader.ResolveSegment(100, 110, -3 * B) == 100 && reader.ResolveSegment(100, 110, 0) == 100 &&
        reader.ResolveSegment(100, 110, B) == 110 && reader.ResolveSegment(10, 60, 100 * B) == 60,
        "explicit seek/track group isolates PTS reset from earlier continuity groups");
    h.Clear(8);
    Check(reader.ResolveSegment(10, 60, 100 * B) == 10 && Append(h, 30 * B, 10) && Append(h, 40 * B, 20) &&
        reader.ResolveSegment(10, 20, 6 * B) == 10 && reader.ResolveSegment(10, 20, 40 * B) == 20,
        "new media clears prior segment boundaries even when IDs are reused");
    h.Clear();
    constexpr auto finalSegment = (std::numeric_limits<std::uint64_t>::max)();
    Check(Append(h, -B, finalSegment - 1) && Append(h, 0, finalSegment) &&
        reader.ResolveSegment(finalSegment - 1, finalSegment, -1) == finalSegment - 1 &&
        reader.ResolveSegment(finalSegment - 1, finalSegment, 0) == finalSegment,
        "negative starts and maximum uint64 IDs resolve without arithmetic overflow");
}

void SegmentResolutionAfterSourceEviction() {
    MonitorProgrammeHistory h;
    Check(Append(h, -B, 5), "eviction group old first segment");
    constexpr auto total = MonitorProgrammeHistory::SourceCapacity + 10;
    const auto measured = Measurement();
    const auto before = allocations.load();
    for (std::uint32_t i = 0; i < total; ++i)
        Check(h.Append(static_cast<std::int64_t>(i) * 10000, 48, 48000, 2, 9, measured), "eviction long segment append");
    Check(h.Append(static_cast<std::int64_t>(total) * 10000, 48, 48000, 2, 11, measured), "eviction future identity append");
    Check(h.ResolveSegment(5, 11, -1) == 5 && h.ResolveSegment(5, 11, 0) == 9 &&
        h.ResolveSegment(5, 11, static_cast<std::int64_t>(total) * 10000 - 1) == 9 &&
        h.ResolveSegment(5, 11, static_cast<std::int64_t>(total) * 10000) == 11,
        "source ring wrap preserves real segment start after its prefix and previous identity are evicted");
    Small small{};
    h.Snapshot(h.ResolveSegment(5, 11, 0), 0, small);
    Check(small.currentSegment == 9 && (small.flags & FFF3FPProgrammeSourceTruncated) &&
        !(small.flags & FFF3FPProgrammeHasValue), "resolved evicted cutoff stays explicitly unmeasured, never fabricated");
    h.Snapshot(h.ResolveSegment(5, 11, -1), -1, small);
    Check(small.currentSegment == 5 && (small.flags & FFF3FPProgrammeSegmentMissing),
        "fully evicted eligible identity falls back to first without choosing a future segment");
    Check(allocations.load() == before, "segment identity retention and binary lookup allocate nothing after construction");
    h.Clear();
    for (std::uint32_t i = 0; i < total; ++i)
        Check(h.Append(static_cast<std::int64_t>(i) * 10000, 48, 48000, 2, i + 1, measured), "eviction dense identity append");
    Check(h.ResolveSegment(1, total, 100000 - 1) == 1 && h.ResolveSegment(1, total, 100000) == 11 &&
        h.ResolveSegment(1, 20, 200000) == 20 &&
        h.ResolveSegment(1, total, static_cast<std::int64_t>(total - 1) * 10000) == total,
        "wrapped source/segment binary bounds exclude evicted, future and out-of-fence dense identities");
    Check(allocations.load() == before, "one identity per source retains bounded allocation-free lookup");
}

void ConcurrentSegmentResolution() {
    MonitorProgrammeHistory h;
    std::atomic<bool> done{}, bad{};
    constexpr std::uint32_t count = 4000;
    constexpr std::int64_t playhead = 1234567;
    std::jthread producer([&] {
        for (std::uint32_t i = 0; i < count; ++i) {
            if (!h.Append(static_cast<std::int64_t>(i) * 10000, 48, 48000, 2, i + 1, Measurement())) bad.store(true);
        }
        done.store(true);
    });
    std::array<std::jthread, 3> readers;
    for (auto& thread : readers) thread = std::jthread([&] {
        do {
            const auto segment = h.ResolveSegment(1, count, playhead);
            if (!segment || segment > 124 || static_cast<std::int64_t>(segment - 1) * 10000 > playhead)
                bad.store(true);
            Small small{};
            h.Snapshot(segment, playhead, small);
            if ((small.flags & FFF3FPProgrammeHasValue) &&
                (small.value.segment != segment || small.value.end100ns > playhead)) bad.store(true);
        } while (!done.load());
    });
    producer.join();
    for (auto& thread : readers) thread.join();
    Check(!bad.load() && h.ResolveSegment(1, count, playhead) == 124,
        "concurrent source append and segment readers preserve group/no-future boundaries");
}

void SameBucketSourceCutoffs() {
    MonitorProgrammeHistory h;
    for (int i = 0; i < 4; ++i) Check(Append(h, i * B), "same-bucket warmup seed");
    for (int i = 0; i < 5; ++i) {
        auto measured = Measurement(-30.0f + i, -31.0f + i, -5.0f + i);
        measured.integratedLufs = -35.0f + i;
        measured.blockCount = 10 + i;
        Check(h.Append(4 * B + i * B / 5, 960, 48000, 2, 1, measured), "20 ms source in same chart bucket");
    }
    Small small{};
    FFFPlayer::Spatial::LoudnessSnapshot full{};
    h.Snapshot(1, 4 * B + B / 5, small, &full);
    Check((small.flags & FFF3FPProgrammeHasValue) && (small.flags & FFF3FPProgrammeFuturePending) &&
        !(small.flags & FFF3FPProgrammeGapAtPlayhead) && small.value.sequence == 5 &&
        small.value.end100ns == 4 * B + B / 5 && small.value.momentaryLufs == -30 &&
        small.value.truePeakDbtp == -5 && full.integratedLufs == -35 && full.blockCount == 10,
        "later sources in one bucket cannot overwrite already-played M/TP/I cutoff");
    h.Snapshot(1, 4 * B + B / 5 - 1, small, &full);
    Check(small.value.sequence == 4 && small.value.end100ns == 4 * B,
        "source snapshot withheld even one tick before its measured cutoff");
    Check(h.SnapshotLoudness(1, 4 * B + B / 4, full) && full.integratedLufs == -35,
        "between source ends retains played source without invented gap");
    h.Snapshot(1, 5 * B, small, &full);
    Check(small.value.sequence == 5 && small.value.momentaryLufs == -26 && full.integratedLufs == -31 &&
        !(small.flags & FFF3FPProgrammeFuturePending), "last source becomes visible only at its own cutoff");
    std::array<Entry, 16> entries{};
    auto page = Request();
    Check(h.Read(page, entries.data()) && page.count == 5 && entries[4].end100ns == 5 * B &&
        entries[4].covered100ns == B && entries[4].momentaryLufs == -26 && entries[4].truePeakDbtp == -1,
        "chart bucket independently keeps latest M and maximum TP");
}

void SourceRingEviction() {
    MonitorProgrammeHistory h;
    const auto measured = Measurement();
    const auto before = allocations.load();
    constexpr auto total = MonitorProgrammeHistory::SourceCapacity + 10;
    for (std::uint32_t i = 0; i < total; ++i)
        Check(h.Append(static_cast<std::int64_t>(i) * 10000, 48, 48000, 2, 1, measured), "tiny-block source ring append");
    Small small{};
    h.Snapshot(1, 10000, small);
    Check((small.flags & FFF3FPProgrammeSourceTruncated) && !(small.flags & FFF3FPProgrammeHasValue) &&
        (small.flags & FFF3FPProgrammeFuturePending) && !small.evictedEntries && small.retainedEntries < 9000,
        "source cutoff eviction explicit independently from retained chart history");
    h.Snapshot(1, 110000, small);
    Check((small.flags & FFF3FPProgrammeHasValue) && small.value.firstPts100ns == 100000 &&
        small.value.end100ns == 110000, "source-ring binary search selects oldest retained exact cutoff after wrap");
    h.Snapshot(1, static_cast<std::int64_t>(total) * 10000, small);
    Check(small.value.end100ns == static_cast<std::int64_t>(total) * 10000 &&
        !(small.flags & FFF3FPProgrammeFuturePending), "source-ring wrap preserves newest exact cutoff");
    Check(allocations.load() == before, "source-ring wrap never allocates");
    h.Clear();
    h.Snapshot(1, 0, small);
    Check(!(small.flags & FFF3FPProgrammeSourceTruncated), "new media clears source eviction status");
}

void CoarsePartialAndTail() {
    MonitorProgrammeHistory h;
    auto measurement = Measurement(-19, -20, -3);
    Check(h.Append(0, 12000, 48000, 2, 1, measurement), "250 ms source block");
    std::array<Entry, 16> data{};
    auto p = Request();
    Check(h.Read(p, data.data()) && p.count == 3 && data[0].end100ns == 2500000 &&
        data[0].covered100ns == B && data[1].covered100ns == B && data[2].covered100ns == B / 2 &&
        (data[0].flags & FFF3FPHistoryCoarse) && (data[2].flags & FFF3FPHistoryPartial), "cross-bucket cutoff and explicit partial/coarse");
    Small s{};
    h.Snapshot(1, 2 * B, s);
    Check(!(s.flags & FFF3FPProgrammeHasValue), "coarse source snapshot not backdated to nominal bucket end");
    h.Snapshot(1, 2500000, s);
    Check(s.value.sequence == 3 && s.value.truePeakDbtp == -3, "coarse block available at actual end");
    measurement.truePeakDbtp = -1;
    Check(h.UpdateTailPeak(1, measurement), "EOS true-peak tail update accepted");
    h.Snapshot(1, 2500000, s);
    Check(s.value.sequence == 3 && s.value.end100ns == 2500000 && s.value.covered100ns == B / 2 &&
        s.value.truePeakDbtp == -1, "tail flush does not extend PCM coverage or sequence");
    Check(!h.UpdateTailPeak(2, measurement), "tail flush refuses stale segment");
    p = Request();
    p.afterSequence = 2;
    Check(h.Read(p, data.data()) && p.count == 1 && data[0].truePeakDbtp == -1, "live cursor rereads revised tail");
    Check(h.Append(2500000, 2400, 48000, 2, 1, Measurement(-18, -19, -5)), "fill partial tail");
    p = Request();
    Check(h.Read(p, data.data()) && p.count == 3 && data[2].covered100ns == B &&
        !(data[2].flags & FFF3FPHistoryPartial) && data[2].truePeakDbtp == -1, "bucket retains TP maximum and clears coverage partial");
    h.Snapshot(1, 2500000, s);
    Check(s.value.sequence == 3 && s.value.end100ns == 2500000 && s.value.truePeakDbtp == -1,
        "chart revision preserves previous exact source cutoff and flushed peak");
    h.Snapshot(1, 3 * B, s);
    Check(s.value.end100ns == 3 * B && !(s.value.valid & FFF3FPHistoryMomentaryValid), "sub-400 ms remains unmeasured");
    h.Clear(2);
    Check(h.Append(-B / 2, 4800, 48000, 2, 1, Measurement()), "negative media PTS supported");
    p = Request();
    Check(h.Read(p, data.data()) && p.count == 2 && data[0].bucketStart100ns == -B &&
        data[0].firstPts100ns == -B / 2 && data[0].end100ns == B / 2, "negative bucket floors toward minus infinity");
}

void SegmentsGapsAndInvalid() {
    MonitorProgrammeHistory h;
    for (int i = 0; i < 30; ++i) Check(Append(h, i * B), "seed continuous segment");
    Check(Append(h, 0, 2, Measurement(-10, -11, -1)), "seek preserves previous segment");
    Small s{};
    h.Snapshot(2, B / 2, s);
    Check(!(s.flags & FFF3FPProgrammeHasValue), "new segment never falls back to old overlapping PTS");
    h.Snapshot(2, B, s);
    Check(s.value.segment == 2 && s.value.sequence == 31 && s.value.valid == 4, "seek resets M/S coverage");
    h.Snapshot(1, 30 * B, s);
    Check(s.value.sequence == 30 && s.value.valid == 7, "old segment remains queryable");
    Check(!Append(h, B, 1), "regressing segment rejected");
    Check(h.Append(3 * B, 4800, 48000, 2, 2, Measurement(), 2), "gap and cumulative dropped blocks");
    h.Snapshot(2, 2 * B, s);
    Check(s.value.sequence == 31 && (s.flags & FFF3FPProgrammeGapAtPlayhead) &&
        (s.flags & FFF3FPProgrammeIncomplete) && s.droppedBlocks == 2, "gap query holds only prior value and marks missing coverage");
    h.Snapshot(2, 4 * B, s);
    Check((s.value.flags & (FFF3FPHistoryGapBefore | FFF3FPHistoryDropped | FFF3FPHistoryInvalid)) ==
        (FFF3FPHistoryGapBefore | FFF3FPHistoryDropped | FFF3FPHistoryInvalid) && s.value.valid == 4, "gap resets warmup, pending rejected input stays explicit");
    auto bad = Measurement();
    bad.momentaryLufs = (std::numeric_limits<float>::quiet_NaN)();
    Check(h.Append(4 * B, 4800, 48000, 2, 2, bad, 2), "bad measurement keeps coverage marker");
    h.Snapshot(2, 5 * B, s);
    Check(!s.value.valid && (s.value.flags & FFF3FPHistoryInvalid) && s.invalidBlocks == 2,
        "invalid measurement cannot masquerade as silence");
    Check(!h.Append(5 * B, 4800, 48000, 2, 2, Measurement(), 1), "drop counter regression rejected");
    Check(h.Append(5 * B, 4410, 44100, 2, 2, Measurement(), 2), "format change appends coverage");
    h.Snapshot(2, 6 * B, s);
    Check((s.value.flags & FFF3FPHistoryFormatChanged) && s.value.valid == 4, "format change forces new coverage window");
    Check(h.Append(6 * B, 4410, 44100, 2, 2, Measurement(), 2,
        FFF3FPHistoryGapBefore | FFF3FPHistoryPartial), "batch missing coverage marked");
    h.Snapshot(2, 7 * B, s);
    Check((s.value.flags & FFF3FPHistoryPartial) && s.value.valid == 4, "explicit source partial survives nominal full bucket");
    const auto invalids = s.invalidBlocks;
    Check(!h.Append(FFF3FP_MONITOR_HISTORY_NO_PTS, 1, 48000, 2, 2, Measurement(), 2) &&
        !h.Append((std::numeric_limits<std::int64_t>::max)(), 1, 48000, 2, 2, Measurement(), 2) &&
        !h.Append(7 * B, 0, 48000, 2, 2, Measurement(), 2) &&
        !h.Append(7 * B, 1, 0, 2, 2, Measurement(), 2), "invalid PTS and format rejected without unsafe arithmetic");
    h.Snapshot(2, 7 * B, s);
    Check(s.invalidBlocks == invalids + 4, "rejected coverage counted");
    h.Clear(8);
    h.Snapshot(2, 7 * B, s);
    Check(s.generation == 8 && s.retainedEntries == 0 && s.droppedBlocks == 0 && s.invalidBlocks == 0,
        "only explicit new-media Clear discards history/counters");
}

void PagingRingAndAllocation() {
    MonitorProgrammeHistory h(7);
    auto s = Measurement();
    const auto before = allocations.load();
    for (int i = 0; i < 9030; ++i) Check(h.Append(i * B, 4800, 48000, 2, 1, s), "ring append");
    Small small{};
    h.Snapshot(1, 9030 * B, small);
    Check(small.retainedEntries == 9000 && small.evictedEntries == 30 &&
        small.oldestSequence == 31 && small.newestSequence == 9030 &&
        (small.flags & FFF3FPProgrammeTruncated), "15 minute ring evicts oldest with coverage metadata");
    std::array<Entry, 64> entries{};
    auto p = Request(0);
    Check(h.Read(p, nullptr) && !p.count && (p.flags & FFF3FPHistoryPageMore), "metadata-only small buffer protocol");
    p = Request(64);
    p.afterSequence = 1;
    Check(h.Read(p, entries.data()) && (p.flags & FFF3FPHistoryCursorLost) && entries[0].sequence == 31,
        "overwritten cursor explicitly reported");
    p = Request(64);
    std::uint64_t last = 30;
    unsigned copied = 0;
    do {
        p.afterSequence = last;
        Check(h.Read(p, entries.data()), "paged read accepted");
        for (unsigned i = 0; i < p.count; ++i) {
            Check(entries[i].sequence == ++last && entries[i].size == 96 && entries[i].version == 1 &&
                entries[i].reserved == 0 && entries[i].reserved2 == 0, "stable sequence and entry ABI");
        }
        copied += p.count;
    } while (p.flags & FFF3FPHistoryPageMore);
    Check(copied == 9000 && last == 9030 && p.nextCursor == 9030, "pages cover all retained buckets without duplicates");
    p = Request(513);
    p.count = 999;
    Check(!h.Read(p, entries.data()) && p.count == 999, "oversized page rejected without touching output");
    p = Request(1);
    Check(!h.Read(p, nullptr), "nonzero capacity requires caller storage");
    p.size -= 8;
    Check(!h.Read(p, entries.data()), "old/small header rejected");
    p = Request(1);
    p.version = 2;
    Check(!h.Read(p, entries.data()), "unknown version rejected");
    Check(allocations.load() == before, "append/snapshot/paging perform no heap allocations");

    h.Clear();
    for (int i = 0; i < 4; ++i) Check(Append(h, i * B, 1), "page segment one");
    for (int i = 0; i < 4; ++i) Check(Append(h, i * B, 2), "page segment two");
    p = Request(2, 1);
    Check(h.Read(p, entries.data()) && p.count == 2 && p.throughSequence == 8, "segment-filtered first page");
    p.afterSequence = p.nextCursor;
    Check(Append(h, 4 * B, 2), "append while paging");
    Check(h.Read(p, entries.data()) && p.count == 2 && entries[0].segment == 1 &&
        entries[1].sequence == 4 && !(p.flags & FFF3FPHistoryPageMore), "retained through fence and segment bound");
    p = Request(16);
    p.throughSequence = 8;
    Check(h.Read(p, entries.data()) && p.count == 8 && p.newestSequence == 9,
        "throughSequence excludes newly appended records");
    h.Clear();
    Check(h.Append(0, 43248000, 48000, 2, 1, Measurement()), "oversized source block bounded to ring capacity");
    h.Snapshot(1, 901 * 10000000LL, small);
    Check(small.retainedEntries == 9000 && small.evictedEntries == 10 &&
        (small.value.flags & FFF3FPHistoryEntryTruncated), "oversized source explicitly truncated");
}

void NonIntegralRatesAndConcurrency() {
    for (const unsigned rate : {44100u, 48000u, 96000u}) {
        MonitorProgrammeHistory h;
        for (unsigned i = 0; i < 200; ++i) {
            const auto pts = static_cast<std::int64_t>(i) * 1024 * 10000000 / rate;
            Check(h.Append(pts, 1024, rate, 2, 1, Measurement()), "sample-rounded timestamp accepted");
        }
        Small s{};
        const auto playhead = 200LL * 1024 * 10000000 / rate;
        h.Snapshot(1, playhead, s);
        Check(!s.gapCount && !s.invalidBlocks && (!(s.flags & FFF3FPProgrammeHasValue) || s.value.end100ns <= playhead),
            "44.1/48/96 kHz rounding never exposes future measurement");
    }
    MonitorProgrammeHistory h;
    std::atomic<bool> done{}, bad{};
    std::jthread producer([&] {
        for (int i = 0; i < 20000; ++i) {
            if (!Append(h, (i % 1000) * B, 1 + i / 1000)) bad.store(true);
        }
        done.store(true);
    });
    std::array<std::jthread, 3> readers;
    for (auto& thread : readers) thread = std::jthread([&] {
        std::array<Entry, 32> entries{};
        do {
            auto p = Request(32);
            if (!h.Read(p, entries.data())) bad.store(true);
            for (unsigned i = 0; i < p.count; ++i) {
                if (entries[i].size != 96 || entries[i].version != 1 || entries[i].end100ns < entries[i].firstPts100ns ||
                    (i && entries[i].sequence != entries[i-1].sequence + 1)) bad.store(true);
            }
            Small s{};
            h.Snapshot(20, 500 * B, s);
            if ((s.flags & FFF3FPProgrammeHasValue) && (s.value.segment != 20 || s.value.end100ns > 500 * B)) bad.store(true);
        } while (!done.load());
    });
    producer.join();
    for (auto& thread : readers) thread.join();
    Check(!bad.load(), "single producer with three concurrent readers returns consistent snapshots/pages");
}
} // namespace

void* operator new(std::size_t size) {
    ++allocations;
    if (auto* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }

int main() {
    AlignmentAndWarmup();
    PlaybackAlignedLegacyLoudness();
    TerminalCutoffsAndHold();
    TerminalGapsAndValidity();
    TerminalRevocation();
    ContinuityGroupSegmentResolution();
    SegmentResolutionAfterSourceEviction();
    ConcurrentSegmentResolution();
    SameBucketSourceCutoffs();
    SourceRingEviction();
    CoarsePartialAndTail();
    SegmentsGapsAndInvalid();
    PagingRingAndAllocation();
    NonIntegralRatesAndConcurrency();
    std::printf("[programme-history] %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
