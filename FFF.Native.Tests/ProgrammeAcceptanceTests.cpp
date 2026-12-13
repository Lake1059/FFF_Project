// Standalone C++20 ownership/history regressions; no decoder or player build.
#include "3FP/Audio/MonitorProgrammeAcceptance.h"
#include "3FP/Audio/MonitorProgrammeHistory.h"

#include <cstdio>
#include <cstdlib>

namespace {
constexpr auto B = MonitorProgrammeHistory::Bucket;
using Snapshot = FFF3FPMonitorProgrammeSnapshot;
using Loudness = FFFPlayer::Spatial::LoudnessSnapshot;
int failures = 0;

void Check(const bool ok, const char* const message) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[programme-acceptance] FAIL: %s\n", message);
    }
}

Loudness Measurement(const float peak = -18.0f) {
    Loudness value{};
    value.valid = true;
    value.channelCount = 2;
    value.momentaryLufs = value.shortTermLufs = -30.0f;
    value.truePeakDbtp = value.maxTruePeakDbtp = peak;
    return value;
}

// Exercise the worker's ownership contract with the real bounded history. The
// bridge supplies revision-bearing tails; the latest adopted reference's Append
// result determines whether that revision may revise or seal a retained cutoff.
struct WorkerHistory {
    MonitorProgrammeHistory history;
    MonitorProgrammeAcceptance acceptance;

    bool Adopt(const std::int64_t pts, const std::uint64_t revision,
        const std::uint64_t segment = 1, const std::uint32_t frames = 4800) {
        const bool accepted = history.Append(pts, frames, 48000, 2, segment, Measurement());
        acceptance.Observe(accepted, revision, segment);
        return accepted;
    }

    bool Tail(const std::uint64_t revision, const std::uint64_t segment, const float peak) {
        return acceptance.Accepts(revision, segment) &&
            history.UpdateTailPeak(segment, Measurement(peak));
    }

    bool Seal(const std::uint64_t revision, const std::uint64_t segment) {
        return acceptance.Accepts(revision, segment) && history.MarkTerminal(segment);
    }

    Snapshot Read(const std::uint64_t segment, const std::int64_t clock) const {
        Snapshot value{};
        history.Snapshot(segment, clock, value);
        return value;
    }
};

void UntimedReferenceRevokesTailAndEos() {
    WorkerHistory worker;
    Check(worker.Adopt(0, 11), "timed source accepted");
    Check(worker.Tail(11, 1, -12), "old timed FIR tail may be adopted before untimed callback");
    Check(!worker.Adopt(FFF3FP_MONITOR_HISTORY_NO_PTS, 12), "untimed reference rejected by history");
    Check(!worker.Tail(12, 1, 5), "untimed loud peak cannot revise timed cutoff");
    Check(!worker.Tail(11, 1, 4), "rejection revokes even a stale matching timed tail");
    Check(!worker.Seal(12, 1) && !worker.Seal(11, 1), "EOS after rejection cannot seal retained timed source");
    const auto value = worker.Read(1, 2 * B);
    Check((value.flags & FFF3FPProgrammeHasValue) != 0, "timed source remains retained");
    Check((value.flags & FFF3FPProgrammeGapAtPlayhead) != 0, "EOS does not hide coverage gap after unknown source");
    Check(value.value.end100ns == B && value.value.truePeakDbtp == -12,
        "unknown source changes neither the exact cutoff nor its accepted timed peak");
}

void RejectedSameRevisionAlsoRevokes() {
    WorkerHistory worker;
    Check(worker.Adopt(0, 21), "first same-revision source accepted");
    Check(worker.Seal(21, 1), "genuine EOS initially seals accepted source");
    Check(!(worker.Read(1, 2 * B).flags & FFF3FPProgrammeGapAtPlayhead), "sealed cutoff holds past EOS");
    Check(!worker.Adopt(B, 21, 1, 0), "invalid geometry rejected without identity change");
    Check(!worker.Tail(21, 1, 3) && !worker.Seal(21, 1), "same-revision rejection revokes tail and terminal ownership");
    const auto value = worker.Read(1, 2 * B);
    Check((value.flags & FFF3FPProgrammeGapAtPlayhead) != 0, "rejected append revokes previous EOS seal");
    Check(value.value.truePeakDbtp == -18 && value.value.end100ns == B,
        "rejected same-revision block cannot alter retained cutoff");
}

void RevisionAndSegmentBothOwnTheTail() {
    WorkerHistory worker;
    Check(worker.Adopt(0, 31), "first identity accepted");
    Check(!worker.Tail(32, 1, 6) && !worker.Seal(32, 1), "current unaccepted meter cannot own older accepted history");
    Check(!worker.Tail(31, 2, 6) && !worker.Seal(31, 2), "revision match cannot cross a segment boundary");
    Check(worker.Tail(31, 1, -9), "matching accepted tail remains eligible");
    worker.acceptance.Reset();
    Check(!worker.Tail(31, 1, 6) && !worker.Seal(31, 1), "new group resets ownership even before next source");
    Check(worker.Read(1, B).value.truePeakDbtp == -9, "earlier accepted tail remains readable");
}

void KnownRecoveryMayStartBeforeOldPts() {
    WorkerHistory worker;
    Check(worker.Adopt(50 * B, 41), "old timed group accepted");
    Check(!worker.Adopt(FFF3FP_MONITOR_HISTORY_NO_PTS, 42, 2), "unknown transition is not an accepted source");
    worker.acceptance.Reset();
    Check(worker.Adopt(0, 43, 3), "known recovery accepted with regressed PTS in new group");
    Check(worker.history.ResolveSegment(3, 3, B) == 3, "new logical group resolves recovered timestamp directly");
    Check(!worker.Tail(41, 3, 7) && !worker.Seal(41, 3), "old revision cannot revise recovered source");
    Check(worker.Tail(43, 3, -6) && worker.Seal(43, 3), "recovered accepted source owns FIR tail and genuine EOS");
    const auto recovered = worker.Read(3, 3 * B);
    Check(!(recovered.flags & FFF3FPProgrammeGapAtPlayhead) && recovered.value.end100ns == B &&
        recovered.value.truePeakDbtp == -6, "EOS holds only recovered cutoff without extending coverage");
    const auto old = worker.Read(1, 51 * B);
    Check(old.value.segment == 1 && old.value.end100ns == 51 * B && old.value.truePeakDbtp == -18,
        "recovery leaves previous logical group's cutoff and peak intact");
}
}

int main() {
    UntimedReferenceRevokesTailAndEos();
    RejectedSameRevisionAlsoRevokes();
    RevisionAndSegmentBothOwnTheTail();
    KnownRecoveryMayStartBeforeOldPts();
    if (failures) return EXIT_FAILURE;
    std::puts("[programme-acceptance] all regressions passed");
    return EXIT_SUCCESS;
}
