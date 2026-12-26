#pragma once
#include "FFF.Player.Api.h"

// Offline only. Writes eight one-second, interleaved stereo clips at the endpoint
// rate: FL, FR, BL, BR, TFL, TFR, TBL, TBR. Empty path = parametric reference.
// A requested SOFA must actually render. Capacity is in floats, not frames.
FFF3FP_API int FFF3FP_RenderHrtfPreview(const wchar_t* path, std::uint32_t rate,
    float* interleaved, std::uint32_t capacityFloats, wchar_t* reason,
    std::uint32_t reasonChars) noexcept;

// command 0: cancel, 1: copy/start a clip, 2: read state. Negative = rejected.
// State 0 = idle/interrupted, 1 = playing, 2 = submitted (not a DAC timestamp).
FFF3FP_API int FFF3FP_HrtfPreviewControl(FFF3FPHandle player, std::uint32_t generation,
    std::uint32_t rate, const float* stereo, std::uint32_t frames, std::uint32_t command) noexcept;
