#pragma once

#include <cstdint>

// HDR Vivid (CUVA / T-UWA 005.1-2024) display-adaptation data model.
//
// The parsed bitstream values are stored as fixed-size raw parameters in
// HdrDynamicMetadata, so the cross-thread frame state stays trivially
// copyable.  HdrVivid::Build() evaluates the standard parameter derivation
// and bakes the result into lookup tables in the renderer, mirroring how
// ST 2094-50 already works.
inline constexpr std::uint32_t kHdrVividCurveLutSize = 1024;

struct HdrVividSplineParam {
    int thMode = 0;              // 3Spline_TH_mode[j] (0..3)
    int thEnableMbRaw = 0;       // 3Spline_TH_MB[j] raw byte (0..255)
    float th = 0.0f;             // 3Spline_TH[j], normalized PQ code (0..1)
    float delta1 = 0.0f;         // 3Spline_TH_Delta1[j] (0..0.25)
    float delta2 = 0.0f;         // 3Spline_TH_Delta2[j] (0..0.25)
    float strength = 0.0f;       // 3Spline_Strength[j] (-1..1)
};

struct HdrVividToneMappingParam {
    float targetedSystemDisplay = 0.0f; // normalized PQ code (0..1), 2080/4095 = SDR
    bool baseEnable = false;
    float mP0 = 0.0f;            // 10 * base_param_m_p
    float mM0 = 0.0f;            // base_param_m_m
    float mA0 = 0.0f;            // base_param_m_a
    float mB0 = 0.0f;            // 0.25 * base_param_m_b
    float mN0 = 0.0f;            // base_param_m_n
    int k1 = 1;
    int k2 = 1;
    int k3 = 1;                  // 2 => maximum_maxrgb
    int deltaMode = 0;           // base_param_Delta_mode
    float delta = 0.0f;          // |base_param_Delta| (0..1)
    bool splineEnable = false;   // 3Spline_flag
    int splineNum = 1;           // 3Spline_num (1 or 2)
    HdrVividSplineParam spline[2];
};

struct HdrVividWindowParam {
    float minimumMaxRgb = 0.0f;
    float averageMaxRgb = 0.0f;
    float varianceMaxRgb = 0.0f;
    float maximumMaxRgb = 0.0f;
    bool toneMappingModeFlag = false;
    int toneMappingParamNum = 0; // 1 or 2
    HdrVividToneMappingParam tm[2];
    bool colorSaturationMapping = false;
    int colorSaturationNum = 0;
    float colorSaturationGain[8] = {}; // normalized raw/128
};

struct HdrVividRawMetadata {
    bool present = false;
    std::uint8_t systemStartCode = 0;
    std::uint8_t numWindows = 0;
    HdrVividWindowParam window; // window 0; Vivid defines a single full-frame window
};

struct HdrVividCurve {
    bool present = false;
    bool saturationEnabled = false;
    float curveLut[kHdrVividCurveLutSize] = {};
    float saturationLut[kHdrVividCurveLutSize] = {};
    float maxLum = 0.0f;
    float maxDisplayPq = 0.0f;
    float targetNits = 0.0f;
    float baseMp = 0.0f;
    float baseMa = 0.0f;
    float baseMb = 0.0f;
};

namespace HdrVivid {

// ST 2084 EOTF/OETF helpers on normalized [0,1] PQ code and absolute cd/m².
float PqToNits(float code) noexcept;
float NitsToPq(float nits) noexcept;

// Build the T/UWA 005.1-2024 HDR display-adaptation curves for the selected
// tone-mapping parameter set and the actual display peak.  hdrOutput=false
// selects the SDR-targeted parameter set when the bitstream carries one.
bool Build(const HdrVividRawMetadata& raw, float masteringMaxNits,
    float displayPeakNits, bool hdrOutput, HdrVividCurve& out) noexcept;

} // namespace HdrVivid