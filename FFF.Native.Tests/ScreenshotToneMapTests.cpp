// Pure tests for the screenshot products' shared CPU colour core
// (FFF.Native/3FP/Render/ScreenshotToneMap.h): the PNG 8-bit SDR product and
// the JPEG XL 10-bit HDR product share one capture leg and one kernel, so
// these tests pin the properties TrueToneCap's mechanism is built on --
// monotonicity (no dark ring), SDR passthrough fidelity, LUT accuracy and the
// PQ quantization contract.

#include "3FP/Render/ScreenshotToneMap.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

using namespace FFFScreenshotToneMap;
using FFFColorMathCpu::Float3;

namespace {

std::uint16_t HalfBits(const float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const auto sign = static_cast<std::uint16_t>((bits >> 16) & 0x8000u);
    const auto exponent = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
    const auto mantissa = (bits >> 13) & 0x03FFu;
    if (exponent <= 0) return sign;   // tests never rely on subnormal inputs
    if (exponent >= 0x1F) return static_cast<std::uint16_t>(sign | 0x7C00u);
    return static_cast<std::uint16_t>(sign |
        (static_cast<std::uint32_t>(exponent) << 10) | mantissa);
}

void FillHalf(std::uint16_t* pixel, const float r, const float g, const float b) {
    // scRGB contract: 1.0 = 80 nits.
    pixel[0] = HalfBits(r);
    pixel[1] = HalfBits(g);
    pixel[2] = HalfBits(b);
    pixel[3] = HalfBits(1.0f);
}

int Check(int& failures, const bool passed, const char* message) {
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", message);
    if (!passed) ++failures;
    return failures;
}

}  // namespace

int main() {
    int failures = 0;
    const auto near1 = [](const int actual, const int expected) {
        return std::abs(actual - expected) <= 1;
    };

    // ---- half decode ----
    Check(failures, HalfToFloat(0x3C00u) == 1.0f, "half 1.0");
    Check(failures, HalfToFloat(0xC000u) == -2.0f, "half -2.0");
    Check(failures, std::isnan(HalfToFloat(0x7E00u)), "half NaN");

    // ---- sRGB LUT accuracy: < 0.1 LSB against exact pow over the domain ----
    {
        double worst = 0.0;
        for (int i = 0; i <= 4096; ++i) {
            const float linear = static_cast<float>(i) / 4096.0f;
            const float exact = linear <= 0.0031308f
                ? 12.92f * linear
                : 1.055f * std::pow(linear, 1.0f / 2.4f) - 0.055f;
            worst = std::max(worst,
                static_cast<double>(std::abs(LinearToSrgb(linear) - exact)));
        }
        Check(failures, worst < 0.001, "sRGB LUT stays under 0.1 LSB (8-bit)");
    }
    Check(failures, SrgbEncodeByte(0.0f) == 0 && SrgbEncodeByte(1.0f) == 255,
        "sRGB encode endpoints");
    Check(failures, SrgbEncodeByte(-1.0f) == 0 &&
        SrgbEncodeByte(2.0f) == 255 &&
        SrgbEncodeByte(std::numeric_limits<float>::quiet_NaN()) == 0,
        "sRGB encode clamps garbage");

    // ---- PQ LUT: monotonic, endpoints, <= 1 code at 10-bit vs exact ----
    {
        float previous = -1.0f;
        double worstCode = 0.0;
        bool monotonic = true;
        for (int i = 0; i <= 10000; ++i) {
            const float nits = static_cast<float>(i) * 0.5f;   // 0..5000 nits
            const float lut = PqEncodeNits(nits);
            if (lut < previous) monotonic = false;
            previous = lut;
            const double exact = PqEncodeNitsExact(nits);
            worstCode = std::max(worstCode, std::abs(exact - lut) * 1023.0);
        }
        Check(failures, monotonic, "PQ LUT is monotonic");
        std::printf("INFO PQ LUT worst deviation: %.3f codes at 10-bit\n", worstCode);
        Check(failures, worstCode <= 1.0, "PQ LUT within 1 code at 10-bit");
        Check(failures, PqEncodeNits(0.0f) == 0.0f && PqEncodeNits(10000.0f) == 1.0f,
            "PQ LUT endpoints");
    }

    // ---- PQ round trip ----
    {
        bool roundTrip = true;
        for (int i = 0; i <= 1000; ++i) {
            const float nits = static_cast<float>(i) * 10.0f;   // 0..10000
            if (std::abs(PqDecodeToNits(PqEncodeNitsExact(nits)) - nits) >
                nits * 0.001f + 1.0f) roundTrip = false;
        }
        Check(failures, roundTrip, "PQ encode/decode round trip");
    }

    // ---- SegmentedReinhard: passthrough, saturation, monotonicity ----
    // ---- SegmentedReinhard arm (TrueToneCap's curve, HDR source) ----
    {
        DownMapParams params{};   // paper white = sdr peak = 203, source 1000
        params.curve = ToneCurve::SegmentedReinhard;
        params.hdrSource = true;
        std::uint16_t source[4];
        std::uint8_t destination[4]{};
        // 101.5-nit gray = half the paper white: passthrough, sRGB encoded.
        FillHalf(source, 0.5f * 203.0f / 80.0f, 0.0f, 0.0f);
        ScRgbHalfToBgra8(source, destination, 1, params);
        Check(failures, near1(destination[2], 188), "segmented 0.5 passthrough (188)");

        // Above the paper white the maximum channel saturates at white.
        FillHalf(source, 2.0f * 203.0f / 80.0f, 0.0f, 0.0f);
        ScRgbHalfToBgra8(source, destination, 1, params);
        Check(failures, destination[2] == 255, "highlight saturates at white");

        // Monotonic across the boundary: no dark ring (TrueToneCap 2026-08-30).
        bool monotonic = true;
        int previous = -1;
        for (int step = 0; step <= 400; ++step) {
            const float nits = 203.0f * static_cast<float>(step) / 100.0f;
            FillHalf(source, nits / 80.0f, 0.0f, 0.0f);
            ScRgbHalfToBgra8(source, destination, 1, params);
            const int value = destination[2];
            if (previous >= 0 && value < previous) monotonic = false;
            previous = value;
        }
        Check(failures, monotonic, "segmented curve is monotonic through the knee");
    }

    // SDR source screenshots must mirror the shader's output transfer: BT.709
    // sources (passthrough or wide-gamut) use the video OETF, while other
    // explicit alternate transfer curves use the SDR shader's sRGB encode.
    {
        DownMapParams params{};
        params.hdrSource = false;
        std::uint16_t source[4];
        std::uint8_t destination[4]{};
        FillHalf(source, 0.5f * 203.0f / 80.0f,
            0.5f * 203.0f / 80.0f, 0.5f * 203.0f / 80.0f);
        params.sdrBt709Encode = true;
        ScRgbHalfToBgra8(source, destination, 1, params);
        Check(failures, near1(destination[2], 180), "SDR BT.709 passthrough uses BT.709 OETF");
        params.sdrBt709Encode = false;
        ScRgbHalfToBgra8(source, destination, 1, params);
        Check(failures, near1(destination[2], 188), "alternate SDR transfer uses sRGB OETF");
        params.sdrBt709Encode = true;
        params.sdrConstantLuminance = true;
        ScRgbHalfToBgra8(source, destination, 1, params);
        Check(failures, near1(destination[2], 180), "BT.2020-CL uses constant-luminance OETF");
    }

    // ---- BT.2390 arm: an HDR source is tone mapped as a whole ----
    // Pinned references (shader mode-0 arm): 100 nits -> 186, 500 -> 253,
    // the source peak lands on white.
    {
        DownMapParams params{};
        params.curve = ToneCurve::Bt2390;
        params.hdrSource = true;
        std::uint16_t source[4];
        std::uint8_t destination[4]{};
        FillHalf(source, 100.0f / 80.0f, 0.0f, 0.0f);
        ScRgbHalfToBgra8(source, destination, 1, params);
        Check(failures, near1(destination[2], 186), "BT.2390 100 nits -> ~186");
        // Source peak 1000 nits lands on white.
        FillHalf(source, 1000.0f / 80.0f, 0.0f, 0.0f);
        ScRgbHalfToBgra8(source, destination, 1, params);
        Check(failures, destination[2] == 255, "BT.2390 source peak -> white");
        // Rolloff: a 500-nit gray stays below white (not clipped).
        FillHalf(source, 500.0f / 80.0f, 500.0f / 80.0f, 500.0f / 80.0f);
        ScRgbHalfToBgra8(source, destination, 1, params);
        Check(failures, near1(destination[2], 253), "BT.2390 rolls 500 nits off to ~253");
        // Hue preservation: a saturated red highlight stays red.
        FillHalf(source, 500.0f / 80.0f, 0.0f, 0.0f);
        ScRgbHalfToBgra8(source, destination, 1, params);
        Check(failures, destination[2] > 200 && destination[1] < 40 &&
            destination[0] < 40, "BT.2390 keeps saturated red red");
    }

    // ---- JPEG XL PQ 10-bit leg ----
    {
        std::uint16_t source[4];
        std::uint16_t pq10[4]{};
        // 100-nit gray: exact PQ code reference computed in double precision.
        FillHalf(source, 100.0f / 80.0f, 100.0f / 80.0f, 100.0f / 80.0f);
        ScRgbHalfToJxlPq10(source, pq10, 1);
        const double expected = PqEncodeNitsExact(100.0f) * 1023.0;
        Check(failures, near1(static_cast<int>(pq10[0]),
            static_cast<int>(std::lround(expected))), "PQ10 100 nits matches exact");
        Check(failures, pq10[3] == 1023, "PQ10 alpha opaque");

        // A negative 709 green excursion is still representable after the
        // 709->2020 matrix. Clamping before conversion would discard its
        // contribution and make all three encoded channels too bright.
        FillHalf(source, 1.0f, -0.05f, 0.0f);
        ScRgbHalfToJxlPq10(source, pq10, 1);
        float expectedR = 80.0f;
        float expectedG = -4.0f;
        float expectedB = 0.0f;
        Convert709To2020(expectedR, expectedG, expectedB);
        const auto expectedRCode = static_cast<int>(std::lround(PqEncodeNits(
            std::max(expectedR, 0.0f)) * 1023.0f));
        const auto expectedGCode = static_cast<int>(std::lround(PqEncodeNits(
            std::max(expectedG, 0.0f)) * 1023.0f));
        const auto expectedBCode = static_cast<int>(std::lround(PqEncodeNits(
            std::max(expectedB, 0.0f)) * 1023.0f));
        Check(failures, expectedG > 0.0f && expectedB > 0.0f &&
            std::abs(static_cast<int>(pq10[0]) - expectedRCode) <= 1 &&
            std::abs(static_cast<int>(pq10[1]) - expectedGCode) <= 1 &&
            std::abs(static_cast<int>(pq10[2]) - expectedBCode) <= 1,
            "PQ10 converts negative 709 excursion before clamping BT.2020");

        // Excursions that remain negative in BT.2020 clamp instead of wrapping.
        FillHalf(source, -0.01f, 0.0f, 0.0f);
        ScRgbHalfToJxlPq10(source, pq10, 1);
        Check(failures, pq10[2] == 0, "PQ10 clamps negative linear to black");

        // HDR10-chain passthrough quantizes the PQ codes directly.
        FillHalf(source, 0.5f, 0.5f, 0.5f);
        PqHalfToJxlPq10(source, pq10, 1);
        Check(failures, near1(static_cast<int>(pq10[0]), 512),
            "PQ chain passthrough quantizes the code");
    }

    // ---- multi-pixel stride ----
    {
        std::uint16_t source[8];
        std::uint8_t destination[8]{};
        FillHalf(source, 0.26127f * 203.0f / 80.0f, 0.26127f * 203.0f / 80.0f,
            0.26127f * 203.0f / 80.0f);
        FillHalf(source + 4, 0.0f, 0.0f, 0.0f);
        ScRgbHalfToBgra8(source, destination, 2, DownMapParams{});
        Check(failures, near1(destination[0], 128) && destination[4] == 0 &&
            destination[7] == 255, "two-pixel stride");
    }

    if (failures != 0) {
        std::printf("FAIL screenshot tone map: %d case(s) mismatched\n", failures);
        return 1;
    }
    std::printf("PASS screenshot tone map\n");
    return 0;
}
