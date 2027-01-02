// Pure unit tests for the video decode-skip policy (VideoSkipPolicy.h).
// No decoder, clock, or Windows API: EvaluateWindow takes the measured window
// evidence as plain structs, so every escalation/recovery/gating rule is checked
// deterministically here before the probe verifies the wiring in PlayerSession.

#include "3FP/Core/VideoSkipPolicy.h"

#include <cstdint>
#include <cstdio>
#include <string>

namespace {

int checks = 0;
int failures = 0;

void Check(bool value, const std::string& name) {
    ++checks;
    if (value) {
        std::printf("PASS %s\n", name.c_str());
    } else {
        ++failures;
        std::printf("FAIL %s\n", name.c_str());
    }
}

using namespace VideoSkipPolicy;

constexpr std::int64_t kClock = 20'000'000;      // 2 s
constexpr std::int64_t kFullVideo = 20'000'000;  // covers the whole clock
constexpr std::int64_t kBehindVideo = 15'000'000; // 75% of the clock

WindowInput HealthyInput(std::uint32_t rung = 0, std::uint32_t maxRung = MaxRung) {
    WindowInput in;
    in.rung = rung;
    in.maxRung = maxRung;
    in.decodedOutput = true;
    in.clockAdvanced = true;
    in.timelineMeasured = true;
    in.extensionsExhausted = true;
    in.clockDelta100ns = kClock;
    in.videoDelta100ns = kFullVideo;
    in.decodedDelta = 60;
    in.presentedDelta = 60;
    in.pipelineLateDelta = 0;
    in.syncLateDelta = 0;
    return in;
}

WindowInput SyncLossInput(std::uint32_t rung = 0, std::uint32_t maxRung = MaxRung) {
    auto in = HealthyInput(rung, maxRung);
    in.videoDelta100ns = kBehindVideo;
    in.syncLateDelta = 12;  // 12 / 60 = 20% of rendered pictures late
    return in;
}

WindowDecision Run(const WindowInput& in, WindowState& state) {
    const auto decision = EvaluateWindow(in, state);
    state.deficitWindows = decision.deficitWindows;
    state.healthyWindows = decision.healthyWindows;
    return decision;
}

}  // namespace

int main() {
    // --- Extension gate: pool / placement / threads / priority go first ---
    {
        WindowState state;
        auto in = SyncLossInput();
        in.extensionsExhausted = false;
        const auto d1 = Run(in, state);
        const auto d2 = Run(in, state);
        Check(d1.outcome == WindowOutcome::BlockedByExtensions, "gate blocks first deficit window");
        Check(!d1.escalated && d2.nextRung == 0, "gate never escalates while extensions remain");
        Check(d1.deficitWindows == 0 && d2.deficitWindows == 0, "gated windows bank no skip evidence");
        Check(d1.supplyDeficit && d1.syncLate && d1.decodeConfirmed, "gate still reports the measured sync loss");
    }

    // --- Escalation: two consecutive confirmed windows earn rung 1 ---
    {
        WindowState state;
        const auto in = SyncLossInput();
        const auto d1 = Run(in, state);
        Check(d1.outcome == WindowOutcome::Deficit && !d1.escalated && d1.nextRung == 0,
            "first sync-loss window does not escalate");
        Check(d1.deficitWindows == 1, "first deficit window counted");
        const auto d2 = Run(in, state);
        Check(d2.escalated && d2.nextRung == 1 && d2.deficitWindows == 0,
            "second consecutive sync-loss window escalates to rung 1");
        Check(d2.reason == ReasonDecode, "decode sync loss records decode reason");
    }

    // --- Hysteresis: one healthy window resets the deficit streak ---
    {
        WindowState state;
        const auto loss = SyncLossInput();
        auto healthy = HealthyInput();
        (void)Run(loss, state);
        const auto h = Run(healthy, state);
        Check(h.deficitWindows == 0 && h.healthyWindows == 0 && h.outcome == WindowOutcome::Healthy,
            "healthy window resets deficit streak at rung 0");
        const auto again = Run(loss, state);
        Check(!again.escalated && again.deficitWindows == 1, "deficit after healthy needs two windows again");
    }

    // --- Rung 1 -> 2 on continued sync loss ---
    {
        WindowState state;
        const auto in = SyncLossInput(1);
        (void)Run(in, state);
        const auto d2 = Run(in, state);
        Check(d2.escalated && d2.nextRung == 2 && d2.reason == ReasonDecode,
            "rung 1 escalates to rung 2 on sustained sync loss");
    }

    // --- Presentation-only evidence at rung 1 (no decode supply expectation) ---
    {
        WindowState state;
        auto in = HealthyInput(1);
        in.pipelineLateDelta = 12;  // 20% of decoded 60
        const auto d1 = Run(in, state);
        const auto d2 = Run(in, state);
        Check(d1.presentationConfirmed && !d1.decodeConfirmed, "rung 1 accepts presentation drops without supply deficit");
        Check(d2.escalated && d2.nextRung == 2 && d2.reason == ReasonPresentation,
            "rung 1 presentation drops escalate to rung 2");
    }

    // --- Rung 0 presentation drops alone do not escalate ---
    {
        WindowState state;
        auto in = HealthyInput(0);
        in.pipelineLateDelta = 30;  // lots of late drops, but decode has full supply
        const auto d1 = Run(in, state);
        const auto d2 = Run(in, state);
        Check(d1.outcome == WindowOutcome::Healthy && !d1.presentationConfirmed,
            "rung 0 ignores pipeline drops without supply deficit");
        Check(!d2.escalated && d2.nextRung == 0, "rung 0 stays put on presentation drops alone");
    }

    // --- Supply deficit alone without visible sync loss does not escalate ---
    {
        WindowState state;
        auto in = HealthyInput(0);
        in.videoDelta100ns = kBehindVideo;
        in.syncLateDelta = 0;
        const auto d1 = Run(in, state);
        const auto d2 = Run(in, state);
        Check(d1.supplyDeficit && !d1.decodeConfirmed && !d1.presentationConfirmed,
            "supply deficit requires measured sync loss");
        Check(!d2.escalated && d2.nextRung == 0, "demand shortfall without visible sync loss does not escalate");
    }

    // --- Supply deficit + pipeline-late drops confirms presentation at rung 0 ---
    {
        WindowState state;
        auto in = HealthyInput(0);
        in.videoDelta100ns = kBehindVideo;
        in.pipelineLateDelta = 12;
        const auto d1 = Run(in, state);
        const auto d2 = Run(in, state);
        Check(d1.presentationConfirmed && !d1.decodeConfirmed, "supply deficit enables presentation evidence at rung 0");
        Check(d2.escalated && d2.nextRung == 1 && d2.reason == ReasonPresentation,
            "supply deficit + pipeline drops escalate via presentation reason");
    }

    // --- Both decode and presentation confirmed record both reason bits ---
    {
        WindowState state;
        auto in = SyncLossInput(0);
        in.pipelineLateDelta = 12;
        (void)Run(in, state);
        const auto d2 = Run(in, state);
        Check(d2.escalated && d2.reason == (ReasonDecode | ReasonPresentation),
            "decode and presentation evidence together record both reason bits");
    }

    // --- Recovery: three healthy windows give one rung back ---
    {
        WindowState state;
        const auto in = HealthyInput(2);
        const auto h1 = Run(in, state);
        Check(!h1.recovered && h1.healthyWindows == 1 && h1.nextRung == 2,
            "first healthy window does not recover");
        const auto h2 = Run(in, state);
        Check(!h2.recovered && h2.healthyWindows == 2 && h2.nextRung == 2,
            "second healthy window does not recover");
        const auto h3 = Run(in, state);
        Check(h3.recovered && h3.nextRung == 1 && h3.healthyWindows == 0,
            "third healthy window steps rung 2 back to rung 1");
    }

    // --- Neutral windows preserve evidence (long-GOP keyframe-only rung) ---
    {
        WindowState state;
        state.deficitWindows = 1;
        state.healthyWindows = 2;
        auto empty = HealthyInput(2);
        empty.decodedOutput = false;
        empty.decodedDelta = 0;
        const auto n1 = Run(empty, state);
        Check(n1.outcome == WindowOutcome::Neutral && n1.healthyWindows == 2 && n1.deficitWindows == 1,
            "zero-decode window preserves recovery/deficit counters");
        auto starved = HealthyInput(2);
        starved.inputStarved = true;
        const auto n2 = Run(starved, state);
        Check(n2.outcome == WindowOutcome::Neutral && n2.healthyWindows == 2 && n2.deficitWindows == 1,
            "input-starved window preserves counters");
        auto noClock = HealthyInput(2);
        noClock.clockAdvanced = false;
        const auto n3 = Run(noClock, state);
        Check(n3.outcome == WindowOutcome::Neutral && n3.healthyWindows == 2,
            "stalled clock window preserves counters");
        auto noTimeline = HealthyInput(2);
        noTimeline.timelineMeasured = false;
        const auto n4 = Run(noTimeline, state);
        Check(n4.outcome == WindowOutcome::Neutral && n4.healthyWindows == 2,
            "unmeasured timeline window preserves counters");
        const auto h = Run(HealthyInput(2), state);
        Check(h.recovered && h.nextRung == 1, "healthy window after neutral windows completes recovery");
    }

    // --- Max rung cap ---
    {
        WindowState state;
        const auto in = SyncLossInput(1, 1);
        (void)Run(in, state);
        const auto d2 = Run(in, state);
        Check(!d2.escalated && d2.nextRung == 1 && d2.deficitWindows == 0,
            "maxRung=1 never escalates to rung 2");
        Check(d2.outcome == WindowOutcome::Deficit && d2.decodeConfirmed,
            "maxRung=1 still classifies the confirmed deficit");
    }
    {
        WindowState state;
        const auto in = SyncLossInput(2, 2);
        (void)Run(in, state);
        const auto d2 = Run(in, state);
        Check(!d2.escalated && d2.nextRung == 2, "rung 2 never escalates past max");
    }

    // --- Recovery counters reset on deficit ---
    {
        WindowState state;
        state.healthyWindows = 2;
        const auto d = Run(SyncLossInput(1), state);
        Check(d.outcome == WindowOutcome::Deficit && d.healthyWindows == 0 && d.deficitWindows == 1,
            "deficit window clears healthy recovery progress");
    }
    {
        WindowState state;
        state.healthyWindows = 2;
        auto in = SyncLossInput(1);
        in.extensionsExhausted = false;
        const auto d = Run(in, state);
        Check(d.outcome == WindowOutcome::BlockedByExtensions && d.healthyWindows == 0,
            "gated window clears healthy progress but banks no deficit");
    }

    // --- Extension availability combinations ---
    {
        ExtensionAvailability gpu;
        gpu.softwareDecode = false;
        gpu.threadRoom = true;
        gpu.poolClimbPending = true;
        gpu.placementSpill = true;
        gpu.priorityPending = true;
        Check(ExtensionsMechanicallyExhausted(gpu), "hardware decode has no software extensions (exhausted)");
        Check(!ExtensionsExhausted(gpu), "hardware decode skip still requires the proof latch");
        gpu.extensionProofConfirmed = true;
        Check(ExtensionsExhausted(gpu), "hardware decode skip opens once the proof latch completes");

        ExtensionAvailability pool;
        pool.softwareDecode = true;
        pool.poolClimbPending = true;
        Check(!ExtensionsMechanicallyExhausted(pool), "pending pool climb blocks skip");

        ExtensionAvailability threads;
        threads.softwareDecode = true;
        threads.threadRoom = true;
        Check(!ExtensionsMechanicallyExhausted(threads), "adaptive thread room blocks skip");

        ExtensionAvailability failedThreads = threads;
        failedThreads.threadClimbFailed = true;
        Check(ExtensionsMechanicallyExhausted(failedThreads), "failed thread climb no longer blocks skip");

        ExtensionAvailability spill;
        spill.softwareDecode = true;
        spill.placementSpill = true;
        Check(!ExtensionsMechanicallyExhausted(spill), "available placement spill blocks skip");

        ExtensionAvailability boost;
        boost.softwareDecode = true;
        boost.placementBoost = true;
        Check(!ExtensionsMechanicallyExhausted(boost), "available placement boost blocks skip");

        ExtensionAvailability priority;
        priority.softwareDecode = true;
        priority.priorityPending = true;
        Check(!ExtensionsMechanicallyExhausted(priority), "pending priority overlay blocks skip");

        ExtensionAvailability none;
        none.softwareDecode = true;
        Check(ExtensionsMechanicallyExhausted(none), "software decode with all concrete moves spent is mechanically exhausted");
        Check(!ExtensionsExhausted(none), "software skip still requires the multi-window proof latch");
        none.extensionProofConfirmed = true;
        Check(ExtensionsExhausted(none), "software skip opens only with proof plus all moves spent");

        ExtensionAvailability proofWithThreadRoom = none;
        proofWithThreadRoom.threadRoom = true;
        Check(!ExtensionsExhausted(proofWithThreadRoom), "stale proof cannot bypass a newly available thread rung");

        ExtensionAvailability proofWithPool = none;
        proofWithPool.poolClimbPending = true;
        Check(!ExtensionsExhausted(proofWithPool), "stale proof cannot bypass a pending pool climb");

        Check(ExtensionProofWindows == 2, "extension proof requires two consecutive completed windows");
    }

    // --- Threshold helpers ---
    {
        Check(SyncLateShareConfirmed(12, 60) && !SyncLateShareConfirmed(11, 60),
            "sync-late share uses >= 20% of rendered pictures");
        Check(SyncLateShareConfirmed(3, 10) && !SyncLateShareConfirmed(2, 10),
            "sync-late share has a 3-frame floor");
        Check(!SyncLateShareConfirmed(5, 0), "sync-late share rejects zero rendered frames");
        Check(PresentationDropsConfirmed(12, 60) && !PresentationDropsConfirmed(11, 60),
            "presentation drops use >= 20% of decoded pictures");
        Check(PresentationDropsConfirmed(3, 10) && !PresentationDropsConfirmed(2, 10),
            "presentation drops have a 3-frame floor");
        Check(!PresentationDropsConfirmed(5, 0), "presentation drops reject zero decoded frames");
    }
    {
        Check(DecodeSupplyDeficit(kClock, 18'900'000, true), "75-95% clock coverage is a supply deficit");
        Check(!DecodeSupplyDeficit(kClock, 19'200'000, true), ">= 95% clock coverage is not a supply deficit");
        Check(!DecodeSupplyDeficit(kClock, 15'000'000, false), "unmeasured timeline never reports deficit");
        Check(!DecodeSupplyDeficit(0, 15'000'000, true), "zero clock progress never reports deficit");
        Check(!DecodeSupplyDeficit(kClock, -1, true), "negative PTS progress never reports deficit");
    }

    std::printf("checks=%d failures=%d\n", checks, failures);
    return failures == 0 ? 0 : 1;
}