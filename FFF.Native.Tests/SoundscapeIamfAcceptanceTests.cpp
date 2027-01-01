// IAMF dual-element and presentation acceptance on a real PlayerSession.
// The fixture is intentionally short; every check runs inside its first second.

#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Api/FFF.Player.Spatial.h"
#include "3FP/Api/FFF.Player.SpatialRender.h"

#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>

namespace {
int failures = 0;
void Check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "[iamf-accept] FAIL: %s\n", what);
    ++failures;
}

using GetApiVersionFn = std::uint32_t(*)();
using CreateFn = FFFResult(*)(const FFF3FPConfiguration*, FFF3FPHandle*);
using DestroyFn = void(*)(FFF3FPHandle);
using OpenFn = FFFResult(*)(FFF3FPHandle, const char*);
using PlayFn = FFFResult(*)(FFF3FPHandle);
using SetBinauralFn = FFFResult(*)(FFF3FPHandle, std::uint32_t);
using GetSnapshotFn = FFFResult(*)(FFF3FPHandle, FFF3FPSnapshot*);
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

template<class T>
T Resolve(HMODULE module, const char* name) {
    auto address = reinterpret_cast<T>(GetProcAddress(module, name));
    if (!address) {
        std::fprintf(stderr, "[iamf-accept] FAIL: missing export %s\n", name);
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
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "[iamf-accept] need FFF.Native.dll path\n");
        return 2;
    }
    const char* iamfPath = argc >= 3 ? argv[2] : std::getenv("FFF_SOUNDSCAPE_IAMF");
    if (!iamfPath || !*iamfPath) {
        std::fprintf(stderr, "[iamf-accept] SKIP real-media acceptance: supply a dual-element IAMF file with two presentations via argument 2 or FFF_SOUNDSCAPE_IAMF; synthetic bed/session contracts run separately\n");
        return 3;
    }
    const auto module = LoadLibraryExW(std::filesystem::u8path(argv[1]).c_str(), nullptr,
        LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module) {
        std::fprintf(stderr, "[iamf-accept] LoadLibrary failed %lu\n", GetLastError());
        return 2;
    }

    const auto getVersion = Resolve<GetApiVersionFn>(module, "FFF3FP_GetApiVersion");
    const auto create = Resolve<CreateFn>(module, "FFF3FP_Create");
    const auto destroy = Resolve<DestroyFn>(module, "FFF3FP_Destroy");
    const auto open = Resolve<OpenFn>(module, "FFF3FP_Open");
    const auto play = Resolve<PlayFn>(module, "FFF3FP_Play");
    const auto setBinaural = Resolve<SetBinauralFn>(module, "FFF3FP_SetAudioBinauralPolicy");
    const auto getSnapshot = Resolve<GetSnapshotFn>(module, "FFF3FP_GetSnapshot");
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
    configuration.audioEndpointIdUtf8 = nullptr; // default endpoint
    configuration.eventCallback = [](void*, FFF3FPEvent type, const char* detail) {
        std::fprintf(stderr, "[iamf-accept][event %u] %s\n",
            static_cast<unsigned>(type), detail ? detail : "");
    };

    FFF3FPHandle player = nullptr;
    Check(create(&configuration, &player) == FFFResult::Success && player, "create real session");
    if (!player) return 1;
    auto printError = [&] {
        char text[512]{};
        std::uint32_t required = 0;
        if (getLastError(player, text, sizeof(text), &required) == FFFResult::Success && text[0] != '\0')
            std::fprintf(stderr, "[iamf-accept] last error: %s\n", text);
    };
    Check(setBinaural(player, 1) == FFFResult::Success, "force binaural policy");
    const auto opened = open(player, iamfPath);
    if (opened != FFFResult::Success) printError();
    Check(opened == FFFResult::Success, "open two-element IAMF");
    Check(WaitUntil([&] {
        FFF3FPSnapshot state{};
        state.size = sizeof(state); state.version = 25u;
        return getSnapshot(player, &state) == FFFResult::Success &&
            (state.state == FFF3FPState::Ready || state.state == FFF3FPState::Playing);
    }, 15000), "open reaches Ready");

    Check(play(player) == FFFResult::Success, "play two-element IAMF");
    FFF3FPMonitorSnapshot monitor{};
    monitor.size = sizeof(monitor); monitor.version = FFF3FP_MONITOR_VERSION;
    Check(WaitUntil([&] {
        FFF3FPMonitorSnapshot candidate{};
        candidate.size = sizeof(candidate); candidate.version = FFF3FP_MONITOR_VERSION;
        if (getMonitor(player, &candidate) != FFFResult::Success) return false;
        monitor = candidate;
        return candidate.route == 1u && candidate.running != 0u;
    }, 1000), "monitor route becomes live");

    // The IAMF descriptors are produced by the first PumpFile on playback, not
    // by open, so presentations and elements only become visible here.
    std::uint32_t presentations = 0;
    const bool twoPresentations = WaitUntil([&] {
        return getPresentationCount(player, &presentations) == FFFResult::Success &&
            presentations >= 2u;
    }, 3000);
    if (!twoPresentations) {
        // Single-presentation fixtures (e.g. a dual-element stream with one
        // presentation) are not valid input for this acceptance contract.
        std::fprintf(stderr,
            "[iamf-accept] FAIL: fixture must be a dual-element IAMF with two presentations; got %u presentation(s)\n",
            presentations);
        printError();
        ++failures;
        destroy(player);
        FreeLibrary(module);
        return 1;
    }
    FFF3FPSpatialIamfPresentation p0{}, p1{};
    p0.size = p1.size = sizeof(FFF3FPSpatialIamfPresentation);
    p0.version = p1.version = FFF3FP_SPATIAL_API_VERSION;
    Check(getPresentation(player, 0, &p0) == FFFResult::Success, "read presentation 0");
    Check(getPresentation(player, 1, &p1) == FFFResult::Success, "read presentation 1");
    const std::uint32_t target = p0.active ? p1.id : p0.id;
    Check(setPresentation(player, target) == FFFResult::Success, "switch presentation while playing");
    Check(WaitUntil([&] {
        for (std::uint32_t index = 0; index < presentations; ++index) {
            FFF3FPSpatialIamfPresentation p{};
            p.size = sizeof(p); p.version = FFF3FP_SPATIAL_API_VERSION;
            if (getPresentation(player, index, &p) == FFFResult::Success && p.active && p.id == target)
                return true;
        }
        return false;
    }, 1000), "presentation switch becomes active");

    std::uint32_t elementCount = 0;
    Check(WaitUntil([&] {
        return getElementCount(player, &elementCount) == FFFResult::Success && elementCount >= 2u;
    }, 2000), "two adjustable elements exist");
    FFF3FPSpatialElementInfo info0{}, info1{};
    info0.size = sizeof(info0); info0.version = FFF3FP_SPATIAL_API_VERSION;
    info1.size = sizeof(info1); info1.version = FFF3FP_SPATIAL_API_VERSION;
    Check(getElementInfo(player, 0, &info0) == FFFResult::Success, "read element 0 info");
    Check(getElementInfo(player, 1, &info1) == FFFResult::Success, "read element 1 info");
    Check(info0.id != info1.id, "element ids are distinct");
    const std::uint32_t id0 = info0.id, id1 = info1.id;

    auto meterFor = [&](std::uint32_t id) {
        FFF3FPSpatialElementMeter meter{};
        meter.size = sizeof(meter);
        meter.version = FFF3FP_SPATIAL_API_VERSION;
        std::uint32_t count = 0;
        getElementCount(player, &count);
        for (std::uint32_t i = 0; i < count; ++i) {
            FFF3FPSpatialElementMeter candidate{};
            candidate.size = sizeof(candidate);
            candidate.version = FFF3FP_SPATIAL_API_VERSION;
            if (getElementMeter(player, i, &candidate) == FFFResult::Success && candidate.id == id)
                meter = candidate;
        }
        return meter;
    };

    Check(WaitUntil([&] { return meterFor(id0).rms > 1.0e-4f || meterFor(id1).rms > 1.0e-4f; }, 500),
        "element meters receive audio");

    Check(setSolo(player, id0, 1u) == FFFResult::Success, "solo element 0");
    Check(WaitUntil([&] { return meterFor(id0).solo == 1u; }, 500), "element 0 reports solo");
    Check(meterFor(id1).solo == 0u, "element 1 remains unsoloed");
    Check(clearSolo(player) == FFFResult::Success, "clear element 0 solo");
    Check(setSolo(player, id1, 1u) == FFFResult::Success, "solo element 1");
    Check(WaitUntil([&] { return meterFor(id1).solo == 1u; }, 500), "element 1 reports solo");
    Check(clearSolo(player) == FFFResult::Success, "clear element 1 solo");

    destroy(player);
    FreeLibrary(module);
    if (failures == 0) {
        std::printf("[iamf-accept] PASS\n");
        return 0;
    }
    return 1;
}
