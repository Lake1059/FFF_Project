// Public-API GPU regression for CopyFrame: both backends, 8/10/16-bit
// presentation, SDR/HDR sources, domain-2 LUTs, text/bitmap overlays and
// restoration of the presentation contract after repeated SDR screenshots.
#define NOMINMAX
#include "3FP/Api/FFF.Player.Api.h"
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

void Pump() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
}

bool Snapshot(FFF3FPHandle player, FFF3FPSnapshot& snapshot) {
    snapshot = {};
    snapshot.size = sizeof(snapshot);
    snapshot.version = FFF3FP_SNAPSHOT_VERSION;
    return FFF3FP_GetSnapshot(player, &snapshot) == FFFResult::Success;
}

bool Wait(FFF3FPHandle player, const bool frame) {
    const auto deadline = Clock::now() + std::chrono::seconds(20);
    while (Clock::now() < deadline) {
        Pump();
        FFF3FPSnapshot snapshot{};
        if (!Snapshot(player, snapshot) || snapshot.state == FFF3FPState::Failed) return false;
        if (frame ? snapshot.frameIndex == 1 && snapshot.presentedVideoFrames > 0
                  : snapshot.state == FFF3FPState::Ready) return true;
    }
    return false;
}

bool InstallDomain2(FFF3FPHandle player) {
    auto payload = std::make_unique<FFF3FPColorTransformPayload>();
    payload->size = sizeof(*payload);
    payload->version = 2;
    payload->lutDomain = 2;
    payload->lutResolution = kColorTransformLutResolution;
    for (std::size_t i = 0; i < std::size(payload->curveLut); i += 3) {
        payload->curveLut[i] = 0.25f;
        payload->curveLut[i + 1] = 0.5f;
        payload->curveLut[i + 2] = 0.75f;
    }
    FFF3FPDynamicMetadataPacket packet{};
    packet.size = sizeof(packet);
    packet.version = 1;
    packet.kind = static_cast<unsigned>(FFF3FPDynamicMetadataKind::ExternalColorTransform);
    packet.kindVersion = 2;
    packet.payloadSize = sizeof(*payload);
    packet.payload = payload.get();
    return FFF3FP_SetDynamicMetadata(player, &packet, 1) == FFFResult::Success;
}

bool InstallOverlay(FFF3FPHandle player) {
    const std::uint32_t bitmap[4] = {0xFF606060, 0xFF606060, 0xFF606060, 0xFF606060};
    FFF3FPTimedTextCommand commands[2]{};
    for (auto& command : commands) {
        command.size = sizeof(command);
        command.version = 20;
    }
    commands[0].type = FFF3FPTimedTextCommandType::Bitmap;
    commands[0].x = 4; commands[0].y = 4;
    commands[0].width = 16; commands[0].height = 16;
    commands[0].bitmapBgra = bitmap;
    commands[0].bitmapWidth = commands[0].bitmapHeight = 2;
    commands[0].bitmapStride = 8;
    commands[0].bitmapBytes = sizeof(bitmap);
    commands[1].type = FFF3FPTimedTextCommandType::Text;
    commands[1].x = 24; commands[1].y = 4;
    commands[1].width = 100; commands[1].height = 24;
    commands[1].fontSize = 18;
    commands[1].foregroundArgb = 0xFF808080;
    commands[1].textUtf8 = "SDR";
    commands[1].fontFamilyUtf8 = "Arial";
    FFF3FPTimedTextLayer layer{};
    layer.size = sizeof(layer);
    layer.version = 20;
    layer.targetFrameRate = 60;
    layer.canvasWidth = 160; layer.canvasHeight = 90;
    layer.commandCount = 2;
    layer.sequence = 1;
    layer.commands = commands;
    return FFF3FP_SetTimedTextLayer(player, &layer) == FFFResult::Success;
}

struct Arm {
    const char* label;
    const char* file;
    bool hdr;
    bool scRgb;
    unsigned bits;
    bool domain2 = false;
    bool overlay = false;
};

bool Run(const unsigned backend, const Arm& arm, std::vector<std::uint8_t>& image) {
    RECT rect{0, 0, 160, 90};
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
    HWND window = CreateWindowExW(0, L"ScreenshotReadbackTests", L"Screenshot readback tests",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE, 30, 30, rect.right - rect.left,
        rect.bottom - rect.top, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return false;
    FFF3FPConfiguration config{};
    config.size = sizeof(config);
    config.version = FFF3FP_GetApiVersion();
    config.decodeMode = FFF3FPDecodeMode::Cpu;
    config.colorMode = arm.hdr ? FFF3FPColorMode::MapToHdr : FFF3FPColorMode::MapToSdr;
    config.sdrPeakNits = 203;
    config.hdrPeakNits = 1000;
    config.sdrPaperWhiteNits = 203;
    config.sdrScRgbMode = arm.scRgb ? 1 : 0;
    // Exercise the actual FP16 render path even on an SDR-only test monitor.
    // The output bit-depth assertion below prevents fallback from passing.
    config.forceHdrOutput = arm.scRgb ? 1 : 0;
    config.preferredAdapterIndex = -1;
    config.outputWindow = window;
    config.videoScalingQuality = FFF3FPVideoScalingQuality::Balanced;
    FFF3FPHandle player = nullptr;
    bool ok = false;
    const char* stage = "create";
    do {
        if (FFF3FP_Create(&config, &player) != FFFResult::Success || !player) break;
        stage = "backend/open";
        if (FFF3FP_SetVideoRenderBackend(player, backend) != FFFResult::Success ||
            FFF3FP_Open(player, arm.file) != FFFResult::Success || !Wait(player, false)) break;
        stage = "metadata/overlay";
        if (arm.domain2 && !InstallDomain2(player)) break;
        if (arm.overlay && !InstallOverlay(player)) break;
        stage = "seek";
        if (FFF3FP_SeekFrame(player, 1) != FFFResult::Success || !Wait(player, true)) break;
        FFF3FPSnapshot before{};
        if (!Snapshot(player, before)) break;
        std::printf("backend=%u arm=%s outputBits=%u expected=%u hdrSource=%u\n",
            backend, arm.label, before.videoOutputBitDepth, arm.bits, before.isHdrSource);
        stage = "output-bits";
        if (before.videoOutputBitDepth != arm.bits) break;
        FFF3FPVideoPixelProbe probe{};
        probe.size = sizeof(probe); probe.version = 20;
        probe.x = 80; probe.y = 45;
        stage = "presentation-before";
        if (FFF3FP_ReadVideoPixel(player, &probe) != FFFResult::Success) break;
        for (const auto layout : {FFF3FPCopyFrameLayout::Source, FFF3FPCopyFrameLayout::Window}) {
            std::uint32_t width = 0, height = 0;
            stage = "size-query";
            if (FFF3FP_CopyFrame(player, nullptr, 0, &width, &height, layout,
                    FFF3FPCopyFrameFormat::Bgra8) != FFFResult::BufferTooSmall ||
                width != 160 || height != 90) goto done;
            const auto count = width * height * 4;
            std::vector<std::uint8_t> buffer(count + 16, 0xA5);
            stage = "short-buffer";
            if (FFF3FP_CopyFrame(player, buffer.data(), count - 1, &width, &height,
                    layout, FFF3FPCopyFrameFormat::Bgra8) != FFFResult::BufferTooSmall ||
                !std::all_of(buffer.begin(), buffer.end(), [](auto v) { return v == 0xA5; })) goto done;
            for (int iteration = 0; iteration < 3; ++iteration) {
                stage = "copy-bgra8";
                if (FFF3FP_CopyFrame(player, buffer.data(), count, &width, &height,
                        layout, FFF3FPCopyFrameFormat::Bgra8) != FFFResult::Success ||
                    !std::all_of(buffer.begin() + count, buffer.end(), [](auto v) { return v == 0xA5; })) goto done;
                std::uint32_t bitDepth = 0;
                if (FFF3FP_GetLastCopyFrameBitDepth(player, &bitDepth) != FFFResult::Success || bitDepth != 8) goto done;
            }
            const auto center = (height / 2 * width + width / 2) * 4;
            std::printf("  layout=%u bgra=%u/%u/%u/%u\n", static_cast<unsigned>(layout),
                buffer[center], buffer[center + 1], buffer[center + 2], buffer[center + 3]);
            stage = "valid-color";
            if (buffer[center + 2] < 30 || buffer[center + 2] > 250 || buffer[center + 3] != 255) goto done;
            if (arm.domain2 && (std::abs(int(buffer[center]) - 191) > 1 ||
                std::abs(int(buffer[center + 1]) - 128) > 1 || std::abs(int(buffer[center + 2]) - 64) > 1)) goto done;
            if (arm.overlay) {
                const auto bitmap = (8 * width + 8) * 4;
                stage = "bitmap-overlay";
                for (unsigned c = 0; c < 3; ++c) if (std::abs(int(buffer[bitmap + c]) - 96) > 1) goto done;
            }
            if (layout == FFF3FPCopyFrameLayout::Source) image.assign(buffer.begin(), buffer.begin() + count);
            std::vector<std::uint16_t> half(width * height * 4);
            stage = "copy-fp16";
            if (FFF3FP_CopyFrame(player, half.data(), static_cast<unsigned>(half.size() * 2),
                    &width, &height, layout, FFF3FPCopyFrameFormat::Rgba16Float) != FFFResult::Success) goto done;
            std::uint32_t bitDepth = 0;
            if (FFF3FP_GetLastCopyFrameBitDepth(player, &bitDepth) != FFFResult::Success || bitDepth != 16) goto done;
        }
        {
            auto afterProbe = probe;
            FFF3FPSnapshot after{};
            stage = "presentation-restored";
            if (!Snapshot(player, after) || after.actualColorMode != before.actualColorMode ||
                after.videoOutputBitDepth != before.videoOutputBitDepth ||
                FFF3FP_ReadVideoPixel(player, &afterProbe) != FFFResult::Success ||
                afterProbe.colorMode != probe.colorMode || afterProbe.outputBitDepth != probe.outputBitDepth ||
                std::abs(afterProbe.red - probe.red) > 0.001f ||
                std::abs(afterProbe.green - probe.green) > 0.001f ||
                std::abs(afterProbe.blue - probe.blue) > 0.001f) break;
            if (arm.overlay) {
                std::uint32_t width = 0, height = 0;
                if (FFF3FP_CopyFrame(player, nullptr, 0, &width, &height,
                        FFF3FPCopyFrameLayout::Source, FFF3FPCopyFrameFormat::Bgra8) !=
                        FFFResult::BufferTooSmall) break;
                std::vector<std::uint8_t> restored(static_cast<std::size_t>(width) * height * 4);
                if (FFF3FP_CopyFrame(player, restored.data(), static_cast<unsigned>(restored.size()),
                        &width, &height, FFF3FPCopyFrameLayout::Source,
                        FFF3FPCopyFrameFormat::Bgra8) != FFFResult::Success) break;
                const auto bitmap = (8 * width + 8) * 4;
                for (unsigned c = 0; c < 3; ++c)
                    if (std::abs(int(restored[bitmap + c]) - 96) > 1) goto done;
            }
        }
        ok = true;
    } while (false);
done:
    if (player) { FFF3FP_Close(player); FFF3FP_Destroy(player); }
    DestroyWindow(window);
    std::printf("%s backend=%u arm=%s%s%s\n", ok ? "PASS" : "FAIL", backend, arm.label,
        ok ? "" : " stage=", ok ? "" : stage);
    return ok;
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 4) return 2;
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"ScreenshotReadbackTests";
    if (!RegisterClassW(&wc)) return 1;
    SetEnvironmentVariableW(L"FFF3FP_D3D12_HDR_VP", L"0");
    SetEnvironmentVariableW(L"FFF3FP_SDR_SCRGB", nullptr);
    const Arm arms[] = {{"sdr8", argv[1], false, false, 8},
        {"sdr10", argv[2], false, false, 10}, {"scrgb-sdr16", argv[2], false, true, 16},
        {"hdr-sdr10", argv[3], false, false, 10}, {"scrgb-hdr16", argv[3], true, true, 16},
        {"domain2-sdr10", argv[3], false, false, 10, true},
        {"domain2-scrgb16", argv[3], true, true, 16, true},
        {"overlay-sdr10", argv[2], false, false, 10, false, true},
        {"overlay-scrgb16", argv[2], false, true, 16, false, true}};
    int failures = 0;
    for (unsigned backend : {0u, 1u}) {
        std::vector<std::vector<std::uint8_t>> images(std::size(arms));
        for (unsigned i = 0; i < std::size(arms); ++i) if (!Run(backend, arms[i], images[i])) ++failures;
        for (const auto pair : {std::pair{1u, 2u}, std::pair{3u, 4u}, std::pair{5u, 6u}, std::pair{7u, 8u}}) {
            if (images[pair.first].empty() || images[pair.first].size() != images[pair.second].size()) { ++failures; continue; }
            int delta = 0;
            for (std::size_t i = 0; i < images[pair.first].size(); ++i)
                delta = std::max(delta, std::abs(int(images[pair.first][i]) - int(images[pair.second][i])));
            std::printf("%s backend=%u parity=%s/%s maxDelta=%d\n", delta <= 2 ? "PASS" : "FAIL",
                backend, arms[pair.first].label, arms[pair.second].label, delta);
            if (delta > 2) ++failures;
        }
    }
    std::printf("SUMMARY failures=%d\n", failures);
    return failures ? 1 : 0;
}
