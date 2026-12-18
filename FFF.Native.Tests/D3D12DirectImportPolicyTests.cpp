#include "3FP/Render/D3D12/D3D12DirectImportPolicy.h"
#include "3FP/Render/VideoShaderSettings.h"

#include <cstdio>

using FFFD3D12DirectImportPolicy::CanUseDirect;

static_assert(sizeof(VideoShaderSettings) == 144);

int main() {
    int failures = 0;
    const auto check = [&](const bool passed, const char* message) {
        std::printf("%s %s\n", passed ? "PASS" : "FAIL", message);
        if (!passed) ++failures;
    };

    check(CanUseDirect(true, false, false, false, false),
        "base direct import works without an auxiliary layer");
    check(CanUseDirect(true, false, false, true, false),
        "base array direct import works without an auxiliary layer");
    check(CanUseDirect(true, true, true, false, false),
        "matching 2D base and auxiliary surfaces use direct import");
    check(CanUseDirect(true, true, true, true, true),
        "matching array base and auxiliary surfaces use direct import");
    check(!CanUseDirect(true, true, true, false, true),
        "mixed 2D base and array auxiliary surfaces fall back together");
    check(!CanUseDirect(true, true, true, true, false),
        "mixed array base and 2D auxiliary surfaces fall back together");
    check(!CanUseDirect(true, true, false, false, false),
        "unimportable auxiliary surface disables the combined direct route");
    check(!CanUseDirect(false, false, false, false, false),
        "base eligibility still gates direct import");
    return failures ? 1 : 0;
}
