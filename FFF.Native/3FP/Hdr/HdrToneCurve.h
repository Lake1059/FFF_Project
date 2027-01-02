#pragma once

// ST 2094-40 tone-mapping function reconstruction (8.7.4 + Annex B).
//
// Exact 8.7.4 curve, not a PCHIP approximation
// --------------------------------------------
// ST 2094-40 8.7.4 specifies the normalised curve F_N(s) exactly:
//   * control points of the degree-N Bezier curve B_N are [0, P1..Pm, 1]
//     with N = m + 1 (m = num_bezier_curve_anchors, 0..15), evaluated by
//     de Casteljau's algorithm -- anchors are CONTROL points, not (y, x)
//     interpolation samples at uniform x positions;
//   * if Ks >= 1 or s < Ks:        F_N(s) = KF * s / Ks;
//   * otherwise (including Ks=0):  t = (s - Ks) / (1 - Ks),
//                                  F_N(s) = KF + (1 - KF) * B_N(t).
// Three special cases follow directly: Ks = 0 bends from (0, KF) along B_N,
// Ks = 1 is the straight line KF * s, and m = 0 is the straight line from
// (Ks, KF) to (1, 1). Monotonicity holds whenever 0 <= P1 <= ... <= Pm <= 1
// because Bezier curves preserve the control polygon's monotonicity.
//
// Why bake into a CPU LUT
// -----------------------
// Evaluating de Casteljau (up to 17 control points) plus the logarithmic
// saturation gain per pixel per window in the pixel shader would be costly.
// Instead we bake both F_N(s) and B.5.3 saturation gain f_SCSM(s) into
// 1024-entry float tables once per frame, shared by the D3D11 and D3D12 paths.

#include "3FP/Hdr/HdrDynamicMetadata.h"

#include <cstdint>

/// Table resolution. 1024 entries keep linear-interpolation error of the
/// rational Bezier slope well below 10-bit SDR/HDR code quantisation.
inline constexpr std::uint32_t kHdrToneCurveLutSize = 1024;

/// One reconstructed window curve plus its Annex B input/output scale factors.
struct HdrToneCurve {
    /// Identity mapping: y = x. Used whenever no usable metadata curve exists.
    bool identity = true;
    /// Reconstructed F_N(s) sampled uniformly over s in [0,1]:
    /// lut[i] = F_N(i / (kHdrToneCurveLutSize - 1)).
    float lut[kHdrToneCurveLutSize] = {};
    /// B.5.3 saturation gain f_SCSM(s) at the same s samples (1.0 when B.5 is
    /// not applied). Only sampled when saturationMapping is true.
    float saturationGain[kHdrToneCurveLutSize] = {};
    bool saturationMapping = false;
    /// B.3 S_norm: input normalisation divisor as a 0..1 linear RGB fraction
    /// (1.0 = 10000 cd/m^2), so rgb01 / S_norm normalises to the curve's input.
    float inputNormalization = 0.0f;
    /// Window curve's output peak TP_w in cd/m^2: TML (times targeted actual
    /// peak table factor at this window's statistics when present). Multiplying
    /// the normalised Annex B output by TP_w yields linear nits on the targeted
    /// display.
    float targetCurvePeakNits = 0.0f;
    float kneePointX = 0.0f;
    float kneePointY = 0.0f;
};

namespace HdrToneCurveBuild {

/// Fill `curve` with the identity mapping (and unit saturation gain).
void BuildIdentity(HdrToneCurve& curve) noexcept;

/// Exact ST 2094-40 8.7.4 F_N(s), s and return value in [0,1]. Never allocates.
float EvaluateToneCurve(float kneeX, float kneeY, const float* anchors,
    std::uint32_t anchorCount, float s) noexcept;

/// Evaluate the window's 8.7.4 curve at normalised input s in [0,1].
float EvaluateCurve(const HdrProcessingWindow& window, float s) noexcept;

/// Reconstruct one ST 2094-40 window's curve, input normalisation, output
/// peak and optional B.5 saturation gains.
///
/// `metadata` supplies the actual-peak tables and ST 2086 mastering peak MML
/// (may be nullptr for standalone curve tests). `targetedNominalNits` is the
/// nominal targeted display peak T (nits). Returns false when the window has
/// no usable curve or a zero/invalid normalisation, leaving `curve` as the
/// identity; callers must then stay on their previous static path.
bool BuildFromWindow(const HdrProcessingWindow& window, HdrToneCurve& curve,
    const HdrDynamicMetadata* metadata = nullptr,
    float targetedNominalNits = 0.0f) noexcept;

}  // namespace HdrToneCurveBuild
