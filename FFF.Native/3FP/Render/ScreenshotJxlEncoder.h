#pragma once

// JPEG XL 10-bit HDR screenshot product (see ScreenshotToneMap.h for the
// pixel-conversion kernel). Thin wrapper over the libjxl C API so the player
// can save a Rec.2100 PQ capture without a helper process.

#include <cstdint>

#include "3FR/Api/FFF.Native.Api.h"

namespace FFFScreenshotJxl {

// True when the runtime jxl.dll is loadable (build has FFF_WITH_LIBJXL=1).
bool RuntimeAvailable() noexcept;

// Encodes BT.2020 PQ 10-bit RGBA (codes 0..1023, 4:4:4) as a .jxl file.
// pathUtf8 is UTF-8 encoded; qualityDistance is the Butteraugli distance
// (1.0 = visually lossless default).
FFFResult EncodePq10(const std::uint16_t* rgba10, std::uint32_t width,
    std::uint32_t height, const char* pathUtf8, float qualityDistance) noexcept;

}  // namespace FFFScreenshotJxl
