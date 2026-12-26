#pragma once

// SMPTE ST 2094-50 (Application #5 / Eclipsa Video / AGTM) tone map model.
//
// Fixed-size, trivially copyable and allocation-free so it rides inside
// HdrDynamicMetadata / HdrFrameState and is copied under HdrProcessor's mutex.
//
// Implementation follows ST 2094-50:2026-08 clauses 6.2, 6.4, 6.5, A.2-A.4 and
// Annex C (C.3.3-C.3.9):
//   * hdr_reference_white      -> clamp(code,1,50000)/5 cd/m^2 (default 203);
//   * headrooms                -> min(code,60000)/10000 log2 stops;
//   * component mixing         -> 6 coefficients normalised by k_sum (types 0..3);
//   * curve x, y               -> min(code,64000)/1000 and s*min(code,60000)/10000,
//                                 s = +1 when H_baseline < H_alt else -1;
//   * curve slope m            -> theta: tan((clamp(theta,1,35999)-18000)*pi/36000),
//                                 or Fritsch-Carlson PCHIP (C.3.9);
//   * GainCurve(x) (6.5 eq 12) -> Hermite cubic on segments, y0 below x0, and
//                                 y_last + log2(x_last/x) at x >= x_last;
//   * use_reference_white_tone_mapping_flag==1 -> C.3.8 derived parametric curve;
//   * ToneMap(C,H_target)      -> C * 2^G with G the headroom-weighted average
//                                 of the alternate gain functions (baseline's
//                                 gain is identically zero, 6.2.5 eq 1-5);
//   * ToTargetColorVolume(T)   -> L_white,target * M_gain,target * T (A.4 eq 273).

#include <cstdint>

struct AVDynamicHDRSmpte2094App5;

inline constexpr std::uint32_t kApp5MaxAlternates = 4;
inline constexpr std::uint32_t kApp5MaxControlPoints = 32;
inline constexpr std::uint32_t kApp5MaxSlots = kApp5MaxAlternates + 1;
inline constexpr std::uint32_t kApp5CurveLutSize = 1024;
inline constexpr float kApp5GainCurveMaxInput = 64.0f;   // 6.5.2: x_i in [0, 64]
inline constexpr float kApp5DefaultReferenceWhiteNits = 203.0f;

struct HdrApp5Alternate {
    float headroom = 0.0f;                              ///< H_alt,a (stops)
    /// Component mixing coefficients normalised by k_sum: [kr, kg, kb, kmax, kmin, kcomponent].
    float k[6] = {};
    /// GainCurve_a(x) in log2 stops on the non-uniform quadratic grid x = 64*u^2,
    /// u = i/(N-1) (dense in shadows where curvature is high; shader inverts via sqrt).
    float gainCurve[kApp5CurveLutSize] = {};
};

struct HdrApp5ToneMap {
    bool present = false;
    bool hasAdaptiveToneMap = false;
    float referenceWhiteNits = kApp5DefaultReferenceWhiteNits;
    float baselineHeadroom = 0.0f;                      ///< H_baseline (stops)
    std::uint32_t numAlternates = 0;
    /// Gain application chromaticities: xr,yr,xg,yg,xb,yb,xw,yw (C.3.5).
    float chromaticities[8] = {
        0.708f, 0.292f, 0.17f, 0.797f, 0.131f, 0.046f, 0.3127f, 0.329f };
    HdrApp5Alternate alternates[kApp5MaxAlternates] = {};

    /// Headroom-sorted slots of length N = numAlternates + 1 (6.2.5). Baseline's
    /// gain is the zero color gain function, so shader only needs per-alternate
    /// accumulated weights.
    std::uint32_t slotCount = 0;
    float sortedHeadroom[kApp5MaxSlots] = {};
    std::int32_t sortedAlternate[kApp5MaxSlots] = {};    ///< -1 baseline, else alternate index a

    /// Row-major 3x3 linear matrices (between linear BT.2020 relative light and
    /// linear gain-application primaries, chromatic adaptation included).
    float bt2020ToGain[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    float gainToBt2020[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
};

namespace HdrApp5 {

/// Input luminance (relative to reference white) of LUT slot `index` on the
/// quadratic grid x = kApp5GainCurveMaxInput * u^2, u = index/(N-1). HLSL inverts
/// with u = sqrt(x / kApp5GainCurveMaxInput) before sampling with linear filter.
inline float LutSampleX(const std::uint32_t index) noexcept {
    const float u = static_cast<float>(index) /
        static_cast<float>(kApp5CurveLutSize - 1u);
    return kApp5GainCurveMaxInput * u * u;
}

/// Exact 6.5 Formula (11)/(12) gain curve evaluation. Exposed for unit tests.
float EvaluateGainCurve(const float* xs, const float* ys, const float* ms,
    std::uint32_t ncp, float x) noexcept;

/// C.3.9 Fritsch-Carlson / PCHIP slopes (m = dy/dx). Exposed for unit tests.
void ComputePchipSlopes(const float* xs, const float* ys, std::uint32_t ncp,
    float* ms) noexcept;

/// Converts libavutil's AVDynamicHDRSmpte2094App5 into the validated, baked
/// model. Returns false for unrecognized minimum_application_version (!= 0),
/// invalid chromaticities, or non-conforming curve parameters; in that case the
/// caller must fall back to its static / other dynamic path.
bool Build(const AVDynamicHDRSmpte2094App5& src, HdrApp5ToneMap& out) noexcept;

/// 6.2.5 headroom-adaptive weights for a target display of peak `displayPeakNits`
/// whose HDR reference white is displayed at L_white,target = min(203, D) cd/m^2
/// (H_target = log2(D / L_white,target), clamped to the sorted headroom list).
/// Accumulates slot weights into outWeights[a] for alternate a (baseline's
/// zero-gain slot is omitted because it contributes G = 0). Also returns the
/// target white luminance L_white,target and the nominal mapped peak in cd/m^2.
void ComputeHeadroomBlend(const HdrApp5ToneMap& m, float displayPeakNits,
    float& outTargetWhiteNits, float& outTargetPeakNits,
    float outWeights[kApp5MaxAlternates]) noexcept;

}  // namespace HdrApp5
