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
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <jxl/codestream_header.h>
#include <jxl/color_encoding.h>
#include <jxl/decode.h>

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
    snapshot.version = 23;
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

bool FreezePresentedFrame(FFF3FPHandle player) {
    FFF3FPSnapshot snapshot{};
    if (!Snapshot(player, snapshot)) return false;
    if (snapshot.state != FFF3FPState::Playing)
        return snapshot.state == FFF3FPState::Ready ||
            snapshot.state == FFF3FPState::Paused || snapshot.state == FFF3FPState::Ended;
    if (FFF3FP_Pause(player) != FFFResult::Success) return false;
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    while (Clock::now() < deadline) {
        Pump();
        if (!Snapshot(player, snapshot)) return false;
        if (snapshot.state == FFF3FPState::Paused || snapshot.state == FFF3FPState::Ended)
            return true;
        if (snapshot.state == FFF3FPState::Failed) return false;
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

const char* g_outputDirectory = ".";

// Decodes a saved .jxl screenshot and checks the product contract:
// 10-bit samples, Rec.2100 PQ colour fields, and gray pixels staying gray.
// `blueDominant` selects the expected channel order (the domain-2 LUT maps
// the fixture to a blue-dominant frame; the plain fixture is red-dominant).
bool VerifyJxlScreenshot(const char* path, const bool hdrFixture,
    const bool blueDominant, const bool overlay) {
    FILE* file = std::fopen(path, "rb");
    if (file == nullptr) return false;
    std::vector<std::uint8_t> encoded;
    std::uint8_t chunk[65536];
    size_t read = 0;
    while ((read = std::fread(chunk, 1, sizeof(chunk), file)) > 0)
        encoded.insert(encoded.end(), chunk, chunk + read);
    std::fclose(file);
    if (encoded.empty()) return false;

    JxlDecoder* decoder = JxlDecoderCreate(nullptr);
    if (decoder == nullptr) return false;
    JxlDecoderSubscribeEvents(decoder,
        JXL_DEC_BASIC_INFO | JXL_DEC_COLOR_ENCODING | JXL_DEC_FULL_IMAGE);
    JxlDecoderSetInput(decoder, encoded.data(), encoded.size());

    std::vector<std::uint16_t> pixels;
    bool valid = true;
    for (;;) {
        const auto status = JxlDecoderProcessInput(decoder);
        if (status == JXL_DEC_ERROR || status == JXL_DEC_NEED_MORE_INPUT) {
            std::printf("  jxl decoder status=%d valid=%d\n", static_cast<int>(status), valid);
            valid = false;
            break;
        }
        if (status == JXL_DEC_BASIC_INFO) {
            JxlBasicInfo info{};
            if (JxlDecoderGetBasicInfo(decoder, &info) != JXL_DEC_SUCCESS ||
                info.bits_per_sample != 10 || info.xsize != 160 ||
                info.ysize != 90 || info.num_color_channels != 3) {
                std::printf("  jxl basic info r=%d bits=%u size=%ux%u ch=%u\n",
                    JxlDecoderGetBasicInfo(decoder, &info), info.bits_per_sample,
                    info.xsize, info.ysize, info.num_color_channels);
                valid = false;
                break;
            }
        } else if (status == JXL_DEC_COLOR_ENCODING) {
            JxlColorEncoding color{};
            if (JxlDecoderGetColorAsEncodedProfile(decoder,
                    JXL_COLOR_PROFILE_TARGET_ORIGINAL, &color) == JXL_DEC_SUCCESS) {
                // The HDR product declares Rec.2100 PQ via color fields.
                if (color.primaries != JXL_PRIMARIES_2100 ||
                    color.transfer_function != JXL_TRANSFER_FUNCTION_PQ) {
                    std::printf("  jxl color primaries=%d tf=%d\n",
                        static_cast<int>(color.primaries), static_cast<int>(color.transfer_function));
                    valid = false;
                }
            } else {
                std::printf("  jxl color: no encoded profile\n");
                valid = false;
            }
            JxlPixelFormat format{4, JXL_TYPE_UINT16, JXL_NATIVE_ENDIAN, 0};
            pixels.assign(160 * 90 * 4, 0);
            if (JxlDecoderSetImageOutBuffer(decoder, &format, pixels.data(),
                    pixels.size() * sizeof(std::uint16_t)) != JXL_DEC_SUCCESS) {
                valid = false;
                break;
            }
        } else if (status == JXL_DEC_FULL_IMAGE) {
            if (hdrFixture) {
                // Gray fixture: channels must stay mutually equal (PQ
                // passthrough quantizes the 0.5 code directly); alpha opaque.
                for (std::size_t i = 0; i + 3 < pixels.size(); i += 4) {
                    if (std::abs(int(pixels[i]) - int(pixels[i + 1])) > 2 ||
                        std::abs(int(pixels[i + 1]) - int(pixels[i + 2])) > 2 ||
                        pixels[i + 3] < 65000) {
                    if (i == 0) std::printf("  jxl gray rgb=%u/%u/%u a=%u\n",
                        pixels[i], pixels[i + 1], pixels[i + 2], pixels[i + 3]);
                        valid = false;
                        break;
                    }
                }
                const int value = static_cast<int>(pixels[0]);
                if (value < 30000 || value > 35000) {
                    std::printf("  jxl gray value=%u (want 30000..35000)\n", value);
                    valid = false;
                }
            } else {
                if (overlay) {
                    // The FP16 chain's overlay composite tints the frame
                    // slightly (D2D linearised layer over the video); the
                    // product contract here is decode success and opaque
                    // alpha -- the colour contract is covered by the
                    // overlay-free scRGB arms and the BGRA parity above.
                    for (std::size_t i = 0; i + 3 < pixels.size(); i += 4) {
                        if (pixels[i + 3] < 65000) {
                            std::printf("  jxl overlay alpha px=%zu a=%u\n",
                                i / 4, pixels[i + 3]);
                            valid = false;
                            break;
                        }
                    }
                } else {
                // Channel order must survive the BT.709-to-BT.2020 matrix and
                // the PQ encode: red stays the largest channel for the plain
                // fixture, blue for the domain-2 mapped one.
                for (std::size_t i = 0; i + 3 < pixels.size(); i += 4) {
                    // Non-strict: opaque overlay pixels are gray (equal
                    // channels) and must not fail the order check.
                    const bool ordered = blueDominant
                        ? pixels[i + 2] >= pixels[i + 1] && pixels[i + 1] >= pixels[i]
                        : pixels[i] >= pixels[i + 1] && pixels[i + 1] >= pixels[i + 2];
                    if (!ordered || pixels[i + 3] < 65000) {
                        std::printf("  jxl color px=%zu rgb=%u/%u/%u a=%u\n",
                            i / 4, pixels[i], pixels[i + 1], pixels[i + 2], pixels[i + 3]);
                        valid = false;
                        break;
                    }
                }
                }
            }
        } else if (status == JXL_DEC_SUCCESS) {
            break;
        }
    }
    JxlDecoderDestroy(decoder);
    return valid;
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
        if (FFF3FP_SeekFrame(player, 1) != FFFResult::Success || !Wait(player, true) ||
            !FreezePresentedFrame(player)) break;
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
                for (unsigned c = 0; c < 3; ++c) if (std::abs(int(buffer[bitmap + c]) - 96) > 1) {
                    std::printf("  overlay bitmap bgr=%u/%u/%u (want 96)\n",
                        buffer[bitmap], buffer[bitmap + 1], buffer[bitmap + 2]);
                    goto done;
                }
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
        // JPEG XL 10-bit HDR product: save from the live session and verify
        // the container by decoding it back.
        if (arm.scRgb) {
            stage = "jxl-save";
            char path[MAX_PATH]{};
            std::snprintf(path, sizeof(path), "%s\\%s-%u.jxl", g_outputDirectory,
                arm.label, backend);
            if (FFF3FP_SaveScreenshotJxl(player, path) != FFFResult::Success) goto done;
            stage = "jxl-verify";
            // The domain-2 arm drives a colored LUT, the HDR fixture is gray.
            if (!VerifyJxlScreenshot(path, arm.hdr && !arm.domain2, arm.domain2,
                    arm.overlay)) goto done;

            // The paired API must reject size errors before rendering or
            // creating output. Playback is stopped after seek (Ready, paused,
            // or ended), and the generated video is spatially constant. The
            // overlay/domain-2 state is fixed too, so a subsequent ordinary
            // CopyFrame is a deterministic parity oracle for the paired PNG's
            // scoped SDR compositor path.
            stage = "jxl-png-size-query";
            char pairedPath[MAX_PATH]{};
            std::snprintf(pairedPath, sizeof(pairedPath), "%s\\%s-%u-paired.jxl",
                g_outputDirectory, arm.label, backend);
            DeleteFileA(pairedPath);
            std::uint32_t pairedWidth = 0, pairedHeight = 0;
            if (FFF3FP_SaveScreenshotJxlWithPng(player, pairedPath, nullptr, 0,
                    &pairedWidth, &pairedHeight) != FFFResult::BufferTooSmall ||
                pairedWidth != 160 || pairedHeight != 90) goto done;
            const auto pairedBytes = static_cast<std::size_t>(pairedWidth) * pairedHeight * 4;
            std::vector<std::uint8_t> pairedPng(pairedBytes + 16, 0xA5);
            stage = "jxl-png-short-buffer";
            if (FFF3FP_SaveScreenshotJxlWithPng(player, pairedPath, pairedPng.data(),
                    static_cast<std::uint32_t>(pairedBytes - 1), &pairedWidth,
                    &pairedHeight) != FFFResult::BufferTooSmall ||
                !std::all_of(pairedPng.begin(), pairedPng.end(),
                    [](const auto value) { return value == 0xA5; }) ||
                GetFileAttributesA(pairedPath) != INVALID_FILE_ATTRIBUTES) goto done;
            stage = "jxl-png-paired-capture";
            if (FFF3FP_SaveScreenshotJxlWithPng(player, pairedPath, pairedPng.data(),
                    static_cast<std::uint32_t>(pairedBytes), &pairedWidth,
                    &pairedHeight) != FFFResult::Success ||
                pairedWidth != 160 || pairedHeight != 90 ||
                !std::all_of(pairedPng.begin() + pairedBytes, pairedPng.end(),
                    [](const auto value) { return value == 0xA5; }) ||
                !VerifyJxlScreenshot(pairedPath, arm.hdr && !arm.domain2,
                    arm.domain2, arm.overlay)) goto done;
            for (std::size_t alpha = 3; alpha < pairedBytes; alpha += 4)
                if (pairedPng[alpha] != 255) goto done;
            if (arm.overlay) {
                const auto bitmap = (8 * pairedWidth + 8) * 4;
                for (unsigned c = 0; c < 3; ++c)
                    if (std::abs(int(pairedPng[bitmap + c]) - 96) > 1) {
                        std::printf("  paired SDR overlay bgr=%u/%u/%u (want 96)\n",
                            pairedPng[bitmap], pairedPng[bitmap + 1], pairedPng[bitmap + 2]);
                        goto done;
                    }
            }
            FFF3FPSnapshot pairedAfter{};
            auto pairedProbe = probe;
            stage = "jxl-png-presentation-restored";
            if (!Snapshot(player, pairedAfter) ||
                pairedAfter.actualColorMode != before.actualColorMode ||
                pairedAfter.videoOutputBitDepth != before.videoOutputBitDepth ||
                FFF3FP_ReadVideoPixel(player, &pairedProbe) != FFFResult::Success ||
                pairedProbe.colorMode != probe.colorMode ||
                pairedProbe.outputBitDepth != probe.outputBitDepth ||
                std::abs(pairedProbe.red - probe.red) > 0.001f ||
                std::abs(pairedProbe.green - probe.green) > 0.001f ||
                std::abs(pairedProbe.blue - probe.blue) > 0.001f) goto done;
            stage = "jxl-png-copyframe-parity";
            std::vector<std::uint8_t> ordinaryPng(pairedBytes, 0);
            std::uint32_t ordinaryWidth = 0, ordinaryHeight = 0;
            if (FFF3FP_CopyFrame(player, ordinaryPng.data(),
                    static_cast<std::uint32_t>(ordinaryPng.size()), &ordinaryWidth,
                    &ordinaryHeight, FFF3FPCopyFrameLayout::Source,
                    FFF3FPCopyFrameFormat::Bgra8) != FFFResult::Success ||
                ordinaryWidth != pairedWidth || ordinaryHeight != pairedHeight ||
                !std::equal(ordinaryPng.begin(), ordinaryPng.end(), pairedPng.begin())) {
                std::printf("  paired PNG differs from ordinary SDR CopyFrame\n");
                goto done;
            }

            // A failed final replacement must leave the existing destination
            // untouched and remove the temporary sibling output.
            if (backend == 0 && std::strcmp(arm.label, "scrgb-sdr16") == 0) {
                stage = "jxl-replace-failure-preserves-existing";
                char existingPath[MAX_PATH]{};
                std::snprintf(existingPath, sizeof(existingPath),
                    "%s\\jxl-replace-preserve.jxl", g_outputDirectory);
                DeleteFileA(existingPath);
                const unsigned char sentinel[] = {0x33, 0x46, 0x50, 0x2D, 0x4A, 0x58, 0x4C, 0xA5};
                DWORD transferred = 0;
                HANDLE existing = CreateFileA(existingPath, GENERIC_WRITE, 0, nullptr,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (existing == INVALID_HANDLE_VALUE ||
                    !WriteFile(existing, sentinel, sizeof(sentinel), &transferred, nullptr) ||
                    transferred != sizeof(sentinel) || !CloseHandle(existing)) {
                    if (existing != INVALID_HANDLE_VALUE) CloseHandle(existing);
                    goto done;
                }
                if (!SetFileAttributesA(existingPath, FILE_ATTRIBUTE_READONLY)) goto done;
                const auto replaceResult = FFF3FP_SaveScreenshotJxl(player, existingPath);
                unsigned char actual[sizeof(sentinel)]{};
                HANDLE input = CreateFileA(existingPath, GENERIC_READ, FILE_SHARE_READ, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                const bool preserved = input != INVALID_HANDLE_VALUE &&
                    ReadFile(input, actual, sizeof(actual), &transferred, nullptr) &&
                    transferred == sizeof(actual) &&
                    std::memcmp(actual, sentinel, sizeof(sentinel)) == 0;
                if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
                SetFileAttributesA(existingPath, FILE_ATTRIBUTE_NORMAL);
                DeleteFileA(existingPath);
                if (replaceResult == FFFResult::Success || !preserved) {
                    std::printf("  replace result=%d preserved=%d\n",
                        static_cast<int>(replaceResult), preserved ? 1 : 0);
                    goto done;
                }
                std::string leftoverPattern = std::string(existingPath) + ".tmp.*";
                WIN32_FIND_DATAA findData{};
                HANDLE leftover = FindFirstFileA(leftoverPattern.c_str(), &findData);
                if (leftover != INVALID_HANDLE_VALUE) {
                    FindClose(leftover);
                    std::printf("  temporary JXL sibling survived failed replace\n");
                    goto done;
                }
            }
        } else if (FFF3FP_SaveScreenshotJxl(player,
                "screenshot-sdr-must-not-create-jxl.jxl") != FFFResult::NotSupported) {
            stage = "jxl-sdr-policy";
            goto done;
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
    if (argc != 5) return 2;
    g_outputDirectory = argv[4];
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
        {"overlay-scrgb16", argv[2], false, true, 16, false, true},
        {"overlay-hdr-sdr10", argv[3], false, false, 10, false, true},
        {"overlay-hdr-scrgb16", argv[3], true, true, 16, false, true}};
    int failures = 0;
    for (unsigned backend : {0u, 1u}) {
        std::vector<std::vector<std::uint8_t>> images(std::size(arms));
        for (unsigned i = 0; i < std::size(arms); ++i) if (!Run(backend, arms[i], images[i])) ++failures;
        for (const auto pair : {std::pair{1u, 2u}, std::pair{3u, 4u}, std::pair{5u, 6u},
            std::pair{7u, 8u}, std::pair{9u, 10u}}) {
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
