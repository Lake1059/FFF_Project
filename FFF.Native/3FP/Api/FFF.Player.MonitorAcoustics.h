#pragma once
#include <cstddef>
#include <cstdint>

// Additive fixed-width ABI. This controls the monitor spatial path only; it
// never changes the authored Programme reference or the existing spatial v2 ABI.
#define FFF3FP_MONITOR_ACOUSTICS_VERSION 1u
#define FFF3FP_MONITOR_ACOUSTICS_PATH 1024u
#define FFF3FP_MONITOR_ACOUSTICS_REASON 256u

struct FFF3FPMonitorAcousticsConfig {
    std::uint32_t size, version, generation, requestId;
    std::uint32_t sofaEnabled, reserved[3];
    // Finite manual listener pose: yaw/pitch/roll each in [-180,180].
    // +yaw turns right, +pitch looks up, +roll tilts the right ear down.
    float yawDegrees, pitchDegrees, rollDegrees;
    std::uint32_t reservedRotation;
    // NUL-terminated UTF-16 absolute local drive path to a .sofa file. An empty
    // path is allowed only with sofaEnabled=0. File loading is a worker action.
    std::uint16_t sofaPath[FFF3FP_MONITOR_ACOUSTICS_PATH];
};

struct FFF3FPMonitorAcousticsSnapshot {
    std::uint32_t size, version, generation, requestId;
    // requestId/config are the latest accepted request. appliedRequest is the
    // last successful worker application; it does not claim SOFA was audible.
    // A queued replacement may differ from both the preparing and applied IDs.
    std::uint32_t appliedRequest, preparingRequest, failedRequest, sofaRequested;
    // sofaRequested is the latest requested enable flag. These three flags,
    // sampleRate and pose describe the currently published runtime state, even
    // while a replacement is queued or a replacement has failed. Active means
    // the last adopted block used SOFA; ready alone is never proof of that.
    std::uint32_t sofaReady, sofaActive, sofaReprepareRequired, sampleRate;
    float yawDegrees, pitchDegrees, rollDegrees;
    std::uint32_t reserved;
    // NUL-terminated UTF-8. A failure of the latest request remains visible
    // across runtime publications; otherwise this reports the current node.
    char reason[FFF3FP_MONITOR_ACOUSTICS_REASON];
};

static_assert(sizeof(FFF3FPMonitorAcousticsConfig) == 2096);
static_assert(offsetof(FFF3FPMonitorAcousticsConfig, sofaPath) == 48);
static_assert(sizeof(FFF3FPMonitorAcousticsSnapshot) == 320);
static_assert(offsetof(FFF3FPMonitorAcousticsSnapshot, reason) == 64);
