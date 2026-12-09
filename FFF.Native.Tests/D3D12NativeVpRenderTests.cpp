// End-to-end A/B check for the optional D3D12 fixed-function VP path.
//
// Opens the same SDR H.264 fixture twice in the native player: once with
// FFF3FP_D3D12_NATIVE_VP=0 (three-plane shader path) and once with =1. The
// sampled flat colour-bar pixel must remain close, which catches a VP output
// that is black, wrongly ranged or sampled with the wrong state. The renderer
// prints "[d3d12] native VP first frame: ..." on stderr when the VP path really
// ran; the suite runner keeps that log as evidence rather than silently
// accepting a fallback.

#include "3FP/Api/FFF.Player.Api.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <windows.h>
#include <dxgi.h>
#include <wrl/client.h>

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "user32.lib")

using Clock = std::chrono::steady_clock;
using Microsoft::WRL::ComPtr;

namespace {
void PumpMessages() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

int PickHardwareAdapter() {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || !factory) return -1;
    int best = -1;
    unsigned long long bestMemory = 0;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(i, &adapter)) || !adapter) break;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) continue;
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
        if (best < 0 || desc.DedicatedVideoMemory > bestMemory) {
            best = static_cast<int>(i);
            bestMemory = desc.DedicatedVideoMemory;
        }
    }
    return best;
}

HWND CreateProbeWindow(const int width = 960, const int height = 540,
    const bool clientArea = false) {
    static const wchar_t* kClass = L"FFF3FPNativeVpTestWindow";
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return nullptr;
    int outerWidth = width;
    int outerHeight = height;
    if (clientArea) {
        RECT rect{0, 0, width, height};
        AdjustWindowRectEx(&rect, WS_OVERLAPPEDWINDOW, FALSE, 0);
        outerWidth = rect.right - rect.left;
        outerHeight = rect.bottom - rect.top;
    }
    HWND window = CreateWindowExW(0, kClass, L"3FP native VP test",
        WS_OVERLAPPEDWINDOW, 40, 40, outerWidth, outerHeight, nullptr, nullptr,
        wc.hInstance, nullptr);
    if (window != nullptr) {
        ShowWindow(window, SW_SHOWNORMAL);
        UpdateWindow(window);
    }
    return window;
}

bool Snapshot(FFF3FPHandle player, FFF3FPSnapshot& snapshot) {
    snapshot = {};
    snapshot.size = sizeof(snapshot);
    snapshot.version = 23;
    return FFF3FP_GetSnapshot(player, &snapshot) == FFFResult::Success;
}

bool WaitState(FFF3FPHandle player, FFF3FPState wanted, int timeoutMs) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < deadline) {
        PumpMessages();
        FFF3FPSnapshot snapshot{};
        if (!Snapshot(player, snapshot)) return false;
        if (snapshot.state == wanted) return true;
        if (snapshot.state == FFF3FPState::Failed) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

bool WaitFrame(FFF3FPHandle player, std::int64_t frameIndex, int timeoutMs) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < deadline) {
        PumpMessages();
        FFF3FPSnapshot snapshot{};
        if (!Snapshot(player, snapshot)) return false;
        if (snapshot.state == FFF3FPState::Failed) return false;
        if (snapshot.frameIndex == frameIndex && snapshot.presentedVideoFrames > 0) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

struct Pixel {
    float red = 0, green = 0, blue = 0, alpha = 0;
    bool valid = false;
};

bool RenderOnce(const char* file, const bool nativeVp, Pixel& pixel, std::string& error) {
    SetEnvironmentVariableW(L"FFF3FP_D3D12_NATIVE_VP", nativeVp ? L"1" : L"0");
    // Keep every other fixed-function request out of this comparison.
    SetEnvironmentVariableW(L"FFF3FP_D3D12_DIRECT_DECODE", L"0");
    SetEnvironmentVariableW(L"FFF3FP_D3D12_BASELINE_VP", L"0");
    SetEnvironmentVariableW(L"FFF3FP_D3D12_HDR_VP", L"0");

    const int adapterIndex = PickHardwareAdapter();
    HWND window = CreateProbeWindow();
    if (adapterIndex < 0 || window == nullptr) {
        error = "no D3D12 adapter/window";
        if (window != nullptr) DestroyWindow(window);
        return false;
    }

    FFF3FPConfiguration config{};
    config.size = sizeof(config);
    config.version = 20;
    config.decodeMode = FFF3FPDecodeMode::Gpu;
    config.colorMode = FFF3FPColorMode::MapToSdr;
    config.sdrPeakNits = 100.0f;
    config.hdrPeakNits = 1000.0f;
    config.sdrPaperWhiteNits = 100.0f;
    config.videoScalingQuality = FFF3FPVideoScalingQuality::Balanced;
    config.preferredAdapterIndex = adapterIndex;
    config.outputWindow = window;

    FFF3FPHandle player = nullptr;
    if (FFF3FP_Create(&config, &player) != FFFResult::Success || player == nullptr) {
        error = "create failed";
        DestroyWindow(window);
        return false;
    }
    bool opened = false;
    do {
        if (FFF3FP_SetVideoRenderBackend(player, 1) != FFFResult::Success) {
            error = "D3D12 backend rejected";
            break;
        }
        if (FFF3FP_Open(player, file) != FFFResult::Success ||
            !WaitState(player, FFF3FPState::Ready, 15000)) {
            error = "open failed";
            break;
        }
        opened = true;
        if (FFF3FP_SeekFrame(player, 10) != FFFResult::Success ||
            !WaitFrame(player, 10, 15000)) {
            error = "seek frame 10 failed";
            break;
        }
        FFF3FPRenderTargetInfo target{};
        target.size = sizeof(target);
        target.version = 20;
        if (FFF3FP_GetRenderTargetInfo(player, &target) != FFFResult::Success ||
            target.swapWidth == 0 || target.swapHeight == 0) {
            error = "render target info failed";
            break;
        }
        FFF3FPVideoPixelProbe probe{};
        probe.size = sizeof(probe);
        probe.version = 20;
        // The fixture is SMPTE-style color bars. Sample the flat red bar in the
        // upper-left quadrant instead of the moving pattern near the center:
        // a VP's scaler may filter that pattern differently from the shader
        // path, which would make a single-pixel A/B noisy without indicating a
        // colour-range defect.
        probe.x = target.swapWidth / 10;
        probe.y = target.swapHeight / 5;
        const auto readResult = FFF3FP_ReadVideoPixel(player, &probe);
        if (readResult != FFFResult::Success) {
            error = "pixel read failed (" + std::to_string(static_cast<int>(readResult)) + ")";
            break;
        }
        pixel = {probe.red, probe.green, probe.blue, probe.alpha, true};
        FFF3FP_Close(player);
        FFF3FP_Destroy(player);
        DestroyWindow(window);
        return true;
    } while (false);

    if (opened) FFF3FP_Close(player);
    FFF3FP_Destroy(player);
    DestroyWindow(window);
    return false;
}

bool Diagnostics(FFF3FPHandle player, FFF3FPVideoRenderDiagnostics& diagnostics) {
    diagnostics = {};
    diagnostics.size = sizeof(diagnostics);
    diagnostics.version = 20;
    return FFF3FP_GetVideoRenderDiagnostics(player, &diagnostics) == FFFResult::Success;
}

struct PerfArm {
    const char* name = "";
    bool nativeVp = false;
    bool baselineVp = false;
    bool direct = false;
};

struct PerfResult {
    double seconds = 0;
    std::uint64_t frames = 0;
    std::uint64_t presents = 0;
    double playbackFps = 0;
    double presentFps = 0;
    double gpuDrawMs = 0;
    double presentWaitMs = 0;
    double fenceWaitMs = 0;
    std::uint64_t gpuSamples = 0;
    std::uint64_t nativeDraws = 0;
    std::uint64_t nativeScalePasses = 0;
    double processCpuMs = 0;
    double processCpuPerFrameMs = 0;
    double processCpuPercent = 0;
    double readbackMs = 0;
    std::uint64_t readbackIterations = 0;
    bool readbackOk = false;
    std::string readbackError;
    Pixel pixel;
};

std::uint64_t ProcessCpu100ns() {
    FILETIME creation{};
    FILETIME exit{};
    FILETIME kernel{};
    FILETIME user{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) return 0;
    ULARGE_INTEGER kernelTime{};
    ULARGE_INTEGER userTime{};
    kernelTime.LowPart = kernel.dwLowDateTime;
    kernelTime.HighPart = kernel.dwHighDateTime;
    userTime.LowPart = user.dwLowDateTime;
    userTime.HighPart = user.dwHighDateTime;
    return kernelTime.QuadPart + userTime.QuadPart;
}

bool MeasureReadback(FFF3FPHandle player, PerfResult& result, std::string& error) {
    FFF3FPRenderTargetInfo target{};
    target.size = sizeof(target);
    target.version = 20;
    if (FFF3FP_GetRenderTargetInfo(player, &target) != FFFResult::Success ||
        target.swapWidth == 0 || target.swapHeight == 0) {
        error = "render target info failed";
        return false;
    }
    FFF3FPVideoPixelProbe base{};
    base.size = sizeof(base);
    base.version = 20;
    base.x = target.swapWidth / 2;
    base.y = target.swapHeight / 2;
    auto probe = base;
    if (FFF3FP_ReadVideoPixel(player, &probe) != FFFResult::Success) {
        error = "readback warmup failed";
        return false;
    }
    constexpr int kIterations = 30;
    const auto start = Clock::now();
    int ok = 0;
    for (int i = 0; i < kIterations; ++i) {
        probe = base;
        if (FFF3FP_ReadVideoPixel(player, &probe) == FFFResult::Success) ++ok;
    }
    const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    result.readbackIterations = kIterations;
    result.readbackMs = elapsed * 1000.0 / kIterations;
    result.readbackOk = ok == kIterations;
    if (!result.readbackOk) {
        result.readbackError = "readback succeeded " + std::to_string(ok) + "/" +
            std::to_string(kIterations);
    }
    return true;
}

bool MeasureColorBarPixel(FFF3FPHandle player, PerfResult& result) {
    FFF3FPRenderTargetInfo target{};
    target.size = sizeof(target);
    target.version = 20;
    if (FFF3FP_GetRenderTargetInfo(player, &target) != FFFResult::Success ||
        target.swapWidth == 0 || target.swapHeight == 0) return false;
    FFF3FPVideoPixelProbe probe{};
    probe.size = sizeof(probe);
    probe.version = 20;
    probe.x = target.swapWidth / 10;
    probe.y = target.swapHeight / 5;
    if (FFF3FP_ReadVideoPixel(player, &probe) != FFFResult::Success) return false;
    result.pixel = {probe.red, probe.green, probe.blue, probe.alpha, true};
    wchar_t centerProbe[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_PERF_PROBE_CENTER", centerProbe, 8) > 0 &&
        centerProbe[0] == L'1') {
        auto center = probe;
        center.x = target.swapWidth / 2;
        center.y = target.swapHeight / 2;
        if (FFF3FP_ReadVideoPixel(player, &center) == FFFResult::Success)
            std::fprintf(stderr,
                "[nativevp-perf] probe bar=%.4f/%.4f/%.4f/%.4f center=%.4f/%.4f/%.4f/%.4f\n",
                probe.red, probe.green, probe.blue, probe.alpha,
                center.red, center.green, center.blue, center.alpha);
    }
    wchar_t blueProbe[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_PERF_PROBE_BLUE", blueProbe, 8) > 0 &&
        blueProbe[0] == L'1') {
        auto blue = probe;
        blue.x = target.swapWidth * 9 / 16;
        blue.y = target.swapHeight / 2;
        if (FFF3FP_ReadVideoPixel(player, &blue) == FFFResult::Success)
            std::fprintf(stderr,
                "[nativevp-perf] probe blue=%.4f/%.4f/%.4f/%.4f\n",
                blue.red, blue.green, blue.blue, blue.alpha);
    }
    return true;
}

bool MeasurePlayback(FFF3FPHandle player, const double seconds, PerfResult& result,
    std::string& error) {
    FFF3FPSnapshot first{};
    if (!Snapshot(player, first)) {
        error = "snapshot before playback failed";
        return false;
    }
    FFF3FPVideoRenderDiagnostics diagFirst{};
    if (!Diagnostics(player, diagFirst)) {
        error = "diagnostics before playback failed";
        return false;
    }
    const auto start = Clock::now();
    const auto cpuStart = ProcessCpu100ns();
    auto deadline = start + std::chrono::duration_cast<Clock::duration>(
        std::chrono::duration<double>(seconds));
    while (Clock::now() < deadline) {
        PumpMessages();
        FFF3FPSnapshot current{};
        if (!Snapshot(player, current)) {
            error = "snapshot during playback failed";
            return false;
        }
        if (current.state == FFF3FPState::Failed) {
            error = "playback entered Failed";
            return false;
        }
        if (current.state == FFF3FPState::Ended) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto end = Clock::now();
    const auto cpuEnd = ProcessCpu100ns();
    FFF3FPSnapshot last{};
    FFF3FPVideoRenderDiagnostics diagLast{};
    if (!Snapshot(player, last) || !Diagnostics(player, diagLast)) {
        error = "final snapshot/diagnostics failed";
        return false;
    }
    result.seconds = std::chrono::duration<double>(end - start).count();
    result.frames = last.presentedVideoFrames - first.presentedVideoFrames;
    result.presents = last.swapChainPresents - first.swapChainPresents;
    result.playbackFps = result.seconds > 0 ? result.frames / result.seconds : 0;
    result.presentFps = result.seconds > 0 ? result.presents / result.seconds : 0;
    result.processCpuMs = static_cast<double>(cpuEnd - cpuStart) / 10000.0;
    result.processCpuPerFrameMs = result.frames > 0 ? result.processCpuMs / result.frames : 0;
    result.processCpuPercent = result.seconds > 0
        ? static_cast<double>(cpuEnd - cpuStart) / (result.seconds * 1e7) * 100.0 : 0;
    result.gpuSamples = diagLast.gpuDrawSamples - diagFirst.gpuDrawSamples;
    if (result.gpuSamples > 0) {
        result.gpuDrawMs = static_cast<double>(diagLast.gpuDraw100ns - diagFirst.gpuDraw100ns) /
            10000.0 / static_cast<double>(result.gpuSamples);
    }
    if (result.presents > 0) {
        result.presentWaitMs = static_cast<double>(last.presentWait100ns - first.presentWait100ns) /
            10000.0 / static_cast<double>(result.presents);
        result.fenceWaitMs = static_cast<double>(diagLast.fenceWait100ns - diagFirst.fenceWait100ns) /
            10000.0 / static_cast<double>(result.presents);
    }
    result.nativeDraws = diagLast.nativeVideoDraws - diagFirst.nativeVideoDraws;
    result.nativeScalePasses = diagLast.nativeScalePasses - diagFirst.nativeScalePasses;
    return true;
}

bool RunPerfArm(const char* file, const PerfArm& arm, PerfResult& result, std::string& error) {
    SetEnvironmentVariableW(L"FFF3FP_D3D12_NATIVE_VP", arm.nativeVp ? L"1" : L"0");
    SetEnvironmentVariableW(L"FFF3FP_D3D12_BASELINE_VP", arm.baselineVp ? L"1" : L"0");
    SetEnvironmentVariableW(L"FFF3FP_D3D12_DIRECT_DECODE", arm.direct ? L"1" : L"0");
    // Probe switch: decode directly into a hardware frame, but route the frame
    // through 3FP's copy target before the VP consumes it. This separates
    // "decoder wrote the texture correctly" from "VP can read that texture".
    bool nativeVpDirect = arm.direct;
    wchar_t nativeVpDirectValue[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_PERF_NATIVE_VP_DIRECT", nativeVpDirectValue,
            ARRAYSIZE(nativeVpDirectValue)) > 0) {
        nativeVpDirect = nativeVpDirectValue[0] == L'1';
    }
    SetEnvironmentVariableW(L"FFF3FP_D3D12_NATIVE_VP_DIRECT", nativeVpDirect ? L"1" : L"0");
    bool nativeVpRender = true;
    wchar_t nativeVpRenderValue[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_PERF_NATIVE_VP_RENDER", nativeVpRenderValue,
            ARRAYSIZE(nativeVpRenderValue)) > 0) {
        nativeVpRender = nativeVpRenderValue[0] == L'1';
    }
    SetEnvironmentVariableW(L"FFF3FP_D3D12_NATIVE_VP_RENDER", nativeVpRender ? L"1" : L"0");
    bool nativeVpDirectAll = true;
    wchar_t nativeVpDirectAllValue[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_PERF_NATIVE_VP_DIRECT_ALL", nativeVpDirectAllValue,
            ARRAYSIZE(nativeVpDirectAllValue)) > 0) {
        nativeVpDirectAll = nativeVpDirectAllValue[0] == L'1';
    }
    SetEnvironmentVariableW(L"FFF3FP_D3D12_NATIVE_VP_DIRECT_ALL", nativeVpDirectAll ? L"1" : L"0");
    SetEnvironmentVariableW(L"FFF3FP_D3D12_DECODER_EXCLUSIVE", arm.direct ? L"1" : L"0");
    SetEnvironmentVariableW(L"FFF3FP_D3D12_DECODER_TEXTURE_ARRAY", arm.direct ? L"1" : L"0");
    wchar_t decoderArrayValue[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_PERF_DECODER_ARRAY", decoderArrayValue,
            ARRAYSIZE(decoderArrayValue)) > 0) {
        SetEnvironmentVariableW(L"FFF3FP_D3D12_DECODER_TEXTURE_ARRAY",
            decoderArrayValue[0] == L'1' ? L"1" : L"0");
    }
    SetEnvironmentVariableW(L"FFF3FP_D3D12_HDR_VP", L"0");
    SetEnvironmentVariableW(L"FFF3FP_D3D12_GPU_TIMING", L"1");
    SetEnvironmentVariableW(L"FFF3FP_D3D12_NATIVE_VP_TRACE", L"1");

    const int adapterIndex = PickHardwareAdapter();
    int windowWidth = 1920;
    int windowHeight = 1080;
    wchar_t sizeValue[32]{};
    if (GetEnvironmentVariableW(L"FFF3FP_PERF_WINDOW", sizeValue, ARRAYSIZE(sizeValue)) > 0) {
        int parsedWidth = 0;
        int parsedHeight = 0;
        if (swscanf_s(sizeValue, L"%dx%d", &parsedWidth, &parsedHeight) == 2 &&
            parsedWidth >= 320 && parsedHeight >= 180) {
            windowWidth = parsedWidth;
            windowHeight = parsedHeight;
        }
    }
    HWND window = CreateProbeWindow(windowWidth, windowHeight, [] {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_PERF_CLIENT_SIZE", value, 8);
        return written > 0 && written < 8 && value[0] == L'1';
    }());
    if (adapterIndex < 0 || window == nullptr) {
        error = "no D3D12 adapter/window";
        if (window != nullptr) DestroyWindow(window);
        return false;
    }

    FFF3FPConfiguration config{};
    config.size = sizeof(config);
    config.version = 20;
    config.decodeMode = FFF3FPDecodeMode::Gpu;
    config.colorMode = FFF3FPColorMode::MapToSdr;
    config.sdrPeakNits = 100.0f;
    config.hdrPeakNits = 1000.0f;
    config.sdrPaperWhiteNits = 100.0f;
    config.videoScalingQuality = FFF3FPVideoScalingQuality::Balanced;
    config.preferredAdapterIndex = adapterIndex;
    config.outputWindow = window;

    FFF3FPHandle player = nullptr;
    if (FFF3FP_Create(&config, &player) != FFFResult::Success || player == nullptr) {
        error = "create failed";
        DestroyWindow(window);
        return false;
    }
    bool opened = false;
    bool ok = false;
    do {
        if (FFF3FP_SetVideoRenderBackend(player, 1) != FFFResult::Success) {
            error = "D3D12 backend rejected";
            break;
        }
        if (FFF3FP_Open(player, file) != FFFResult::Success ||
            !WaitState(player, FFF3FPState::Ready, 30000)) {
            error = "open failed";
            break;
        }
        opened = true;
        if (FFF3FP_SeekFrame(player, 10) != FFFResult::Success ||
            !WaitFrame(player, 10, 30000)) {
            error = "seek frame 10 failed";
            break;
        }
        std::string readbackError;
        if (!MeasureColorBarPixel(player, result))
            std::fprintf(stderr, "[nativevp-perf] arm=%s color-bar pixel probe failed\n", arm.name);
        if (!MeasureReadback(player, result, readbackError)) {
            result.readbackOk = false;
            result.readbackError = readbackError;
        }

        FFF3FPSnapshot warmup{};
        if (!Snapshot(player, warmup)) {
            error = "snapshot before play failed";
            break;
        }
        if (FFF3FP_Play(player) != FFFResult::Success) {
            error = "play failed";
            break;
        }
        // Let the decoder, GPU clocks and the presenter reach steady state before
        // sampling. A frame-count warmup is too short on a cold laptop GPU and
        // produced bimodal 4K120 results (65 vs 120 fps) during development.
        const auto warmupDeadline = Clock::now() + std::chrono::seconds(6);
        while (Clock::now() < warmupDeadline) {
            PumpMessages();
            FFF3FPSnapshot current{};
            if (!Snapshot(player, current) || current.state == FFF3FPState::Failed) {
                error = "playback failed during warmup";
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (error.empty()) {
            if (!MeasurePlayback(player, 5.0, result, error)) break;
            ok = true;
        }
    } while (false);

    if (opened) {
        (void)FFF3FP_Pause(player);
        (void)FFF3FP_Close(player);
    }
    FFF3FP_Destroy(player);
    DestroyWindow(window);
    if (!error.empty()) ok = false;
    return ok;
}

void PrintPerfResult(const PerfArm& arm, const PerfResult& result) {
    std::printf("[nativevp-perf] arm=%s nativeVP=%d baselineVP=%d "
        "frames=%llu presents=%llu seconds=%.2f playbackFps=%.2f presentFps=%.2f "
        "gpuDrawMs=%.3f gpuSamples=%llu presentWaitMs=%.3f fenceWaitMs=%.3f "
        "cpuMs=%.1f cpuMsPerFrame=%.3f cpuPct=%.1f "
        "nativeDraws=%llu nativeScalePasses=%llu readbackMs=%.3f readbackIters=%llu "
        "pixel=%.4f/%.4f/%.4f/%.4f\n",
        arm.name, arm.nativeVp ? 1 : 0, arm.baselineVp ? 1 : 0,
        static_cast<unsigned long long>(result.frames),
        static_cast<unsigned long long>(result.presents), result.seconds,
        result.playbackFps, result.presentFps, result.gpuDrawMs,
        static_cast<unsigned long long>(result.gpuSamples), result.presentWaitMs,
        result.fenceWaitMs, result.processCpuMs, result.processCpuPerFrameMs,
        result.processCpuPercent,
        static_cast<unsigned long long>(result.nativeDraws),
        static_cast<unsigned long long>(result.nativeScalePasses), result.readbackMs,
        static_cast<unsigned long long>(result.readbackIterations),
        result.pixel.red, result.pixel.green, result.pixel.blue, result.pixel.alpha);
    if (!result.readbackError.empty())
        std::fprintf(stderr, "[nativevp-perf] arm=%s readback warning: %s\n",
            arm.name, result.readbackError.c_str());
}

int RunPerf(const char* file) {
    const PerfArm arms[] = {
        {"shader", false, false},
        {"native", true, false},
        {"bridge", false, true},
    };
    bool ok = true;
    char armFilter[64]{};
    const bool filtered = GetEnvironmentVariableA("FFF3FP_PERF_ARM", armFilter,
        ARRAYSIZE(armFilter)) > 0;
    if (filtered && std::strcmp(armFilter, "nativeDirectOnly") == 0) {
        // Single-arm mode for the external-texture experiment: no shader arm
        // runs first, so the renderer reads all direct/exclusive switches from
        // the environment before any cached setting is latched.
        PerfResult direct{};
        std::string error;
        if (!RunPerfArm(file, {"nativeDirect", true, false, true}, direct, error)) {
            std::fprintf(stderr, "[nativevp-perf] nativeDirectOnly FAILED: %s\n", error.c_str());
            return 1;
        }
        PrintPerfResult({"nativeDirect", true, false, true}, direct);
        // The fixture's flat upper-left bar is SMPTE red: frame 10 at
        // (swapWidth/10, swapHeight/5) decodes to 245/3/0 in the software path
        // and 80/88/242 in the NV12 readback. The old 1.0000/0.5569/0.0039
        // constant was the VP's own orange output, not a source reference, so
        // it made a correct shader result look like a UV failure.
        const Pixel expected{1.0000f, 0.0000f, 0.0000f, 1.0000f};
        const auto delta = (std::max)({std::abs(expected.red - direct.pixel.red),
            std::abs(expected.green - direct.pixel.green),
            std::abs(expected.blue - direct.pixel.blue),
            std::abs(expected.alpha - direct.pixel.alpha)});
        if (delta > 0.15f) {
            std::fprintf(stderr,
                "[nativevp-perf] nativeDirectOnly FAIL: pixel delta %.4f > 0.15\n", delta);
            return 1;
        }
        std::printf("[nativevp-perf] nativeDirectOnly PASS (pixel delta %.4f)\n", delta);
        return 0;
    }
    if (filtered && std::strcmp(armFilter, "directCopyShader") == 0) {
        // Hardware decode into FFmpeg's own surface, then 3FP's ordinary
        // CopyTextureRegion -> shader path. This is the baseline the external
        // texture zero-copy arm must be compared against; the plain "shader"
        // arm uses software decode and is not a hardware-path baseline.
        SetEnvironmentVariableW(L"FFF3FP_D3D12_DECODER_EXTERNAL_TEXTURE", L"0");
        SetEnvironmentVariableW(L"FFF3FP_PERF_NATIVE_VP_DIRECT", L"0");
        PerfResult shader{};
        std::string error;
        if (!RunPerfArm(file, {"directCopyShader", false, false, true}, shader, error)) {
            std::fprintf(stderr, "[nativevp-perf] directCopyShader FAILED: %s\n", error.c_str());
            return 1;
        }
        PrintPerfResult({"directCopyShader", false, false, true}, shader);
        const Pixel expected{1.0000f, 0.0000f, 0.0000f, 1.0000f};
        const auto delta = (std::max)({std::abs(expected.red - shader.pixel.red),
            std::abs(expected.green - shader.pixel.green),
            std::abs(expected.blue - shader.pixel.blue),
            std::abs(expected.alpha - shader.pixel.alpha)});
        if (delta > 0.15f) {
            std::fprintf(stderr,
                "[nativevp-perf] directCopyShader FAIL: pixel delta %.4f > 0.15\n", delta);
            return 1;
        }
        std::printf("[nativevp-perf] directCopyShader PASS (pixel delta %.4f)\n", delta);
        return 0;
    }
    if (filtered && std::strcmp(armFilter, "externalShader") == 0) {
        // External decoder texture + ordinary shader sampling. This is the
        // control that distinguishes a texture/UV-layout failure from the
        // native VP's direct-input contract failure: the shader must reproduce
        // the source red bar, including its chroma.
        SetEnvironmentVariableW(L"FFF3FP_D3D12_DECODER_EXTERNAL_TEXTURE", L"1");
        SetEnvironmentVariableW(L"FFF3FP_PERF_NATIVE_VP_RENDER", L"0");
        PerfResult shader{};
        std::string error;
        if (!RunPerfArm(file, {"externalShader", false, false, true}, shader, error)) {
            std::fprintf(stderr, "[nativevp-perf] externalShader FAILED: %s\n", error.c_str());
            return 1;
        }
        PrintPerfResult({"externalShader", false, false, true}, shader);
        const Pixel expected{1.0000f, 0.0000f, 0.0000f, 1.0000f};
        const auto delta = (std::max)({std::abs(expected.red - shader.pixel.red),
            std::abs(expected.green - shader.pixel.green),
            std::abs(expected.blue - shader.pixel.blue),
            std::abs(expected.alpha - shader.pixel.alpha)});
        if (delta > 0.15f) {
            std::fprintf(stderr,
                "[nativevp-perf] externalShader FAIL: pixel delta %.4f > 0.15\n", delta);
            return 1;
        }
        std::printf("[nativevp-perf] externalShader PASS (pixel delta %.4f)\n", delta);
        return 0;
    }
    if (filtered && std::strcmp(armFilter, "nativeDirect") == 0) {
        // Direct decoder-surface input is an experimental contract probe. Run
        // the shader arm first as the pixel reference, then compare the VP output.
        PerfResult shader{};
        PerfResult direct{};
        std::string error;
        if (!RunPerfArm(file, {"shader", false, false}, shader, error)) {
            std::fprintf(stderr, "[nativevp-perf] direct reference shader FAILED: %s\n", error.c_str());
            return 1;
        }
        if (!RunPerfArm(file, {"nativeDirect", true, false, true}, direct, error)) {
            std::fprintf(stderr, "[nativevp-perf] nativeDirect FAILED: %s\n", error.c_str());
            return 1;
        }
        PrintPerfResult({"shader", false, false}, shader);
        PrintPerfResult({"nativeDirect", true, false, true}, direct);
        const auto delta = (std::max)({std::abs(shader.pixel.red - direct.pixel.red),
            std::abs(shader.pixel.green - direct.pixel.green),
            std::abs(shader.pixel.blue - direct.pixel.blue),
            std::abs(shader.pixel.alpha - direct.pixel.alpha)});
        if (delta > 0.15f) {
            std::fprintf(stderr,
                "[nativevp-perf] nativeDirect FAIL: pixel delta %.4f > 0.15\n", delta);
            return 1;
        }
        std::printf("[nativevp-perf] nativeDirect PASS (pixel delta %.4f)\n", delta);
        return 0;
    }
    for (const auto& arm : arms) {
        if (filtered && std::strcmp(arm.name, armFilter) != 0) continue;
        PerfResult result{};
        std::string error;
        if (!RunPerfArm(file, arm, result, error)) {
            std::fprintf(stderr, "[nativevp-perf] arm=%s FAILED: %s\n", arm.name, error.c_str());
            ok = false;
            continue;
        }
        PrintPerfResult(arm, result);
    }
    if (!ok) return 1;
    std::printf("[nativevp-perf] PASS\n");
    return 0;
}
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <sdr-2plane.mp4> [--perf]\n", argv[0]);
        return 2;
    }
    if (argc >= 3 && std::strcmp(argv[2], "--perf") == 0) return RunPerf(argv[1]);
    Pixel shader{};
    Pixel native{};
    std::string error;
    if (!RenderOnce(argv[1], false, shader, error)) {
        std::fprintf(stderr, "[nativevp-test] shader arm failed: %s\n", error.c_str());
        return 1;
    }
    if (!RenderOnce(argv[1], true, native, error)) {
        std::fprintf(stderr, "[nativevp-test] native VP arm failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("[nativevp-test] shader=%.4f/%.4f/%.4f/%.4f native=%.4f/%.4f/%.4f/%.4f\n",
        shader.red, shader.green, shader.blue, shader.alpha,
        native.red, native.green, native.blue, native.alpha);
    const auto delta = (std::max)({std::abs(shader.red - native.red),
        std::abs(shader.green - native.green), std::abs(shader.blue - native.blue),
        std::abs(shader.alpha - native.alpha)});
    // The fixed-function VP and the shader path use different chroma
    // upsampling/scaling filters, so a flat bar can legitimately differ by a
    // few percent in a single pixel. 0.15 still rejects black output or a
    // limited/full-range mistake while tolerating that filter difference.
    if (delta > 0.15f) {
        std::fprintf(stderr, "[nativevp-test] FAIL: arm delta %.4f > 0.15\n", delta);
        return 1;
    }
    if (native.red <= 0.0f && native.green <= 0.0f && native.blue <= 0.0f) {
        std::fprintf(stderr, "[nativevp-test] FAIL: native VP produced black\n");
        return 1;
    }
    std::printf("[nativevp-test] PASS (max channel delta %.4f)\n", delta);
    return 0;
}
