#pragma once

#include "3FP/Api/FFF.Player.AudioPassthrough.h"

#include <cstdint>

namespace FFFPlayer::Spatial {

// Pure transport policy. The kernel owns the endpoint decision; modules own
// authorization and bitstream semantics. Keeping the invariant here makes the
// rule testable without a device: a passthrough plan is legal only on an
// exclusive endpoint, because IEC 61937 bursts must own the WASAPI period.
enum class AudioTransport : std::uint32_t {
    Shared = 0,
    Exclusive = 1,
};

enum class AudioOutputRoute : std::uint32_t {
    Locked = 0,
    NativePcm,
    ModuleInput,
    ModulePreSpatialized,
    Passthrough,
};

struct AudioOutputPlan {
    AudioTransport transport = AudioTransport::Shared;
    AudioOutputRoute route = AudioOutputRoute::Locked;
};

constexpr bool IsValid(const AudioOutputPlan& plan) noexcept {
    if (plan.route == AudioOutputRoute::Passthrough)
        return plan.transport == AudioTransport::Exclusive;
    return true;
}

constexpr bool CanUsePassthrough(const bool exclusive, const bool tableInstalled,
    const std::uint32_t mode, const std::uint32_t codecId) noexcept {
    return exclusive && tableInstalled && mode != FFF3FP_PT_MODE_OFF &&
        codecId != FFF3FP_PT_CODEC_NONE;
}

// Try FFmpeg after both module routes. Only lock once basic decode fails too.
constexpr AudioOutputRoute LicensedFallbackRoute(const bool moduleInput,
    const bool modulePcm, const bool nativePcmAvailable = true) noexcept {
    if (moduleInput) return AudioOutputRoute::ModuleInput;
    if (modulePcm) return AudioOutputRoute::ModulePreSpatialized;
    return nativePcmAvailable ? AudioOutputRoute::NativePcm : AudioOutputRoute::Locked;
}

// FORCE is all-or-nothing, except when the host explicitly leaves the route
// (mode OFF). A strict failure stops the track; AUTO always tries PCM fallback.
constexpr bool IsStrictPassthroughFailure(const std::uint32_t mode,
    const bool explicitLeave) noexcept {
    return mode == FFF3FP_PT_MODE_FORCE && !explicitLeave;
}

} // namespace FFFPlayer::Spatial
