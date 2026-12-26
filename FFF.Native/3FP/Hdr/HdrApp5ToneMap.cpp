#include "pch.h"
#include "3FP/Hdr/HdrApp5ToneMap.h"

#include <algorithm>
#include <cmath>

extern "C" {
#include <libavutil/hdr_dynamic_metadata.h>
}

namespace {

constexpr double kPi = 3.14159265358979323846;

double Log2(const double v) noexcept { return std::log(v) / std::log(2.0); }

bool Invert3x3(const double m[9], double out[9]) noexcept {
    const double det = m[0] * (m[4] * m[8] - m[5] * m[7]) -
        m[1] * (m[3] * m[8] - m[5] * m[6]) +
        m[2] * (m[3] * m[7] - m[4] * m[6]);
    if (std::abs(det) < 1.0e-12) return false;
    const double inv = 1.0 / det;
    out[0] = (m[4] * m[8] - m[5] * m[7]) * inv;
    out[1] = (m[2] * m[7] - m[1] * m[8]) * inv;
    out[2] = (m[1] * m[5] - m[2] * m[4]) * inv;
    out[3] = (m[5] * m[6] - m[3] * m[8]) * inv;
    out[4] = (m[0] * m[8] - m[2] * m[6]) * inv;
    out[5] = (m[2] * m[3] - m[0] * m[5]) * inv;
    out[6] = (m[3] * m[7] - m[4] * m[6]) * inv;
    out[7] = (m[1] * m[6] - m[0] * m[7]) * inv;
    out[8] = (m[0] * m[4] - m[1] * m[3]) * inv;
    return true;
}

void Mul3x3(const double a[9], const double b[9], double out[9]) noexcept {
    double r[9] = {};
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col)
            r[row * 3 + col] = a[row * 3 + 0] * b[0 * 3 + col] +
                a[row * 3 + 1] * b[1 * 3 + col] + a[row * 3 + 2] * b[2 * 3 + col];
    std::copy(r, r + 9, out);
}

bool XyToXyz(const float x, const float y, double out[3]) noexcept {
    if (!(y > 0.0) || !std::isfinite(y) || x < 0.0f || x > 1.0f) return false;
    out[0] = static_cast<double>(x) / static_cast<double>(y);
    out[1] = 1.0;
    out[2] = (1.0 - static_cast<double>(x) - static_cast<double>(y)) /
        static_cast<double>(y);
    return out[2] >= 0.0;  // spectral-locus primaries (e.g. BT.2020 red) have Z = 0
}

/// Linear RGB <-> XYZ matrix for the 8 xy chromaticities (rgb_to_xyz, xyz_to_rgb).
bool RgbMatrices(const float chroma[8], double rgbToXyz[9], double xyzToRgb[9]) noexcept {
    double primaries[3][3] = {}, white[3] = {};
    if (!XyToXyz(chroma[0], chroma[1], primaries[0]) ||
        !XyToXyz(chroma[2], chroma[3], primaries[1]) ||
        !XyToXyz(chroma[4], chroma[5], primaries[2]) ||
        !XyToXyz(chroma[6], chroma[7], white)) return false;

    // Columns are primaries' XYZ.
    double p[9] = {
        primaries[0][0], primaries[1][0], primaries[2][0],
        primaries[0][1], primaries[1][1], primaries[2][1],
        primaries[0][2], primaries[1][2], primaries[2][2] };
    double pInv[9] = {};
    if (!Invert3x3(p, pInv)) return false;
    double scale[3] = {
        pInv[0] * white[0] + pInv[1] * white[1] + pInv[2] * white[2],
        pInv[3] * white[0] + pInv[4] * white[1] + pInv[5] * white[2],
        pInv[6] * white[0] + pInv[7] * white[1] + pInv[8] * white[2] };
    if (scale[0] <= 0.0 || scale[1] <= 0.0 || scale[2] <= 0.0) return false;

    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            rgbToXyz[r * 3 + c] = p[r * 3 + c] * scale[c];
    return Invert3x3(rgbToXyz, xyzToRgb);
}

/// Chromatic adaptation matrix in XYZ for srcWhite -> dstWhite (Bradford cones,
/// ICC.1:2022 Annex E). Identity when white points already match.
void BradfordAdapt(const double srcW[3], const double dstW[3], double out[9]) noexcept {
    static constexpr double b[9] = {
        0.8951, 0.2664, -0.1614,
        -0.7502, 1.7135, 0.0367,
        0.0389, -0.0685, 1.0296 };
    static constexpr double bInv[9] = {
        0.9869929, -0.1470543, 0.1599627,
        0.4323053, 0.5183603, 0.0492912,
        -0.0085287, 0.0400428, 0.9684867 };
    auto cones = [&](const double* w, double* c) {
        for (int i = 0; i < 3; ++i)
            c[i] = b[i * 3] * w[0] + b[i * 3 + 1] * w[1] + b[i * 3 + 2] * w[2];
    };
    double cs[3], cd[3];
    cones(srcW, cs);
    cones(dstW, cd);
    if (cs[0] <= 0.0 || cs[1] <= 0.0 || cs[2] <= 0.0) {
        out[0] = out[4] = out[8] = 1.0; out[1] = out[2] = out[3] = out[5] = out[6] = out[7] = 0.0;
        return;
    }
    double d[9] = {
        cd[0] / cs[0], 0, 0,
        0, cd[1] / cs[1], 0,
        0, 0, cd[2] / cs[2] };
    double t[9] = {};
    Mul3x3(d, b, t);
    Mul3x3(bInv, t, out);
}

bool ConversionMatrix(const float srcChroma[8], const float dstChroma[8],
    float outRowMajor[9]) noexcept {
    double srcRgbXyz[9], srcXyzRgb[9], dstRgbXyz[9], dstXyzRgb[9];
    if (!RgbMatrices(srcChroma, srcRgbXyz, srcXyzRgb) ||
        !RgbMatrices(dstChroma, dstRgbXyz, dstXyzRgb)) return false;
    double sW[3], dW[3];
    sW[0] = srcRgbXyz[0] + srcRgbXyz[1] + srcRgbXyz[2];
    sW[1] = srcRgbXyz[3] + srcRgbXyz[4] + srcRgbXyz[5];
    sW[2] = srcRgbXyz[6] + srcRgbXyz[7] + srcRgbXyz[8];
    dW[0] = dstRgbXyz[0] + dstRgbXyz[1] + dstRgbXyz[2];
    dW[1] = dstRgbXyz[3] + dstRgbXyz[4] + dstRgbXyz[5];
    dW[2] = dstRgbXyz[6] + dstRgbXyz[7] + dstRgbXyz[8];
    double cat[9], t[9], m[9];
    BradfordAdapt(sW, dW, cat);
    Mul3x3(cat, srcRgbXyz, t);
    Mul3x3(dstXyzRgb, t, m);
    for (int i = 0; i < 9; ++i) {
        if (!std::isfinite(m[i])) return false;
        outRowMajor[i] = static_cast<float>(m[i]);
    }
    return true;
}

bool ValidGainChromaticities(const float c[8]) noexcept {
    for (int i = 0; i < 8; ++i)
        if (!std::isfinite(c[i]) || c[i] < 0.0f || c[i] > 1.0f) return false;
    // 6.2.1: primaries triangle has non-zero area and white lies inside it.
    const double r[2] = { c[0], c[1] }, g[2] = { c[2], c[3] }, b[2] = { c[4], c[5] };
    const double w[2] = { c[6], c[7] };
    const double area2 = (g[0] - r[0]) * (b[1] - r[1]) - (g[1] - r[1]) * (b[0] - r[0]);
    if (std::abs(area2) < 1.0e-6) return false;
    auto edge = [&](const double* p, const double* q, const double* pt) {
        return (q[0] - p[0]) * (pt[1] - p[1]) - (q[1] - p[1]) * (pt[0] - p[0]);
    };
    const double e0 = edge(r, g, w), e1 = edge(g, b, w), e2 = edge(b, r, w);
    constexpr double eps = 1.0e-9;
    const bool pos = (e0 >= -eps && e1 >= -eps && e2 >= -eps);
    const bool neg = (e0 <= eps && e1 <= eps && e2 <= eps);
    return pos || neg;
}

/// C.3.8 reference-white adaptive gain curve generator (Formulas C.1-C.6).
bool BuildReferenceWhiteCurves(const float hBaseline,
    HdrApp5Alternate outAlt[2], std::uint32_t& outCount) noexcept {
    const double hBase = hBaseline;
    outCount = hBase == 0.0 ? 0u : 2u;
    if (outCount == 0) return true;

    const double refScale = std::min(hBase / Log2(1000.0 / 203.0), 1.0);
    double hAlt[2] = { 0.0, Log2(8.0 / 3.0) * refScale };
    double yWhite[2] = { 1.0 - 0.5 * refScale, 1.0 };
    const double xk = 1.0, xmax = std::exp2(hBase), kappa = 0.65;

    for (std::uint32_t a = 0; a < 2; ++a) {
        auto& alt = outAlt[a];
        alt.headroom = static_cast<float>(hAlt[a]);
        // ComponentMixMax = 1, all others 0 (already sums to 1).
        alt.k[0] = alt.k[1] = alt.k[2] = 0.0f;
        alt.k[3] = 1.0f;
        alt.k[4] = alt.k[5] = 0.0f;

        const double yk = yWhite[a], ymax = std::exp2(hAlt[a]);
        const double xmid = (1.0 - kappa) * xk + kappa * (xk * ymax / yk);
        const double ymid = (1.0 - kappa) * yk + kappa * ymax;
        const double ax = xk - 2.0 * xmid + xmax, bx = 2.0 * xmid - 2.0 * xk, cx = xk;
        const double ay = yk - 2.0 * ymid + ymax, by = 2.0 * ymid - 2.0 * yk, cy = yk;

        float xs[8], ys[8], ms[8];
        for (std::uint32_t c = 0; c < 8; ++c) {
            const double t = static_cast<double>(c) / 7.0;  // c / (Ncp - 1), Ncp = 8
            const double x = ax * t * t + bx * t + cx;
            const double y = ay * t * t + by * t + cy;
            const double dxdt = 2.0 * ax * t + bx;
            if (!(x > 1.0e-6) || !(y > 1.0e-6) || std::abs(dxdt) < 1.0e-12) return false;
            const double mBez = (2.0 * ay * t + by) / dxdt;  // dy/dx
            xs[c] = static_cast<float>(x);
            ys[c] = static_cast<float>(Log2(y / x));
            ms[c] = static_cast<float>((x * mBez - y) / (std::log(2.0) * x * y));
        }
        for (std::uint32_t c = 0; c < 8; ++c) {
            if (!std::isfinite(xs[c]) || !std::isfinite(ys[c]) || !std::isfinite(ms[c]))
                return false;
        }
        const auto last = kApp5CurveLutSize - 1;
        for (std::uint32_t i = 0; i < kApp5CurveLutSize; ++i) {
            const float x = static_cast<float>(i) * (kApp5GainCurveMaxInput / static_cast<float>(last));
            alt.gainCurve[i] = HdrApp5::EvaluateGainCurve(xs, ys, ms, 8, x);
        }
    }
    return true;
}

}  // namespace

namespace HdrApp5 {

float EvaluateGainCurve(const float* xs, const float* ys, const float* ms,
    const std::uint32_t ncp, const float x) noexcept {
    if (ncp == 0 || xs == nullptr || ys == nullptr || ms == nullptr || !std::isfinite(x))
        return 0.0f;
    const float inX = std::max(0.0f, x);
    if (inX < xs[0]) return ys[0];
    for (std::uint32_t i = 0; i < ncp; ++i) {
        if (inX == xs[i]) return ys[i];
        if (i + 1u < ncp && inX < xs[i + 1]) {
            const double h = static_cast<double>(xs[i + 1]) - static_cast<double>(xs[i]);
            if (h <= 0.0) return ys[i];
            const double t = (static_cast<double>(inX) - xs[i]) / h;
            const double mh0 = h * static_cast<double>(ms[i]);
            const double mh1 = h * static_cast<double>(ms[i + 1]);
            const double c3 = 2.0 * ys[i] + mh0 - 2.0 * ys[i + 1] + mh1;
            const double c2 = -3.0 * ys[i] + 3.0 * ys[i + 1] - 2.0 * mh0 - mh1;
            const double c1 = mh0;
            const double c0 = ys[i];
            const double v = c3 * t * t * t + c2 * t * t + c1 * t + c0;
            return static_cast<float>(std::clamp(v, -32.0, 32.0));
        }
    }
    // Formula (12) last branch: y_{Ncp-1} + log2(x_{Ncp-1} / x) for x >= x_last.
    const float lastX = xs[ncp - 1];
    const float lastY = ys[ncp - 1];
    if (lastX <= 1.0e-6f || inX <= lastX) return lastY;
    const double v = static_cast<double>(lastY) + Log2(static_cast<double>(lastX) / inX);
    return static_cast<float>(std::clamp(v, -32.0, 32.0));
}

void ComputePchipSlopes(const float* xs, const float* ys, const std::uint32_t ncp,
    float* ms) noexcept {
    if (ncp == 0 || xs == nullptr || ys == nullptr || ms == nullptr) return;
    if (ncp == 1) { ms[0] = 0.0f; return; }

    double h[kApp5MaxControlPoints - 1] = {};
    double s[kApp5MaxControlPoints - 1] = {};
    for (std::uint32_t i = 0; i + 1u < ncp; ++i) {
        h[i] = static_cast<double>(xs[i + 1]) - static_cast<double>(xs[i]);
        s[i] = h[i] == 0.0 ? 0.0 : (static_cast<double>(ys[i + 1]) - ys[i]) / h[i];
    }

    for (std::uint32_t i = 0; i < ncp; ++i) {
        double m = 0.0;
        const bool interior = i >= 1u && xs[i - 1] < xs[i] && i + 1u < ncp && xs[i] < xs[i + 1];
        if (interior) {
            const double sm = s[i - 1], sp = s[i];
            const double hm = h[i - 1], hp = h[i];
            if (std::signbit(sm) != std::signbit(sp) || (sm == 0.0 && sp == 0.0) || sm == 0.0 || sp == 0.0) {
                m = 0.0;
            } else {
                // C.3.9 (C.8) weighted harmonic mean.
                m = 3.0 * (hm + hp) * sm * sp / ((2.0 * hm + hp) * sm + (hm + 2.0 * hp) * sp);
            }
        } else if (i + 1u < ncp && xs[i] < xs[i + 1]) {
            // Left endpoint.
            if (i + 2u < ncp && xs[i + 1] < xs[i + 2]) {
                m = ((2.0 * h[0] + h[1]) * s[0] - h[0] * s[1]) / (h[0] + h[1]);
                if (std::signbit(m) != std::signbit(s[0])) m = 0.0;
                if (m != 0.0 && std::signbit(m) != std::signbit(s[1]) && std::abs(m) > 3.0 * std::abs(s[0]))
                    m = 3.0 * s[0];
            } else {
                m = s[0];
            }
        } else if (i >= 1u && xs[i - 1] < xs[i]) {
            // Right endpoint.
            if (i >= 2u && xs[i - 2] < xs[i - 1]) {
                const double hm = h[i - 2], hp = h[i - 1];
                const double smm = s[i - 2], sm = s[i - 1];
                m = ((2.0 * hm + hp) * sm - hm * smm) / (hm + hp);
                if (std::signbit(m) != std::signbit(sm)) m = 0.0;
                if (m != 0.0 && std::signbit(m) != std::signbit(smm) && std::abs(m) > 3.0 * std::abs(sm))
                    m = 3.0 * sm;
            } else {
                m = s[i - 1];
            }
        }
        ms[i] = static_cast<float>(m);
    }
}

bool Build(const AVDynamicHDRSmpte2094App5& src, HdrApp5ToneMap& out) noexcept {
    out = HdrApp5ToneMap{};
    // C.2.1: "The minimum_application_version syntax element shall be 0 in this
    // version of the specification... A parser encountering an unrecognized
    // minimum_application_version shall ignore the entire ... bitstream."
    if (src.minimum_application_version != 0) return false;

    if (src.has_custom_hdr_reference_white_flag) {
        const auto code = std::clamp<int>(src.hdr_reference_white, 1, 50000);
        out.referenceWhiteNits = static_cast<float>(static_cast<double>(code) / 5.0);
    } else {
        out.referenceWhiteNits = kApp5DefaultReferenceWhiteNits;
    }
    out.hasAdaptiveToneMap = src.has_adaptive_tone_map_flag != 0;

    if (!out.hasAdaptiveToneMap) {
        // Reference-white anchor only; gain application space defaults to BT.2020.
        if (!ConversionMatrix(&out.chromaticities[0], &out.chromaticities[0], out.bt2020ToGain) ||
            !ConversionMatrix(&out.chromaticities[0], &out.chromaticities[0], out.gainToBt2020))
            return false;
        out.present = true;
        return true;
    }

    const double hBase = static_cast<double>(std::min<uint16_t>(src.baseline_hdr_headroom, 60000u)) / 10000.0;
    out.baselineHeadroom = static_cast<float>(hBase);

    if (src.use_reference_white_tone_mapping_flag == 0) {
        const auto mode = src.gain_application_space_chromaticities_flag;
        if (mode == 0) {
            const float c[8] = { 0.64f, 0.33f, 0.3f, 0.6f, 0.15f, 0.06f, 0.3127f, 0.329f };
            std::copy(c, c + 8, out.chromaticities);
        } else if (mode == 1) {
            const float c[8] = { 0.68f, 0.32f, 0.265f, 0.69f, 0.15f, 0.06f, 0.3127f, 0.329f };
            std::copy(c, c + 8, out.chromaticities);
        } else if (mode == 2) {
            const float c[8] = { 0.708f, 0.292f, 0.17f, 0.797f, 0.131f, 0.046f, 0.3127f, 0.329f };
            std::copy(c, c + 8, out.chromaticities);
        } else {
            for (int r = 0; r < 8; ++r)
                out.chromaticities[r] = static_cast<float>(
                    std::min<uint16_t>(src.gain_application_space_chromaticities[r], 50000u)) / 50000.0f;
        }
    }
    // For use_reference_white_tone_mapping_flag==1 C.3.8 fixes chromaticities to BT.2020.

    static constexpr float kBt2020Chroma[8] = {
        0.708f, 0.292f, 0.17f, 0.797f, 0.131f, 0.046f, 0.3127f, 0.329f };
    if (!ValidGainChromaticities(out.chromaticities) ||
        !ConversionMatrix(kBt2020Chroma, out.chromaticities, out.bt2020ToGain) ||
        !ConversionMatrix(out.chromaticities, kBt2020Chroma, out.gainToBt2020))
        return false;

    if (src.use_reference_white_tone_mapping_flag != 0) {
        HdrApp5Alternate derived[2]{};
        std::uint32_t count = 0;
        if (!BuildReferenceWhiteCurves(out.baselineHeadroom, derived, count)) return false;
        out.numAlternates = count;
        for (std::uint32_t a = 0; a < count; ++a) out.alternates[a] = derived[a];
    } else {
        const std::uint32_t nAlt = std::min<uint32_t>(src.num_alternate_images, kApp5MaxAlternates);
        out.numAlternates = nAlt;
        float prevAltH = -1.0f;
        for (std::uint32_t a = 0; a < nAlt; ++a) {
            auto& alt = out.alternates[a];
            const float hAlt = static_cast<float>(
                std::min<uint16_t>(src.alternate_hdr_headrooms[a], 60000u)) / 10000.0f;
            // 6.2.1: H_alt in [0,6], H_alt != H_baseline, strictly increasing list.
            if (!(hAlt >= 0.0f && hAlt <= 6.0f) || std::abs(hAlt - out.baselineHeadroom) < 1.0e-6f ||
                hAlt <= prevAltH)
                return false;
            prevAltH = hAlt;
            alt.headroom = hAlt;

            // C.3.6 component mixing coefficients (raw -> normalised by k_sum).
            double raw[6] = {};
            const auto type = src.component_mixing_type[a];
            if (type == 0) {
                raw[3] = 1.0;  // ComponentMixMax = 1
            } else if (type == 1) {
                raw[5] = 1.0;  // ComponentMixComponent = 1
            } else if (type == 2) {
                raw[0] = raw[1] = raw[2] = 1.0 / 6.0;
                raw[3] = 0.5;
            } else {
                for (int j = 0; j < 6; ++j)
                    raw[j] = static_cast<double>(
                        std::min<uint16_t>(src.component_mixing_coefficient[a][j], 50000u)) / 50000.0;
            }
            double kSum = 0.0;
            for (int j = 0; j < 6; ++j) kSum += raw[j];
            if (!(kSum > 1.0e-9)) return false;
            for (int j = 0; j < 6; ++j) alt.k[j] = static_cast<float>(raw[j] / kSum);

            // C.3.7 curve control points and slopes.
            const std::uint32_t ncp = static_cast<std::uint32_t>(
                std::min<uint8_t>(src.gain_curve_num_control_points_minus_1[a], 31u)) + 1u;
            const float signY = (src.baseline_hdr_headroom < src.alternate_hdr_headrooms[a]) ? 1.0f : -1.0f;
            float xs[kApp5MaxControlPoints] = {}, ys[kApp5MaxControlPoints] = {}, ms[kApp5MaxControlPoints] = {};
            for (std::uint32_t c = 0; c < ncp; ++c) {
                xs[c] = static_cast<float>(
                    std::min<uint16_t>(src.gain_curve_control_points_x[a][c], 64000u)) / 1000.0f;
                ys[c] = signY * static_cast<float>(
                    std::min<uint16_t>(src.gain_curve_control_points_y[a][c], 60000u)) / 10000.0f;
                // 6.5.2: xi in [0,64], yi in [-6,6], non-decreasing xi (equal xi requires equal yi).
                if (c > 0) {
                    if (xs[c] < xs[c - 1] - 1.0e-6f) return false;
                    if (std::abs(xs[c] - xs[c - 1]) <= 1.0e-6f && std::abs(ys[c] - ys[c - 1]) > 1.0e-5f)
                        return false;
                }
            }
            if (src.gain_curve_use_pchip_slope_flag[a] != 0) {
                ComputePchipSlopes(xs, ys, ncp, ms);
            } else {
                for (std::uint32_t c = 0; c < ncp; ++c) {
                    const int theta = std::clamp<int>(src.gain_curve_control_points_theta[a][c], 1, 35999);
                    ms[c] = static_cast<float>(std::tan(static_cast<double>(theta - 18000) * kPi / 36000.0));
                }
            }
            const auto last = kApp5CurveLutSize - 1;
            for (std::uint32_t i = 0; i < kApp5CurveLutSize; ++i) {
                const float x = static_cast<float>(i) * (kApp5GainCurveMaxInput / static_cast<float>(last));
                alt.gainCurve[i] = EvaluateGainCurve(xs, ys, ms, ncp, x);
            }
        }
    }

    // 6.2.5: sorted list of headrooms with baseline (zero gain) inserted.
    out.slotCount = out.numAlternates + 1u;
    for (std::uint32_t i = 0; i < out.slotCount; ++i) {
        if (i < out.numAlternates) {
            out.sortedHeadroom[i] = out.alternates[i].headroom;
            out.sortedAlternate[i] = static_cast<std::int32_t>(i);
        } else {
            out.sortedHeadroom[i] = out.baselineHeadroom;
            out.sortedAlternate[i] = -1;
        }
    }
    for (std::uint32_t i = 1; i < out.slotCount; ++i) {
        const float hv = out.sortedHeadroom[i];
        const std::int32_t ai = out.sortedAlternate[i];
        std::uint32_t j = i;
        while (j > 0 && out.sortedHeadroom[j - 1] > hv) {
            out.sortedHeadroom[j] = out.sortedHeadroom[j - 1];
            out.sortedAlternate[j] = out.sortedAlternate[j - 1];
            --j;
        }
        out.sortedHeadroom[j] = hv;
        out.sortedAlternate[j] = ai;
    }

    out.present = true;
    return true;
}

void ComputeHeadroomBlend(const HdrApp5ToneMap& m, const float displayPeakNits,
    float& outTargetWhiteNits, float& outTargetPeakNits,
    float outWeights[kApp5MaxAlternates]) noexcept {
    for (int a = 0; a < kApp5MaxAlternates; ++a) outWeights[a] = 0.0f;
    const float d = std::isfinite(displayPeakNits)
        ? std::clamp(displayPeakNits, 1.0f, 10000.0f) : 1000.0f;
    // L_white,target = min(203, D): reference white lands at SDR peak on SDR and at
    // BT.2408 HDR reference white (203 nits) on HDR displays.
    outTargetWhiteNits = std::min(kApp5DefaultReferenceWhiteNits, d);
    const double hTarget = Log2(static_cast<double>(d) / outTargetWhiteNits);
    outTargetPeakNits = d;

    if (!m.hasAdaptiveToneMap || m.slotCount == 0) return;

    const double hMin = m.sortedHeadroom[0];
    const double hMax = m.sortedHeadroom[m.slotCount - 1];
    const double hc = std::clamp(hTarget, hMin, hMax);
    outTargetPeakNits = outTargetWhiteNits * static_cast<float>(std::exp2(hc));

    // Exact headroom match (Formula 2): one slot takes weight 1.
    for (std::uint32_t i = 0; i < m.slotCount; ++i) {
        if (std::abs(static_cast<double>(m.sortedHeadroom[i]) - hc) < 1.0e-5) {
            const auto a = m.sortedAlternate[i];
            if (a >= 0 && a < kApp5MaxAlternates) outWeights[a] = 1.0f;
            return;
        }
    }
    // Interior of a bracket (Formulas 3 and 4): baseline's zero gain drops out,
    // so only alternate slots contribute to G(C).
    for (std::uint32_t i = 0; i + 1u < m.slotCount; ++i) {
        const double h0 = m.sortedHeadroom[i], h1 = m.sortedHeadroom[i + 1];
        if (hc > h0 && hc < h1 && h1 > h0) {
            const double w0 = (hc - h1) / (h0 - h1);
            const double w1 = 1.0 - w0;
            const auto a0 = m.sortedAlternate[i], a1 = m.sortedAlternate[i + 1];
            if (a0 >= 0 && a0 < kApp5MaxAlternates) outWeights[a0] += static_cast<float>(w0);
            if (a1 >= 0 && a1 < kApp5MaxAlternates) outWeights[a1] += static_cast<float>(w1);
            return;
        }
    }
}

}  // namespace HdrApp5
