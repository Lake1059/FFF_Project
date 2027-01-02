#include "pch.h"
#include "3FP/Hdr/HdrMetadataParse.h"

extern "C" {
#include <libavutil/hdr_dynamic_metadata.h>
#include <libavutil/hdr_dynamic_vivid_metadata.h>
#include <libavutil/rational.h>
}

#include <algorithm>
#include <cmath>

namespace {

/// av_q2d on a rational that may be unset/invalid. Unset AVRationals are
/// {0,0} or {1,0}; both would divide by zero, so guard before converting.
bool RationalToDouble(const AVRational value, double& out) noexcept {
    if (value.den == 0) return false;
    const auto converted = av_q2d(value);
    if (!std::isfinite(converted)) return false;
    out = converted;
    return true;
}

/// A value that must land in [0,1] to be usable as a normalised signal.
bool RationalUnit(const AVRational value, float& out) noexcept {
    double converted = 0.0;
    if (!RationalToDouble(value, converted)) return false;
    if (converted < 0.0 || converted > 1.0) return false;
    out = static_cast<float>(converted);
    return true;
}

/// Same, but tolerates the tiny overshoot that fixed-point encoders produce
/// (e.g. 1.0000001) by clamping instead of rejecting.
bool RationalUnitTolerant(const AVRational value, float& out) noexcept {
    double converted = 0.0;
    if (!RationalToDouble(value, converted)) return false;
    if (converted < -1.0e-4 || converted > 1.0 + 1.0e-4) return false;
    out = static_cast<float>(std::clamp(converted, 0.0, 1.0));
    return true;
}

/// Parse one optional 25x25-capped actual-peak table. Malformed or absent
/// tables simply stay present=false (an optional refinement, never a reason to
/// reject the window's tone curve).
void ParseActualPeakTable(const std::uint8_t flag, const std::uint8_t rows,
    const std::uint8_t cols,
    const AVRational (&coded)[25][25], HdrActualPeakTable& out) noexcept {
    out = HdrActualPeakTable{};
    if (flag == 0 || rows < 2 || rows > 25 || cols < 2 || cols > 25) return;
    HdrActualPeakTable table{};
    table.present = true;
    table.rows = rows;
    table.cols = cols;
    for (int r = 0; r < static_cast<int>(rows); ++r) {
        for (int c = 0; c < static_cast<int>(cols); ++c) {
            float value = 0.0f;
            if (!RationalUnitTolerant(coded[r][c], value)) {
                out = HdrActualPeakTable{};
                return;
            }
            table.values[r * static_cast<int>(cols) + c] = value;
        }
    }
    out = table;
}

}  // namespace

namespace HdrMetadataParse {

float LinearizedToNits(const float linearized) noexcept {
    if (!std::isfinite(linearized)) return 0.0f;
    if (linearized <= 0.0f) return 0.0f;
    // maxscl/documentation: linearized RGB in [0,1] where 1.0 is the PQ peak.
    return std::clamp(linearized, 0.0f, 1.0f) * 10000.0f;
}

float TargetedDisplayCodeToNits(const double code,
    const std::uint8_t applicationVersion) noexcept {
    if (!std::isfinite(code) || code <= 0.0) return 0.0f;
    // libavutil gives the raw 27-bit integer code ({code, 1}). CTA-861-H Table
    // 170 / keinbonus: version 0 codes above 10000 are 0.0001 cd/m^2 units;
    // version 0 codes <= 10000 and every version 1+ code are 1 cd/m^2 units.
    const double nits = (applicationVersion == 0 && code > 10000.0)
        ? code / 10000.0 : code;
    if (nits <= 0.0) return 0.0f;
    return std::clamp(static_cast<float>(nits), 1.0f, 10000.0f);
}

float TargetedDisplayToNits(const double rationalValue) noexcept {
    if (!std::isfinite(rationalValue) || rationalValue <= 0.0) return 0.0f;
    return std::clamp(static_cast<float>(rationalValue), 1.0f, 10000.0f);
}

HdrDynamicMetadata FromHdr10Plus(const AVDynamicHDRPlus& plus,
    const std::uint32_t pictureWidth, const std::uint32_t pictureHeight) noexcept {
    HdrDynamicMetadata result{};
    result.kind = HdrMetadataKind::Hdr10Plus;
    result.applicationVersion = plus.application_version;
    result.pictureWidth = pictureWidth;
    result.pictureHeight = pictureHeight;

    // ---- window count -----------------------------------------------------
    // Spec: 1..3. Anything else is non-conforming; keep the sample usable by
    // treating window 0 as a full-frame window, but record why.
    std::uint32_t count = plus.num_windows;
    if (count < 1 || count > kHdrMaxProcessingWindows) {
        result.degrade = HdrMetadataDegrade::WindowCountInvalid;
        count = 1;
    }
    result.windowCount = count;

    // ---- targeted system display luminance --------------------------------
    // libavutil hands over {raw27BitCode, 1}, not pre-divided by 10000.
    double targetedCode = 0.0;
    if (RationalToDouble(plus.targeted_system_display_maximum_luminance, targetedCode) &&
        targetedCode > 0.0) {
        result.targetedDisplayNits = TargetedDisplayCodeToNits(
            targetedCode, plus.application_version);
        result.hasTargetedDisplay = result.targetedDisplayNits > 0.0f;
    }

    // ---- actual-peak luminance tables (v0 profile features) ---------------
    ParseActualPeakTable(
        plus.targeted_system_display_actual_peak_luminance_flag,
        plus.num_rows_targeted_system_display_actual_peak_luminance,
        plus.num_cols_targeted_system_display_actual_peak_luminance,
        plus.targeted_system_display_actual_peak_luminance,
        result.targetedActualPeak);
    ParseActualPeakTable(
        plus.mastering_display_actual_peak_luminance_flag,
        plus.num_rows_mastering_display_actual_peak_luminance,
        plus.num_cols_mastering_display_actual_peak_luminance,
        plus.mastering_display_actual_peak_luminance,
        result.masteringActualPeak);

    const float spanX = pictureWidth > 1 ? static_cast<float>(pictureWidth - 1) : 1.0f;
    const float spanY = pictureHeight > 1 ? static_cast<float>(pictureHeight - 1) : 1.0f;

    // ---- per-window parameters -------------------------------------------
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto& source = plus.params[index];
        auto& window = result.windows[index];
        window.valid = true;

        // ST 2094-40 9.2: window 0 always covers the entire picture. Local
        // windows (index >= 1) carry absolute pixel corners in libavutil.
        if (index == 0 || result.degrade == HdrMetadataDegrade::WindowCountInvalid) {
            window.upperLeftX = 0.0f; window.upperLeftY = 0.0f;
            window.lowerRightX = 1.0f; window.lowerRightY = 1.0f;
        } else {
            double x0 = 0.0, y0 = 0.0, x1 = 0.0, y1 = 0.0;
            const bool ok = RationalToDouble(source.window_upper_left_corner_x, x0) &&
                RationalToDouble(source.window_upper_left_corner_y, y0) &&
                RationalToDouble(source.window_lower_right_corner_x, x1) &&
                RationalToDouble(source.window_lower_right_corner_y, y1);
            const float nx0 = static_cast<float>(x0) / spanX;
            const float ny0 = static_cast<float>(y0) / spanY;
            const float nx1 = static_cast<float>(x1) / spanX;
            const float ny1 = static_cast<float>(y1) / spanY;
            if (!ok || x0 < 0.0 || y0 < 0.0 || x1 < x0 || y1 < y0 ||
                nx1 <= nx0 || ny1 <= ny0 || nx0 >= 1.0f || ny0 >= 1.0f) {
                // Degenerate/invalid selector selects no pixels rather than
                // covering the whole frame and overwriting window 0.
                window.upperLeftX = 0.0f; window.lowerRightX = 0.0f;
                window.upperLeftY = 0.0f; window.lowerRightY = 0.0f;
            } else {
                window.upperLeftX = std::clamp(nx0, 0.0f, 1.0f);
                window.upperLeftY = std::clamp(ny0, 0.0f, 1.0f);
                window.lowerRightX = std::clamp(nx1, 0.0f, 1.0f);
                window.lowerRightY = std::clamp(ny1, 0.0f, 1.0f);
            }
            window.ellipseCenterX = static_cast<float>(source.center_of_ellipse_x);
            window.ellipseCenterY = static_cast<float>(source.center_of_ellipse_y);
            window.ellipseRotationDegrees = static_cast<float>(source.rotation_angle);
            window.ellipseSemiMajorInternal =
                static_cast<float>(source.semimajor_axis_internal_ellipse);
            window.ellipseSemiMajorExternal =
                static_cast<float>(source.semimajor_axis_external_ellipse);
            window.ellipseSemiMinorExternal =
                static_cast<float>(source.semiminor_axis_external_ellipse);
            window.overlapProcessOption = source.overlap_process_option != 0 ? 1u : 0u;
            window.hasEllipseSelector =
                window.ellipseSemiMajorExternal > 0.0f &&
                window.ellipseSemiMinorExternal > 0.0f &&
                window.lowerRightX > window.upperLeftX &&
                window.lowerRightY > window.upperLeftY;
        }

        // maxscl: linearized RGB, so nits = value * 10000 (see header notes).
        float maxSclPeak = 0.0f;
        for (std::uint32_t channel = 0; channel < 3; ++channel) {
            float value = 0.0f;
            if (!RationalUnitTolerant(source.maxscl[channel], value)) {
                value = 0.0f;
                if (result.degrade == HdrMetadataDegrade::None)
                    result.degrade = HdrMetadataDegrade::NonFiniteValues;
            }
            window.maxScl[channel] = value;
            maxSclPeak = std::max(maxSclPeak, value);
        }
        window.signalPeakNits = LinearizedToNits(maxSclPeak);

        float average = 0.0f;
        if (RationalUnitTolerant(source.average_maxrgb, average))
            window.averageMaxRgb = average;
        float fraction = 0.0f;
        if (RationalUnitTolerant(source.fraction_bright_pixels, fraction))
            window.fractionBrightPixels = fraction;

        // ---- distribution_maxrgb ------------------------------------------
        // Field names are swapped relative to their meaning: `percentage` is
        // the percentage (0..100) and `percentile` is the linearized maxRGB.
        // Only the encoding ranges are validated here.
        auto distributionCount = std::min<std::uint32_t>(
            source.num_distribution_maxrgb_percentiles, kHdrMaxDistributionPoints);
        for (std::uint32_t point = 0; point < distributionCount; ++point) {
            const auto& entry = source.distribution_maxrgb[point];
            float maxRgb = 0.0f;
            if (!RationalUnitTolerant(entry.percentile, maxRgb)) {
                distributionCount = point;
                if (result.degrade == HdrMetadataDegrade::None)
                    result.degrade = HdrMetadataDegrade::NonFiniteValues;
                break;
            }
            auto& target = window.distribution[point];
            target.percentage = entry.percentage;
            target.linearizedMaxRgb = maxRgb;
            target.nits = LinearizedToNits(maxRgb);
        }
        window.distributionCount = distributionCount;
        for (std::uint32_t point = 0; point < distributionCount; ++point)
            window.distributionPeakNits = std::max(
                window.distributionPeakNits, window.distribution[point].nits);

        // ---- colour saturation mapping (8.8 / B.5) ------------------------
        window.colorSaturationMapping = source.color_saturation_mapping_flag != 0;
        window.colorSaturationWeight = 1.0f;
        if (window.colorSaturationMapping) {
            double weight = 1.0;
            if (RationalToDouble(source.color_saturation_weight, weight))
                window.colorSaturationWeight = static_cast<float>(
                    std::clamp(weight, 0.0, 63.0 / 8.0));
        }

        // ---- tone mapping function (8.7.4) --------------------------------
        window.toneMappingPresent = source.tone_mapping_flag != 0;
        if (!window.toneMappingPresent) {
            if (result.degrade == HdrMetadataDegrade::None)
                result.degrade = HdrMetadataDegrade::ToneMappingAbsent;
            continue;
        }

        float kneeX = 0.0f;
        float kneeY = 0.0f;
        // Both endpoints are 0..1. kneeX = 0 is case 1 (curve starts at F(0)=KF
        // on the Bezier branch; pixel mapping still uses r(0)=0 so black stays
        // black), kneeX = 1 is case 3 (pure line kf*s). kneeY above kneeX is
        // legal in the general equation (it bends shadows upward).
        if (!RationalUnitTolerant(source.knee_point_x, kneeX) ||
            !RationalUnitTolerant(source.knee_point_y, kneeY)) {
            window.toneMappingPresent = false;
            if (result.degrade == HdrMetadataDegrade::None)
                result.degrade = HdrMetadataDegrade::NonFiniteValues;
            continue;
        }
        window.kneePointX = kneeX;
        window.kneePointY = kneeY;

        const auto anchorCount = std::min<std::uint32_t>(
            source.num_bezier_curve_anchors, kHdrMaxBezierAnchors);
        // Monotonicity of the control polygon [0, P1..Pm, 1] guarantees a
        // non-decreasing Bezier curve. Anchors are control-point ordinates, so
        // they are compared from 0 (P0 = 0), not from kneeY, and m = 0 simply
        // leaves the straight line from (Ks, KF) to (1, 1).
        float previousAnchor = 0.0f;
        bool anchorsValid = true;
        for (std::uint32_t anchor = 0; anchor < anchorCount; ++anchor) {
            float value = 0.0f;
            if (!RationalUnitTolerant(source.bezier_curve_anchors[anchor], value) ||
                value + 1.0e-6f < previousAnchor) {
                anchorsValid = false;
                break;
            }
            previousAnchor = value;
            window.bezierAnchors[anchor] = value;
        }
        if (!anchorsValid) {
            window.toneMappingPresent = false;
            if (result.degrade == HdrMetadataDegrade::None)
                result.degrade = HdrMetadataDegrade::AnchorsOutOfRange;
            continue;
        }
        window.bezierAnchorCount = anchorCount;
    }

    return result;
}

namespace {

void ParseVividToneMappingParam(const AVHDRVividColorToneMappingParams& source,
    HdrVividToneMappingParam& out) noexcept {
    double value = 0.0;
    if (RationalToDouble(source.targeted_system_display_maximum_luminance, value))
        out.targetedSystemDisplay = static_cast<float>(std::clamp(value, 0.0, 1.0));
    out.baseEnable = source.base_enable_flag != 0;
    if (RationalToDouble(source.base_param_m_p, value))
        out.mP0 = static_cast<float>(value * 10.0);
    if (RationalToDouble(source.base_param_m_m, value))
        out.mM0 = static_cast<float>(value);
    if (RationalToDouble(source.base_param_m_a, value))
        out.mA0 = static_cast<float>(value);
    if (RationalToDouble(source.base_param_m_b, value))
        out.mB0 = static_cast<float>(value * 0.25);
    if (RationalToDouble(source.base_param_m_n, value))
        out.mN0 = static_cast<float>(value);
    out.k1 = source.base_param_k1;
    out.k2 = source.base_param_k2;
    out.k3 = source.base_param_k3;
    out.deltaMode = source.base_param_Delta_enable_mode;
    if (RationalToDouble(source.base_param_Delta, value))
        out.delta = static_cast<float>(std::clamp(value, 0.0, 1.0));
    out.splineEnable = source.three_Spline_enable_flag != 0;
    out.splineNum = std::clamp(source.three_Spline_num, 1, 2);
    for (int i = 0; i < 2; ++i) {
        const AVHDRVivid3SplineParams& src = source.three_spline[i];
        HdrVividSplineParam& dst = out.spline[i];
        dst.thMode = src.th_mode;
        if (RationalToDouble(src.th_enable_mb, value))
            dst.thEnableMbRaw = std::clamp(
                static_cast<int>(std::lround(value * 255.0)), 0, 255);
        if (RationalToDouble(src.th_enable, value))
            dst.th = static_cast<float>(std::clamp(value, 0.0, 1.0));
        if (RationalToDouble(src.th_delta1, value))
            dst.delta1 = static_cast<float>(std::clamp(value * 0.25, 0.0, 0.25));
        if (RationalToDouble(src.th_delta2, value))
            dst.delta2 = static_cast<float>(std::clamp(value * 0.25, 0.0, 0.25));
        if (RationalToDouble(src.enable_strength, value))
            dst.strength = static_cast<float>(std::clamp(value * 2.0 - 1.0, -1.0, 1.0));
    }
}

} // namespace

HdrDynamicMetadata FromVivid(const AVDynamicHDRVivid& vivid) noexcept {
    HdrDynamicMetadata result{};
    result.kind = HdrMetadataKind::HdrVivid;

    std::uint32_t count = vivid.num_windows;
    if (count < 1 || count > kHdrMaxProcessingWindows) {
        result.degrade = HdrMetadataDegrade::WindowCountInvalid;
        count = 1;
    }
    result.windowCount = count;

    for (std::uint32_t index = 0; index < count; ++index) {
        const auto& source = vivid.params[index];
        auto& window = result.windows[index];
        window.valid = true;
        window.upperLeftX = 0.0f; window.upperLeftY = 0.0f;
        window.lowerRightX = 1.0f; window.lowerRightY = 1.0f;

        float maximumMaxRgb = 0.0f;
        if (RationalUnitTolerant(source.maximum_maxrgb, maximumMaxRgb))
            window.maxScl[0] = window.maxScl[1] = window.maxScl[2] = maximumMaxRgb;
        float average = 0.0f;
        if (RationalUnitTolerant(source.average_maxrgb, average))
            window.averageMaxRgb = average;
        float minimum = 0.0f, variance = 0.0f;
        RationalUnitTolerant(source.minimum_maxrgb, minimum);
        RationalUnitTolerant(source.variance_maxrgb, variance);
        // Vivid statistics are PQ-domain code values, so the peak must pass
        // through the PQ EOTF (not the linear maxscl scaling used by HDR10+).
        window.signalPeakNits = HdrVivid::PqToNits(maximumMaxRgb);
        window.toneMappingPresent = source.tone_mapping_mode_flag != 0;

        // The tone-mapping builder consumes one full-frame parameter set
        // (result.vivid.window); keep it bound to the primary window 0 instead
        // of letting later windows overwrite it. Additional windows still keep
        // their per-window statistics above for diagnostics.
        if (index != 0) continue;

        HdrVividWindowParam& raw = result.vivid.window;
        raw.minimumMaxRgb = minimum;
        raw.averageMaxRgb = average;
        raw.varianceMaxRgb = variance;
        raw.maximumMaxRgb = maximumMaxRgb;
        raw.toneMappingModeFlag = source.tone_mapping_mode_flag != 0;
        raw.toneMappingParamNum = std::clamp(source.tone_mapping_param_num, 0, 2);
        for (int i = 0; i < 2; ++i)
            ParseVividToneMappingParam(source.tm_params[i], raw.tm[i]);
        raw.colorSaturationMapping = source.color_saturation_mapping_flag != 0;
        raw.colorSaturationNum = std::clamp(source.color_saturation_num, 0, 7);
        for (int i = 0; i < 8; ++i) {
            double gain = 0.0;
            if (RationalToDouble(source.color_saturation_gain[i], gain))
                raw.colorSaturationGain[i] = static_cast<float>(std::clamp(gain, 0.0, 2.0));
        }

        if (index == 0) {
            result.vivid.present = true;
            result.vivid.systemStartCode = vivid.system_start_code;
            result.vivid.numWindows = vivid.num_windows;
        }

        if (raw.toneMappingModeFlag && raw.toneMappingParamNum > 0) {
            // Prefer the HDR-targeted parameter set for bookkeeping; the
            // renderer selects the set matching the actual output peak.
            const HdrVividToneMappingParam* selected = nullptr;
            for (int i = 0; i < raw.toneMappingParamNum; ++i) {
                const double targeted = raw.tm[i].targetedSystemDisplay;
                if (std::fabs(targeted * 4095.0 - 2080.0) >= 0.75) {
                    selected = &raw.tm[i];
                    break;
                }
            }
            if (!selected) selected = &raw.tm[0];
            if (const double targeted = selected->targetedSystemDisplay;
                std::isfinite(targeted) && targeted > 0.0) {
                const float nits = HdrVivid::PqToNits(static_cast<float>(targeted));
                result.targetedDisplayNits = std::clamp(nits, 1.0f, 10000.0f);
                result.hasTargetedDisplay = true;
            }
        }
    }

    // Both explicit tone-mapping mode and the statistics-only default path
    // define a CUVA curve; ToneMappingAbsent is not a valid Vivid verdict.
    if (result.degrade == HdrMetadataDegrade::None && !result.vivid.present)
        result.degrade = HdrMetadataDegrade::NonFiniteValues;
    return result;
}

}  // namespace HdrMetadataParse
