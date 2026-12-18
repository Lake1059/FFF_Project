#include "3FP/Render/VrrPolicy.h"
#include <cstdio>
#include <limits>

using namespace FFFVrrPolicy;

constexpr auto driverActive = Known | Possible | DriverRequested | DriverEnabled | InMode;
static_assert(Classify(0) == FFF3FP_VRR_STATE_UNKNOWN);
static_assert(Classify(DriverEnabled | InMode) == FFF3FP_VRR_STATE_UNKNOWN);
static_assert(Classify(Known) == FFF3FP_VRR_STATE_UNSUPPORTED);
static_assert(Classify(Known | OsKnown) == FFF3FP_VRR_STATE_UNSUPPORTED);
static_assert(Classify(driverActive | OsKnown) == FFF3FP_VRR_STATE_ACTIVE);
static_assert(Classify(Known | Possible | OsKnown | OsOn) == FFF3FP_VRR_STATE_ACTIVE);
static_assert(Classify(driverActive & ~InMode) == FFF3FP_VRR_STATE_ACTIVE);
static_assert(Classify(Known | Possible | OsKnown | OsOn) != FFF3FP_VRR_STATE_ACTIVE ||
    GenericPathReady(Known | Possible | OsKnown | OsOn));
static_assert(Classify(driverActive & ~DriverRequested) == FFF3FP_VRR_STATE_DRIVER_OFF);
static_assert(Classify(driverActive & ~DriverEnabled) == FFF3FP_VRR_STATE_DRIVER_OFF);
static_assert(Classify(driverActive) == FFF3FP_VRR_STATE_ACTIVE);
static_assert(Classify(driverActive | OsKnown | OsOn) == FFF3FP_VRR_STATE_ACTIVE);
static_assert(DriverPathReady(driverActive & ~InMode));
static_assert(GenericPathReady(Known | Possible | OsKnown | OsOn));
static_assert(VariableRefreshPathReady(driverActive & ~InMode));
static_assert(VariableRefreshPathReady(Known | Possible | OsKnown | OsOn));
static_assert(!VariableRefreshPathReady(Known | Possible));

int main() {
    int failures = 0;
    const auto check = [&](const bool passed, const char* message) {
        std::printf("%s %s\n", passed ? "PASS" : "FAIL", message);
        if (!passed) ++failures;
    };
    constexpr std::int64_t frequency = 10000000;
    check(WatchdogSampleHealthy(1, 1, 166667, frequency, 144.0), "following VRR sample is healthy");
    check(WatchdogSampleHealthy(2, 1, 138889, frequency, 144.0), "plausible fixed-refresh sample remains observable");
    check(WatchdogSampleHealthy(0, 1, 166667, frequency, 144.0), "stalled refresh count is observable with progressing present/QPC sample");
    check(!WatchdogSampleHealthy(1, 0, 166667, frequency, 144.0), "duplicate present statistics are ignored");
    check(!WatchdogSampleHealthy(1, 1, 0, frequency, 144.0), "stale sync QPC is ignored");
    check(!WatchdogSampleHealthy(-1, 1, 166667, frequency, 144.0), "counter wrap/discontinuity is ignored");
    check(!WatchdogSampleHealthy(65600000, 4600, 166667, frequency, 144.0), "bad count ratio is ignored");
    check(!WatchdogSampleHealthy(1000000, 500000, 166667, frequency, 144.0), "correlated corrupt counters cannot pass on ratio alone");
    check(!WatchdogSampleHealthy(1, 1, 166667, 0, 144.0), "missing QPC frequency is ignored");
    check(!WatchdogSampleHealthy(1, 1, 166667, frequency, 0.0), "missing panel cadence is ignored");
    check(!WatchdogSampleHealthy(1, 1, 166667, frequency,
        (std::numeric_limits<double>::infinity)()), "non-finite panel cadence is ignored");
    check(!WatchdogSampleHealthy((std::numeric_limits<std::int64_t>::max)(),
        (std::numeric_limits<std::int64_t>::max)(), 1, frequency, 144.0),
        "extreme counters are rejected without integer multiplication overflow");
    return failures ? 1 : 0;
}
