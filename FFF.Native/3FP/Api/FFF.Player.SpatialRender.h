// Kernel-native spatial *render* tuning surface. Additive to
// FFF.Player.Spatial.h, which describes the scene the body renders.
//
// The unified engine owns the only render graph. This header is the narrow
// window the host may use to read and write the post-stage parameters that are
// legitimately its business:
//   - bass management (enable / crossover / LFE send)
//   - programme limiter (enable / threshold / release)
//   - built-in parametric HRTF (head width / ear height / ITD / brightness /
//     crossfeed)
//   - master trim
//
// Endpoint geometry (sample rate, channel count, headphone) is deliberately not
// here: it is derived from the active WASAPI endpoint and stays with
// PlayerSession. Dolby/DTS stay out as well; a licensed module never renders
// through this surface.
//
// Every structure is plain-old-data with a size/version pair so a host built
// against an older header can still call the exports after a field is appended.

#pragma once

#include <cstdint>

#define FFF3FP_SPATIAL_RENDER_API_VERSION 1u

struct FFF3FPSpatialRenderConfig {
    std::uint32_t size;
    std::uint32_t version;
    float masterGainDb;           // -96..+24
    float hrtfHeadWidthScale;     // 0.5..2.0 (1 = average adult head)
    float hrtfEarHeight;          // -1..+1 (negative = ears below the canal axis)
    float hrtfItdScale;           // 0.5..2.0 (1 = 0.65 ms at hard left/right)
    float hrtfBrightnessDb;       // -24..+24 (pinna shelf above the shadow LP)
    float hrtfCrossfeed;          // 0..0.5 (0 = discrete, 0.5 = nearly mono)
    std::uint32_t bassManagement; // 0/1
    float bassCrossoverHz;        // 20..400
    float bassGainDb;             // -24..+24 on the LFE send
    std::uint32_t limiter;        // 0/1
    float limiterThresholdDb;     // -60..0
    float limiterReleaseMs;       // 1..1000
};

// What the engine can actually do on the current endpoint. The false entries
// exist so the host does not draw dead controls for room correction, loudness
// and head tracking before those nodes exist.
struct FFF3FPSpatialRenderCapabilities {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t headphone;            // 1 when the active endpoint is a stereo pair
    std::uint32_t bassManagement;
    std::uint32_t limiter;
    std::uint32_t hrtf;
    std::uint32_t hrtfPersonalization;  // binaural path is active on this endpoint
    std::uint32_t headTracking;         // reserved: no sensor node yet
    std::uint32_t roomCorrection;       // reserved: needs measured IR
    std::uint32_t loudness;             // reserved: EBU R128 node not wired
};

static_assert(sizeof(FFF3FPSpatialRenderConfig) == 56,
    "spatial render config ABI size changed");
static_assert(sizeof(FFF3FPSpatialRenderCapabilities) == 40,
    "spatial render capabilities ABI size changed");
