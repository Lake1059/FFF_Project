// Pure policy tests for the kernel's spatial-audio boundary.
//
// These do not decode media. They pin the one rule that matters before any DSP:
// Dolby/DTS carriers are classified as licensed and must never be routed to the
// kernel's FFmpeg decoder without an authorized module. They also pin the ABI
// headers that modules and hosts compile against.

#include "3FP/Audio/CodecRouter.h"
#include "3FP/Api/FFF.Player.Spatial.h"
#include "3FP/Api/FFF.Player.LicensedSpatial.h"

#include <cstdint>
#include <cstdio>

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace {

int failures = 0;

void Check(const bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "[spatial-test] FAIL: %s\n", what);
    ++failures;
}

void CheckRoute(const std::int32_t codecId, const FFFPlayer::Spatial::CodecRoute expected,
    const char* what) {
    const auto decision = FFFPlayer::Spatial::ClassifyCodec(codecId);
    Check(decision.route == expected, what);
    Check(decision.licensed == (expected != FFFPlayer::Spatial::CodecRoute::Native),
        "licensed flag follows the route");
}

} // namespace

int main() {
    using FFFPlayer::Spatial::ClassifyCodec;
    using FFFPlayer::Spatial::CodecRoute;

    CheckRoute(AV_CODEC_ID_AC3, CodecRoute::Licensed, "AC-3 is licensed");
    CheckRoute(AV_CODEC_ID_EAC3, CodecRoute::Licensed, "E-AC-3 is licensed");
    CheckRoute(AV_CODEC_ID_TRUEHD, CodecRoute::Licensed, "TrueHD is licensed");
    CheckRoute(AV_CODEC_ID_MLP, CodecRoute::Licensed, "MLP is licensed");
    CheckRoute(AV_CODEC_ID_DTS, CodecRoute::Licensed, "DTS is licensed");
    CheckRoute(AV_CODEC_ID_AAC, CodecRoute::Native, "AAC stays native");
    CheckRoute(AV_CODEC_ID_FLAC, CodecRoute::Native, "FLAC stays native");
    CheckRoute(AV_CODEC_ID_OPUS, CodecRoute::Native, "Opus stays native");

    const auto passthrough = ClassifyCodec(AV_CODEC_ID_EAC3, true);
    Check(passthrough.route == CodecRoute::Passthrough, "E-AC-3 passthrough is explicit");
    Check(passthrough.licensed, "passthrough is still licensed");

    Check(!FFFPlayer::Spatial::IsLicensedCodec(AV_CODEC_ID_AAC), "AAC is not licensed");
    Check(FFFPlayer::Spatial::IsLicensedCodec(AV_CODEC_ID_TRUEHD), "TrueHD is licensed");

    Check(FFF3FP_SPATIAL_API_VERSION == 1u, "spatial API version");
    Check(FFF3FP_LS_API_VERSION == 1u, "licensed ABI version");
    Check(sizeof(FFF3FPSpatialScene) > 0, "scene is plain data");
    Check(sizeof(FFF3FP_LicensedSpatialApi) > 0, "module table is plain data");

    if (failures == 0) {
        std::printf("[spatial-test] PASS: codec boundary + ABI headers\n");
        return 0;
    }
    return 1;
}
