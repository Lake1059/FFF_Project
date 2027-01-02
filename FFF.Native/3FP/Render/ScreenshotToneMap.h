#pragma once

// Screenshot products' shared CPU colour core (TrueToneCap-style).
//
// Two products are built on one capture leg and one kernel so the two output
// paths cannot drift (TrueToneCap's 2026-09-17 lesson: the 8-bit and 10-bit
// legs must share one tone-map kernel and differ only in the final
// quantization -- otherwise the same input produces different colours on the
// two paths, a difference that is nearly invisible on a screenshot yet
// poisons every regression baseline).
//
// Capture semantics: the input is the FP16 frame the picture shader emits for
// the active output chain (overlays and cover backdrop included):
//   * scRGB chain (ColorMode 2): linear Rec.709, 1.0 = 80 nits
//   * HDR10 chain (ColorMode 3): absolute PQ code in [0,1] over BT.2020
//
// The SDR product keys its classification per stream, never per pixel:
// ordinary Rec.709 passthrough is re-encoded with the video OETF, while an SDR
// source with BT.709 transfer and an alternate gamut uses that same video
// OETF; other alternate transfer curves use the SDR shader's sRGB encode. An
// HDR source rolls the whole frame through the selected curve with
// sRGB encode (matching the shader's mode-0 arm, which tone maps an entire PQ
// frame through ToSrgb). Splitting an HDR frame at paper white would disagree
// with that arm -- the trap the old per-pixel branch fell into.
//
// The HDR product performs no tone mapping at all: it converts the linear
// Rec.709 capture to BT.2020 and encodes absolute PQ, quantized to 10 bits.

#include "3FP/Render/ColorMathCpu.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace FFFScreenshotToneMap {

using namespace FFFColorMathCpu;

// ---------- half decode ----------
// Bit-exact IEEE 754 binary16 to float32, subnormals and NaN payloads included.

inline float HalfToFloat(const std::uint16_t bits) noexcept {
    const std::uint32_t sign = static_cast<std::uint32_t>(bits >> 15) << 31;
    std::uint32_t exponent = (bits >> 10) & 0x1Fu;
    std::uint32_t mantissa = bits & 0x03FFu;
    std::uint32_t result;
    if (exponent == 0) {
        if (mantissa == 0) {
            result = sign;   // +-0
        } else {
            // Subnormal half: renormalise into a float32 normal.
            exponent = 127 - 15 + 1;
            while ((mantissa & 0x0400u) == 0) {
                mantissa <<= 1;
                --exponent;
            }
            result = sign | (exponent << 23) | ((mantissa & 0x03FFu) << 13);
        }
    } else if (exponent == 0x1Fu) {
        result = sign | 0x7F800000u | (mantissa << 13);   // Inf / NaN
    } else {
        result = sign | ((exponent + 112u) << 23) | (mantissa << 13);
    }
    float value = 0.0f;
    std::memcpy(&value, &result, sizeof(result));
    return value;
}

// ---------- sRGB transfer (LUT) ----------
// 4096 segments + linear interpolation replaces the hot pow call; measured
// shape from TrueToneCap: < 0.1 LSB against exact pow at 8-bit output.

inline constexpr std::uint32_t kSrgbLutSize = 4096;

inline const float* SrgbLut() noexcept {
    static const auto table = [] {
        std::array<float, kSrgbLutSize + 1> built{};
        for (std::uint32_t i = 0; i <= kSrgbLutSize; ++i) {
            const float linear = static_cast<float>(i) / static_cast<float>(kSrgbLutSize);
            built[i] = linear <= 0.0031308f
                ? 12.92f * linear
                : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
        }
        return built;
    }();
    return table.data();
}

// linear sRGB [0,1] -> encoded sRGB [0,1], LUT + lerp. Out-of-range clamps.
inline float LinearToSrgb(const float linear) noexcept {
    const float clamped = std::clamp(linear, 0.0f, 1.0f);
    const float scaled = clamped * static_cast<float>(kSrgbLutSize);
    const auto index = static_cast<std::uint32_t>(scaled);
    const float* table = SrgbLut();
    if (index >= kSrgbLutSize) return table[kSrgbLutSize];
    const float fraction = scaled - static_cast<float>(index);
    return table[index] + (table[index + 1] - table[index]) * fraction;
}

// linear sRGB -> 8-bit code. NaN and out-of-range inputs clamp instead of
// producing garbage.
inline std::uint8_t SrgbEncodeByte(const float linear) noexcept {
    if (!(linear > 0.0f)) return 0;   // also catches NaN
    return static_cast<std::uint8_t>(std::min(LinearToSrgb(linear), 1.0f) * 255.0f + 0.5f);
}

// BT.709 OETF encode -> 8-bit code. The SDR passthrough branch uses the video
// OETF, not sRGB: the SDR presentation chains emit coded Rec.709 samples
// (shader mode-0 passthrough), so the 16-bit chain's SDR branch must re-encode
// with the same OETF for the two chains to agree byte for byte.
inline std::uint8_t SdrEncodeByte(const float linear) noexcept {
    if (!(linear > 0.0f)) return 0;   // also catches NaN
    return static_cast<std::uint8_t>(
        std::clamp(LinearToBt709(linear), 0.0f, 1.0f) * 255.0f + 0.5f);
}

// Constant-luminance BT.709 OETF encode (shader ClEncode). The matrix maps
// BT.2020-CL codes decoded through the CL inverse back to Rec.709 linear.
inline std::uint8_t ClEncodeByte(const float linear) noexcept {
    if (!(linear > 0.0f)) return 0;
    const float value = std::clamp(linear, 0.0f, 1.0f);
    const float encoded = value < 0.018053968510807f
        ? 4.5f * value
        : 1.09929682680944f * std::pow(value, 0.45f) - 0.09929682680944f;
    return static_cast<std::uint8_t>(
        std::clamp(encoded, 0.0f, 1.0f) * 255.0f + 0.5f);
}

// ---------- PQ transfer ----------
// ST 2084 over absolute linear luminance. The LUT is built on the s = L^(1/4)
// shape (two sqrt replace two pow, TrueToneCap-measured 2.3x on a 4K frame);
// at 10-bit quantization the deviation stays far inside 1 code.

inline float PqEncodeNitsExact(const float nits) noexcept {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;
    const float l = std::clamp(nits / 10000.0f, 0.0f, 1.0f);
    const float lp = std::pow(l, m1);
    return std::pow((c1 + c2 * lp) / (1.0f + c3 * lp), m2);
}

inline constexpr std::uint32_t kPqLutSegments = 4096;

inline const float* PqLut() noexcept {
    static const auto table = [] {
        std::array<float, kPqLutSegments + 1> built{};
        for (std::uint32_t i = 0; i <= kPqLutSegments; ++i) {
            const double s = static_cast<double>(i) / static_cast<double>(kPqLutSegments);
            built[i] = static_cast<float>(PqEncodeNitsExact(
                static_cast<float>(s * s * s * s * 10000.0)));   // s^4 = L, in nits
        }
        return built;
    }();
    return table.data();
}

// LUT arm: s = L^(1/4) lands on a segment, linear interpolation inside.
inline float PqEncodeNits(const float nits) noexcept {
    if (!(nits > 0.0f)) return 0.0f;   // NaN clamps to black
    const float l = nits / 10000.0f;
    if (l >= 1.0f) return 1.0f;
    const float s = std::sqrt(std::sqrt(l));
    const float position = s * static_cast<float>(kPqLutSegments);
    const auto index = static_cast<std::uint32_t>(position);
    const float* table = PqLut();
    if (index >= kPqLutSegments) return table[kPqLutSegments];
    const float fraction = position - static_cast<float>(index);
    return table[index] + (table[index + 1] - table[index]) * fraction;
}

// Exact ST 2084 inverse: absolute PQ code -> linear nits.
inline float PqDecodeToNits(const float pq) noexcept {
    constexpr float m1 = 2610.0f / 16384.0f;
    constexpr float m2 = 2523.0f / 32.0f;
    constexpr float c1 = 3424.0f / 4096.0f;
    constexpr float c2 = 2413.0f / 128.0f;
    constexpr float c3 = 2392.0f / 128.0f;
    const float e = std::clamp(pq, 0.0f, 1.0f);
    const float signal = std::pow(e, 1.0f / m2);
    const float numerator = std::max(signal - c1, 0.0f);
    const float denominator = std::max(c2 - c3 * signal, 1.0e-6f);
    return 10000.0f * std::pow(numerator / denominator, 1.0f / m1);
}

// ---------- tone curves (HDR shoulder) ----------

enum class ToneCurve : std::uint32_t {
    // BT.2390 IPT intensity mapping with the chroma hull (video standard).
    Bt2390 = 0,
    // TrueToneCap's segmented Reinhard: y <= 1 passthrough, above it the
    // maximum channel saturates at 1.0 -- monotonic by construction (the
    // 2026-08-30 fix removes the libultrahdr dark ring).
    SegmentedReinhard = 1,
};

struct DownMapParams {
    // The paper white the shader used to raise this frame's SDR white
    // (cachedVideoSettings_.paperWhite). Content at or below it is SDR.
    float paperWhiteNits = 203.0f;
    // SDR reference white the tone map targets (BT.2408 = 203 nits).
    float sdrPeakNits = 203.0f;
    // HDR source peak (mastering / HLG / TrueHDR contract, e.g. 1000 nits).
    float sourcePeakNits = 1000.0f;
    // Whether the stream is HDR content (PQ/HLG transfer or a TrueHDR frame).
    // SDR sources take the exact 709 passthrough branch; HDR sources are tone
    // mapped as a whole -- a PQ pixel below the paper white is still HDR
    // content, and splitting it at the knee would disagree with the SDR
    // chains' mode-0 arm (which tone maps the entire PQ frame).
    bool hdrSource = false;
    // Ordinary Rec.709 passthrough is already video-OETF encoded by the SDR
    // chain. BT.709-tagged SDR with an alternate gamut is decoded, matrixed
    // and re-encoded with the same video OETF; other alternate transfer curves
    // keep the SDR shader's sRGB re-encode.
    bool sdrBt709Encode = true;
    bool sdrConstantLuminance = false;
    ToneCurve curve = ToneCurve::Bt2390;
};

// scRGB-chain capture (linear Rec.709, 1.0 = 80 nits) -> SDR BGRA8.
inline void ScRgbHalfToBgra8(const std::uint16_t* const source,
    std::uint8_t* const destination, const std::size_t pixels,
    const DownMapParams& params) noexcept {
    const float paperWhite = std::max(params.paperWhiteNits, 1.0f);
    const float sdrPeak = std::max(params.sdrPeakNits, 1.0f);
    const float sourcePeak = std::max(params.sourcePeakNits, sdrPeak);
    if (!params.hdrSource) {
        // SDR source: the capture is raised to paper white. Divide it back out
        // and use the same OETF as the mode-0 SDR shader arm. Superwhites clamp.
        for (std::size_t index = 0; index < pixels; ++index) {
            const auto* const pixel = source + index * 4;
            auto* const out = destination + index * 4;
            auto encode = [&params](const float linear) noexcept {
                if (!params.sdrBt709Encode) return SrgbEncodeByte(linear);
                return params.sdrConstantLuminance
                    ? ClEncodeByte(linear) : SdrEncodeByte(linear);
            };
            out[0] = encode(HalfToFloat(pixel[2]) * 80.0f / paperWhite);
            out[1] = encode(HalfToFloat(pixel[1]) * 80.0f / paperWhite);
            out[2] = encode(HalfToFloat(pixel[0]) * 80.0f / paperWhite);
            out[3] = 255;
        }
        return;
    }
    for (std::size_t index = 0; index < pixels; ++index) {
        const auto* const pixel = source + index * 4;
        float r = HalfToFloat(pixel[0]) * 80.0f;    // linear 709 nits
        float g = HalfToFloat(pixel[1]) * 80.0f;
        float b = HalfToFloat(pixel[2]) * 80.0f;
        if (params.curve == ToneCurve::SegmentedReinhard) {
            // Paper-white normalise first (TrueToneCap's kernel order), then
            // the hue-preserving scale: y <= 1 passes through, above it the
            // maximum channel saturates at 1.0.
            r /= paperWhite; g /= paperWhite; b /= paperWhite;
            const float y = std::max({r, g, b});
            const float maxSdr = y <= 1.0f ? y : 1.0f;
            const float scale = y > 1.0e-6f ? maxSdr / y : 0.0f;
            auto* const out = destination + index * 4;
            out[0] = SrgbEncodeByte(b * scale);
            out[1] = SrgbEncodeByte(g * scale);
            out[2] = SrgbEncodeByte(r * scale);
            out[3] = 255;
            continue;
        }
        // BT.2390 on IPT intensity over BT.2020, chroma follows the hull.
        Convert709To2020(r, g, b);
        const auto mapped = MapHdrToSdr({r, g, b}, sourcePeak, sdrPeak);
        r = mapped.r; g = mapped.g; b = mapped.b;
        Convert2020To709(r, g, b);
        auto* const out = destination + index * 4;
        out[0] = SrgbEncodeByte(b / sdrPeak);
        out[1] = SrgbEncodeByte(g / sdrPeak);
        out[2] = SrgbEncodeByte(r / sdrPeak);
        out[3] = 255;
    }
}

// HDR10-chain capture (absolute PQ over BT.2020) -> SDR BGRA8. The chain only
// exists for HDR content, so the whole frame goes through the curve.
inline void PqHalfToBgra8(const std::uint16_t* const source,
    std::uint8_t* const destination, const std::size_t pixels,
    const DownMapParams& params) noexcept {
    const float sdrPeak = std::max(params.sdrPeakNits, 1.0f);
    const float sourcePeak = std::max(params.sourcePeakNits, sdrPeak);
    for (std::size_t index = 0; index < pixels; ++index) {
        const auto* const pixel = source + index * 4;
        float r = PqDecodeToNits(HalfToFloat(pixel[0]));   // linear 2020 nits
        float g = PqDecodeToNits(HalfToFloat(pixel[1]));
        float b = PqDecodeToNits(HalfToFloat(pixel[2]));
        if (params.curve == ToneCurve::SegmentedReinhard) {
            // PQ decode produced linear BT.2020 nits; this arm is a BT.709 SDR
            // capture, so convert primaries before normalising/mapping.
            Convert2020To709(r, g, b);
            const float paperWhite = std::max(params.paperWhiteNits, 1.0f);
            r /= paperWhite; g /= paperWhite; b /= paperWhite;
            const float y = std::max({r, g, b});
            const float maxSdr = y <= 1.0f ? y : 1.0f;
            const float scale = y > 1.0e-6f ? maxSdr / y : 0.0f;
            auto* const out = destination + index * 4;
            out[0] = SrgbEncodeByte(b * scale);
            out[1] = SrgbEncodeByte(g * scale);
            out[2] = SrgbEncodeByte(r * scale);
            out[3] = 255;
            continue;
        }
        const auto mapped = MapHdrToSdr({r, g, b}, sourcePeak, sdrPeak);
        r = mapped.r; g = mapped.g; b = mapped.b;
        Convert2020To709(r, g, b);
        auto* const out = destination + index * 4;
        out[0] = SrgbEncodeByte(b / sdrPeak);
        out[1] = SrgbEncodeByte(g / sdrPeak);
        out[2] = SrgbEncodeByte(r / sdrPeak);
        out[3] = 255;
    }
}

// JPEG XL 10-bit HDR product: BT.2020 + PQ, quantized to 10-bit codes.
// No tone mapping: the capture is display-referred linear light, and the PQ
// encoding preserves it for an HDR consumer (TrueToneCap's Rec2100PQ leg).

// scRGB-chain capture (linear Rec.709) -> BT.2020 PQ 10-bit codes.
inline void ScRgbHalfToJxlPq10(const std::uint16_t* const source,
    std::uint16_t* const destination, const std::size_t pixels) noexcept {
    for (std::size_t index = 0; index < pixels; ++index) {
        const auto* const pixel = source + index * 4;
        float r = HalfToFloat(pixel[0]) * 80.0f;   // linear 709 nits
        float g = HalfToFloat(pixel[1]) * 80.0f;
        float b = HalfToFloat(pixel[2]) * 80.0f;
        // Preserve out-of-709 excursions through the linear primary conversion:
        // a negative 709 component can contribute to valid positive BT.2020
        // components. Clamp only the converted channels, which PQ cannot encode.
        Convert709To2020(r, g, b);
        r = std::max(r, 0.0f); g = std::max(g, 0.0f); b = std::max(b, 0.0f);
        auto* const out = destination + index * 4;
        // RGBA buffer order: channel 0 is red.
        out[0] = static_cast<std::uint16_t>(std::lround(
            PqEncodeNits(r) * 1023.0f));
        out[1] = static_cast<std::uint16_t>(std::lround(
            PqEncodeNits(g) * 1023.0f));
        out[2] = static_cast<std::uint16_t>(std::lround(
            PqEncodeNits(b) * 1023.0f));
        out[3] = 1023;
    }
}

// HDR10-chain capture: the FP16 samples already are absolute PQ codes, so the
// product quantizes them directly (float round trip, no decode/encode drift).
inline void PqHalfToJxlPq10(const std::uint16_t* const source,
    std::uint16_t* const destination, const std::size_t pixels) noexcept {
    for (std::size_t index = 0; index < pixels; ++index) {
        const auto* const pixel = source + index * 4;
        auto* const out = destination + index * 4;
        for (std::size_t channel = 0; channel < 3; ++channel) {
            const float pq = HalfToFloat(pixel[channel]);
            out[channel] = static_cast<std::uint16_t>(std::lround(
                std::clamp(pq, 0.0f, 1.0f) * 1023.0f));
        }
        out[3] = 1023;
    }
}

}  // namespace FFFScreenshotToneMap
