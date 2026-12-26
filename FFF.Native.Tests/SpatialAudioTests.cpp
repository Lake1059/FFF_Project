// Pure policy tests for the kernel's spatial-audio boundary.
//
// These do not decode media. They pin the one rule that matters before any DSP:
// Dolby/DTS carriers are classified as licensed and must never be routed to the
// kernel's FFmpeg decoder without an authorized module. They also pin the ABI
// headers that modules and hosts compile against.

#include "3FP/Audio/CodecRouter.h"
#include "3FP/Audio/AudioOutputPolicy.h"
#include "3FP/Audio/AudioPassthrough.h"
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

struct MockPassthroughContext {
    int describeCount = 0;
    int packCount = 0;
    int resetCount = 0;
    int destroyCount = 0;
};

std::int32_t MockDescribe(void* const opaque,
    const FFF3FPAudioPassthroughTrackInfo* const info,
    FFF3FPAudioPassthroughFormat* const format) noexcept {
    auto* context = static_cast<MockPassthroughContext*>(opaque);
    if (context == nullptr || info == nullptr || format == nullptr ||
        info->codecId != FFF3FP_PT_CODEC_TYPE2) return -1;
    ++context->describeCount;
    format->size = sizeof(*format);
    format->version = FFF3FP_AUDIO_PASSTHROUGH_VERSION;
    format->subFormat[0] = 1u;
    format->subFormat[1] = 2u;
    format->subFormat[2] = 3u;
    format->subFormat[3] = 4u;
    format->linkSampleRate = 48'000u;
    format->linkChannels = 2u;
    format->burstBytes = 6144u;
    format->flags = FFF3FP_PT_FLAG_1;
    format->displayName = "Mock carrier";
    return 0;
}

std::int32_t MockPack(void* const opaque, const std::uint8_t* const frame,
    const std::uint32_t frameSize, const std::int64_t framePts100ns,
    std::uint8_t* const burst, const std::uint32_t capacity,
    std::uint32_t* const burstSize, std::int64_t* const burstPts100ns,
    std::int64_t* const burstDuration100ns) noexcept {
    auto* context = static_cast<MockPassthroughContext*>(opaque);
    if (context == nullptr || frame == nullptr || frameSize == 0 || burst == nullptr ||
        burstSize == nullptr || burstPts100ns == nullptr || burstDuration100ns == nullptr ||
        capacity < 4u) return -1;
    ++context->packCount;
    std::memset(burst, 0x5A, 4);
    *burstSize = 4u;
    *burstPts100ns = framePts100ns;
    *burstDuration100ns = 10'000'000 / 48'000;
    return 0;
}

void MockReset(void* const opaque) noexcept {
    auto* context = static_cast<MockPassthroughContext*>(opaque);
    if (context != nullptr) ++context->resetCount;
}

void MockDestroy(void* const opaque) noexcept {
    auto* context = static_cast<MockPassthroughContext*>(opaque);
    if (context != nullptr) ++context->destroyCount;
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
    CheckRoute(AV_CODEC_ID_AC4, CodecRoute::Licensed, "AC-4 is licensed");
    CheckRoute(AV_CODEC_ID_AAC, CodecRoute::Native, "AAC stays native");
    CheckRoute(AV_CODEC_ID_FLAC, CodecRoute::Native, "FLAC stays native");
    CheckRoute(AV_CODEC_ID_OPUS, CodecRoute::Native, "Opus stays native");

    const auto passthrough = ClassifyCodec(AV_CODEC_ID_EAC3, true);
    Check(passthrough.route == CodecRoute::Passthrough, "E-AC-3 passthrough is explicit");
    Check(passthrough.licensed, "passthrough is still licensed");
    const auto ac4Passthrough = ClassifyCodec(AV_CODEC_ID_AC4, true);
    Check(FFFPlayer::Spatial::IsLicensedCodec(AV_CODEC_ID_AC4), "AC-4 is protected by licensed routing");
    Check(ac4Passthrough.route == CodecRoute::Passthrough && ac4Passthrough.licensed &&
        std::strcmp(ac4Passthrough.family, "ac4") == 0, "AC-4 passthrough retains its licensed family");

    using FFFPlayer::Spatial::AudioOutputPlan;
    using FFFPlayer::Spatial::AudioOutputRoute;
    using FFFPlayer::Spatial::AudioTransport;
    Check(FFFPlayer::Spatial::IsValid({AudioTransport::Exclusive,
        AudioOutputRoute::Passthrough}), "exclusive passthrough plan is legal");
    Check(!FFFPlayer::Spatial::IsValid({AudioTransport::Shared,
        AudioOutputRoute::Passthrough}), "shared passthrough plan is illegal");
    Check(FFFPlayer::Spatial::CanUsePassthrough(true, true, FFF3FP_PT_MODE_AUTO,
        FFF3FP_PT_CODEC_TYPE2), "exclusive AUTO can engage");
    Check(!FFFPlayer::Spatial::CanUsePassthrough(false, true, FFF3FP_PT_MODE_AUTO,
        FFF3FP_PT_CODEC_TYPE2), "shared AUTO must not seize exclusive");
    Check(!FFFPlayer::Spatial::CanUsePassthrough(true, true, FFF3FP_PT_MODE_OFF,
        FFF3FP_PT_CODEC_TYPE2), "OFF never engages");
    Check(!FFFPlayer::Spatial::CanUsePassthrough(true, false, FFF3FP_PT_MODE_FORCE,
        FFF3FP_PT_CODEC_TYPE2), "missing module never engages");
    Check(FFFPlayer::Spatial::LicensedFallbackRoute(true, true) ==
        AudioOutputRoute::ModuleInput, "v2 is the first PCM fallback");
    Check(FFFPlayer::Spatial::LicensedFallbackRoute(true, false) ==
        AudioOutputRoute::ModuleInput, "v2 works without v1");
    Check(FFFPlayer::Spatial::LicensedFallbackRoute(false, true) ==
        AudioOutputRoute::ModulePreSpatialized, "v1 precedes FFmpeg basic decode");
    Check(FFFPlayer::Spatial::LicensedFallbackRoute(false, false) ==
        AudioOutputRoute::NativePcm, "missing module falls back to FFmpeg basic decode");
    Check(FFFPlayer::Spatial::LicensedFallbackRoute(false, false, false) ==
        AudioOutputRoute::Locked, "lock only after module and FFmpeg routes fail");
    Check(FFFPlayer::Spatial::IsStrictPassthroughFailure(FFF3FP_PT_MODE_FORCE, false),
        "FORCE failure is strict");
    Check(!FFFPlayer::Spatial::IsStrictPassthroughFailure(FFF3FP_PT_MODE_FORCE, true),
        "explicit mode OFF is never strict");
    Check(!FFFPlayer::Spatial::IsStrictPassthroughFailure(FFF3FP_PT_MODE_AUTO, false),
        "AUTO always falls back");

    MockPassthroughContext mock{};
    FFF3FPAudioPassthroughApi api{};
    api.size = sizeof(api);
    api.version = FFF3FP_AUDIO_PASSTHROUGH_VERSION;
    api.context = &mock;
    api.describe = MockDescribe;
    api.pack = MockPack;
    api.reset = MockReset;
    api.destroy = MockDestroy;
    AudioPassthroughLane lane;
    Check(lane.InstallTable(&api) == FFFResult::Success && lane.TableInstalled(),
        "passthrough table installs");
    Check(lane.Mode() == FFF3FP_PT_MODE_AUTO && lane.WantsTrack(FFF3FP_PT_CODEC_TYPE2),
        "AUTO wants an accepted codec");
    Check(!lane.WantsTrack(FFF3FP_PT_CODEC_NONE), "NONE is never a passthrough candidate");
    lane.Arm();
    Check(lane.Armed(), "track can be armed");
    FFF3FPAudioPassthroughTrackInfo info{};
    info.size = sizeof(info);
    info.version = FFF3FP_AUDIO_PASSTHROUGH_VERSION;
    info.codecId = FFF3FP_PT_CODEC_TYPE2;
    info.sampleRate = 48'000u;
    info.channelCount = 6u;
    Check(lane.DescribeTrack(info) && mock.describeCount == 1,
        "describe is called once per armed track");
    Check(lane.Format().linkSampleRate == 48'000u &&
        std::strcmp(lane.DisplayName().c_str(), "Mock carrier") == 0,
        "module format and display name are carried verbatim");
    lane.MarkEngaged(FFF3FP_PT_CODEC_TYPE2);
    Check(lane.Engaged() && lane.EngagedCodec() == FFF3FP_PT_CODEC_TYPE2,
        "engaged state exposes the module codec");
    std::uint8_t frame[8]{};
    std::uint8_t burst[FFF3FP_AUDIO_PASSTHROUGH_BURST_CAPACITY_MIN]{};
    std::uint32_t burstSize = 0;
    std::int64_t burstPts = 0;
    std::int64_t burstDuration = 0;
    AudioPassthroughLane::Reason reason = AudioPassthroughLane::Reason::None;
    Check(lane.Pack(frame, sizeof(frame), 1234, burst, sizeof(burst), &burstSize,
        &burstPts, &burstDuration, &reason) == 0 && mock.packCount == 1 &&
        burstSize == 4u && burstPts == 1234 && reason == AudioPassthroughLane::Reason::None,
        "pack returns the module burst and metadata");
    lane.ModuleReset();
    Check(mock.resetCount == 1, "seek resets the module context");
    lane.Disarm();
    Check(!lane.Armed() && !lane.Engaged(), "disarm clears ownership");
    lane.Arm();
    info.codecId = FFF3FP_PT_CODEC_TYPE3;
    Check(!lane.DescribeTrack(info), "module decline fails closed");
    lane.Disarm();
    Check(lane.SetMode(FFF3FP_PT_MODE_FORCE) && lane.WantsTrack(FFF3FP_PT_CODEC_TYPE2),
        "FORCE remains an accepted preference");
    Check(lane.SetMode(FFF3FP_PT_MODE_OFF) && !lane.WantsTrack(FFF3FP_PT_CODEC_TYPE2),
        "OFF refuses the track");
    Check(!lane.SetMode(99u), "unknown mode is refused");
    Check(lane.SetMode(FFF3FP_PT_MODE_AUTO), "AUTO can be restored");
    Check(lane.InstallTable(nullptr) == FFFResult::Success && mock.destroyCount == 1,
        "uninstall destroys the module context exactly once");
    Check(!lane.TableInstalled(), "uninstall clears the table");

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
