// Pure policy tests for the kernel's spatial-audio boundary.
//
// These do not decode media. They pin the one rule that matters before any DSP:
// Dolby/DTS carriers are classified as licensed and must never be routed to the
// kernel's FFmpeg decoder without an authorized module. They also pin the ABI
// headers that modules and hosts compile against.

#include "3FP/Audio/CodecRouter.h"
#include "3FP/Api/FFF.Player.Spatial.h"
#include "3FP/Api/FFF.Player.SpatialRender.h"
#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Api/FFF.Player.LicensedSpatial.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>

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
    Check(sizeof(FFF3FPSpatialSpeakerLayoutEntry) == 40,
        "speaker layout entry ABI size");
    Check(sizeof(FFF3FPSpatialSpeakerLayout) == 976,
        "speaker layout ABI size");

    FFF3FPSpatialSpeakerLayout layout{};
    layout.size = sizeof(layout);
    Check(FFF3FP_GetSpatialSpeakerLayout(12, &layout) == FFFResult::Success,
        "12-channel speaker layout is exported");
    Check(layout.channels == 12 && layout.speakers[8].top == 1 &&
        std::strcmp(layout.speakers[8].name, "TFL") == 0,
        "7.1.4 layout slot 8 is the TFL height speaker");
    Check(std::abs(layout.speakers[8].elevationDegrees - 45.0f) < 0.1f,
        "TFL layout entry carries the 45-degree elevation");
    FFF3FPSpatialSpeakerLayout layout51{};
    layout51.size = sizeof(layout51);
    Check(FFF3FP_GetSpatialSpeakerLayout(6, &layout51) == FFFResult::Success &&
        std::abs(layout51.speakers[4].azimuthDegrees + 115.0f) < 0.1f,
        "5.1 layout entry carries the 115-degree back speaker");
    FFF3FPSpatialSpeakerLayout layout514{};
    layout514.size = sizeof(layout514);
    Check(FFF3FP_GetSpatialSpeakerLayout(10, &layout514) == FFFResult::Success &&
        layout514.speakers[4].speaker == FFF3FP_SPEAKER_BACK_LEFT &&
        layout514.speakers[6].speaker == FFF3FP_SPEAKER_TOP_FRONT_LEFT,
        "5.1.4 layout keeps BL/BR in the bed and TFL at slot 6");
    Check(FFF3FP_GetSpatialSpeakerLayout(11, &layout51) == FFFResult::InvalidArgument,
        "unsupported channel count is rejected");

    if (failures == 0) {
        std::printf("[spatial-test] PASS: codec boundary + ABI headers\n");
        return 0;
    }
    return 1;
}
