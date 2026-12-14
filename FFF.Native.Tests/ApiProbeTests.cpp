#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Api/FFF.Player.DecodeAdapter.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <windows.h>

namespace {

std::string ExeDirectoryUtf8() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return ".";
    std::wstring wide(exePath, length);
    const auto slash = wide.find_last_of(L"\\/");
    const std::wstring dir = slash == std::wstring::npos ? L"." : wide.substr(0, slash);
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return ".";
    std::string result(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, result.data(), bytes, nullptr, nullptr);
    if (!result.empty() && result.back() == '\0') result.pop_back();
    return result;
}

std::string LocalFixturePath() {
    return ExeDirectoryUtf8() + "\\..\\assets\\slow-test.mp4";
}

const char* kHttpUrl = "http://127.0.0.1:9/probe.mp4";

FFF3FPHandle CreatePlayer() {
    FFF3FPConfiguration config{};
    config.size = sizeof(config);
    config.version = 20;
    config.decodeMode = FFF3FPDecodeMode::Cpu;
    config.colorMode = FFF3FPColorMode::MapToSdr;
    config.sdrPeakNits = 100.0f;
    config.hdrPeakNits = 1000.0f;
    config.sdrPaperWhiteNits = 100.0f;
    config.preferredAdapterIndex = -1;
    FFF3FPHandle player = nullptr;
    if (FFF3FP_Create(&config, &player) != FFFResult::Success) return nullptr;
    return player;
}

FFF3FPIoOptions MakeOptions(std::uint32_t flags) {
    FFF3FPIoOptions options{};
    options.size = sizeof(options);
    options.version = 1;
    options.flags = flags;
    options.openDeadlineMs = 60000;
    options.readIdleTimeoutMs = 30000;
    options.seekDeadlineMs = 30000;
    options.maxBytesInFlight = 0;
    return options;
}

// One OpenEx call on a fresh session. The probe only exercises the open/reject
// boundary; it does not drain the stream.
int RunCase(const char* label, const char* path, const FFF3FPIoOptions* options,
    FFFResult expected, int& failures) {
    FFF3FPHandle player = CreatePlayer();
    if (player == nullptr) {
        std::printf("case=\"%s\" create=FAIL\n", label);
        ++failures;
        return -1;
    }
    const auto result = FFF3FP_OpenEx(player, path, options);
    std::printf("case=\"%s\" result=%d expect=%d\n", label, static_cast<int>(result),
        static_cast<int>(expected));
    if (result != expected) ++failures;
    FFF3FP_Close(player);
    FFF3FP_Destroy(player);
    return static_cast<int>(result);
}

} // namespace

int main() {
    std::printf("api=%u\n", FFF3FP_GetApiVersion());
    std::fflush(stdout);
    int failures = 0;

    // Existing decode-adapter probe, kept from the original probe.
    {
        FFF3FPHandle player = CreatePlayer();
        if (player == nullptr) {
            std::printf("create=FAIL\n");
            return 1;
        }
        FFF3FPDecodeAdapterInfo info{};
        info.size = sizeof(info);
        info.version = FFF3FP_DECODE_ADAPTER_VERSION;
        const auto read = FFF3FP_GetDecodeAdapterInfo(player, &info);
        std::printf("cpuAdapter=%d size=%u version=%u hardware=%u index=%d\n",
            static_cast<int>(read), info.size, info.version, info.hardware, info.adapterIndex);
        if (read != FFFResult::Success || info.hardware != 0 || info.adapterIndex != -1) {
            std::printf("FAIL CPU decode adapter must report hardware=0 index=-1\n");
            ++failures;
        }
        FFF3FPDecodeAdapterInfo badVersion{};
        badVersion.size = sizeof(badVersion);
        badVersion.version = FFF3FP_DECODE_ADAPTER_VERSION + 1;
        const auto badRead = FFF3FP_GetDecodeAdapterInfo(player, &badVersion);
        std::printf("badVersionAdapter=%d\n", static_cast<int>(badRead));
        if (badRead != FFFResult::InvalidArgument) ++failures;
        FFF3FPSpatialScene scene{};
        const auto sceneRead = FFF3FP_GetSpatialScene(player, &scene);
        std::printf("spatialScene=%d route=%u sources=%u\n", static_cast<int>(sceneRead),
            static_cast<unsigned>(scene.route), scene.sourceCount);
        if (sceneRead != FFFResult::Success || scene.size != sizeof(scene) ||
            scene.version != FFF3FP_SPATIAL_API_VERSION || scene.sourceCount != 0)
            ++failures;

        // Kernel-native render tuning: defaults, clamping and rejection are all
        // host-visible contract, independent of any media or audio endpoint.
        FFF3FPSpatialRenderConfig render{};
        render.size = sizeof(render);
        const auto renderRead = FFF3FP_GetSpatialRenderConfig(player, &render);
        std::printf("renderConfig=%d size=%u version=%u master=%.1f bass=%u xover=%.1f limiter=%u\n",
            static_cast<int>(renderRead), render.size, render.version, render.masterGainDb,
            render.bassManagement, render.bassCrossoverHz, render.limiter);
        if (renderRead != FFFResult::Success ||
            render.size != sizeof(render) ||
            render.version != FFF3FP_SPATIAL_RENDER_API_VERSION ||
            render.masterGainDb != 0.0f || render.bassManagement != 0u ||
            render.bassCrossoverHz != 80.0f || render.limiter != 0u ||
            render.limiterThresholdDb != -1.0f || render.limiterReleaseMs != 120.0f ||
            render.hrtfHeadWidthScale != 1.0f || render.hrtfItdScale != 1.0f ||
            render.bedPolicy != 0u || render.hoaMaxOrder != 2u ||
            render.objectWidthScale != 1.0f || render.objectDivergenceScale != 1.0f ||
            render.monoMonitor != 0u)
            ++failures;

        FFF3FPSpatialRenderConfig badRenderVersion = render;
        badRenderVersion.version = FFF3FP_SPATIAL_RENDER_API_VERSION + 1;
        if (FFF3FP_SetSpatialRenderConfig(player, &badRenderVersion) != FFFResult::InvalidArgument)
            ++failures;

        FFF3FPSpatialRenderConfig nanConfig = render;
        nanConfig.bassManagement = 1;
        nanConfig.bassCrossoverHz = std::numeric_limits<float>::quiet_NaN();
        if (FFF3FP_SetSpatialRenderConfig(player, &nanConfig) != FFFResult::InvalidArgument)
            ++failures;

        FFF3FPSpatialRenderConfig tuned = render;
        tuned.bassManagement = 1;
        tuned.bassCrossoverHz = 120.0f;
        tuned.bassGainDb = 3.0f;
        tuned.limiter = 1;
        tuned.limiterThresholdDb = -3.0f;
        tuned.limiterReleaseMs = 200.0f;
        tuned.hrtfHeadWidthScale = 1.25f;
        tuned.hrtfCrossfeed = 0.2f;
        tuned.masterGainDb = 999.0f;   // clamped to +24
        tuned.bedPolicy = 2;           // downmix
        tuned.hoaMaxOrder = 9;         // clamped to 2
        tuned.objectWidthScale = 3.0f; // clamped to 2
        tuned.objectDivergenceScale = 1.5f;
        tuned.monoMonitor = 1;
        const auto renderWrite = FFF3FP_SetSpatialRenderConfig(player, &tuned);
        FFF3FPSpatialRenderConfig echo{};
        echo.size = sizeof(echo);
        const auto echoRead = FFF3FP_GetSpatialRenderConfig(player, &echo);
        std::printf("renderWrite=%d echo=%d master=%.1f bass=%u xover=%.1f limiter=%u release=%.0f\n",
            static_cast<int>(renderWrite), static_cast<int>(echoRead), echo.masterGainDb,
            echo.bassManagement, echo.bassCrossoverHz, echo.limiter, echo.limiterReleaseMs);
        if (renderWrite != FFFResult::Success || echoRead != FFFResult::Success ||
            echo.masterGainDb != 24.0f || echo.bassManagement != 1u ||
            echo.bassCrossoverHz != 120.0f || echo.bassGainDb != 3.0f ||
            echo.limiter != 1u || echo.limiterThresholdDb != -3.0f ||
            echo.limiterReleaseMs != 200.0f || echo.hrtfHeadWidthScale != 1.25f ||
            echo.hrtfCrossfeed != 0.2f || echo.bedPolicy != 2u ||
            echo.hoaMaxOrder != 2u || echo.objectWidthScale != 2.0f ||
            echo.objectDivergenceScale != 1.5f || echo.monoMonitor != 1u)
            ++failures;

        FFF3FPSpatialRenderCapabilities capabilities{};
        capabilities.size = sizeof(capabilities);
        const auto capabilityRead = FFF3FP_GetSpatialRenderCapabilities(player, &capabilities);
        std::printf("renderCaps=%d bass=%u limiter=%u hrtf=%u headphone=%u\n",
            static_cast<int>(capabilityRead), capabilities.bassManagement,
            capabilities.limiter, capabilities.hrtf, capabilities.headphone);
        if (capabilityRead != FFFResult::Success ||
            capabilities.size != sizeof(capabilities) ||
            capabilities.version != FFF3FP_SPATIAL_RENDER_API_VERSION ||
            capabilities.bassManagement != 0u || capabilities.limiter != 0u ||
            capabilities.hrtf != 0u || capabilities.headphone != 0u ||
            capabilities.hrtfPersonalization != 0u || capabilities.outputChannels != 0u ||
            capabilities.renderChannels != 0u || capabilities.sampleRate != 0u ||
            capabilities.headTracking != 0u || capabilities.roomCorrection != 0u ||
            capabilities.loudness != 0u || capabilities.bedPolicy != 0u ||
            capabilities.hoa != 0u || capabilities.objectWidth != 0u ||
            capabilities.objectDivergence != 0u || capabilities.meter != 0u ||
            capabilities.monoMonitor != 0u)
            ++failures;

        FFF3FPSpatialRenderMeter meter{};
        meter.size = sizeof(meter);
        const auto meterRead = FFF3FP_GetSpatialRenderMeter(player, &meter);
        std::printf("renderMeter=%d size=%u channels=%u peak=%.3f clip=%u\n",
            static_cast<int>(meterRead), meter.size, meter.channelCount,
            meter.inputPeak, meter.clipCount);
        if (meterRead != FFFResult::Success ||
            meter.size != sizeof(meter) ||
            meter.version != FFF3FP_SPATIAL_RENDER_API_VERSION ||
            meter.channelCount != 0u || meter.inputPeak != 0.0f ||
            meter.clipCount != 0u)
            ++failures;
        if (FFF3FP_ResetSpatialRenderMeter(player) != FFFResult::Success)
            ++failures;
        if (FFF3FP_GetSpatialRenderMeter(player, nullptr) != FFFResult::InvalidArgument)
            ++failures;

        if (FFF3FP_SetSpatialRenderConfig(player, nullptr) != FFFResult::InvalidArgument)
            ++failures;
        if (FFF3FP_GetSpatialRenderConfig(player, nullptr) != FFFResult::InvalidArgument)
            ++failures;
        if (FFF3FP_GetSpatialRenderCapabilities(player, nullptr) != FFFResult::InvalidArgument)
            ++failures;
        FFF3FP_Close(player);
        FFF3FP_Destroy(player);
    }

    const std::string localPath = LocalFixturePath();
    std::printf("fixture=%s\n", localPath.c_str());

    // (a) local file, flags=0: default correctness-first local open succeeds.
    {
        auto options = MakeOptions(0);
        RunCase("local-flags0", localPath.c_str(), &options, FFFResult::Success, failures);
    }
    // (b) http, non-null options without AllowNetwork: network refused.
    {
        auto options = MakeOptions(0);
        RunCase("http-no-allow-network", kHttpUrl, &options, FFFResult::InvalidArgument, failures);
    }
    // (c) http + AllowNetwork: open request enqueued.
    {
        auto options = MakeOptions(FFF3FPIoAllowNetwork);
        RunCase("http-allow-network", kHttpUrl, &options, FFFResult::Success, failures);
    }
    // (d) options == nullptr: legacy OpenNetwork behavior, network allowed.
    RunCase("http-null-options", kHttpUrl, nullptr, FFFResult::Success, failures);
    // (e) http + Realtime: explicit realtime-first, no boundary error.
    {
        auto options = MakeOptions(FFF3FPIoAllowNetwork | FFF3FPIoRealtime);
        RunCase("http-realtime", kHttpUrl, &options, FFFResult::Success, failures);
    }
    // (f) http + AllowNetwork | DisableReconnect: explicit reconnect opt-out.
    {
        auto options = MakeOptions(FFF3FPIoAllowNetwork | FFF3FPIoDisableReconnect);
        RunCase("http-no-reconnect", kHttpUrl, &options, FFFResult::Success, failures);
    }

    // C-2 lease invariant: after a sequence of refused opens a fresh session can
    // still acquire the route budget and open the local fixture.
    for (int attempt = 0; attempt < 3; ++attempt) {
        auto options = MakeOptions(0);
        RunCase("repeated-refused-open", kHttpUrl, &options, FFFResult::InvalidArgument, failures);
    }
    {
        auto options = MakeOptions(0);
        RunCase("success-after-refused", localPath.c_str(), &options, FFFResult::Success, failures);
    }

    if (failures != 0) {
        std::printf("FAIL api probe: %d case(s) mismatched\n", failures);
        return 1;
    }
    std::printf("PASS api probe OpenEx flags contract\n");
    return 0;
}
