#include "pch.h"
#include "3FP/Hdr/HdrVividToneMap.h"

#include <algorithm>
#include <cmath>

namespace {

constexpr double kPqM1 = 2610.0 / 16384.0;
constexpr double kPqM2 = 2523.0 / 4096.0 * 128.0;
constexpr double kPqC1 = 3424.0 / 4096.0;
constexpr double kPqC2 = 2413.0 / 4096.0 * 32.0;
constexpr double kPqC3 = 2392.0 / 4096.0 * 32.0;

double Clamp(double v, double lo, double hi) noexcept {
    return std::min(std::max(v, lo), hi);
}

double PqToNitsD(double code) noexcept {
    if (!std::isfinite(code)) return 0.0;
    const double v = Clamp(code, 0.0, 1.0);
    const double p = std::pow(v, 1.0 / kPqM2);
    const double num = std::max(p - kPqC1, 0.0);
    const double den = kPqC2 - kPqC3 * p;
    if (den <= 1e-15) return 10000.0;
    const double l = std::pow(num / den, 1.0 / kPqM1);
    return 10000.0 * Clamp(l, 0.0, 1.0);
}

double NitsToPqD(double nits) noexcept {
    if (!std::isfinite(nits)) return 0.0;
    const double y = std::pow(Clamp(nits / 10000.0, 0.0, 1.0), kPqM1);
    const double num = kPqC1 + kPqC2 * y;
    const double den = 1.0 + kPqC3 * y;
    return std::pow(num / den, kPqM2);
}

struct CurveParams {
    double mp = 4.0;
    double mm = 2.4;
    double mn = 1.0;
    double ma = 1.0;
    double mb = 0.0;
    double K1 = 1.0;
    double K2 = 1.0;
    double K3 = 1.0;
};

// f(L) from formula (19), without m_a / m_b, used for both m_a normalization
// and the base curve H(L) = m_a * f(L) + m_b.
double BaseRatio(double L, const CurveParams& p) noexcept {
    const double l = Clamp(L, 0.0, 1.0);
    if (l <= 0.0) return 0.0;
    const double lmn = std::pow(l, p.mn);
    const double den = (p.K1 * p.mp - p.K2) * lmn + p.K3;
    if (den <= 1e-12) return 0.0;
    const double r = p.mp * lmn / den;
    if (!(r > 0.0)) return 0.0;
    return std::pow(r, p.mm);
}

double BaseCurve(double L, const CurveParams& p) noexcept {
    return p.ma * BaseRatio(L, p) + p.mb;
}

// dH/dL from formulas (48), (66), (85).  The formula is singular at L = 0;
// the curve's value is finite there, so return zero slope.
double BaseDerivative(double L, const CurveParams& p) noexcept {
    const double l = Clamp(L, 1e-7, 1.0);
    if (L <= 1e-7) return 0.0;
    const double lmn = std::pow(l, p.mn);
    const double den = (p.K1 * p.mp - p.K2) * lmn + p.K3;
    if (den <= 1e-12) return 0.0;
    const double ratio = p.mp * lmn / den;
    if (!(ratio > 0.0)) return 0.0;
    const double dgd = std::pow(ratio, p.mm + 1.0) *
        std::pow(1.0 / std::max(lmn * p.mp, 1e-12), 2.0);
    const double d = p.ma * p.mm * p.mp * p.K3 * p.mn *
        std::pow(l, p.mn - 1.0) * dgd;
    return std::isfinite(d) ? d : 0.0;
}

double Mart(double mp) noexcept {
    if (mp < 2.5) return 0.990;
    if (mp < 3.5) return 0.990 - (mp - 2.5) * 0.111;
    if (mp < 4.5) return 0.879 - (mp - 3.5) * 0.102;
    if (mp < 7.5) return 0.777 - (mp - 4.5) * 0.079;
    return 0.540;
}

struct SplineSegs {
    bool valid = false;
    double th1 = 0.0, th2 = 0.0, th3 = 0.0;
    double a0 = 0.0, b0 = 0.0, c0 = 0.0, d0 = 0.0;
    double a1 = 0.0, b1 = 0.0, c1 = 0.0, d1 = 0.0;
};

// Cubic spline coefficients for the two spans [TH1, TH2] and [TH2, TH3].
// Formulas (49)-(53), (67)-(71), (89)-(93) are identical after naming the
// boundary values VA1/VA2/VA3 and slopes GD1/GD3.
bool MakeSpline(double th1, double th2, double th3,
    double va1, double va2, double va3, double gd1, double gd3,
    SplineSegs& out) noexcept {
    const double h1 = th2 - th1;
    const double h2 = th3 - th2;
    if (!(h1 > 1e-6 && h2 > 1e-6) ||
        !std::isfinite(va1) || !std::isfinite(va2) || !std::isfinite(va3) ||
        !std::isfinite(gd1) || !std::isfinite(gd3)) {
        return false;
    }
    const double h1sq = h1 * h1;
    const double h2sq = h2 * h2;
    const double denB = 2.0 * h1 * h2 * (h1 + h2);
    if (denB <= 1e-12) return false;
    const double B1 = (-3.0 * (va1 * h2sq + va2 * h1sq - va3 * h1sq - h2sq * va2)
        - h1 * h2 * (h1 * gd3 + gd1 * h2)) / denB;
    const double C0 = (3.0 * (va2 - va1) - 2.0 * gd1 * h1 - B1 * h1) / h1sq;
    const double D0 = (h1 * gd1 + h1 * B1 + 2.0 * va1 - 2.0 * va2) / (h1sq * h1);
    const double C1 = C0 + 3.0 * D0 * h1;
    const double D1 = -(va3 - va2 - h2 * gd3 + C0 * h2sq + 3.0 * D0 * h1 * h2sq) /
        (2.0 * h2sq * h2);
    if (!std::isfinite(B1) || !std::isfinite(C0) || !std::isfinite(D0) ||
        !std::isfinite(C1) || !std::isfinite(D1)) {
        return false;
    }
    out.valid = true;
    out.th1 = th1; out.th2 = th2; out.th3 = th3;
    out.a0 = va1; out.b0 = gd1; out.c0 = C0; out.d0 = D0;
    out.a1 = va2; out.b1 = B1; out.c1 = C1; out.d1 = D1;
    return true;
}

double EvalSpline(const SplineSegs& s, double L) noexcept {
    if (L >= s.th2) {
        const double h = L - s.th2;
        return s.a1 + s.b1 * h + s.c1 * h * h + s.d1 * h * h * h;
    }
    const double h = L - s.th1;
    return s.a0 + s.b0 * h + s.c0 * h * h + s.d0 * h * h * h;
}

} // namespace

namespace HdrVivid {

float PqToNits(float code) noexcept {
    return static_cast<float>(PqToNitsD(code));
}

float NitsToPq(float nits) noexcept {
    return static_cast<float>(NitsToPqD(nits));
}

bool Build(const HdrVividRawMetadata& raw, float masteringMaxNits,
    float displayPeakNits, bool hdrOutput, HdrVividCurve& out) noexcept {
    out = {};
    if (!raw.present) return false;
    const HdrVividWindowParam& w = raw.window;
    if (!std::isfinite(w.minimumMaxRgb) || !std::isfinite(w.averageMaxRgb) ||
        !std::isfinite(w.varianceMaxRgb) || !std::isfinite(w.maximumMaxRgb)) {
        return false;
    }

    const double displayNits = Clamp(
        (std::isfinite(displayPeakNits) && displayPeakNits > 0.0f) ? displayPeakNits : 1000.0,
        1.0, 10000.0);
    const double MaxDisplayPQ = Clamp(NitsToPqD(displayNits), 0.0, 1.0);
    constexpr double MinDisplayPQ = 0.0;
    const double masterNits = Clamp(
        (std::isfinite(masteringMaxNits) && masteringMaxNits > 0.0f) ? masteringMaxNits : 1000.0,
        1.0, 10000.0);
    const double MaxRefDisplay = Clamp(NitsToPqD(masterNits), 0.0, 1.0);

    // Choose the parameter set addressed to this output.  A target of
    // 2080/4095 (SDR MaxDisplayPQ) is explicitly reserved for SDR output by
    // 7.4.8.  For HDR output skip it; for SDR output prefer it.
    int chosen = -1;
    if (w.toneMappingModeFlag) {
        const int count = std::clamp(w.toneMappingParamNum, 0, 2);
        if (count <= 0) return false;
        double bestDistance = 1e9;
        for (int i = 0; i < count; ++i) {
            const HdrVividToneMappingParam& candidate = w.tm[i];
            if (!std::isfinite(candidate.targetedSystemDisplay) ||
                candidate.targetedSystemDisplay <= 0.0f) {
                continue;
            }
            const double targeted = Clamp(candidate.targetedSystemDisplay, 0.0, 1.0);
            const bool isSdrTarget = std::fabs(targeted * 4095.0 - 2080.0) < 0.75;
            if (hdrOutput && isSdrTarget) continue;
            if (!hdrOutput && isSdrTarget) {
                chosen = i;
                break;
            }
            const double distance = std::fabs(targeted - MaxDisplayPQ);
            if (distance < bestDistance) {
                bestDistance = distance;
                chosen = i;
            }
        }
        if (chosen < 0 && hdrOutput) {
            // The bitstream only carries SDR-targeted parameters; do not
            // pretend they are an HDR curve.
            return false;
        }
    }

    const HdrVividToneMappingParam* tp = chosen >= 0 ? &w.tm[chosen] : nullptr;
    const bool hasBase = w.toneMappingModeFlag && tp != nullptr && tp->baseEnable;
    const bool splineFlag = hasBase && tp->splineEnable;
    const int splineCount = splineFlag ? std::clamp(tp->splineNum, 1, 2) : 1;

    // 9.2.2 statistics and max_lum.
    const double maxRgb = Clamp(w.maximumMaxRgb, 0.0, 1.0);
    const double avg = Clamp(w.averageMaxRgb, 0.0, 1.0);
    const double variance = Clamp(w.varianceMaxRgb, 0.0, 1.0);
    const double max1 = 0.2 * maxRgb + 0.8 * avg + 0.4 * variance;
    double maxLum = max1 > MaxRefDisplay ? MaxRefDisplay
        : (max1 >= 0.5081 ? max1 : 0.5081);
    if (maxLum > MaxRefDisplay) maxLum = MaxRefDisplay;
    if (maxLum < MaxDisplayPQ) maxLum = MaxDisplayPQ;
    maxLum = Clamp(maxLum, 0.0, 1.0);

    // 9.2.3 initial statistics-only curve.
    double mp0;
    if (avg > 0.6) {
        mp0 = 3.5;
    } else if (avg < 0.3) {
        mp0 = 4.0;
    } else {
        const double wgt = (avg - 0.3) / 0.3;
        mp0 = 3.5 * wgt + 4.0 * (1.0 - wgt);
    }
    double mp;
    if (maxLum > 0.9) {
        mp = mp0 + 0.6;
    } else if (maxLum < 0.75) {
        mp = mp0;
    } else {
        mp = mp0 + 0.6 * ((maxLum - 0.75) / 0.15);
    }

    CurveParams p;
    p.mp = mp;
    p.mm = 2.4;
    p.mn = 1.0;
    p.mb = MinDisplayPQ;
    p.K1 = p.K2 = p.K3 = 1.0;
    p.ma = (MaxDisplayPQ - MinDisplayPQ) / std::max(BaseRatio(maxLum, p), 1e-9);

    bool rawPreserve = false;
    if (hasBase) {
        const HdrVividToneMappingParam& t = *tp;
        const double rawK1 = t.k1 <= 1 ? static_cast<double>(t.k1) : 1.0;
        const double rawK2 = t.k2 <= 1 ? static_cast<double>(t.k2) : 1.0;
        const double rawK3 = t.k3 == 2 ? maxRgb : 1.0;
        const double rawMp = Clamp(t.mP0, 0.001, 10.0);
        const double rawMm = Clamp(t.mM0, 0.01, 10.0);
        const double rawMn = Clamp(t.mN0, 0.01, 10.0);
        const double targeted = Clamp(t.targetedSystemDisplay, 1e-6, 1.0);
        const int mode = t.deltaMode;
        const bool equalTarget =
            std::lround(targeted * 4095.0) == std::lround(MaxDisplayPQ * 4095.0);
        if (mode == 3 || equalTarget) {
            // 9.2.1 3): bitstream curve is already authored for this display.
            rawPreserve = true;
            p.mp = rawMp;
            p.mm = rawMm;
            p.mn = rawMn;
            p.ma = t.mA0;
            p.mb = t.mB0;
            p.K1 = rawK1;
            p.K2 = rawK2;
            p.K3 = rawK3;
        } else if (mode == 0 || mode == 2 || mode == 4 || mode == 6) {
            // 9.2.4 / 9.2.5 process 1.
            const double delta = (mode == 2 || mode == 6) ? -t.delta : t.delta;
            const double lumTerm = std::pow(
                std::fabs(PqToNitsD(MaxDisplayPQ) - PqToNitsD(targeted)) / 100.0, 0.5);
            p.mp = Clamp(rawMp + delta * lumTerm, 3.0, 7.5);
            p.mm = rawMm;
            p.mn = rawMn;
            p.K1 = rawK1;
            p.K2 = rawK2;
            p.K3 = rawK3;
            const double scale = (MaxDisplayPQ - MinDisplayPQ) / targeted;
            p.ma = t.mA0 * scale;
            p.mb = t.mB0 * scale;
        } else {
            // 9.2.5 process 2 (delta modes 1 and 5, and conservative handling
            // for any reserved mode): blend raw and statistics-only curves.
            const double lumTerm = std::pow(
                std::fabs(PqToNitsD(MaxDisplayPQ) - PqToNitsD(targeted)) / 100.0, 0.5);
            const double wgt = Clamp(t.delta * lumTerm, 0.0, 1.0);
            p.mp = rawMp * wgt + mp * (1.0 - wgt);
            p.mm = rawMm * wgt + 2.4 * (1.0 - wgt);
            p.mn = rawMn * wgt + 1.0 * (1.0 - wgt);
            p.K1 = rawK1 * wgt + 1.0 * (1.0 - wgt);
            p.K2 = rawK2 * wgt + 1.0 * (1.0 - wgt);
            p.K3 = rawK3 * wgt + 1.0 * (1.0 - wgt);
            p.mb = MinDisplayPQ;
            p.ma = (MaxDisplayPQ - MinDisplayPQ) /
                std::max(BaseRatio(maxLum, p), 1e-9);
        }
    }

    // 9.3.2.2 default linear-spline interval parameters.
    double th0;
    double mb00;
    double baseOffset = 0.0;
    if (avg > 0.6) {
        th0 = 0.1;
        mb00 = 0.96;
    } else if (avg < 0.3) {
        th0 = 0.25;
        mb00 = 1.0;
    } else {
        const double wgt = (avg - 0.3) / 0.3;
        th0 = 0.1 * wgt + 0.25 * (1.0 - wgt);
        mb00 = 0.96 * wgt + 1.0 * (1.0 - wgt);
    }

    int thMode0 = 0;
    int thMode1 = 0;
    if (hasBase && splineFlag) {
        thMode0 = std::clamp(tp->spline[0].thMode, 0, 3);
        if (splineCount > 1) thMode1 = std::clamp(tp->spline[1].thMode, 0, 3);
        if (thMode0 == 0) {
            th0 = Clamp(tp->spline[0].th, 0.0, 1.0);
            const int rawMb = std::clamp(tp->spline[0].thEnableMbRaw, 0, 255);
            mb00 = (rawMb >> 2) / 63.0;
            baseOffset = (rawMb & 3) * (0.1 / 3.0);
        }
    }

    // Provisional TH3[1] needed by 9.2.6 (formula 26 uses the raw first
    // spline entry when 3Spline parameters are present).
    const bool rawFirstProcess1 = hasBase && splineFlag && thMode0 == 0;
    const bool rawFirstProcess2 = hasBase && splineFlag && thMode0 != 0;
    const bool hasRawSpline = hasBase && splineFlag;
    const double th0Raw = hasRawSpline ? Clamp(tp->spline[0].th, 0.0, 1.0) : th0;
    const double th3FirstProvisional = hasRawSpline
        ? Clamp(th0Raw + Clamp(tp->spline[0].delta1, 0.0, 1.0) +
            Clamp(tp->spline[0].delta2, 0.0, 1.0), 0.0, 1.0)
        : Clamp(th0 + 0.225, 0.0, 1.0);

    // 9.2.6 m_b adjustment.
    if (!rawPreserve) {
        double mb0 = p.mb;
        const bool clampModes = !hasBase || tp->deltaMode < 3;
        if (hasBase && clampModes && p.ma > Mart(p.mp)) {
            const double maT = Mart(p.mp);
            const double hMax = maT * BaseRatio(maxLum, p); // formula (24), no +m_b
            const double denom = 1.0 - hMax / maxLum;
            double wa = denom > 1e-9
                ? (MaxDisplayPQ / maxLum - hMax / maxLum) / denom : 1.0;
            wa = Clamp(wa, 0.0, 1.0);
            mb0 = (1.0 - wa) * p.mb;
        }
        const double va3 = p.ma * BaseRatio(Clamp(th3FirstProvisional, 0.0, 1.0), p) + mb0;
        const int modeForClamp = hasBase ? tp->deltaMode : 0;
        if (va3 > th3FirstProvisional && va3 > 0.0 &&
            modeForClamp != 2 && modeForClamp != 3 && modeForClamp != 6) {
            p.mb = mb0 - (va3 - th3FirstProvisional);
        } else {
            p.mb = mb0;
        }
    }

    // 9.3.2.4 linear-spline adjustment.
    if (hasBase && tp->deltaMode < 3 && p.ma > Mart(p.mp)) {
        const double maT = Mart(p.mp);
        const double hMax = maT * BaseRatio(maxLum, p) + p.mb;
        const double denom = 1.0 - hMax / maxLum;
        double wa = denom > 1e-9
            ? (MaxDisplayPQ / maxLum - hMax / maxLum) / denom : 1.0;
        wa = Clamp(wa, 0.0, 1.0);
        const double midMB = mb00;
        const double midTH = th0;
        mb00 = Clamp(midMB + (1.0 - midMB) * wa, midMB, 1.0);
        th0 = Clamp(midTH + (maxLum - midTH) * wa, midTH, 1.0);
    }

    // Cubic spline interval construction.
    SplineSegs firstSpline;

    if (rawFirstProcess1) {
        // 9.3.3.3 process 1 for TH_mode 0: interval bounds come from the
        // bitstream deltas.
        const double th1s = Clamp(th0, 0.0, 1.0);
        const double th2s = Clamp(th1s + Clamp(tp->spline[0].delta1, 0.0, 1.0), 0.0, 1.0);
        const double th3s = Clamp(th2s + Clamp(tp->spline[0].delta2, 0.0, 1.0), 0.0, 1.0);
        // TH3[0] may legitimately be 0 (the real FATE Vivid sample carries
        // th_enable=0 with TH_mode=0); only the two span widths must be positive.
        if (th2s > th1s + 1e-6 && th3s > th2s + 1e-6) {
            const double va1 = mb00 * th1s + baseOffset;
            double va3 = BaseCurve(th3s, p);
            const int dm = tp->deltaMode;
            if (va3 > th3s && dm != 2 && dm != 3 && dm != 6) va3 = th3s;
            double va2 = va1 + (th2s - th1s) * (va3 - va1) / (th3s - th1s) +
                (va3 - va1) * Clamp(tp->spline[0].strength, -1.0, 1.0) / 2.0;
            if (va2 > th2s && dm != 2 && dm != 3 && dm != 6) va2 = th2s;
            MakeSpline(th1s, th2s, th3s, va1, va2, va3, mb00,
                BaseDerivative(th3s, p), firstSpline);
        }
    } else if (rawFirstProcess2) {
        // 9.3.3.4 process 2 with j = 0 when TH_mode[0] is 1..3.
        const int dm = tp->deltaMode;
        const bool specialMode = thMode0 == 1 || thMode0 == 2;
        const bool noClampMode = dm == 2 || dm == 6;
        const HdrVividSplineParam& sp = tp->spline[0];
        double sTh1 = Clamp(sp.th, 0.0, 1.0);
        double sTh2 = sTh1 + Clamp(sp.delta1, 0.0, 1.0);
        double sTh3 = sTh2 + Clamp(sp.delta2, 0.0, 1.0);
        double va1 = BaseCurve(sTh1, p);
        double va3 = BaseCurve(sTh3, p);
        if (specialMode) {
            if (dm == 3) {
                va3 = Clamp(tp->targetedSystemDisplay, 0.0, 1.0);
            } else {
                va3 = MaxDisplayPQ;
                if (va3 > sTh3 && !noClampMode) {
                    sTh3 = va3;
                    sTh2 = sTh1 + (sTh3 - sTh1) / 2.0;
                }
            }
        }
        if (sTh2 > sTh1 + 1e-6 && sTh3 > sTh2 + 1e-6) {
            const double strength = Clamp(sp.strength, -1.0, 1.0);
            double va2 = va1 + (sTh2 - sTh1) * (va3 - va1) / (sTh3 - sTh1) +
                (va3 - va1) * strength / 2.0;
            if (specialMode && va2 > sTh2 && !noClampMode && dm != 3) va2 = sTh2;
            const double gd1 = BaseDerivative(sTh1, p);
            const double gd2 = BaseDerivative(sTh2, p);
            double gd3 = gd2;
            if (specialMode && std::fabs(va3 - sTh3) < 1e-9 &&
                dm != 2 && dm != 3 && dm != 6) {
                gd3 = 1.0;
            } else if (thMode0 == 1) {
                const double midT = (va3 - va1) / (sTh3 - sTh1);
                const double downT = std::max(gd1, (va3 - va1) * 0.1 / (sTh3 - sTh1));
                const double upT = std::max(gd1, (va3 - va1) / (sTh3 - sTh2));
                gd3 = strength < 0.0
                    ? downT * (-strength) + midT * (1.0 + strength)
                    : upT * strength + midT * (1.0 - strength);
                gd3 = std::min(gd3, 1.0);
            } else if (thMode0 == 2) {
                const double mbSpec = static_cast<double>(
                    std::clamp(sp.thEnableMbRaw, 0, 255)) * 1.1 / 255.0;
                gd3 = gd2 - mbSpec;
            }
            MakeSpline(sTh1, sTh2, sTh3, va1, va2, va3, gd1, gd3, firstSpline);
        }
    } else {
        // 9.3.3.2 process 0 default: TH2 = TH3[0] + 0.15,
        // TH3 = TH2 + 0.5 * TH2 - 0.5 * TH3[0].
        const double th1s = Clamp(th0, 0.0, 1.0);
        const double th2s = Clamp(th1s + 0.15, 0.0, 1.0);
        const double th3s = Clamp(th2s + 0.5 * th2s - 0.5 * th1s, 0.0, 1.0);
        if (th2s > th1s + 1e-6 && th3s > th2s + 1e-6) {
            const double va1 = mb00 * th1s;
            const double va3 = BaseCurve(th3s, p);
            const double va2 = va1 + (th2s - th1s) * (va3 - va1) / (th3s - th1s);
            MakeSpline(th1s, th2s, th3s, va1, va2, va3,
                mb00, BaseDerivative(th3s, p), firstSpline);
        }
    }

    // Second cubic spline interval from 3Spline_TH[1] (process 2 for j = 1),
    // valid for any TH_mode; the mode only controls endpoint handling.
    SplineSegs secondSpline;
    if (hasBase && splineFlag && splineCount > 1 && firstSpline.valid) {
        const int dm = tp->deltaMode;
        const HdrVividSplineParam& sp = tp->spline[1];
        const bool specialMode = thMode1 == 1 || thMode1 == 2;
        const bool noClampMode = dm == 2 || dm == 6;
        const double firstEnd = firstSpline.th3;
        double sTh1 = Clamp(sp.th, 0.0, 1.0);
        double sTh2 = sTh1 + Clamp(sp.delta1, 0.0, 1.0);
        double sTh3 = sTh2 + Clamp(sp.delta2, 0.0, 1.0);
        if (sTh3 >= firstEnd - 1e-6) {
            if (sTh1 < firstEnd - 1e-6) {
                sTh1 = firstEnd;
                sTh2 = (sTh1 + sTh3) / 2.0;
            }
            double va1 = BaseCurve(sTh1, p);
            double va3 = BaseCurve(sTh3, p);
            if (specialMode) {
                if (dm == 3) {
                    va3 = Clamp(tp->targetedSystemDisplay, 0.0, 1.0);
                } else {
                    va3 = MaxDisplayPQ;
                    if (va3 > sTh3 && !noClampMode) {
                        sTh3 = va3;
                        sTh2 = sTh1 + (sTh3 - sTh1) / 2.0;
                    }
                }
            }
            if (sTh2 > sTh1 + 1e-6 && sTh3 > sTh2 + 1e-6) {
                const double strength = Clamp(sp.strength, -1.0, 1.0);
                double va2 = va1 + (sTh2 - sTh1) * (va3 - va1) / (sTh3 - sTh1) +
                    (va3 - va1) * strength / 2.0;
                if (specialMode && va2 > sTh2 && !noClampMode && dm != 3) va2 = sTh2;
                const double gd1 = BaseDerivative(sTh1, p);
                const double gd2 = BaseDerivative(sTh2, p);
                double gd3 = gd2;
                if (specialMode && std::fabs(va3 - sTh3) < 1e-9 &&
                    dm != 2 && dm != 3 && dm != 6) {
                    gd3 = 1.0;
                } else if (thMode1 == 1) {
                    const double midT = (va3 - va1) / (sTh3 - sTh1);
                    const double downT = std::max(gd1, (va3 - va1) * 0.1 / (sTh3 - sTh1));
                    const double upT = std::max(gd1, (va3 - va1) / (sTh3 - sTh2));
                    gd3 = strength < 0.0
                        ? downT * (-strength) + midT * (1.0 + strength)
                        : upT * strength + midT * (1.0 - strength);
                    gd3 = std::min(gd3, 1.0);
                } else if (thMode1 == 2) {
                    const double mbSpec = static_cast<double>(
                        std::clamp(sp.thEnableMbRaw, 0, 255)) * 1.1 / 255.0;
                    gd3 = gd2 - mbSpec;
                }
                MakeSpline(sTh1, sTh2, sTh3, va1, va2, va3, gd1, gd3, secondSpline);
            }
        }
    }

    const double th0Final = firstSpline.valid ? firstSpline.th1 : th0;

    auto Evaluate = [&](double L) noexcept -> double {
        if (L <= 0.0) return 0.0;
        if (L < th0Final) {
            return (rawFirstProcess1 ? baseOffset : 0.0) + mb00 * L;
        }
        if (firstSpline.valid && L < firstSpline.th3) {
            return EvalSpline(firstSpline, L);
        }
        if (secondSpline.valid) {
            if (L >= secondSpline.th1 && L < secondSpline.th2) {
                const double h = L - secondSpline.th1;
                return secondSpline.a0 + secondSpline.b0 * h +
                    secondSpline.c0 * h * h + secondSpline.d0 * h * h * h;
            }
            if (L >= secondSpline.th2 && L < secondSpline.th3) {
                const double h = L - secondSpline.th2;
                return secondSpline.a1 + secondSpline.b1 * h +
                    secondSpline.c1 * h * h + secondSpline.d1 * h * h * h;
            }
            if (L >= secondSpline.th3) {
                if (thMode1 == 1 || thMode1 == 2) {
                    const double hEnd = secondSpline.th3 - secondSpline.th2;
                    const double slopeEnd = 3.0 * secondSpline.d1 * hEnd * hEnd +
                        2.0 * secondSpline.c1 * hEnd + secondSpline.b1;
                    const double baseEnd = secondSpline.d1 * hEnd * hEnd * hEnd +
                        secondSpline.c1 * hEnd * hEnd + secondSpline.b1 * hEnd +
                        secondSpline.a1;
                    return baseEnd + slopeEnd * (L - secondSpline.th3);
                }
                return BaseCurve(L, p);
            }
        }
        return BaseCurve(L, p);
    };

    out.present = true;
    out.maxLum = static_cast<float>(maxLum);
    out.maxDisplayPq = static_cast<float>(MaxDisplayPQ);
    out.targetNits = static_cast<float>(displayNits);
    out.baseMp = static_cast<float>(p.mp);
    out.baseMa = static_cast<float>(p.ma);
    out.baseMb = static_cast<float>(p.mb);

    const double invCount = 1.0 / static_cast<double>(kHdrVividCurveLutSize - 1);
    for (std::uint32_t i = 0; i < kHdrVividCurveLutSize; ++i) {
        const double L = static_cast<double>(i) * invCount;
        const double v = Evaluate(L);
        out.curveLut[i] = static_cast<float>(
            std::isfinite(v) ? Clamp(v, 0.0, 1.0) : 0.0);
    }

    // 9.5 colour saturation adjustment, baked by source maximum PQ code.
    const bool satMapping = w.colorSaturationMapping && w.colorSaturationNum >= 1;
    out.saturationEnabled = satMapping;
    if (!satMapping) {
        for (std::uint32_t i = 0; i < kHdrVividCurveLutSize; ++i) {
            out.saturationLut[i] = 1.0f;
        }
        return true;
    }

    const double c0 = Clamp(w.colorSaturationGain[0], 0.0, 4.0);
    const int rawGain1 = std::clamp(
        static_cast<int>(std::lround(w.colorSaturationGain[1] * 128.0)), 0, 255);
    const double c1 = static_cast<double>(rawGain1 & 0xFC) / 128.0;
    const int mExp = 1 << (rawGain1 & 0x03);
    const double tml = MaxDisplayPQ;
    const double rml = MaxRefDisplay;
    const double top = out.curveLut[kHdrVividCurveLutSize - 1];
    double b = 1.0;
    if (tml > 1e-6) {
        b = Clamp(std::pow(std::max(top, 1e-6) / tml, c0), 0.8, 1.0);
    }
    const double a = rml > 1e-6 ? tml / rml : 1.0;
    for (std::uint32_t i = 0; i < kHdrVividCurveLutSize; ++i) {
        const double src = static_cast<double>(i) * invCount;
        const double mapped = out.curveLut[i];
        double sca;
        if (src > tml && w.colorSaturationNum >= 2 && rml > tml + 1e-6) {
            if (src < rml) {
                const double den = rml - a * rml;
                const double ratio = den > 1e-9
                    ? Clamp((src - a * rml) / den, 0.0, 1.0) : 1.0;
                sca = b - c1 * 0.4 * std::pow(ratio, static_cast<double>(mExp));
            } else {
                sca = b - c1 * 0.4;
            }
            sca = Clamp(sca, 0.0, 1.0);
        } else {
            const double ratio = src > 1e-6 ? mapped / src : 1.0;
            sca = Clamp(std::pow(std::max(ratio, 1e-6), c0), 0.8, 1.0);
        }
        out.saturationLut[i] = static_cast<float>(std::isfinite(sca) ? sca : 1.0);
    }
    return true;
}

} // namespace HdrVivid