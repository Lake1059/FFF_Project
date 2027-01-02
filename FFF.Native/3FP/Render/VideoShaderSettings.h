#pragma once

#include "3FP/Hdr/HdrToneCurve.h"

#include <cstddef>
#include <cstdint>

// CPU mirrors of the shared playback HLSL constant buffers.
struct VideoShaderSettings {
    // gamut: 0 = Rec.709, 1 = Rec.2020, 2 = P3 (DCI/Display).
    std::uint32_t colorMode = 0, transfer = 0, gamut = 0, reserved = 0;
    // sdrPeak is the SDR reference white (BT.2408 = 203 nits), not the panel peak.
    float sdrPeak = 203, hdrPeak = 100, paperWhite = 203, targetPeak = 1000;
    float sourceWidth = 0, sourceHeight = 0, outputWidth = 0, outputHeight = 0;
    std::uint32_t inputLayout = 0;
    float sampleScale = 1, yOffset = 0, yScale = 1;
    float cOffset = 0.5f, cScale = 1, kr = 0.2126f, kb = 0.0722f;
    // imageModeX drives the still-image pixel-block enlargement in SampleVideo;
    // it reuses what used to be a padding slot, so the constant-buffer layout
    // stays the same size.
    float chromaOffsetX = 0, chromaOffsetY = 0, imageModeX = 0, padding2 = 0;
    std::uint32_t projection360 = 0;
    float viewYaw = 0, viewPitch = 0, viewFovY = 90;
    // viewRotation is quarter turns clockwise (0..3) and reuses a former
    // padding slot, so the constant-buffer layout the HLSL cbuffer expects
    // is unchanged in size.
    float viewAspect = 1, viewRotation = 0, padding4 = 0, padding5 = 0;
};
static_assert(sizeof(VideoShaderSettings) == 128);

// Curve table width. Tied to the reconstruction's own LUT size: the shader
// samples the table with normalised coordinates, so a mismatch would rescale
// the tone curve silently instead of failing.
inline constexpr std::uint32_t kDynamicCurveLutWidth = kHdrToneCurveLutSize;
// CurveLut layout: rows 0..2 hold F_N(s) for windows 0..2, rows 3..5 hold the
// B.5 saturation gain f_SCSM(s) for windows 0..2. Rows 6..9 hold ST 2094-50
// alternate gain curves on quadratic grid x = 64*u^2 (u in [0,1]) and row 10 holds the App5 parameter block
// (read with CurveLut.Load so linear filtering never mixes parameters).
// The HLSL divides row centres by the literal 12.0 and texel x by
// (1023+0.5)/1024; pinned below.
inline constexpr std::uint32_t kDynamicCurveLutRows = 12;
static_assert(kDynamicCurveLutRows == 12 && kHdrToneCurveLutSize == 1024,
    "HLSL SampleCurveRow hardcodes 1024 texels and 12 rows");

// Half-width of the cross-window transition band, in normalised frame units.
// Only consulted for multi-window ST 2094 streams.
inline constexpr float kDynamicWindowBlend = 0.05f;

// CPU mirror of the HLSL `DynamicSettings` cbuffer (register b2). Bound only
// when a stream carries usable ST 2094 metadata; DynamicEnabled == 0 otherwise,
// in which case the pixel shader takes its original mapping path.
//
// Layout must match the HLSL declaration exactly:
//   row 0: enabled, windowCount, flags, windowBlend   (4 x 4 = 16)
//   row 1: sourcePeak, targetPeak, pad0.xy            (16)
//   row 2: windowMin0.xy, windowMax0.xy               (16)
//   row 3: windowMin1.xy, windowMax1.xy               (16)
//   row 4: windowMin2.xy, windowMax2.xy               (16)
//   row 5: transformEnabled, transformDomain, lutBound, pad (16)
//   row 6: outputMatrixRows[0][0..2], pad             (16)
//   row 7: outputMatrixRows[1][0..2], pad             (16)
//   row 8: outputMatrixRows[2][0..2], pad             (16)
//   row 9: windowInputScale[0..3]                     (16)
//   row 10: windowTargetPeak[0..3]                    (16)
//   row 11: dynamicLocalInfo[0..3]                    (16)
//   row 12: ellipse1PosRot[0..3]                      (16)
//   row 13: ellipse1Axes[0..3]                        (16)
//   row 14: ellipse2PosRot[0..3]                      (16)
//   row 15: ellipse2Axes[0..3]                        (16)
// Total 256 B == D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT (the D3D12
// backend places b2 at ConstantStride and b3 at 2*ConstantStride, so exceeding
// 256 bytes would overwrite neighbouring constant buffers). Also HLSL cbuffer
// registers are 16-byte rows, so this must never grow past 16 rows.
struct DynamicShaderSettings {
    // flags bits 0..2: window 0..2 applies B.5 saturation mapping in the shader.
    std::uint32_t enabled = 0, windowCount = 1, flags = 0;
    float windowBlend = 0.0f;
    float sourcePeak = 0.0f, targetPeak = 0.0f;
    float pad0[2] = {};
    float windowMin0[2] = {}, windowMax0[2] = {};
    float windowMin1[2] = {}, windowMax1[2] = {};
    float windowMin2[2] = {}, windowMax2[2] = {};
    // Caller-supplied colour transform (FFF3FP_SetDynamicMetadata kind 3). Rows
    // 5..8 are appended, so the ST 2094 rows above keep their offsets and the
    // two features cannot shift each other's fields.
    std::uint32_t transformEnabled = 0;  // 0 = no transform this frame
    std::uint32_t transformDomain = 0;   // payload lutDomain: 0 = coded components, 1 = coded RGB
    std::uint32_t transformLutBound = 0; // 1 = the 3-D LUT is bound at t4
    std::uint32_t transformPad0 = 0;
    // Row-major output matrix (out = M * rgb) applied to the linear-light signal
    // after transfer decoding, before gamut conversion. All-zero = identity, so
    // the uploader normalises an all-zero payload to the identity matrix.
    // Three padded register rows, deliberately NOT a flat float[9]: the
    // shader reads each float4 row's .xyz, so a compact array would put m3
    // into TransformMatrix0.w -- a component nothing reads -- and shift rows
    // 1 and 2 by one float each. sizeof is 144 either way, so only
    // tools/check_shader_cbuffer_layout.py can tell the two apart.
    float outputMatrixRows[3][4] = {};
    // Rows 9..15: ST 2094-40 Annex B window curve scale factors and local pixel
    // selectors. Rows 0..8 above are untouched in offset and meaning.
    float windowInputScale[4] = {};   // xyz = 1/S_norm per window, w = nominal TML T (nits)
    float windowTargetPeak[4] = {};   // xyz = per-window TP_w (nits), w = display peak D (nits)
    float dynamicLocalInfo[4] = {};   // xy = picture W/H (px), z = overlapOption, w = 0
    float ellipse1PosRot[4] = {};     // xy = centre (px), z = cos(theta), w = sin(theta)
    float ellipse1Axes[4] = {};       // x = a1, y = a2, z = b2, w = ellipse on/off (1/0)
    float ellipse2PosRot[4] = {};
    float ellipse2Axes[4] = {};
};
static_assert(sizeof(DynamicShaderSettings) == 256,
    "DynamicShaderSettings must be 16 float4 rows and fit one 256B D3D12 constant slot");
static_assert(offsetof(DynamicShaderSettings, transformEnabled) == 80 &&
    offsetof(DynamicShaderSettings, outputMatrixRows) == 96 &&
    offsetof(DynamicShaderSettings, windowInputScale) == 144 &&
    offsetof(DynamicShaderSettings, windowTargetPeak) == 160 &&
    offsetof(DynamicShaderSettings, dynamicLocalInfo) == 176 &&
    offsetof(DynamicShaderSettings, ellipse1PosRot) == 192 &&
    offsetof(DynamicShaderSettings, ellipse1Axes) == 208 &&
    offsetof(DynamicShaderSettings, ellipse2PosRot) == 224 &&
    offsetof(DynamicShaderSettings, ellipse2Axes) == 240,
    "DynamicShaderSettings field offsets must match HLSL DynamicSettings rows");

// Optional auxiliary-layer composition, bound as its own constant buffer (b3) so
// the b0 and b2 layouts stay bit-identical to the single-stream path. The
// explicit float4 rows keep this mirror identical to HLSL cbuffer packing.
struct ElCompositionSettings {
    std::uint32_t enabled = 0;
    std::uint32_t reserved = 0;
    std::uint32_t headerPad0 = 0;
    std::uint32_t headerPad1 = 0;
    std::uint32_t nlqValid[4] = {};
    std::uint32_t nlqOffset[4] = {};
    float nlqSlope[4] = {};
    float nlqThreshold[4] = {};
    float nlqInMax[4] = {};
    float yccToRgbRows[3][4] = {};
};
static_assert(sizeof(ElCompositionSettings) == 144,
    "ElCompositionSettings must stay in lockstep with the HLSL ElComposition cbuffer");

