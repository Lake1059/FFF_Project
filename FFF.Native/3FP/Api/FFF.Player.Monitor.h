#pragma once
#include <cstdint>

// Additive ABI; independent of the v2 spatial snapshot. Index masks always
// refer to physical interleaved PCM order, never to scene element IDs.
#define FFF3FP_MONITOR_VERSION 1u
#define FFF3FP_MONITOR_CHANNELS 24u
struct FFF3FPMonitorCommand {
    std::uint32_t size, version, generation, requestId;
    // 1 = replace audition settings, 2 = reset meters, 3 = subscribe (value 0/1),
    // 4 = target (0 auto / 1 speakers / 2 headphones), 5 = clear audition,
    // 6 = immediate CUT (value 0/1). CUT is never cleared by a preset.
    // 7 = bypass audition mode/solo/mute/DIM (value 0/1), preserving settings.
    // In the player it also bypasses the prepared device monitor processor.
    // CUT and the player master volume/mute remain active.
    std::uint32_t action, value;
    std::uint32_t mode; // 0 normal, 1 left, 2 right, 3 mid, 4 side, 5 swap, 6 mono
    std::uint32_t soloMask, muteMask;
    float dimDb; // 0 = off, otherwise -60..0 dB
};
struct FFF3FPMonitorSnapshot {
    std::uint32_t size, version, generation, requestId;
    std::uint32_t route; // 0 offline, 1 PCM, 2 encoded passthrough, 3 unsupported PCM
    std::uint32_t channels, sampleRate, channelMask, target;
    std::uint32_t mode, soloMask, muteMask;
    float dimDb;
    std::uint32_t cut, testing, running, subscribed, sequence;
    std::uint32_t programmeChannels, programmeRate;
    float momentary, shortTerm, integrated, rangeLu, maxTruePeak;
    float peak[FFF3FP_MONITOR_CHANNELS], rms[FFF3FP_MONITOR_CHANNELS], hold[FFF3FP_MONITOR_CHANNELS];
    std::uint32_t clips, endpointKeyLo, endpointKeyHi, appliedRequest, testAllowed;
};
// Independent readback: requested settings may be queued ahead of the device.
// effectiveBypassed/appliedRequest describe a successful submission in the
// current segment; both are zero until that segment has submitted a block.
// appliedRequest is also zero when a newer request raced that packet's fixed
// bypass state: effectiveBypassed still describes the actual submitted packet.
// The v1 snapshot above continues to expose the preserved audition settings.
struct FFF3FPMonitorBypassState {
    std::uint32_t size, version, generation, requestId;
    std::uint32_t appliedRequest, bypassed, effectiveBypassed, reserved;
};
static_assert(sizeof(FFF3FPMonitorCommand) == 40);
static_assert(sizeof(FFF3FPMonitorSnapshot) == 408);
static_assert(sizeof(FFF3FPMonitorBypassState) == 32);
