#pragma once

#include "3FP/Api/FFF.Player.Api.h"
#include <cmath>
#include <cstdint>

namespace FFFVrrPolicy {
enum CapabilityBit : std::uint32_t {
    Known = 1u << 0, Possible = 1u << 1, DriverRequested = 1u << 2,
    DriverEnabled = 1u << 3, InMode = 1u << 4, OsKnown = 1u << 5,
    OsOn = 1u << 6,
};

// The driver reports `InMode` only after it has seen a variable-refresh
// present.  Using that bit as a prerequisite for the first present creates a
// circular gate: the application never sends the first tearing present, so
// the driver can never enter VRR mode.  The two predicates below therefore
// describe *routes that are safe to start*, not a retrospective measurement
// of the last scanout.
constexpr bool DriverPathReady(const std::uint32_t bits) noexcept {
    constexpr auto required = Known | Possible | DriverRequested | DriverEnabled;
    return (bits & required) == required;
}

// Generic Windows VRR is only trusted when Windows explicitly reports its
// variable-refresh switch on and the display capability probe says the
// output can do it.  DXGI tearing support alone is not enough: fixed-refresh
// panels also commonly report that capability, and blindly presenting with
// ALLOW_TEARING would visibly tear on them.
constexpr bool GenericPathReady(const std::uint32_t bits) noexcept {
    constexpr auto required = Known | Possible | OsKnown | OsOn;
    return (bits & required) == required;
}

// Driver-managed G-SYNC/G-SYNC Compatible has priority over the generic OS
// route.  Both routes use the same DXGI Present contract once selected.
constexpr bool VariableRefreshPathReady(const std::uint32_t bits) noexcept {
    return DriverPathReady(bits) || GenericPathReady(bits);
}

constexpr std::uint32_t Classify(const std::uint32_t bits) noexcept {
    if (!(bits & Known)) return FFF3FP_VRR_STATE_UNKNOWN;
    if (!(bits & Possible)) return FFF3FP_VRR_STATE_UNSUPPORTED;
    // Prefer the driver-managed route.  `InMode` is deliberately not part of
    // readiness; it is a result of the first Present, not a prerequisite for
    // issuing one.
    if (DriverPathReady(bits)) return FFF3FP_VRR_STATE_ACTIVE;
    if ((bits & OsKnown) && !(bits & OsOn)) return FFF3FP_VRR_STATE_OS_OFF;
    return GenericPathReady(bits) ? FFF3FP_VRR_STATE_ACTIVE : FFF3FP_VRR_STATE_DRIVER_OFF;
}

// Count ratios alone accept corrupt streams when both counters jump together.
// Require progressing present/QPC counters and physically plausible rates.
// A stalled sync counter is a watchdog verdict, not an unhealthy sample.
inline bool WatchdogSampleHealthy(const std::int64_t syncDelta,
    const std::int64_t presentDelta, const std::int64_t qpcDelta,
    const std::int64_t qpcFrequency, const double declaredHz) noexcept {
    if (syncDelta < 0 || presentDelta <= 0 || qpcDelta <= 0 || qpcFrequency <= 0 ||
        !std::isfinite(declaredHz) || declaredHz <= 0.0) return false;
    const auto sync = static_cast<double>(syncDelta);
    const auto presents = static_cast<double>(presentDelta);
    const auto elapsed = static_cast<double>(qpcDelta) / static_cast<double>(qpcFrequency);
    return sync <= 4.0 * presents && sync <= elapsed * declaredHz * 4.0 + 2.0 &&
        presents <= elapsed * declaredHz * 4.0 + 2.0;
}
}
