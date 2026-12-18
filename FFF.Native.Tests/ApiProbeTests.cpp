#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Api/FFF.Player.DecodeAdapter.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <windows.h>

static_assert(sizeof(FFF3FPPresentPacingStatus) == 88);
static_assert(offsetof(FFF3FPPresentPacingStatus, vrrState) == 80);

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
        FFF3FPPresentPacingStatus pacing{};
        pacing.size = sizeof(pacing);
        pacing.version = 20;
        const auto pacingResult = FFF3FP_GetPresentPacingStatus(player, &pacing);
        std::printf("pacing=%d size=%u version=%u vrrState=%u\n",
            static_cast<int>(pacingResult), pacing.size, pacing.version, pacing.vrrState);
        if (pacingResult != FFFResult::Success ||
            pacing.vrrState > FFF3FP_VRR_STATE_UNKNOWN) {
            std::printf("FAIL present pacing status must accept the current ABI and report a valid VRR state\n");
            ++failures;
        }
        FFF3FPVideoRenderDiagnostics renderDiagnostics{};
        renderDiagnostics.size = sizeof(renderDiagnostics);
        renderDiagnostics.version = FFF3FP_VIDEO_RENDER_DIAGNOSTICS_VERSION;
        const auto renderDiagnosticsResult =
            FFF3FP_GetVideoRenderDiagnostics(player, &renderDiagnostics);
        if (renderDiagnosticsResult != FFFResult::Success ||
            renderDiagnostics.version != FFF3FP_VIDEO_RENDER_DIAGNOSTICS_VERSION) {
            std::printf("FAIL video render diagnostics must accept and report its current ABI version\n");
            ++failures;
        }
        auto badRenderDiagnostics = renderDiagnostics;
        badRenderDiagnostics.version = FFF3FP_VIDEO_RENDER_DIAGNOSTICS_VERSION - 1;
        if (FFF3FP_GetVideoRenderDiagnostics(player, &badRenderDiagnostics) !=
            FFFResult::InvalidArgument) {
            std::printf("FAIL stale video render diagnostics version must be rejected\n");
            ++failures;
        }
        FFF3FPPresentPacingStatus shortPacing{};
        shortPacing.size = static_cast<std::uint32_t>(offsetof(FFF3FPPresentPacingStatus, vrrState));
        shortPacing.version = 20;
        if (FFF3FP_GetPresentPacingStatus(player, &shortPacing) != FFFResult::InvalidArgument) {
            std::printf("FAIL truncated present pacing status must be rejected\n");
            ++failures;
        }
        FFF3FPDecodeAdapterInfo badVersion{};
        badVersion.size = sizeof(badVersion);
        badVersion.version = FFF3FP_DECODE_ADAPTER_VERSION + 1;
        const auto badRead = FFF3FP_GetDecodeAdapterInfo(player, &badVersion);
        std::printf("badVersionAdapter=%d\n", static_cast<int>(badRead));
        if (badRead != FFFResult::InvalidArgument) ++failures;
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
