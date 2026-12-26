#pragma once

// Pure conversion from FFmpeg's ST 2094-40 / ST 2094-30 side-data structs into
// the fixed-size HdrDynamicMetadata snapshot.
//
// Everything here is a free function with no state, no allocation and no
// throwing, so it can be unit-tested without a GPU, a window, or a decoder.
// That matters because parsing is the part of this feature most likely to be
// subtly wrong, and the only way to prove it right is to compare against an
// independent implementation (ffprobe / av_dynamic_hdr_plus_from_t35).

#include "3FP/Hdr/HdrDynamicMetadata.h"

struct AVDynamicHDRPlus;
struct AVDynamicHDRVivid;

namespace HdrMetadataParse {

/// ST 2094-40. Never throws. On malformed input returns a snapshot with
/// kind = Hdr10Plus, degrade set, and windowCount possibly 0. pictureWidth and
/// pictureHeight are the coded picture dimensions used to normalise the
/// absolute pixel corner coordinates that libavutil emits for windows 1/2.
HdrDynamicMetadata FromHdr10Plus(const AVDynamicHDRPlus& plus,
    std::uint32_t pictureWidth = 0, std::uint32_t pictureHeight = 0) noexcept;

/// ST 2094-30. Curve interpretation differs from HDR10+, so only the shared
/// window/percentile shape is filled here; the curve itself is built elsewhere.
HdrDynamicMetadata FromVivid(const AVDynamicHDRVivid& vivid) noexcept;

/// maxscl and the distribution values are *linearized* RGB with 1.0 = the PQ
/// peak, so this is a plain ratio -- deliberately not an ST 2084 inverse EOTF.
/// See the header comment in HdrDynamicMetadata.h.
float LinearizedToNits(float linearized) noexcept;

/// Converts libavutil's RAW targeted_system_display_maximum_luminance code
/// ({code, 1}, not pre-descaled) to cd/m^2 following CTA-861-H Table 170:
/// application_version 0 with code > 10000 is in 0.0001 cd/m^2 units, every
/// other case is already in 1 cd/m^2 units. Clamped to 1..10000 nits.
float TargetedDisplayCodeToNits(double code, std::uint8_t applicationVersion) noexcept;

/// Already-descaled targeted display luminance in nits (clamped to 1..10000).
/// Used by the injection API, whose targetedDisplayNits field is in nits.
float TargetedDisplayToNits(double rationalValue) noexcept;

}  // namespace HdrMetadataParse
