#pragma once

#include <algorithm>
#include <cmath>

// CPU mirrors of the colour maths embedded in PixelShaderSource (this
// directory's VideoRenderer.cpp): PQ/HLG decoding, Rec.709<->Rec.2020
// matrices and the BT.2390 HDR-to-SDR tone map. They used to be file-local to
// VideoRenderer.cpp; they live in a header now so the CPU-side colour
// transform path can be tested without the renderer's D3D dependencies.
namespace FFFColorMathCpu {

inline float Clamp01(const float value) noexcept { return std::clamp(value, 0.0f, 1.0f); }

inline float PqToNits(float value) noexcept {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;
    value = std::pow(Clamp01(value), 1.0f / m2);
    const auto numerator = std::max(value - c1, 0.0f);
    const auto denominator = std::max(c2 - c3 * value, 1.0e-6f);
    return 10000.0f * std::pow(numerator / denominator, 1.0f / m1);
}

inline float NitsToPq(float nits) noexcept {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;
    const auto powered = std::pow(Clamp01(nits / 10000.0f), m1);
    return std::pow((c1 + c2 * powered) / (1.0f + c3 * powered), m2);
}

inline float HlgInvOetf(float value) noexcept {
    constexpr float a = 0.17883277f;
    constexpr float b = 0.28466892f;
    constexpr float c = 0.55991073f;
    // No input clamp on purpose: the shader arm does not clamp either, and the
    // two must agree on out-of-range signals (P010 superwhites land slightly
    // above 1.0 and the exponential branch maps them past 1000 nits, which the
    // DWM rolloff then compresses). Clamping here would silently cap the
    // diagnostic path a reference below the production path.
    return value <= 0.5f ? value * value / 3.0f :
        (std::exp((value - c) / a) + b) / 12.0f;
}

inline float Bt709ToLinear(float value) noexcept {
    value = Clamp01(value);
    return value < 0.081f ? value / 4.5f : std::pow((value + 0.099f) / 1.099f, 1.0f / 0.45f);
}

inline float LinearToBt709(float value) noexcept {
    value = std::max(value, 0.0f);
    return Clamp01(value < 0.018f ? 4.5f * value : 1.099f * std::pow(value, 0.45f) - 0.099f);
}

inline void Convert2020To709(float& r, float& g, float& b) noexcept {
    const auto nr = 1.660491f * r - 0.587641f * g - 0.072850f * b;
    const auto ng = -0.124550f * r + 1.132900f * g - 0.008349f * b;
    const auto nb = -0.018151f * r - 0.100579f * g + 1.118730f * b;
    r = nr; g = ng; b = nb;
}

inline void Convert709To2020(float& r, float& g, float& b) noexcept {
    const auto nr = 0.627404f * r + 0.329283f * g + 0.043313f * b;
    const auto ng = 0.069097f * r + 0.919540f * g + 0.011362f * b;
    const auto nb = 0.016392f * r + 0.088013f * g + 0.895595f * b;
    r = nr; g = ng; b = nb;
}

// Display P3 / DCI-P3 (D65 white point) to linear Rec.709. A pure matrix like
// Convert2020To709: P3 red sits outside Rec.709 and produces a negative green
// and blue, which is exactly what the FP16 scRGB swap chain can carry, so
// nothing is clamped here.
inline void ConvertP3To709(float& r, float& g, float& b) noexcept {
    const auto nr = 1.224810f * r - 0.224970f * g - 0.000025f * b;
    const auto ng = -0.042043f * r + 1.042084f * g + 0.000018f * b;
    const auto nb = -0.019642f * r - 0.078649f * g + 1.098527f * b;
    r = nr; g = ng; b = nb;
}

inline float Bt2390HdrToSdrPq(const float pq, const float sourcePeak,
    const float targetPeak) noexcept {
    const auto sourceMaximum = std::max(sourcePeak, 1.0f);
    const auto targetMaximum = std::clamp(targetPeak, 1.0f, sourceMaximum);
    const auto sourcePq = NitsToPq(sourceMaximum);
    const auto targetPq = NitsToPq(targetMaximum);
    if (sourcePq <= 1.0e-6f || targetPq >= sourcePq)
        return std::clamp(pq, 0.0f, targetPq);

    const auto normalizedTarget = targetPq / sourcePq;
    const auto knee = std::clamp(1.5f * normalizedTarget - 0.5f, 0.0f, 1.0f);
    const auto signal = std::clamp(pq / sourcePq, 0.0f, 1.0f);
    auto mapped = signal;
    if (signal > knee && knee < 1.0f) {
        const auto t = (signal - knee) / (1.0f - knee);
        const auto t2 = t * t;
        const auto t3 = t2 * t;
        const auto h00 = 2.0f * t3 - 3.0f * t2 + 1.0f;
        const auto h10 = t3 - 2.0f * t2 + t;
        const auto h01 = -2.0f * t3 + 3.0f * t2;
        mapped = h00 * knee + h10 * (1.0f - knee) +
            h01 * normalizedTarget;
    }
    return std::clamp(mapped * sourcePq, 0.0f, targetPq);
}

struct Float3 { float r, g, b; };

// BT.2100 HLG reference OOTF folded in (gamma = 1.2, nominal peak 1000 nits):
// Yd = alpha * Ys^(gamma-1) * Yc. The gamma is taken on the scene LUMINANCE
// Yc = dot(E, BT.2020 weights) and the one resulting scale multiplies all
// three channels. Pow-ing each channel on its own is only equivalent for
// grays; on saturated pixels it effectively multiplies every channel by
// Yc^(-0.2) -- up to 1.76x on pure blue -- which is exactly the
// saturated-highlight over-brightening the DWM rolloff renders as blown-out
// HDR (see docs/141).
inline Float3 HlgToNits(const Float3 value) noexcept {
    const Float3 scene{HlgInvOetf(value.r), HlgInvOetf(value.g), HlgInvOetf(value.b)};
    const auto yc = 0.2627f * scene.r + 0.6780f * scene.g + 0.0593f * scene.b;
    const auto scale = 1000.0f * std::pow(std::max(yc, 0.0f), 0.2f);
    return {scale * scene.r, scale * scene.g, scale * scene.b};
}

inline Float3 Linear2020NitsToIpt(const Float3 value) noexcept {
    const Float3 lms{
        0.4120363867f * value.r + 0.5239119120f * value.g + 0.0640549816f * value.b,
        0.1666602187f * value.r + 0.7203952135f * value.g + 0.1129461230f * value.b,
        0.0241123586f * value.r + 0.0754749627f * value.g + 0.9004079374f * value.b};
    const Float3 lmsPq{NitsToPq(lms.r), NitsToPq(lms.g), NitsToPq(lms.b)};
    return {
        0.4000f * lmsPq.r + 0.4000f * lmsPq.g + 0.2000f * lmsPq.b,
        4.4550f * lmsPq.r - 4.8510f * lmsPq.g + 0.3960f * lmsPq.b,
        0.8056f * lmsPq.r + 0.3572f * lmsPq.g - 1.1628f * lmsPq.b};
}

inline Float3 IptToLinear2020Nits(const Float3 value) noexcept {
    const Float3 lmsPq{
        value.r + 0.0975689f * value.g + 0.205226f * value.b,
        value.r - 0.1138760f * value.g + 0.133217f * value.b,
        value.r + 0.0326151f * value.g - 0.676887f * value.b};
    const Float3 lms{PqToNits(lmsPq.r), PqToNits(lmsPq.g), PqToNits(lmsPq.b)};
    return {
        3.4368148291f * lms.r - 2.5067738012f * lms.g + 0.0699519280f * lms.b,
        -0.7910582378f * lms.r + 1.9836016695f * lms.g - 0.1925448343f * lms.b,
        -0.0257268061f * lms.r - 0.0991417663f * lms.g + 1.1248741444f * lms.b};
}

inline float IptChromaHull(const float intensity) noexcept {
    return ((intensity - 6.0f) * intensity + 9.0f) * intensity;
}

inline Float3 MapHdrToSdr(const Float3 rec2020Nits, const float sourcePeak,
    const float targetPeak) noexcept {
    auto ipt = Linear2020NitsToIpt(rec2020Nits);
    const auto originalIntensity = ipt.r;
    const auto mappedIntensity = Bt2390HdrToSdrPq(
        originalIntensity, sourcePeak, targetPeak);
    ipt.r = mappedIntensity;
    if (originalIntensity <= 1.0e-6f || mappedIntensity <= 1.0e-6f) {
        ipt.g = ipt.b = 0.0f;
    } else {
        // Reducing IPT intensity must not increase P/I or T/I saturation. The
        // destination hull can impose an even tighter chroma limit.
        const auto chromaScale = std::clamp(std::min(
            mappedIntensity / originalIntensity,
            IptChromaHull(mappedIntensity) /
                std::max(IptChromaHull(originalIntensity), 1.0e-6f)), 0.0f, 1.0f);
        ipt.g *= chromaScale;
        ipt.b *= chromaScale;
    }
    return IptToLinear2020Nits(ipt);
}

}  // namespace FFFColorMathCpu
