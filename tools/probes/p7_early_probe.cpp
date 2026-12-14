// P7 dual-layer, real-host timing probe.
//
// ct_inject_pixel_probe starts the module only after a full A-arm of playback,
// which is a measurement convenience, not what the real player does: the host
// hands the player handle to the module right after Open. On a dual-layer file
// that difference decides whether the kernel opens the auxiliary decoder
// before or after the demuxer has run past the EL packets. This probe uses the
// real ordering and only asks the observable question: does the module pump
// read an EL RPU, bake it and post it back?
//
// usage: p7_early_probe <media> <module.dll> [d3d11|d3d12] [cpu|gpu] [seconds]

#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "3FP/Api/FFF.Player.Api.h"

namespace {

struct MirrorInjectionApi {
    std::uint32_t size;
    std::uint32_t version;
    int(__cdecl* start)(void* kernelHandle);
    void(__cdecl* stop)();
    void(__cdecl* readStatus)(void* status);
};
struct MirrorInjectionStatus {
    std::uint32_t size;
    std::uint32_t running;
    std::uint64_t framesInjected;
    std::uint64_t framesUnchanged;
    std::uint64_t framesSkipped;
    std::uint64_t framesNoMetadata;
    std::int64_t lastFrameIndex;
    float lastFramePeakNits;
    char contentText[64];
    char compositionText[64];
};

bool g_open = false;
void __cdecl OnEvent(void*, const FFF3FPEvent type, const char*) {
    if (type == FFF3FPEvent::OpenCompleted) g_open = true;
}

void Pump(const int milliseconds) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(milliseconds);
    MSG message;
    while (std::chrono::steady_clock::now() < deadline) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::printf("usage: p7_early_probe <media> <module.dll> [backend] [decode] [seconds]\n");
        return 2;
    }
    const wchar_t* media = argv[1];
    const wchar_t* modulePath = argv[2];
    const std::uint32_t backend = argc > 3 && std::wcscmp(argv[3], L"d3d12") == 0 ? 1u : 0u;
    const bool hardware = argc > 4 && std::wcscmp(argv[4], L"gpu") == 0;
    const int seconds = argc > 5 ? std::wcstol(argv[5], nullptr, 10) : 6;

    HMODULE module = ::LoadLibraryExW(modulePath, nullptr, 0x8);
    if (module == nullptr) { std::printf("module load failed %lu\n", GetLastError()); return 3; }
    MirrorInjectionApi injection{};
    injection.size = sizeof(injection);
    const auto getInjection =
        reinterpret_cast<int(__cdecl*)(std::uint32_t, MirrorInjectionApi*)>(
            ::GetProcAddress(module, "FFF_GetInjectionApi"));
    if (getInjection == nullptr || getInjection(1, &injection) != 0) {
        std::printf("FFF_GetInjectionApi failed\n");
        return 4;
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"P7EarlyProbeWnd";
    RegisterClassW(&wc);
    const HWND window = CreateWindowExW(0, L"P7EarlyProbeWnd", L"p7-early",
        WS_OVERLAPPEDWINDOW, 20, 20, 960, 540, nullptr, nullptr, wc.hInstance, nullptr);

    FFF3FPConfiguration configuration{};
    configuration.size = sizeof(configuration);
    configuration.version = FFF3FP_GetApiVersion();
    configuration.outputWindow = window;
    configuration.decodeMode = hardware ? FFF3FPDecodeMode::D3D11 : FFF3FPDecodeMode::Cpu;
    configuration.colorMode = FFF3FPColorMode::MapToSdr;
    configuration.sdrScRgbMode = 1;
    configuration.sdrPeakNits = 100.0f;
    configuration.sdrPaperWhiteNits = 203.0f;
    configuration.eventCallback = &OnEvent;
    configuration.preferredAdapterIndex = -1;

    FFF3FPHandle player = nullptr;
    if (FFF3FP_Create(&configuration, &player) != FFFResult::Success || player == nullptr) {
        std::printf("Create failed\n");
        return 5;
    }
    FFF3FP_SetVideoRenderBackend(player, backend);
    const std::string mediaUtf8 = std::filesystem::path(media).string();
    if (FFF3FP_Open(player, mediaUtf8.c_str()) != FFFResult::Success) {
        std::printf("Open failed\n");
        return 6;
    }
    for (int i = 0; i < 300 && !g_open; ++i) Pump(50);
    std::uint32_t actualBackend = 99u;
    FFF3FP_GetVideoRenderBackend(player, &actualBackend);
    std::printf("opened: backend=%u decode=%s\n", actualBackend, hardware ? "gpu" : "cpu");

    // The real host's ordering: the module gets the session handle immediately
    // after Open, before any playback has advanced the demuxer.
    // P7_NO_INJECT=1 keeps the module loaded but idle; that isolates the
    // player's own cost from the module's bake/upload cost. "0" or absent means
    // inject, so the harness can toggle it without deleting the variable.
    const char* noInjectSetting = std::getenv("P7_NO_INJECT");
    const bool injecting = !(noInjectSetting != nullptr && std::strcmp(noInjectSetting, "0") != 0);
    const int started = injecting ? injection.start(player) : 0;
    std::printf("early start=%d injecting=%d\n", started, injecting ? 1 : 0);
    // P7_AUX_ONLY=1 sends the neutral EL-metadata request without starting the
    // pump. That separates the kernel's per-frame side-data caching from the
    // module's polling thread.
    const char* auxOnlySetting = std::getenv("P7_AUX_ONLY");
    const bool auxOnly = auxOnlySetting != nullptr && std::strcmp(auxOnlySetting, "0") != 0;
    if (auxOnly) {
        const auto request = ::GetProcAddress(::GetModuleHandleW(L"FFF.Native.dll"),
            "FFF3FP_RequestAuxiliaryMetadata");
        if (request != nullptr) {
            const auto result = reinterpret_cast<long(__cdecl*)(void*, unsigned)>(request)(player, 1u);
            std::printf("aux-only request=%ld\n", result);
        }
    }
    // P7_STOP_AFTER_MS: stop the pump mid-playback and keep playing. Splits
    // "the pump thread costs this" from "the render path costs this".
    int stopAfterMs = 0;
    if (const char* setting = std::getenv("P7_STOP_AFTER_MS")) stopAfterMs = std::atoi(setting);
    bool stopped = false;
    const ULONGLONG playStart = ::GetTickCount64();
    FFF3FP_Play(player);
    // Per-second sampling separates "the player advances slowly" from "the
    // player is realtime but the module only injects sparsely".
    for (int second = 1; second <= seconds; ++second) {
        Pump(1000);
        if (!stopped && stopAfterMs > 0 &&
            ::GetTickCount64() - playStart >= static_cast<ULONGLONG>(stopAfterMs)) {
            injection.stop();
            stopped = true;
            std::printf("pump stopped at %dms\n", second * 1000);
        }
        FFF3FPSnapshot snapshot{};
        // The v21 prefix layout is the documented compatibility path and already
        // covers position/decode/present counters; the current version number is
        // a kernel-internal constant the probe does not need to track.
        snapshot.size = 512;
        snapshot.version = 21;
        MirrorInjectionStatus tick{};
        tick.size = sizeof(tick);
        const auto snapshotResult = FFF3FP_GetSnapshot(player, &snapshot);
        injection.readStatus(&tick);
        std::printf("t=%ds pos=%.3fs decoded=%llu presented=%llu dropped=%llu queued=%u "
                    "injected=%llu noMeta=%llu skipped=%llu (snapshot=%d decode=%d)\n",
            second, static_cast<double>(snapshot.position100ns) / 1.0e7,
            (unsigned long long)snapshot.decodedVideoFrames,
            (unsigned long long)snapshot.presentedVideoFrames,
            (unsigned long long)snapshot.droppedVideoFrames, snapshot.queuedVideoFrames,
            (unsigned long long)tick.framesInjected,
            (unsigned long long)tick.framesNoMetadata,
            (unsigned long long)tick.framesSkipped,
            static_cast<int>(snapshotResult), static_cast<int>(snapshot.decodeMode));
        std::fflush(stdout);
        // Upload split: D3D11's Map() blocks until the previous draw released the
        // plane, so `map` and `copy` answer different questions than one total.
        static std::uint64_t prevUpload = 0, prevMap = 0, prevCopy = 0, prevBytes = 0, prevCount = 0;
        const auto uploadMs = static_cast<double>(snapshot.videoUpload100ns - prevUpload) / 10000.0;
        const auto mapMs = static_cast<double>(snapshot.uploadMapWait100ns - prevMap) / 10000.0;
        const auto copyMs = static_cast<double>(snapshot.uploadCopy100ns - prevCopy) / 10000.0;
        const auto bytes = static_cast<double>(snapshot.uploadCopyBytes - prevBytes);
        const auto uploads = snapshot.uploadCount - prevCount;
        std::printf("    upload=%.1fms map=%.1fms copy=%.1fms bytes=%.2fMB n=%llu\n",
            uploadMs, mapMs, copyMs, bytes / (1024.0 * 1024.0), (unsigned long long)uploads);
        prevUpload = snapshot.videoUpload100ns;
        prevMap = snapshot.uploadMapWait100ns;
        prevCopy = snapshot.uploadCopy100ns;
        prevBytes = snapshot.uploadCopyBytes;
        prevCount = snapshot.uploadCount;
    }
    FFF3FP_Pause(player);
    Pump(500);
    // The backend only becomes authoritative after the swap chain exists.
    FFF3FP_GetVideoRenderBackend(player, &actualBackend);
    std::printf("playback backend (authoritative)=%u\n", actualBackend);

    MirrorInjectionStatus status{};
    status.size = sizeof(status);
    injection.readStatus(&status);
    std::printf("module: running=%u injected=%llu unchanged=%llu skipped=%llu noMeta=%llu "
                "lastFrame=%lld peak=%.0f content='%s'\n",
        status.running, (unsigned long long)status.framesInjected,
        (unsigned long long)status.framesUnchanged, (unsigned long long)status.framesSkipped,
        (unsigned long long)status.framesNoMetadata, (long long)status.lastFrameIndex,
        status.lastFramePeakNits, status.contentText);

    std::vector<std::uint8_t> metadata(1u << 20);
    std::uint32_t written = 0;
    std::int64_t found = -1;
    const auto read = FFF3FP_CopyFrameSideDataAfter(player, 24u, 0, metadata.data(),
        static_cast<std::uint32_t>(metadata.size()), &written, &found);
    std::printf("ring type24: result=%d size=%u frame=%lld\n",
        static_cast<int>(read), written, (long long)found);

    if (injecting && !stopped) injection.stop();
    FFF3FP_Close(player);
    FFF3FP_Destroy(player);
    ::FreeLibrary(module);
    return 0;
}
