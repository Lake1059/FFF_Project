#pragma once

namespace FFFD3D12DirectImportPolicy {
// The combined shader permutations support 2D+2D or array+array only. Decide
// the base and auxiliary route together, before any direct lease is installed;
// otherwise a late fallback can skip the base copy and draw the previous frame.
constexpr bool CanUseDirect(const bool baseEligible, const bool hasAuxiliary,
    const bool auxiliaryImportable, const bool baseArray,
    const bool auxiliaryArray) noexcept {
    return baseEligible && (!hasAuxiliary ||
        (auxiliaryImportable && baseArray == auxiliaryArray));
}
}
