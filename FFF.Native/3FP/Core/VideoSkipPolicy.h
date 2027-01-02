#pragma once

#include <algorithm>
#include <cstdint>

// Pure policy boundary for the video decode-skip ladder. PlayerSession owns the
// measurement plumbing (window timers, PTS accumulators, decoder context), while
// the decision rules live here so they can be unit-tested without a decoder or an
// output window.
//
// Ordering rule: on software decode the cheaper load responses -- the look-ahead
// pool, CPU placement, the adaptive worker ladder and the priority overlay -- get
// first refusal. The skip ladder may only escalate when none of those extensions
// can still make progress. Hardware decode has no software extension ladder of its
// own, but it still must pass the same multi-window proof latch before a skip rung
// is allowed; a transient GPU stutter must not open the gate directly.
namespace VideoSkipPolicy {

inline constexpr std::uint32_t MaxRung = 2;              // 0 = all, 1 = drop non-ref, 2 = keyframes only
inline constexpr std::int64_t Window100ns = 20'000'000;  // 2 s evaluation window
inline constexpr std::uint64_t PresentationDropMin = 3;
inline constexpr std::uint64_t PresentationDropDivisor = 5;  // >= 20% of decoded frames
// Decoded picture timeline must cover at least this share of the playback clock
// across the window before it is considered to be keeping up. Shared with the
// software load analyzer so the extension ladders and the skip ladder agree on
// what "the decoder is behind" means.
inline constexpr double SupplyShare = 0.95;
inline constexpr std::uint32_t ReasonDecode = 1u << 0;
inline constexpr std::uint32_t ReasonPresentation = 1u << 1;
inline constexpr std::uint32_t RecoverWindows = 3;       // healthy windows before giving one rung back
inline constexpr std::uint32_t EscalateWindows = 2;      // consecutive deficit windows that earn a rung
// A load window may only declare the software extensions exhausted after this many
// consecutive completed windows ending with no extension action and no room left:
// one window is usually the tail of an extension that was just applied, not proof
// that the pool/worker ladders failed to solve the pressure.
inline constexpr std::uint32_t ExtensionProofWindows = 2;
inline constexpr double KeyframeRateFloor = 4.0;         // NONKEY is a slideshow; only at 4x+

inline bool SyncLateShareConfirmed(const std::uint64_t syncLate,
                                   const std::uint64_t rendered) noexcept {
    if (rendered == 0 || syncLate == 0) return false;
    const auto threshold = (std::max)(PresentationDropMin,
        rendered / PresentationDropDivisor);
    return syncLate >= threshold;
}

inline bool PresentationDropsConfirmed(const std::uint64_t pipelineLate,
                                       const std::uint64_t decoded) noexcept {
    if (decoded == 0 || pipelineLate == 0) return false;
    const auto threshold = (std::max)(PresentationDropMin,
        decoded / PresentationDropDivisor);
    return pipelineLate >= threshold;
}

inline bool DecodeSupplyDeficit(const std::int64_t clockDelta100ns,
                                const std::int64_t videoDelta100ns,
                                const bool measured) noexcept {
    if (!measured || clockDelta100ns <= 0 || videoDelta100ns < 0) return false;
    return static_cast<double>(videoDelta100ns) <
        static_cast<double>(clockDelta100ns) * SupplyShare;
}

struct ExtensionAvailability {
    bool softwareDecode = false;
    bool threadRoom = false;
    bool threadClimbFailed = false;
    bool poolClimbPending = false;
    bool placementSpill = false;
    bool placementBoost = false;
    bool priorityPending = false;
    // Set by EvaluateDecoderLoad only after completed load windows proved that no
    // extension route can keep up (software ladders exhausted, or the GPU route
    // stayed behind with no extension path).
    bool extensionProofConfirmed = false;
};

// All concrete extension moves are spent or unavailable right now. This alone is
// not enough for the skip ladder: it must also be backed by the multi-window proof
// (extensionProofConfirmed) so a transient ceiling reached during startup or a seek
// does not open the skip gate.
inline bool ExtensionsMechanicallyExhausted(const ExtensionAvailability& availability) noexcept {
    if (!availability.softwareDecode) return true;
    if (availability.poolClimbPending) return false;
    if (availability.threadRoom && !availability.threadClimbFailed) return false;
    if (availability.placementSpill || availability.placementBoost) return false;
    if (availability.priorityPending) return false;
    return true;
}

inline bool ExtensionsExhausted(const ExtensionAvailability& availability) noexcept {
    // Both decode routes need the completed-window proof: software proves its
    // pool/placement/worker ladders are spent, hardware proves the GPU route itself
    // stayed behind across the same proof windows instead of reacting to one spike.
    if (!availability.extensionProofConfirmed) return false;
    return ExtensionsMechanicallyExhausted(availability);
}

struct WindowInput {
    std::uint32_t rung = 0;
    std::uint32_t maxRung = MaxRung;
    bool inputStarved = false;
    bool decodedOutput = false;
    bool clockAdvanced = false;
    bool timelineMeasured = false;
    bool extensionsExhausted = false;
    std::int64_t clockDelta100ns = 0;
    std::int64_t videoDelta100ns = 0;
    std::uint64_t decodedDelta = 0;
    std::uint64_t presentedDelta = 0;
    std::uint64_t pipelineLateDelta = 0;
    std::uint64_t syncLateDelta = 0;
};

struct WindowState {
    std::uint32_t deficitWindows = 0;
    std::uint32_t healthyWindows = 0;
};

enum class WindowOutcome {
    Neutral,            // insufficient / disrupted evidence; counters preserved
    Healthy,            // decoder kept sync; may advance recovery
    Deficit,            // sync loss confirmed; may advance escalation
    BlockedByExtensions // sync loss seen, but cheaper extensions still have work to do
};

struct WindowDecision {
    WindowOutcome outcome = WindowOutcome::Neutral;
    std::uint32_t nextRung = 0;
    std::uint32_t reason = 0;
    std::uint32_t deficitWindows = 0;
    std::uint32_t healthyWindows = 0;
    bool escalated = false;
    bool recovered = false;
    bool supplyDeficit = false;
    bool syncLate = false;
    bool decodeConfirmed = false;
    bool presentationConfirmed = false;
};

inline WindowDecision EvaluateWindow(const WindowInput& input,
                                     const WindowState& state) noexcept {
    WindowDecision decision;
    decision.nextRung = input.rung;
    decision.deficitWindows = state.deficitWindows;
    decision.healthyWindows = state.healthyWindows;

    // Zero decode output is normal on the keyframe-only rung between sparse
    // keyframes. Input starvation and a clock that has not started yet likewise
    // say nothing about decoder capacity. Preserve the counters and let the next
    // measured window continue where this one left off.
    if (!input.decodedOutput || !input.clockAdvanced || input.inputStarved ||
        !input.timelineMeasured) {
        decision.outcome = WindowOutcome::Neutral;
        return decision;
    }

    decision.supplyDeficit = DecodeSupplyDeficit(
        input.clockDelta100ns, input.videoDelta100ns, true);
    decision.syncLate = SyncLateShareConfirmed(input.syncLateDelta, input.presentedDelta);
    // A decode bottleneck needs both facts: the decoded timeline is behind the
    // clock and the late output actually reached the screen (queue-empty lateness
    // counts here, unlike the drop-only evidence). Demand shortfall without a
    // visible sync loss is left to pacing/extensions rather than escalating.
    decision.decodeConfirmed = decision.supplyDeficit && decision.syncLate;
    // Presentation-only evidence escalates once a skip rung is already active:
    // rung 1's reference-only output is intentionally below full demand, so the
    // supply check no longer applies there. At rung 0 it still requires supply
    // deficit, otherwise an upload/panel problem would trigger decoding skips.
    decision.presentationConfirmed = PresentationDropsConfirmed(
        input.pipelineLateDelta, input.decodedDelta) &&
        (input.rung > 0 || decision.supplyDeficit);

    const bool deficit = decision.decodeConfirmed || decision.presentationConfirmed;
    if (deficit) {
        decision.healthyWindows = 0;
        if (!input.extensionsExhausted) {
            // Cheaper responses still have room or an action in flight; do not
            // bank skip evidence that could fire before they are measured.
            decision.outcome = WindowOutcome::BlockedByExtensions;
            decision.deficitWindows = 0;
            return decision;
        }
        ++decision.deficitWindows;
        if (decision.deficitWindows >= EscalateWindows) {
            decision.deficitWindows = 0;
            if (input.rung < input.maxRung) {
                decision.escalated = true;
                decision.nextRung = input.rung + 1;
                decision.reason = (decision.decodeConfirmed ? ReasonDecode : 0u) |
                                  (decision.presentationConfirmed ? ReasonPresentation : 0u);
            }
        }
        decision.outcome = WindowOutcome::Deficit;
        return decision;
    }

    decision.deficitWindows = 0;
    if (input.rung > 0) {
        ++decision.healthyWindows;
        if (decision.healthyWindows >= RecoverWindows) {
            decision.healthyWindows = 0;
            decision.recovered = true;
            decision.nextRung = input.rung - 1;
        }
    } else {
        decision.healthyWindows = 0;
    }
    decision.outcome = WindowOutcome::Healthy;
    return decision;
}

}  // namespace VideoSkipPolicy