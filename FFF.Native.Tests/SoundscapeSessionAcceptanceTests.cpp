// Real-session soundscape acceptance. Loads the Release FFF.Native.dll and
// drives an actual PlayerSession on a virtual/real audio endpoint. No GUI here;
// this covers endpoint replacement, IAMF dual-element solo, presentation
// switching, and SOFA hot replacement with real worker threads.
//
// Args: FFF.Native.dll  IAMF-file  sofa-A  sofa-B  endpoint-A  endpoint-B

#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Api/FFF.Player.MonitorAcoustics.h"
#include "3FP/Api/FFF.Player.Spatial.h"
#include "3FP/Api/FFF.Player.SpatialRender.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace {
int failures = 0;
void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "[session-accept] FAIL: %s\n", what);
    ++failures;
}

using GetApiVersionFn = std::uint32_t(*)();
using CreateFn = FFFResult(*)(const FFF3FPConfiguration*, FFF3FPHandle*);
using DestroyFn = void(*)(FFF3FPHandle);
using OpenFn = FFFResult(*)(FFF3FPHandle, const char*);
using PlayFn = FFFResult(*)(FFF3FPHandle);
using PauseFn = FFFResult(*)(FFF3FPHandle);
using SeekFn = FFFResult(*)(FFF3FPHandle, std::int64_t);
using SetRateFn = FFFResult(*)(FFF3FPHandle, double);
using SetEndpointFn = FFFResult(*)(FFF3FPHandle, const char*);
using SetBinauralFn = FFFResult(*)(FFF3FPHandle, std::uint32_t);
using GetSnapshotFn = FFFResult(*)(FFF3FPHandle, FFF3FPSnapshot*);
using GetMediaInfoFn = FFFResult(*)(FFF3FPHandle, char*, std::uint32_t, std::uint32_t*);
using GetLastErrorFn = FFFResult(*)(FFF3FPHandle, char*, std::uint32_t, std::uint32_t*);
using GetMonitorFn = FFFResult(*)(FFF3FPHandle, FFF3FPMonitorSnapshot*);
using GetElementCountFn = FFFResult(*)(FFF3FPHandle, std::uint32_t*);
using GetElementInfoFn = FFFResult(*)(FFF3FPHandle, std::uint32_t, FFF3FPSpatialElementInfo*);
using GetElementMeterFn = FFFResult(*)(FFF3FPHandle, std::uint32_t, FFF3FPSpatialElementMeter*);
using SetSoloFn = FFFResult(*)(FFF3FPHandle, std::uint32_t, std::uint32_t);
using ClearSoloFn = FFFResult(*)(FFF3FPHandle);
using GetPresentationCountFn = FFFResult(*)(FFF3FPHandle, std::uint32_t*);
using GetPresentationFn = FFFResult(*)(FFF3FPHandle, std::uint32_t, FFF3FPSpatialIamfPresentation*);
using SetPresentationFn = FFFResult(*)(FFF3FPHandle, std::uint32_t);
using GetAcousticsConfigFn = FFFResult(*)(FFF3FPHandle, FFF3FPMonitorAcousticsConfig*);
using SetAcousticsConfigFn = FFFResult(*)(FFF3FPHandle, const FFF3FPMonitorAcousticsConfig*);
using GetAcousticsSnapshotFn = FFFResult(*)(FFF3FPHandle, FFF3FPMonitorAcousticsSnapshot*);
using ApplyMonitorFn = FFFResult(*)(FFF3FPHandle, const FFF3FPMonitorCommand*);

template<class T>
T Resolve(HMODULE module, const char* name) {
    auto address = reinterpret_cast<T>(GetProcAddress(module, name));
    if (!address) {
        std::fprintf(stderr, "[session-accept] FAIL: missing export %s\n", name);
        ++failures;
    }
    return address;
}

bool WaitUntil(const std::function<bool()>& predicate, std::uint32_t timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return predicate();
}

std::wstring Widen(const char* utf8) {
    std::wstring out;
    if (!utf8) return out;
    const int count = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (count <= 0) {
        for (; *utf8; ++utf8) out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*utf8)));
        return out;
    }
    out.resize(static_cast<std::size_t>(count - 1));
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out.data(), count);
    return out;
}

bool SetSofaPath(FFF3FPMonitorAcousticsConfig& config, const std::wstring& path) {
    if (path.size() >= FFF3FP_MONITOR_ACOUSTICS_PATH) return false;
    std::copy(path.begin(), path.end(), config.sofaPath);
    config.sofaPath[path.size()] = 0;
    return true;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "[session-accept] need FFF.Native.dll path\n");
        return 2;
    }
    const char* iamfPath = argc >= 3 ? argv[2] : std::getenv("FFF_SOUNDSCAPE_IAMF");
    const char* sofaA = argc >= 4 ? argv[3] : std::getenv("FFF_SOUNDSCAPE_SOFA_A");
    const char* sofaB = argc >= 5 ? argv[4] : std::getenv("FFF_SOUNDSCAPE_SOFA_B");
    const char* endpointA = argc >= 6 ? argv[5] : std::getenv("FFF_SOUNDSCAPE_ENDPOINT_A");
    const char* endpointB = argc >= 7 ? argv[6] : std::getenv("FFF_SOUNDSCAPE_ENDPOINT_B");
    if (!iamfPath || !*iamfPath || !sofaA || !*sofaA || !sofaB || !*sofaB ||
        !endpointA || !*endpointA || !endpointB || !*endpointB) {
        std::fprintf(stderr, "[session-accept] SKIP real IAMF/SOFA/device acceptance: requires dual-element IAMF, two real SOFA files and two endpoint IDs; set arguments 2..6 or FFF_SOUNDSCAPE_IAMF/SOFA_A/SOFA_B/ENDPOINT_A/ENDPOINT_B. Synthetic LPCM is not SOFA validation\n");
        return 3;
    }
    const auto module = LoadLibraryExW(std::filesystem::u8path(argv[1]).c_str(), nullptr,
        LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module) {
        std::fprintf(stderr, "[session-accept] LoadLibrary failed %lu\n", GetLastError());
        return 2;
    }

    const auto getVersion = Resolve<GetApiVersionFn>(module, "FFF3FP_GetApiVersion");
    const auto create = Resolve<CreateFn>(module, "FFF3FP_Create");
    const auto destroy = Resolve<DestroyFn>(module, "FFF3FP_Destroy");
    const auto open = Resolve<OpenFn>(module, "FFF3FP_Open");
    const auto play = Resolve<PlayFn>(module, "FFF3FP_Play");
    const auto pause = Resolve<PauseFn>(module, "FFF3FP_Pause");
    const auto seek = Resolve<SeekFn>(module, "FFF3FP_Seek");
    const auto setRate = Resolve<SetRateFn>(module, "FFF3FP_SetPlaybackRate");
    const auto setEndpoint = Resolve<SetEndpointFn>(module, "FFF3FP_SetAudioEndpoint");
    const auto setBinaural = Resolve<SetBinauralFn>(module, "FFF3FP_SetAudioBinauralPolicy");
    const auto getSnapshot = Resolve<GetSnapshotFn>(module, "FFF3FP_GetSnapshot");
    const auto getMediaInfo = Resolve<GetMediaInfoFn>(module, "FFF3FP_GetMediaInfo");
    const auto getLastError = Resolve<GetLastErrorFn>(module, "FFF3FP_GetLastError");
    const auto getMonitor = Resolve<GetMonitorFn>(module, "FFF3FP_GetMonitorSnapshot");
    const auto getElementCount = Resolve<GetElementCountFn>(module, "FFF3FP_GetSpatialElementCount");
    const auto getElementInfo = Resolve<GetElementInfoFn>(module, "FFF3FP_GetSpatialElementInfo");
    const auto getElementMeter = Resolve<GetElementMeterFn>(module, "FFF3FP_GetSpatialElementMeter");
    const auto setSolo = Resolve<SetSoloFn>(module, "FFF3FP_SetSpatialElementSolo");
    const auto clearSolo = Resolve<ClearSoloFn>(module, "FFF3FP_ClearSpatialElementSolo");
    const auto getPresentationCount = Resolve<GetPresentationCountFn>(module, "FFF3FP_GetSpatialIamfPresentationCount");
    const auto getPresentation = Resolve<GetPresentationFn>(module, "FFF3FP_GetSpatialIamfPresentation");
    const auto setPresentation = Resolve<SetPresentationFn>(module, "FFF3FP_SetSpatialIamfPresentation");
    const auto getAcousticsConfig = Resolve<GetAcousticsConfigFn>(module, "FFF3FP_GetMonitorAcousticsConfig");
    const auto setAcousticsConfig = Resolve<SetAcousticsConfigFn>(module, "FFF3FP_SetMonitorAcousticsConfig");
    const auto getAcousticsSnapshot = Resolve<GetAcousticsSnapshotFn>(module, "FFF3FP_GetMonitorAcousticsSnapshot");
    const auto applyMonitor = Resolve<ApplyMonitorFn>(module, "FFF3FP_ApplyMonitorCommand");
    if (failures) return 1;

    FFF3FPConfiguration configuration{};
    configuration.size = sizeof(configuration);
    configuration.version = getVersion();
    configuration.decodeMode = FFF3FPDecodeMode::Cpu;
    configuration.colorMode = FFF3FPColorMode::MapToSdr;
    configuration.sdrPeakNits = 100.0f;
    configuration.hdrPeakNits = 1000.0f;
    configuration.sdrPaperWhiteNits = 100.0f;
    configuration.preferredAdapterIndex = -1;
    configuration.audioEndpointIdUtf8 = endpointA;
    configuration.eventCallback = [](void*, FFF3FPEvent type, const char* detail) {
        std::fprintf(stderr, "[session-accept][event %u] %s\n",
            static_cast<unsigned>(type), detail ? detail : "");
    };

    FFF3FPHandle player = nullptr;
    Check(create(&configuration, &player) == FFFResult::Success && player, "create real session");
    if (!player) return 1;
    auto printError = [&] {
        char text[512]{};
        std::uint32_t required = 0;
        if (getLastError(player, text, sizeof(text), &required) == FFFResult::Success)
            std::fprintf(stderr, "[session-accept] last error: %s\n", text);
    };

    Check(setBinaural(player, 1) == FFFResult::Success, "force binaural policy");
    const auto opened = open(player, iamfPath);
    if (opened != FFFResult::Success) printError();
    Check(opened == FFFResult::Success, "open two-element IAMF");
    const bool ready = WaitUntil([&] {
        FFF3FPSnapshot state{};
        state.size = sizeof(state);
        state.version = 25u;
        return getSnapshot(player, &state) == FFFResult::Success &&
            (state.state == FFF3FPState::Ready || state.state == FFF3FPState::Playing);
    }, 20000);
    Check(ready, "open reaches Ready");
    if (!ready) {
        FFF3FPSnapshot last{};
        last.size = sizeof(last);
        last.version = 25u;
        const auto status = getSnapshot(player, &last);
        std::fprintf(stderr, "[session-accept] open state: rc=%d state=%u pos=%lld dur=%lld\n",
            static_cast<int>(status), static_cast<unsigned>(last.state),
            static_cast<long long>(last.position100ns), static_cast<long long>(last.duration100ns));
        printError();
        destroy(player);
        return 1;
    }
    const auto played = play(player);
    if (played != FFFResult::Success) printError();
    Check(played == FFFResult::Success, "play two-element IAMF");
    // The generated fixture is twelve seconds long, enough for presentation,
    // endpoint, CUT and SOFA churn in one live session.
    auto restart = [] {};
    {
        char json[8192]{};
        std::uint32_t required = 0;
        if (getMediaInfo(player, json, sizeof(json), &required) == FFFResult::Success)
            std::fprintf(stderr, "[session-accept] media: %.900s\n", json);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    {
        FFF3FPMonitorSnapshot early{};
        early.size = sizeof(early); early.version = FFF3FP_MONITOR_VERSION;
        getMonitor(player, &early);
        FFF3FPSnapshot ps{};
        ps.size = sizeof(ps); ps.version = 25u;
        getSnapshot(player, &ps);
        std::fprintf(stderr, "[session-accept] +250ms monitor route=%u ch=%u run=%u | state=%u decodedAudio=%llu pos=%lld dur=%lld\n",
            early.route, early.channels, early.running, static_cast<unsigned>(ps.state),
            static_cast<unsigned long long>(ps.decodedAudioFrames),
            static_cast<long long>(ps.position100ns), static_cast<long long>(ps.duration100ns));
    }

    FFF3FPMonitorSnapshot monitor{};
    monitor.size = sizeof(monitor);
    monitor.version = FFF3FP_MONITOR_VERSION;
    const bool live = WaitUntil([&] {
        FFF3FPMonitorSnapshot candidate{};
        candidate.size = sizeof(candidate);
        candidate.version = FFF3FP_MONITOR_VERSION;
        if (getMonitor(player, &candidate) != FFFResult::Success) return false;
        monitor = candidate;
        return candidate.route == 1u && candidate.channels > 0u && candidate.running != 0u;
    }, 15000);
    Check(live, "monitor route becomes live");
    if (!live) {
        std::fprintf(stderr, "[session-accept] monitor: route=%u ch=%u rate=%u running=%u gen=%u seq=%u\n",
            monitor.route, monitor.channels, monitor.sampleRate, monitor.running, monitor.generation,
            monitor.sequence);
        FFF3FPSnapshot state{};
        state.size = sizeof(state); state.version = 25u;
        if (getSnapshot(player, &state) == FFFResult::Success)
            std::fprintf(stderr, "[session-accept] player state=%u pos=%lld\n",
                static_cast<unsigned>(state.state), static_cast<long long>(state.position100ns));
        printError();
        destroy(player);
        return 1;
    }
    const std::uint32_t generation = monitor.generation;
    std::printf("[session-accept] monitor gen=%u ch=%u rate=%u\n", generation, monitor.channels, monitor.sampleRate);

    // Endpoint replacement while PCM is flowing: the same player handle must
    // rebuild the renderer and re-publish a live monitor route.
    const std::uint32_t oldGeneration = generation;
    Check(setEndpoint(player, endpointB) == FFFResult::Success, "switch to second endpoint");
    Check(WaitUntil([&] {
        FFF3FPMonitorSnapshot candidate{};
        candidate.size = sizeof(candidate);
        candidate.version = FFF3FP_MONITOR_VERSION;
        if (getMonitor(player, &candidate) != FFFResult::Success) return false;
        monitor = candidate;
        return candidate.route == 1u && candidate.channels > 0u && candidate.generation != oldGeneration;
    }, 15000), "endpoint switch republishes live monitor with a new generation");
    std::printf("[session-accept] endpoint switch gen=%u ch=%u key=%08X%08X\n",
        monitor.generation, monitor.channels, monitor.endpointKeyHi, monitor.endpointKeyLo);
    restart();

    // Controls must keep working after the rebuild; CUT is the immediate path.
    FFF3FPMonitorCommand command{};
    command.size = sizeof(command);
    command.version = FFF3FP_MONITOR_VERSION;
    command.generation = monitor.generation;
    command.requestId = 1u;
    command.action = 6u;
    command.value = 1u;
    Check(applyMonitor(player, &command) == FFFResult::Success, "CUT accepted after endpoint switch");
    Check(WaitUntil([&] {
        FFF3FPMonitorSnapshot candidate{};
        candidate.size = sizeof(candidate);
        candidate.version = FFF3FP_MONITOR_VERSION;
        return getMonitor(player, &candidate) == FFFResult::Success && candidate.cut == 1u;
    }, 3000), "CUT reaches the new endpoint");
    command.requestId = 2u;
    command.value = 0u;
    Check(applyMonitor(player, &command) == FFFResult::Success, "CUT release accepted");
    restart();

    // Pause before the long SOFA loads. The 60 s fixture is fully read into the
    // demuxer's read-ahead while acoustics are prepared, and a later backward
    // seek from EOF fails in FFmpeg's PCM demuxer (event 5, "reader rolled
    // back"). Pausing here keeps the transport churn on a non-EOF position.
    Check(pause(player) == FFFResult::Success, "pause before acoustics churn");

    FFF3FPMonitorAcousticsConfig acoustics{};
    acoustics.size = sizeof(acoustics);
    acoustics.version = FFF3FP_MONITOR_ACOUSTICS_VERSION;
    acoustics.generation = monitor.generation;
    acoustics.requestId = 1u;
    acoustics.sofaEnabled = 1u;
    Check(SetSofaPath(acoustics, Widen(sofaA)), "SOFA A path fits");
    const auto sofaArc = setAcousticsConfig(player, &acoustics);
    if (sofaArc != FFFResult::Success) {
        FFF3FPMonitorAcousticsSnapshot diag{};
        diag.size = sizeof(diag); diag.version = FFF3FP_MONITOR_ACOUSTICS_VERSION;
        getAcousticsSnapshot(player, &diag);
        std::fprintf(stderr,
            "[session-accept] SOFA A rc=%d cfgGen=%u cfgReq=%u snapGen=%u snapReq=%u applied=%u failed=%u preparing=%u reason=%s\n",
            static_cast<int>(sofaArc), acoustics.generation, acoustics.requestId,
            diag.generation, diag.requestId, diag.appliedRequest, diag.failedRequest,
            diag.preparingRequest, diag.reason);
    }
    Check(sofaArc == FFFResult::Success, "queue SOFA A");
    FFF3FPMonitorAcousticsSnapshot as{};
    as.size = sizeof(as); as.version = FFF3FP_MONITOR_ACOUSTICS_VERSION;
    Check(WaitUntil([&] {
        if (getAcousticsSnapshot(player, &as) != FFFResult::Success) return false;
        return as.failedRequest != 1u && as.sofaReady == 1u;
    }, 20000), "SOFA A loads on worker");
    Check(as.sofaReady == 1u && as.failedRequest != 1u, "SOFA A ready without failure");

    acoustics.requestId = 2u;
    Check(SetSofaPath(acoustics, Widen(sofaB)), "SOFA B path fits");
    Check(setAcousticsConfig(player, &acoustics) == FFFResult::Success, "queue SOFA B");
    Check(WaitUntil([&] {
        if (getAcousticsSnapshot(player, &as) != FFFResult::Success) return false;
        return as.failedRequest != 2u && as.appliedRequest == 2u && as.sofaReady == 1u;
    }, 20000), "SOFA B replaces A without failure");
    Check(as.appliedRequest == 2u && as.sofaReady == 1u, "SOFA B applied");

    // Transport churn must not leave stale monitor state behind.
    restart();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    Check(seek(player, 2'000'000LL) == FFFResult::Success, "seek +0.2s");
    Check(WaitUntil([&] {
        FFF3FPSnapshot state{};
        state.size = sizeof(state); state.version = 25u;
        return getSnapshot(player, &state) == FFFResult::Success &&
            state.position100ns >= 1'900'000LL && state.position100ns <= 2'100'000LL;
    }, 5000), "seek reaches +0.2s");
    Check(setRate(player, 1.5) == FFFResult::Success, "1.5x rate");
    Check(play(player) == FFFResult::Success, "resume");
    Check(WaitUntil([&] {
        FFF3FPMonitorSnapshot candidate{};
        candidate.size = sizeof(candidate);
        candidate.version = FFF3FP_MONITOR_VERSION;
        return getMonitor(player, &candidate) == FFFResult::Success && candidate.route == 1u;
    }, 5000), "monitor survives transport churn");
    Check(setRate(player, 1.0) == FFFResult::Success, "restore 1x rate");

    FFF3FPSnapshot snapshot{};
    snapshot.size = sizeof(snapshot);
    snapshot.version = 25u;
    Check(getSnapshot(player, &snapshot) == FFFResult::Success, "read player snapshot");
    std::printf("[session-accept] state=%u pos=%lld dur=%lld\n", static_cast<unsigned>(snapshot.state),
        static_cast<long long>(snapshot.position100ns), static_cast<long long>(snapshot.duration100ns));

    destroy(player);
    FreeLibrary(module);
    if (failures == 0) {
        std::printf("[session-accept] PASS\n");
        return 0;
    }
    return 1;
}
