#include "pch.h"
#include "3FP/Hdr/HdrToneCurve.h"

#include <algorithm>
#include <cmath>

namespace {

constexpr std::uint32_t kMaxControlPoints = kHdrMaxBezierAnchors + 2;

/// Validate knee and control points. Returns false if the curve cannot be
/// monotonically reconstructed.
bool ValidateCurveParams(const float kneeX, const float kneeY,
    const float* anchors, const std::uint32_t anchorCount) noexcept {
    if (!std::isfinite(kneeX) || !std::isfinite(kneeY)) return false;
    if (kneeX < 0.0f || kneeX > 1.0f || kneeY < 0.0f || kneeY > 1.0f) return false;
    if (anchorCount > kHdrMaxBezierAnchors) return false;
    float previous = 0.0f;
    for (std::uint32_t i = 0; i < anchorCount; ++i) {
        const float v = anchors[i];
        if (!std::isfinite(v) || v < 0.0f || v > 1.0f) return false;
        if (v + 1.0e-6f < previous) return false;
        previous = v;
    }
    return true;
}

/// Largest maxscl, falling back to the last distribution_maxrgb percentile
/// when maxscl is all zero (ST 2094-40 B.3).
float MaxSclOrLastPercentile(const HdrProcessingWindow& window) noexcept {
    float peak = 0.0f;
    for (int c = 0; c < 3; ++c)
        if (std::isfinite(window.maxScl[c]))
            peak = std::max(peak, window.maxScl[c]);
    if (peak <= 0.0f && window.distributionCount > 0) {
        const auto last = std::min(window.distributionCount, kHdrMaxDistributionPoints) - 1;
        peak = window.distribution[last].linearizedMaxRgb;
    }
    return peak;
}

float SaturationGainAtS(const HdrProcessingWindow& window,
    const HdrDynamicMetadata* metadata, const float targetedNominalNits,
    const float s, const float f) noexcept {
    if (s <= 0.0f || f <= 0.0f || f > 1.0f) return 1.0f;
    const float weight = std::clamp(window.colorSaturationWeight, 0.0f, 7.875f);
    if (weight <= 0.0f) return 1.0f;

    // (B.1), (B.2), (B.11): MP*MML and TP*TML only when BOTH actual-peak tables
    // are present; otherwise the static MML and nominal TML.
    float source = 0.0f;
    float target = 0.0f;
    if (metadata != nullptr && metadata->masteringActualPeak.present &&
        metadata->targetedActualPeak.present) {
        const float maxSclPeakNits = std::max(window.maxScl[0],
            std::max(window.maxScl[1], window.maxScl[2])) * 10000.0f;
        const float fbp = window.fractionBrightPixels;
        const float avg = window.averageMaxRgb;
        source = metadata->masteringActualPeak.At(fbp, avg) * maxSclPeakNits;
        target = metadata->targetedActualPeak.At(fbp, avg) * maxSclPeakNits;
    } else if (metadata != nullptr) {
        source = metadata->masteringDisplayMaxNits;
        target = targetedNominalNits;
    }
    // Avoid the log(<=1) singularities (and ln 0) in the B.11 ratio: where
    // either domain peak at s is <= 1 nit or non-finite, apply no boost.
    const float numerator = source * s;
    const float denominator = target * f;
    if (!(numerator > 1.0f) || !(denominator > 1.0f)) return 1.0f;
    const float logNum = std::log(numerator);
    const float logDen = std::log(denominator);
    if (!std::isfinite(logNum) || !std::isfinite(logDen) || logDen == 0.0f) return 1.0f;
    const float ratio = logNum / logDen;
    if (!std::isfinite(ratio) || ratio <= 1.0f) return 1.0f;
    return std::clamp(1.0f + weight * (ratio - 1.0f), 1.0f, 64.0f);
}

}  // namespace

namespace HdrToneCurveBuild {

void BuildIdentity(HdrToneCurve& curve) noexcept {
    curve.identity = true;
    curve.saturationMapping = false;
    curve.inputNormalization = 1.0f;
    curve.targetCurvePeakNits = 0.0f;
    curve.kneePointX = 0.0f;
    curve.kneePointY = 0.0f;
    const auto last = static_cast<float>(kHdrToneCurveLutSize - 1);
    for (std::uint32_t index = 0; index < kHdrToneCurveLutSize; ++index) {
        curve.lut[index] = static_cast<float>(index) / last;
        curve.saturationGain[index] = 1.0f;
    }
}

float EvaluateToneCurve(const float kneeX, const float kneeY,
    const float* anchors, const std::uint32_t anchorCount, const float s) noexcept {
    const float x = std::clamp(std::isfinite(s) ? s : 0.0f, 0.0f, 1.0f);
    const float ks = std::clamp(kneeX, 0.0f, 1.0f);
    const float kf = std::clamp(kneeY, 0.0f, 1.0f);
    // Case 3 (Ks >= 1) and case 2 below the knee: straight segment (0,0)->(Ks,KF).
    // ks is only 0 in the fall-through below, never dividing by zero here.
    if (ks >= 1.0f || x < ks) {
        return std::clamp(kf * x / (ks > 0.0f ? ks : 1.0f), 0.0f, 1.0f);
    }
    // Case 1 (Ks == 0) and case 2 above the knee. Degree N = m + 1, so there are
    // N + 1 = m + 2 control points: P0 = 0, P1..Pm = anchors, P_{N} = 1.
    const float t = std::clamp((x - ks) / (1.0f - ks), 0.0f, 1.0f);
    float p[kMaxControlPoints] = {};
    const auto count = std::min(anchorCount, kHdrMaxBezierAnchors) + 2u;
    p[0] = 0.0f;
    for (std::uint32_t i = 0; i + 2u < count; ++i) p[i + 1] = anchors[i];
    p[count - 1] = 1.0f;
    // de Casteljau in place: O(N^2) = at most 136 float ops, stack-only.
    for (std::uint32_t r = 1; r < count; ++r) {
        for (std::uint32_t k = 0; k + r < count; ++k)
            p[k] = (1.0f - t) * p[k] + t * p[k + 1];
    }
    return std::clamp(kf + (1.0f - kf) * p[0], 0.0f, 1.0f);
}

float EvaluateCurve(const HdrProcessingWindow& window, const float s) noexcept {
    if (!window.toneMappingPresent || !ValidateCurveParams(window.kneePointX,
        window.kneePointY, window.bezierAnchors, window.bezierAnchorCount))
        return std::clamp(std::isfinite(s) ? s : 0.0f, 0.0f, 1.0f);
    return EvaluateToneCurve(window.kneePointX, window.kneePointY,
        window.bezierAnchors, window.bezierAnchorCount, s);
}

bool BuildFromWindow(const HdrProcessingWindow& window, HdrToneCurve& curve,
    const HdrDynamicMetadata* metadata, const float targetedNominalNits) noexcept {
    BuildIdentity(curve);
    if (!window.valid || !window.toneMappingPresent ||
        !ValidateCurveParams(window.kneePointX, window.kneePointY,
            window.bezierAnchors, window.bezierAnchorCount))
        return false;

    // B.3 input normalisation S_norm (a 0..1 linear RGB fraction of 10000 nits).
    float scale = 0.0f;
    if (metadata != nullptr && metadata->masteringActualPeak.present) {
        scale = metadata->masteringActualPeak.At(
            window.fractionBrightPixels, window.averageMaxRgb);
    } else {
        scale = MaxSclOrLastPercentile(window);
    }
    if (!std::isfinite(scale) || scale <= 0.0f) return false;

    // Nominal targeted peak T and this window's curve output peak TP_w.
    float nominalT = targetedNominalNits;
    if (!(nominalT > 0.0f))
        nominalT = metadata != nullptr ? metadata->targetedDisplayNits : 0.0f;
    if (!(nominalT > 0.0f) || !std::isfinite(nominalT))
        nominalT = window.signalPeakNits > 0.0f ? window.signalPeakNits : 1000.0f;
    nominalT = std::clamp(nominalT, 1.0f, 10000.0f);

    float targetPeak = nominalT;
    if (metadata != nullptr && metadata->targetedActualPeak.present) {
        targetPeak *= metadata->targetedActualPeak.At(
            window.fractionBrightPixels, window.averageMaxRgb);
    }
    if (!std::isfinite(targetPeak) || targetPeak <= 0.0f) return false;

    // B.5 saturation mapping requires flag + weight and ST 2086 MML > 0 (keinbonus
    // B.5.3 checks MML before evaluating code==0 or either table branch).
    bool saturation = window.colorSaturationMapping &&
        metadata != nullptr && std::isfinite(metadata->masteringDisplayMaxNits) &&
        metadata->masteringDisplayMaxNits > 0.0f &&
        window.colorSaturationWeight > 0.0f;

    const auto last = static_cast<float>(kHdrToneCurveLutSize - 1);
    float previous = 0.0f;
    for (std::uint32_t index = 0; index < kHdrToneCurveLutSize; ++index) {
        const float s = static_cast<float>(index) / last;
        const float y = EvaluateToneCurve(window.kneePointX, window.kneePointY,
            window.bezierAnchors, window.bezierAnchorCount, s);
        const float clamped = std::max(index > 0 ? previous : 0.0f, y);
        curve.lut[index] = clamped;
        previous = clamped;
        curve.saturationGain[index] = saturation
            ? SaturationGainAtS(window, metadata, nominalT, s, clamped) : 1.0f;
    }
    curve.identity = false;
    curve.saturationMapping = saturation;
    curve.inputNormalization = scale;
    curve.targetCurvePeakNits = targetPeak;
    curve.kneePointX = window.kneePointX;
    curve.kneePointY = window.kneePointY;
    return true;
}

}  // namespace HdrToneCurveBuild
