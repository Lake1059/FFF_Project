#pragma once

// ST 2094-40 (HDR10+) / ST 2094-30 (HDR Vivid) dynamic metadata snapshot.
//
// Why this is a separate, fixed-size, trivially-copyable type
// ----------------------------------------------------------
// HdrFrameState is passed by value in several places (HdrProcessor::State()
// returns a copy under the mutex, VideoRenderer::Render holds one for the whole
// frame). Anything reachable from it therefore has to be cheap to copy and
// must not allocate: no std::vector, no std::string. The window/percentile/table
// arrays are fixed at the spec maxima, so one struct covers every conforming
// stream with no heap traffic on the playback path.
//
// Reading maxscl correctly (this is the trap)
// -------------------------------------------
// libavutil/hdr_dynamic_metadata.h documents maxscl as "the maximum of the
// color components of *linearized* RGB values", range 0..1. It is therefore
// already in the light domain with 1.0 = the PQ peak (10000 cd/m^2), and the
// conversion is the plain ratio  nits = maxscl * 10000. It must NOT be fed
// through a second ST 2084 inverse EOTF: maxscl = 0.0334 is 334 nits, whereas
// an inverse EOTF on the same number yields 0.02 nits (a whole clip whose peak
// is black).
//
// Field-name trap in the percentile array
// ---------------------------------------
// AVHDRPlusPercentile swaps the obvious reading: `percentage` (uint8_t) is the
// percentage (0..100) and `percentile` (AVRational) is the *linearized maxRGB
// value* (0..1). Taking them by name silently mixes a 0..100 quantity with a
// 0..1 one and neither range check fires.
//
// FFmpeg rational units that differ from libavutil's header prose
// ---------------------------------------------------------------
// av_dynamic_hdr_plus_from_t35 emits:
//   * targeted_system_display_maximum_luminance as the raw 27-bit code with
//     denominator 1 (NOT pre-scaled by 1/10000), so v0 values above 10000 are
//     in 0.0001 cd/m^2 units and v1 values are in 1 cd/m^2 units;
//   * window 1/2 corner coordinates as absolute pixel coordinates {px, 1}
//     (window 0 corners are left unset, {0,0} with den=0; window 0 is always
//     the full picture by definition).
// HdrMetadataParse converts both using pictureWidth/Height and application_version.

#include <cstdint>

#include "3FP/Hdr/HdrApp5ToneMap.h"
#include "3FP/Hdr/HdrVividToneMap.h"

/// Spec maxima. ST 2094-40 allows num_windows in [1,3], caps both the
/// distribution and the bezier anchor arrays at 15 entries, and bounds each
/// actual-peak luminance table to 25 x 25 samples.
inline constexpr std::uint32_t kHdrMaxProcessingWindows = 3;
inline constexpr std::uint32_t kHdrMaxDistributionPoints = 15;
inline constexpr std::uint32_t kHdrMaxBezierAnchors = 15;
inline constexpr std::uint32_t kHdrActualPeakTableMaxDim = 25;

enum class HdrMetadataKind : std::uint32_t {
    None = 0,
    Hdr10Plus = 1,   // ST 2094-40
    HdrVivid = 2,    // ST 2094-30, peak-only reading. HdrToneCurve implements
                     // no Vivid/CUVA curve at all, so this kind has no curve
                     // to route through.
    // Caller-supplied colour transform (FFF3FP_SetDynamicMetadata kind 3).
    // Carries no ST 2094 window data: the payload is a 3-D lookup table plus
    // a linear-light matrix (FFF3FPColorTransformPayload), applied through the
    // dynamic path. The kernel does not interpret what produced it.
    ExternalColorTransform = 3,
    Smpte2094App5 = 4,  // ST 2094-50 Application #5 (Eclipsa Video / AGTM)
};

/// One entry of distribution_maxrgb. See the field-name trap above.
struct HdrDistributionPoint {
    std::uint8_t percentage = 0;      ///< 0..100 (av's `percentage`)
    float linearizedMaxRgb = 0.0f;    ///< 0..1   (av's `percentile`)
    float nits = 0.0f;                ///< derived: linearizedMaxRgb * 10000
};

/// ST 2094-40 targeted/mastering_display_actual_peak_luminance table.
/// Values are stored as fractions 0..1 (coded 4-bit value / 15), row-major,
/// indexed by [fraction_bright_pixels][average_maxrgb] per ST 2094-1 14.
struct HdrActualPeakTable {
    bool present = false;
    std::uint8_t rows = 0;   ///< 2..25 when present
    std::uint8_t cols = 0;   ///< 2..25 when present
    float values[kHdrActualPeakTableMaxDim * kHdrActualPeakTableMaxDim] = {};

    /// Bilinear interpolation at (fbp, avg), each clamped to [0,1]. Rows run
    /// along fraction_bright_pixels and columns along average_maxrgb.
    float At(const float fbp, const float avg) const noexcept {
        if (!present || rows < 2 || cols < 2) return 1.0f;
        const auto lerp = [](const float a, const float b, const float t) noexcept {
            return a + (b - a) * t;
        };
        const auto cell = [](const float v, const int n, int& i, float& t) noexcept {
            const float clamped = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
            const float p = clamped * static_cast<float>(n - 1);
            int index = static_cast<int>(p);
            if (index >= n - 1) index = n - 2;
            if (index < 0) index = 0;
            i = index;
            t = p - static_cast<float>(index);
        };
        int r = 0, c = 0;
        float tr = 0.0f, tc = 0.0f;
        cell(fbp, rows, r, tr);
        cell(avg, cols, c, tc);
        const int stride = static_cast<int>(cols);
        const float z00 = values[r * stride + c];
        const float z01 = values[r * stride + c + 1];
        const float z10 = values[(r + 1) * stride + c];
        const float z11 = values[(r + 1) * stride + c + 1];
        return lerp(lerp(z00, z01, tc), lerp(z10, z11, tc), tr);
    }
};

/// One ST 2094-40 processing window (params[i]).
struct HdrProcessingWindow {
    bool valid = false;
    /// Window rectangle normalised to the picture ([0,1]). Window 0 is always
    /// [0,0,1,1]. For parsed SEI windows these are derived from the absolute
    /// pixel corners divided by (picture dimension - 1).
    float upperLeftX = 0.0f;
    float upperLeftY = 0.0f;
    float lowerRightX = 1.0f;
    float lowerRightY = 1.0f;
    /// Linearized RGB maxima, 0..1. nits = value * 10000.
    float maxScl[3] = { 0.0f, 0.0f, 0.0f };
    float averageMaxRgb = 0.0f;
    float fractionBrightPixels = 0.0f;
    std::uint32_t distributionCount = 0;
    HdrDistributionPoint distribution[kHdrMaxDistributionPoints] = {};
    // fractionBrightPixels and averageMaxRgb index the actual-peak tables
    // (ST 2094-40 B.3 / B.5). The last distribution sample is the fallback
    // normalisation S_norm when maxscl is all zero (B.3). distributionPeakNits
    // remains a diagnostic readout.
    float distributionPeakNits = 0.0f;
    /// tone_mapping_flag: when 0 the knee/bezier fields carry no function.
    bool toneMappingPresent = false;
    float kneePointX = 0.0f;
    float kneePointY = 0.0f;
    std::uint32_t bezierAnchorCount = 0;   ///< 0 is legal: straight line knee -> (1,1)
    float bezierAnchors[kHdrMaxBezierAnchors] = {};
    /// Derived at parse time so the render path never recomputes them.
    float signalPeakNits = 0.0f;         ///< max(maxScl) * 10000

    // ---- Local window pixel selector (windows 1 and 2, v0 shape) -----------
    // Ellipse parameters in source picture pixel coordinates. The two ellipses
    // are similar, so the internal minor axis is b2 * (a1 / a2) and need not be
    // stored. Injected rectangles set hasEllipseSelector = false.
    bool hasEllipseSelector = false;
    float ellipseCenterX = 0.0f;
    float ellipseCenterY = 0.0f;
    float ellipseRotationDegrees = 0.0f;   ///< clockwise from +x, 0..180
    float ellipseSemiMajorInternal = 0.0f; ///< a1 (pixels)
    float ellipseSemiMajorExternal = 0.0f; ///< a2 (pixels)
    float ellipseSemiMinorExternal = 0.0f; ///< b2 (pixels)
    std::uint32_t overlapProcessOption = 0; ///< 0 = weighted average, 1 = layering

    // ---- Colour saturation correction mapping (B.5 / 8.8) -----------------
    bool colorSaturationMapping = false;
    float colorSaturationWeight = 1.0f;    ///< 0..63/8 (default 1 when not coded)
};

/// Why a field was dropped. Recorded so the snapshot can report *why* a stream
/// fell back instead of silently behaving like plain HDR10.
enum class HdrMetadataDegrade : std::uint32_t {
    None = 0,
    WindowCountInvalid = 1,
    NonMonotonicDistribution = 2,
    AnchorsOutOfRange = 3,
    ToneMappingAbsent = 4,
    TooFewAnchors = 5,   ///< legacy value; 0 anchors is a valid straight Bézier segment
    NonFiniteValues = 6,
};

/// True when the degrade reason makes the tone-mapping function unusable, so the
/// renderer must stay on the previous (static HDR10) path. Non-blocking reasons
/// still allow the curve to be applied.
inline bool IsBlockingDegrade(const HdrMetadataDegrade reason) noexcept {
    switch (reason) {
    case HdrMetadataDegrade::ToneMappingAbsent:
    case HdrMetadataDegrade::NonFiniteValues:
    case HdrMetadataDegrade::WindowCountInvalid:
        return true;
    default:
        return false;
    }
}

struct HdrDynamicMetadata {
    HdrMetadataKind kind = HdrMetadataKind::None;
    /// Validated window count, 0..kHdrMaxProcessingWindows.
    std::uint32_t windowCount = 0;
    HdrProcessingWindow windows[kHdrMaxProcessingWindows] = {};
    /// targeted_system_display_maximum_luminance converted to cd/m^2 (nits).
    /// For application_version 0 raw codes above 10000 use 0.0001 cd/m^2 units;
    /// all other codes/versions are already 1 cd/m^2 units (see header top note).
    float targetedDisplayNits = 0.0f;
    bool hasTargetedDisplay = false;
    HdrMetadataDegrade degrade = HdrMetadataDegrade::None;
    // True when the frame is driven by a caller-supplied colour transform
    // (HdrMetadataKind::ExternalColorTransform). Such an entry carries no ST 2094
    // window data: the payload is a 3-D lookup table plus a linear-light matrix
    // that lives outside this struct, fetched through
    // HdrProcessor::ActiveColorTransform. The kernel does not interpret what
    // produced the table.
    bool externalTransform = false;
    /// ST 2094-40 application_version (0 or 1; 1 is the deployed HDR10+ payload,
    /// 0 the earlier edition that may carry windows 1/2 and actual-peak tables).
    /// 0xFF = not supplied (Vivid, injected tables, or no metadata).
    std::uint8_t applicationVersion = 0xFF;
    /// Source picture dimensions in pixels used to normalise window corners and
    /// to evaluate ellipse pixel selectors. 0 when unknown (injected tables).
    std::uint32_t pictureWidth = 0;
    std::uint32_t pictureHeight = 0;
    HdrActualPeakTable targetedActualPeak{};
    HdrActualPeakTable masteringActualPeak{};
    /// ST 2086 static maximum mastering display luminance (MML), cd/m^2. Filled
    /// from the frame's static metadata when HDR10+ or HDR Vivid is active; 0 when absent.
    float masteringDisplayMaxNits = 0.0f;
    /// Bumped every time a frame carried fresh metadata (diagnostics + tests).
    std::uint64_t serial = 0;
    /// How many consecutive frames have reused this snapshot instead of a new one.
    std::uint64_t heldFrames = 0;
    /// ST 2094-50 (Application #5) baked gain curves and headroom blend tables.
    /// Valid when kind == Smpte2094App5; windowCount stays 0 so ST 2094-40-only
    /// consumers (window curve checks, ST 2086 master-peak overrides) never
    /// mistake App5 slots for 2094-40 windows.
    HdrApp5ToneMap app5{};
    /// Raw CUVA/T-UWA 005.1 HDR Vivid parameters (window 0). Valid when
    /// kind == HdrVivid; the renderer bakes the display-adaptation curve from
    /// these plus the actual display peak in HdrVivid::Build().
    HdrVividRawMetadata vivid{};

    bool HasToneMappingFunction() const noexcept {
        return windowCount > 0 && windows[0].valid && windows[0].toneMappingPresent;
    }
};
