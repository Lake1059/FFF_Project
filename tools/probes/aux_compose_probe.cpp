// EL 合成专用探针（2026-11-29）。
//
// 为什么需要：零拷贝 EL 链路（解码面直接导入 → P010 平面视图 → 打包着色器合成）
// 的验证此前一直借 ct_inject_pixel_probe，而那条路要先让外部模块读 RPU、烘表、投
// 表、再 PostComposition。实测同一份 P7 素材、同一份内核，模块是否真的驱动 EL 合成
// 是**逐次运行**不同的（injected=0/1/2 都出现过，nativeDraws 从 37 到 114 波动），
// 于是"EL 面到底有没有被导入"这件事取决于模块的时序，而不是内核的行为。
//
// 本探针把内核那条缝直接打通：不加载模块，直接投中性的 FFF3FP_SetAuxiliaryComposition
// （enabled=1 / center=512 / shift=2 / max=1023，与真实模块 analyzeEl 的 P7 取值一致）。
// 观察量：
//   1. 内核 diag applied / refused —— 合成是否真的走通；
//   2. 画面横带（合成开/关）—— 合成是否改变了像素；
//   3. 配合 FFF3FP_EL_VERIFY=1，渲染器会把导入面读回与 av_hwframe_transfer_data
//      逐字节比对 —— 导入是否等于软件路径会看到的那份样本。
//
// usage: aux_compose_probe <media> [d3d11|d3d12] [cpu|gpu] [steps=14] [compose=1] [dumpdir]

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <thread>
#include <vector>

#include "3FP/Api/FFF.Player.Api.h"

namespace {

bool g_open = false;
void __cdecl OnEvent(void*, const FFF3FPEvent type, const char*) {
    if (type == FFF3FPEvent::OpenCompleted) g_open = true;
}

void Pump(const int milliseconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    MSG message;
    while (std::chrono::steady_clock::now() < deadline) {
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }
}

struct Band {
    std::vector<float> raw;
    std::uint32_t width = 0, height = 0;
    bool ok = false;
};

Band ReadBand(FFF3FPHandle player, const std::uint32_t y, const std::uint32_t height,
    const std::uint32_t width) {
    Band band;
    band.width = width;
    band.height = height;
    band.raw.assign(static_cast<std::size_t>(width) * height * 4u, 0.0f);
    std::uint32_t bits = 0;
    if (FFF3FP_ReadVideoPixelRegion(player, 0, y, width, height, band.raw.data(),
            static_cast<std::uint32_t>(band.raw.size()), &bits) != FFFResult::Success)
        return band;
    band.ok = true;
    return band;
}

std::uint32_t ResolveBandWidth(FFF3FPHandle player) {
    for (const std::uint32_t candidate : {1600u, 1280u, 1024u})
        if (ReadBand(player, 8u, 8u, candidate).ok) return candidate;
    return 0;
}

bool Identical(const Band& a, const Band& b) {
    return a.ok && b.ok && a.raw.size() == b.raw.size() &&
        std::memcmp(a.raw.data(), b.raw.data(), a.raw.size() * sizeof(float)) == 0;
}

struct Diag {
    std::uint64_t applied = 0, refused = 0;
    std::uint32_t swapHdr = 0;
};

// 横带指纹：同一帧、同一内容的两次采样必须给出同一个值，跨进程比较也靠它。
std::uint32_t Fingerprint(const Band& band) {
    if (!band.ok) return 0;
    std::uint32_t hash = 2166136261u;
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(band.raw.data());
    for (std::size_t i = 0; i < band.raw.size() * sizeof(float); ++i)
        hash = (hash ^ bytes[i]) * 16777619u;
    return hash;
}

Diag ReadDiag(FFF3FPHandle player) {
    FFF3FPHdrSignalDiagnostics diagnostics{};
    diagnostics.size = sizeof(diagnostics);
    diagnostics.version = 20;
    Diag out{};
    if (FFF3FP_GetHdrSignalDiagnostics(player, &diagnostics) != FFFResult::Success) return out;
    out.applied = diagnostics.dynamicCurveFramesApplied;
    out.refused = diagnostics.dynamicCurveFramesRefused;
    out.swapHdr = diagnostics.swapChainHdrEnabled;
    return out;
}

bool PostComposition(FFF3FPHandle player, const std::uint32_t enabled, const std::int64_t frameIndex) {
    FFF3FPAuxiliaryComposition request{};
    request.size = sizeof(request);
    request.version = FFF3FP_AUXILIARY_COMPOSITION_VERSION;
    // 环里"取索引不晚于当前帧的最后一条；索引早于全部条目时取第一条"，
    // 所以一条 frameIndex=0 的请求就覆盖后续所有帧，不需要每帧重投。
    request.frameIndex = frameIndex;
    request.enabled = enabled;
    request.residualCenter = 512;
    request.residualShift = 2;
    request.maxValue = 1023;
    return FFF3FP_SetAuxiliaryComposition(player, &request) == FFFResult::Success;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        std::printf("usage: aux_compose_probe <media> [d3d11|d3d12] [cpu|gpu] [steps=14] [compose=1] [dumpdir]\n");
        return 2;
    }
    const wchar_t* media = argv[1];
    const std::uint32_t backend = argc > 2 && std::wcscmp(argv[2], L"d3d12") == 0 ? 1u : 0u;
    const bool hardware = argc > 3 && std::wcscmp(argv[3], L"gpu") == 0;

    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"AuxComposeProbeWnd";
    RegisterClassW(&wc);
    const HWND window = CreateWindowExW(0, L"AuxComposeProbeWnd", L"aux-compose",
        WS_OVERLAPPEDWINDOW, 20, 20, 1616, 900, nullptr, nullptr, wc.hInstance, nullptr);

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
        return 3;
    }
    FFF3FP_SetVideoRenderBackend(player, backend);
    const auto mediaUtf8 = std::filesystem::path(media).string();
    if (FFF3FP_Open(player, mediaUtf8.c_str()) != FFFResult::Success) {
        std::printf("Open failed\n");
        return 4;
    }
    for (int i = 0; i < 300 && !g_open; ++i) Pump(50);
    // 关键时序：合成请求必须在第一次 Play 之前投。辅层解码器由第一条 enabled!=0 的
    // 请求打开，晚于播放起点时 EL 包已经过去，配对永远凑不齐（模块路径之所以能跑通，
    // 正是因为它按真实宿主时序在 Open 之后立刻 start）。
    const auto composeFirst = argc > 5 ? std::wcstol(argv[5], nullptr, 10) != 0 : true;
    std::printf("setAuxiliaryComposition(%d) = %d (Open 后立即投)\n", composeFirst ? 1 : 0,
        PostComposition(player, composeFirst ? 1u : 0u, 0) ? 1 : 0);
    // 预热：等交换链与辅层解码器起来，再定回读宽度。
    FFF3FP_Play(player);
    Pump(700);
    const auto bandWidth = ResolveBandWidth(player);
    if (bandWidth == 0) { std::printf("像素回读完全失败 —— 不判\n"); return 6; }
    FFF3FP_Pause(player);
    Pump(300);

    const auto targetY = 300u, stripHeight = 48u;
    const std::filesystem::path dumpDir = argc > 6 ? std::filesystem::path(argv[6]) : std::filesystem::path();
    if (!dumpDir.empty()) std::filesystem::create_directories(dumpDir);

    // 采样时序是这份探针最容易出错、也最容易骗人的地方，结论写死在这里：
    //   1. **播放中读交换链不安全。** 边播边采（Pump(250) 后立刻 ReadVideoPixelRegion）会
    //      在部分帧读到正在写或刚被换出的缓冲，表现为 max=1.0、约 2/3 样本不同的
    //      "伪非确定性"——看起来像后端 bug，实际是读到了撕裂/半成品画面。
    //   2. **暂停态也要读两遍。** 暂停后的第一读可能落在最后一帧尚未提交完成时，所以每次
    //      采样读两遍、间隔 300 ms，两遍逐字节相同才落盘（`stable=1`）。
    //   3. **一条进程只跑一臂，且全程不 seek。** seek 会让辅层批解几百帧、队列卡满、
    //      配对从此永久 miss（实测 FFF3FP_AUX_TRACE：decoded=580 queue=8 hits=9
    //      pair=miss），等于把合成关掉。所以 ON/OFF 与曲面/往返的对照都靠多次进程运行，
    //      按停下来的 frameIndex 精确配对 —— 停帧轮询 4 ms，落点与目标帧号完全一致。
    const auto sampleStable = [&](Band& band) {
        Band first = ReadBand(player, targetY, stripHeight, bandWidth);
        Pump(300);
        Band second = ReadBand(player, targetY, stripHeight, bandWidth);
        if (!Identical(first, second)) return false;
        band = first;
        return band.ok;
    };

    const int steps = argc > 4 ? std::wcstol(argv[4], nullptr, 10) : 12;
    // 负数 = 纯播放模式：连续播 |steps| 秒、完全不停帧、不回读。停帧采样本身要两次
    // 全帧重绘 + 两次回读，几十毫秒量级，和"EL 少搬一次"同一数量级，会把负载对照
    // 淹掉。所以负载只在这个模式下测，像素只在上面那个模式下比。
    if (steps < 0) {
        FFF3FP_Play(player);
        Pump(-steps * 1000);
        FFF3FP_Pause(player);
        std::uint32_t actual = 99u;
        FFF3FP_GetVideoRenderBackend(player, &actual);
        std::printf("纯播放 %d s：requested=%u actual=%u decode=%s\n", -steps, backend, actual,
            hardware ? "gpu" : "cpu");
        FFF3FP_Close(player);
        FFF3FP_Destroy(player);
        return 0;
    }
    const auto enabled = composeFirst ? 1u : 0u;
    std::printf("== 单臂 compose=%u（不 seek，从头播）\n", enabled);
    PostComposition(player, enabled, 0);

    // 停帧：播到 frameIndex >= target 立即暂停（4 ms 轮询），记下真正落到的帧号。
    // 目标严格递增 —— 这就是不能 seek 的另一个原因：回退只能靠 seek。
    const auto playUntil = [&](const std::int64_t target, const int budgetMs) {
        FFF3FP_Play(player);
        FFF3FPSnapshot snapshot{};
        snapshot.size = sizeof(snapshot);
        snapshot.version = 21;
        for (int waited = 0; waited < budgetMs; waited += 4) {
            Pump(4);
            (void)FFF3FP_GetSnapshot(player, &snapshot);
            if (snapshot.frameIndex >= target) break;
        }
        FFF3FP_Pause(player);
        Pump(450);
        (void)FFF3FP_GetSnapshot(player, &snapshot);
        return snapshot;
    };

    int written = 0;
    // 每个停点连采两帧（target 与 target+1）。原因：不同运行的"第 24 帧"可能相差一帧
    // 源帧（frameIndex 是本会话的呈现计数，起始偏移会让它整体错位），而源帧身份只能靠
    // framePts。连采两帧后，两个运行各自覆盖 {P, P+1} 与 {P+1, P+2}，必有交集。
    for (std::int64_t base = 24; base <= 24 * steps; base += 24)
    for (std::int64_t target = base; target <= base + 1; ++target) {
        const auto snapshot = playUntil(target, 5000);
        Band band;
        const bool stable = sampleStable(band);
        // framePts 才是源帧身份：frameIndex 只是"本会话已呈现第几帧"，丢帧或起始偏移
        // 都会让它错位（实测同一 frameIndex 在不同运行里对应不同画面）。跨进程比较必须
        // 按 framePts 配对。
        std::printf("   target=%lld frame=%lld pts=%lld pos=%lld drop=%llu crc=%08X stable=%d\n",
            static_cast<long long>(target), static_cast<long long>(snapshot.frameIndex),
            static_cast<long long>(snapshot.framePts),
            static_cast<long long>(snapshot.position100ns),
            static_cast<unsigned long long>(snapshot.droppedVideoFrames),
            Fingerprint(band), stable ? 1 : 0);
        if (stable && band.ok && !dumpDir.empty()) {
            std::ofstream out(dumpDir / ("band_p" + std::to_string(snapshot.framePts) + ".f32"),
                std::ios::binary);
            out.write(reinterpret_cast<const char*>(band.raw.data()),
                static_cast<std::streamsize>(band.raw.size() * sizeof(float)));
            ++written;
        }
        std::fflush(stdout);
        if (snapshot.frameIndex < target - 2) { std::printf("   播不动了，停\n"); break; }
    }
    FFF3FP_Pause(player);
    const auto diag = ReadDiag(player);
    std::uint32_t actualBackend = 99u;
    FFF3FP_GetVideoRenderBackend(player, &actualBackend);
    std::printf("backend: requested=%u actual=%u decode=%s applied=%llu samples=%d\n",
        backend, actualBackend, hardware ? "gpu" : "cpu",
        (unsigned long long)diag.applied, written);

    FFF3FP_Close(player);
    FFF3FP_Destroy(player);
    return 0;
}
