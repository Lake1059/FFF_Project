// Monitor ABI smoke: load the Release FFF.Native.dll, create a real player,
// and exercise the additive monitor exports without opening media. This keeps
// the size/version contract honest for hosts that resolve these dynamically.

#include "3FP/Api/FFF.Player.Api.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>

namespace {

int failures = 0;

void Check(const bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "[monitor-api] FAIL: %s\n", what);
    ++failures;
}

using GetApiVersionFn = std::uint32_t(*)();
using CreateFn = FFFResult(*)(const FFF3FPConfiguration*, FFF3FPHandle*);
using DestroyFn = void(*)(FFF3FPHandle);
using GetSnapshotFn = FFFResult(*)(FFF3FPHandle, FFF3FPMonitorSnapshot*);
using ApplyCommandFn = FFFResult(*)(FFF3FPHandle, const FFF3FPMonitorCommand*);
using GetBypassFn = FFFResult(*)(FFF3FPHandle, FFF3FPMonitorBypassState*);
using GetProcessingConfigFn = FFFResult(*)(FFF3FPHandle, FFF3FPMonitorProcessingConfig*);
using GetProcessingSnapshotFn = FFFResult(*)(FFF3FPHandle, FFF3FPMonitorProcessingSnapshot*);
using GetAcousticsConfigFn = FFFResult(*)(FFF3FPHandle, FFF3FPMonitorAcousticsConfig*);
using GetAcousticsSnapshotFn = FFFResult(*)(FFF3FPHandle, FFF3FPMonitorAcousticsSnapshot*);

template<class T>
T Resolve(HMODULE module, const char* name) {
    const auto address = reinterpret_cast<T>(GetProcAddress(module, name));
    if (!address) {
        std::fprintf(stderr, "[monitor-api] FAIL: missing export %s\n", name);
        ++failures;
    }
    return address;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "[monitor-api] FAIL: missing FFF.Native.dll path\n");
        return 1;
    }
    const auto path = std::filesystem::u8path(argv[1]);
    const auto module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module) {
        std::fprintf(stderr, "[monitor-api] FAIL: LoadLibraryExW failed (%lu)\n", GetLastError());
        return 1;
    }

    const auto getApiVersion = Resolve<GetApiVersionFn>(module, "FFF3FP_GetApiVersion");
    const auto create = Resolve<CreateFn>(module, "FFF3FP_Create");
    const auto destroy = Resolve<DestroyFn>(module, "FFF3FP_Destroy");
    const auto getSnapshot = Resolve<GetSnapshotFn>(module, "FFF3FP_GetMonitorSnapshot");
    const auto applyCommand = Resolve<ApplyCommandFn>(module, "FFF3FP_ApplyMonitorCommand");
    const auto getBypass = Resolve<GetBypassFn>(module, "FFF3FP_GetMonitorBypassState");
    const auto getProcessingConfig = Resolve<GetProcessingConfigFn>(module, "FFF3FP_GetMonitorProcessingConfig");
    const auto getProcessingSnapshot = Resolve<GetProcessingSnapshotFn>(module, "FFF3FP_GetMonitorProcessingSnapshot");
    const auto getAcousticsConfig = Resolve<GetAcousticsConfigFn>(module, "FFF3FP_GetMonitorAcousticsConfig");
    const auto getAcousticsSnapshot = Resolve<GetAcousticsSnapshotFn>(module, "FFF3FP_GetMonitorAcousticsSnapshot");
    if (failures != 0) return 1;

    FFF3FPConfiguration configuration{};
    configuration.size = sizeof(configuration);
    configuration.version = getApiVersion();
    configuration.sdrPeakNits = 100.0f;
    configuration.hdrPeakNits = 1000.0f;
    configuration.sdrPaperWhiteNits = 100.0f;
    configuration.preferredAdapterIndex = -1;

    FFF3FPHandle player = nullptr;
    const auto created = create(&configuration, &player);
    Check(created == FFFResult::Success && player != nullptr, "FFF3FP_Create succeeds");
    if (!player) {
        destroy(player);
        return 1;
    }

    FFF3FPMonitorSnapshot snapshot{};
    snapshot.size = sizeof(snapshot);
    snapshot.version = FFF3FP_MONITOR_VERSION;
    Check(getSnapshot(player, &snapshot) == FFFResult::Success, "monitor snapshot succeeds");
    Check(snapshot.size == sizeof(snapshot) && snapshot.version == FFF3FP_MONITOR_VERSION,
        "monitor snapshot echoes size/version");
    Check(snapshot.route == 0u, "no media reports offline route");
    Check(snapshot.channels == 0u && snapshot.programmeChannels == 0u, "no media has no fake channels");

    FFF3FPMonitorCommand command{};
    command.size = sizeof(command);
    command.version = FFF3FP_MONITOR_VERSION;
    command.generation = snapshot.generation;
    command.requestId = 1u;
    command.action = 3u;
    command.value = 1u;
    Check(applyCommand(player, &command) == FFFResult::Success, "subscribe command succeeds offline");
    FFF3FPMonitorSnapshot subscribed{};
    subscribed.size = sizeof(subscribed);
    subscribed.version = FFF3FP_MONITOR_VERSION;
    Check(getSnapshot(player, &subscribed) == FFFResult::Success && subscribed.subscribed == 1u,
        "subscribe is reflected in snapshot");

    FFF3FPMonitorBypassState bypass{};
    bypass.size = sizeof(bypass);
    bypass.version = FFF3FP_MONITOR_VERSION;
    Check(getBypass(player, &bypass) == FFFResult::Success, "bypass state succeeds");
    Check(bypass.size == sizeof(bypass) && bypass.version == FFF3FP_MONITOR_VERSION,
        "bypass state echoes size/version");
    Check(bypass.generation == subscribed.generation, "bypass generation follows monitor");

    FFF3FPMonitorProcessingConfig processing{};
    processing.size = sizeof(processing);
    processing.version = FFF3FP_MONITOR_PROCESSING_VERSION;
    Check(getProcessingConfig(player, &processing) == FFFResult::Success,
        "processing config succeeds");
    Check(processing.size == sizeof(processing) && processing.version == FFF3FP_MONITOR_PROCESSING_VERSION,
        "processing config echoes size/version");
    Check(processing.enabled == 0u && processing.branch[0].matrixEnabled == 0u,
        "default processing is transparent");

    FFF3FPMonitorProcessingSnapshot processingSnapshot{};
    processingSnapshot.size = sizeof(processingSnapshot);
    processingSnapshot.version = FFF3FP_MONITOR_PROCESSING_VERSION;
    Check(getProcessingSnapshot(player, &processingSnapshot) == FFFResult::Success,
        "processing snapshot succeeds");
    Check(processingSnapshot.size == sizeof(processingSnapshot) &&
        processingSnapshot.version == FFF3FP_MONITOR_PROCESSING_VERSION,
        "processing snapshot echoes size/version");
    Check(processingSnapshot.enabled == 0u && processingSnapshot.processedFrames == 0u,
        "offline processing snapshot is empty");

    FFF3FPMonitorAcousticsConfig acoustics{};
    acoustics.size = sizeof(acoustics);
    acoustics.version = FFF3FP_MONITOR_ACOUSTICS_VERSION;
    Check(getAcousticsConfig(player, &acoustics) == FFFResult::Success,
        "acoustics config succeeds");
    Check(acoustics.size == sizeof(acoustics) && acoustics.version == FFF3FP_MONITOR_ACOUSTICS_VERSION,
        "acoustics config echoes size/version");
    Check(acoustics.sofaEnabled == 0u, "default acoustics is disabled");

    FFF3FPMonitorAcousticsSnapshot acousticsSnapshot{};
    acousticsSnapshot.size = sizeof(acousticsSnapshot);
    acousticsSnapshot.version = FFF3FP_MONITOR_ACOUSTICS_VERSION;
    Check(getAcousticsSnapshot(player, &acousticsSnapshot) == FFFResult::Success,
        "acoustics snapshot succeeds");
    Check(acousticsSnapshot.size == sizeof(acousticsSnapshot) &&
        acousticsSnapshot.version == FFF3FP_MONITOR_ACOUSTICS_VERSION,
        "acoustics snapshot echoes size/version");

    // A smaller buffer must be rejected rather than overwritten.
    FFF3FPMonitorSnapshot shortSnapshot{};
    shortSnapshot.size = sizeof(shortSnapshot) - 4;
    shortSnapshot.version = FFF3FP_MONITOR_VERSION;
    Check(getSnapshot(player, &shortSnapshot) == FFFResult::InvalidArgument,
        "short monitor snapshot is rejected");

    destroy(player);
    FreeLibrary(module);

    if (failures == 0) {
        std::printf("[monitor-api] PASS: dynamic monitor ABI\n");
        return 0;
    }
    return 1;
}
