#include "3FP/Api/FFF.Player.Api.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
}

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr double Pi = 3.14159265358979323846;
int failures = 0;

void Check(const bool condition, const char* label) {
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", label);
    if (!condition) ++failures;
}

std::wstring WideFromUtf8(const std::string& text) {
    if (text.empty()) return {};
    const auto length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(),
        static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
        wide.data(), length);
    return wide;
}

std::string ExeDirectoryUtf8() {
    wchar_t path[MAX_PATH]{};
    const auto length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return ".";
    std::wstring wide(path, length);
    const auto slash = wide.find_last_of(L"\\/");
    const auto directory = slash == std::wstring::npos ? std::wstring(L".") : wide.substr(0, slash);
    const auto bytes = WideCharToMultiByte(CP_UTF8, 0, directory.c_str(), -1,
        nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return ".";
    std::string result(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, directory.c_str(), -1, result.data(), bytes,
        nullptr, nullptr);
    if (!result.empty() && result.back() == '\0') result.pop_back();
    return result;
}

bool EndsWithNoCase(const std::string& text, const std::string& suffix) {
    if (text.size() < suffix.size()) return false;
    return _stricmp(text.c_str() + text.size() - suffix.size(), suffix.c_str()) == 0;
}

std::uint32_t EntitlementStatus(const std::string& path) {
    const auto wide = WideFromUtf8(path);
    HMODULE module = LoadLibraryW(wide.c_str());
    if (module == nullptr) return 0;
    using StatusFn = std::uint32_t(__cdecl*)() noexcept;
    const auto entry = GetProcAddress(module, "FFF_ColorTransformAuthorizationStatus");
    const std::uint32_t status = entry != nullptr
        ? reinterpret_cast<StatusFn>(entry)() : 0u;
    FreeLibrary(module);
    return status;
}

std::string ReadAuthCode(const std::string& path) {
    const auto wide = WideFromUtf8(path);
    HANDLE file = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    char buffer[256]{};
    DWORD read = 0;
    const bool ok = ReadFile(file, buffer, static_cast<DWORD>(sizeof(buffer) - 1),
        &read, nullptr) != 0;
    CloseHandle(file);
    if (!ok) return {};
    std::string code(buffer, read);
    while (!code.empty() && (code.back() == '\r' || code.back() == '\n'
            || code.back() == ' ' || code.back() == '\t')) {
        code.pop_back();
    }
    return code;
}

bool UnlockEntitlement(const std::string& authPath, const std::string& codePath) {
    const std::string code = ReadAuthCode(codePath);
    if (code.empty()) return false;
    const auto wide = WideFromUtf8(authPath);
    HMODULE module = LoadLibraryW(wide.c_str());
    if (module == nullptr) return false;
    using AuthenticateFn = int(__cdecl*)(const char*) noexcept;
    const auto entry = GetProcAddress(module, "FFF_ColorTransformAuthenticate");
    if (entry == nullptr) return false;
    const int result = reinterpret_cast<AuthenticateFn>(entry)(code.c_str());
    std::printf("INFO real V2 Authenticate result=%d\n", result);
    // Deliberately keep this reference: the unlock state is process-local, and
    // the licensed-spatial module reads it from this same loaded PE next.
    return result != 0;
}

struct AudioEvents {
    std::uint32_t expectedReason;
    std::atomic<bool> basicPath{false};
    std::atomic<bool> released{false};
    std::atomic<bool> selected{false};
};

void __cdecl OnEvent(void* context, FFF3FPEvent type, const char* detail) {
    if (!detail) return;
    auto& events = *static_cast<AudioEvents*>(context);
    if (type == FFF3FPEvent::OperationCompleted &&
        std::strstr(detail, "\"operation\":\"select-audio\"")) {
        events.selected = true;
    }
    if (type != FFF3FPEvent::DeviceChanged || !std::strstr(detail, "\"type\":\"audio\"")) return;
    if (std::strstr(detail, "\"exclusive\":true") &&
        std::strstr(detail, "\"releasedWhilePaused\":true")) events.released = true;
    if (!std::strstr(detail, "\"licensed\":true") || !std::strstr(detail, "\"basicPath\":true") ||
        !std::strstr(detail, "\"fallbackTo\":\"native-pcm\"")) return;
    std::printf("INFO basic path: %s\n", detail);
    const auto field = "\"moduleReason\":" + std::to_string(events.expectedReason);
    const auto match = std::strstr(detail, field.c_str());
    if (match && (match[field.size()] == '}' || match[field.size()] == ',')) events.basicPath = true;
}

bool WaitForEvent(const std::atomic<bool>& received) {
    for (int waited = 0; waited < 5000 && !received.load(); waited += 10) Sleep(10);
    return received.load();
}

FFF3FPHandle CreatePlayer(AudioEvents& events) {
    FFF3FPConfiguration config{};
    config.size = sizeof(config);
    config.version = 20;
    config.decodeMode = FFF3FPDecodeMode::Cpu;
    config.colorMode = FFF3FPColorMode::MapToSdr;
    config.sdrPeakNits = 100.0f;
    config.hdrPeakNits = 1000.0f;
    config.sdrPaperWhiteNits = 100.0f;
    config.preferredAdapterIndex = -1;
    config.eventCallback = OnEvent;
    config.eventCallbackContext = &events;
    FFF3FPHandle player = nullptr;
    return FFF3FP_Create(&config, &player) == FFFResult::Success ? player : nullptr;
}

bool WaitReady(const FFF3FPHandle player, const int timeoutMs = 15000) {
    for (int waited = 0; waited < timeoutMs; waited += 10) {
        FFF3FPSnapshot snapshot{};
        snapshot.size = sizeof(snapshot);
        snapshot.version = 25;
        if (FFF3FP_GetSnapshot(player, &snapshot) != FFFResult::Success) return false;
        if (snapshot.state == FFF3FPState::Ready) return true;
        if (snapshot.state == static_cast<FFF3FPState>(5)) return false;
        Sleep(10);
    }
    return false;
}

bool EncodeAc3File(const std::string& path, std::string& error) {
    const auto* codec = avcodec_find_encoder(AV_CODEC_ID_AC3);
    if (codec == nullptr) {
        error = "FFmpeg 没有 AC-3 编码器。";
        return false;
    }
    AVCodecContext* context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
        error = "无法分配 AC-3 编码器上下文。";
        return false;
    }
    context->sample_rate = 48000;
    context->bit_rate = 384000;
    context->sample_fmt = AV_SAMPLE_FMT_FLTP;
    context->time_base = AVRational{1, 48000};
    av_channel_layout_default(&context->ch_layout, 6);
    if (avcodec_open2(context, codec, nullptr) < 0) {
        avcodec_free_context(&context);
        error = "AC-3 编码器打开失败。";
        return false;
    }
    AVFrame* frame = av_frame_alloc();
    frame->nb_samples = context->frame_size > 0 ? context->frame_size : 1536;
    frame->format = context->sample_fmt;
    frame->sample_rate = context->sample_rate;
    av_channel_layout_copy(&frame->ch_layout, &context->ch_layout);
    if (av_frame_get_buffer(frame, 0) < 0) {
        av_frame_free(&frame);
        avcodec_free_context(&context);
        error = "AC-3 帧缓冲分配失败。";
        return false;
    }
    std::vector<std::uint8_t> bytes;
    auto drain = [&](const bool useFrame) {
        if (useFrame && avcodec_send_frame(context, frame) < 0) return false;
        for (;;) {
            AVPacket* packet = av_packet_alloc();
            if (packet == nullptr) return false;
            const auto result = avcodec_receive_packet(context, packet);
            if (result == 0) {
                bytes.insert(bytes.end(), packet->data, packet->data + packet->size);
            }
            av_packet_free(&packet);
            if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) return true;
            if (result < 0) return false;
        }
    };
    for (int pass = 0; pass < 3; ++pass) {
        if (av_frame_make_writable(frame) < 0) break;
        for (int channel = 0; channel < frame->ch_layout.nb_channels; ++channel) {
            auto* plane = reinterpret_cast<float*>(frame->extended_data[channel]);
            for (int sample = 0; sample < frame->nb_samples; ++sample) {
                const auto t = static_cast<double>(sample) / frame->sample_rate;
                plane[sample] = static_cast<float>(0.05 * std::sin(
                    2.0 * Pi * 220.0 * (channel + 1) * t));
            }
        }
        if (!drain(true)) break;
    }
    avcodec_send_frame(context, nullptr);
    drain(false);
    av_frame_free(&frame);
    avcodec_free_context(&context);
    if (bytes.empty()) {
        error = "AC-3 编码器没有输出。";
        return false;
    }
    const auto widePath = WideFromUtf8(path);
    HANDLE file = CreateFileW(widePath.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "无法创建 AC-3 测试文件。";
        return false;
    }
    DWORD written = 0;
    const auto ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()),
        &written, nullptr) != 0 && written == bytes.size();
    CloseHandle(file);
    if (!ok) error = "AC-3 测试文件写入失败。";
    return ok;
}

void CheckSelectionWithoutRenderer(FFF3FPHandle player, AudioEvents& events, int stream) {
    // Ready + exclusive releases the endpoint without requiring a working device.
    const bool released = FFF3FP_SetAudioExclusiveMode(player, 1) == FFFResult::Success &&
        WaitForEvent(events.released);
    Check(released, "exclusive while ready -> renderer released");
    if (!released) return;

    // Re-selecting the fixture's only stream runs DoSelectStream. The selected
    // index alone cannot distinguish completion from the previous open snapshot.
    events.basicPath = false;
    const bool completed = FFF3FP_SelectAudioStream(player, stream) == FFFResult::Success &&
        WaitForEvent(events.selected);
    Check(completed, "no renderer -> select-audio completed");
    Check(events.basicPath.load(), "no renderer -> fresh native-pcm event with missing module reason");
    FFF3FPSnapshot snapshot{};
    snapshot.size = sizeof(snapshot);
    snapshot.version = 25;
    Check(FFF3FP_GetSnapshot(player, &snapshot) == FFFResult::Success &&
        snapshot.selectedAudioStream == stream && snapshot.audioNeedsModule == 0 &&
        snapshot.audioModuleReason == FFF3FP_AUDIO_MODULE_NONE,
        "no renderer -> selected AC-3 stream remains ungated");
}

bool OpenLicensedCase(const std::string& mediaPath, const std::string& modulePath,
    const std::string& denyAuth, const std::uint32_t expectedReason,
    const bool expectNeedsModule, const char* label) {
    SetEnvironmentVariableW(L"FFF3FP_LICENSED_SPATIAL_MODULE",
        modulePath.empty() ? nullptr : WideFromUtf8(modulePath).c_str());
    SetEnvironmentVariableW(L"FFF3FP_LS_DENY_AUTH",
        denyAuth.empty() ? nullptr : WideFromUtf8(denyAuth).c_str());
    AudioEvents events{expectedReason};
    FFF3FPHandle player = CreatePlayer(events);
    if (player == nullptr) {
        std::printf("FAIL %s create\n", label);
        ++failures;
        return false;
    }
    const auto open = FFF3FP_Open(player, mediaPath.c_str());
    const bool ready = open == FFFResult::Success && WaitReady(player);
    FFF3FPSnapshot snapshot{};
    snapshot.size = sizeof(snapshot);
    snapshot.version = 25;
    const auto read = FFF3FP_GetSnapshot(player, &snapshot);
    const bool needs = snapshot.audioNeedsModule != 0;
    const auto reason = snapshot.audioModuleReason;
    std::printf("%s open=%d ready=%d selectedAudio=%d needs=%u reason=%u expectNeeds=%d expectReason=%u\n",
        label, static_cast<int>(open), ready ? 1 : 0, snapshot.selectedAudioStream,
        snapshot.audioNeedsModule, snapshot.audioModuleReason,
        expectNeedsModule ? 1 : 0, expectedReason);
    bool ok = read == FFFResult::Success && ready &&
        needs == expectNeedsModule && (!expectNeedsModule || reason == expectedReason);
    // A gated track must not be left selected with no owner. The other side of
    // the same contract: when the basic path took over, the track must still be
    // selected and audible rather than silently dropped.
    if (expectNeedsModule) ok = ok && snapshot.selectedAudioStream < 0;
    else ok = ok && snapshot.selectedAudioStream >= 0;
    Check(ok, label);
    if (!expectNeedsModule && expectedReason != FFF3FP_AUDIO_MODULE_NONE) {
        Check(events.basicPath.load(), "open -> native-pcm event with numeric module reason");
        Check(reason == FFF3FP_AUDIO_MODULE_NONE, "open -> fallback clears snapshot module reason");
        if (ok && expectedReason == FFF3FP_AUDIO_MODULE_NOT_INSTALLED) {
            CheckSelectionWithoutRenderer(player, events, snapshot.selectedAudioStream);
        }
    }
    FFF3FP_Close(player);
    FFF3FP_Destroy(player);
    return ok;
}

} // namespace

int main(int argc, char** argv) {
    const std::string exeDir = ExeDirectoryUtf8();
    const std::string mediaPath = exeDir + "\\LicensedFallbackTests.ac3";
    const std::string modulePath = argc > 1 ? argv[1]
        : exeDir + "\\..\\..\\FFF.Modules\\LicensedSpatialReference\\_out\\FFF.Player.LicensedSpatial.dll";
    const std::string authCodePath = argc > 3 ? argv[3] : "";

    std::string error;
    if (!EncodeAc3File(mediaPath, error)) {
        std::printf("FAIL fixture: %s\n", error.c_str());
        return 1;
    }

    // The core contract since 2026-12-14: the licensed module is the preferred
    // route, not the only route. A licensed carrier with no module -- or with a
    // module that refuses authorization -- must still play through the FFmpeg
    // basic path, and that fallback must be reported instead of stopping the
    // track. Only "module and FFmpeg both failed" reaches NeedsModule, which an
    // AC-3 fixture cannot express because FFmpeg always has an AC-3 decoder.
    OpenLicensedCase(mediaPath, "Z:\\does-not-exist\\FFF.Player.LicensedSpatial.dll",
        "", FFF3FP_AUDIO_MODULE_NOT_INSTALLED, false, "no module -> FFmpeg basic path");

    const auto moduleWide = WideFromUtf8(modulePath);
    const bool modulePresent = GetFileAttributesW(moduleWide.c_str()) != INVALID_FILE_ATTRIBUTES;
    bool skipped = false;
    if (!modulePresent) {
        std::printf("SKIP module-present cases: %s\n", modulePath.c_str());
        skipped = true;
    } else {
        const auto slash = modulePath.find_last_of("\\/");
        const std::string moduleDir = slash == std::string::npos
            ? std::string(".") : modulePath.substr(0, slash);
        std::string authPath = argc > 2 ? argv[2] : "";
        if (authPath.empty()) {
            const std::string candidate = moduleDir + "\\FFF.LSAuthStub.dll";
            if (GetFileAttributesW(WideFromUtf8(candidate).c_str())
                    != INVALID_FILE_ATTRIBUTES) {
                authPath = candidate;
            }
        }
        const bool stub = EndsWithNoCase(authPath, "FFF.LSAuthStub.dll");
        std::uint32_t realStatus = 0;
        if (!authPath.empty() && !stub) {
            realStatus = EntitlementStatus(authPath);
            if (realStatus != 2u && !authCodePath.empty()) {
                if (UnlockEntitlement(authPath, authCodePath))
                    realStatus = EntitlementStatus(authPath);
                else {
                    std::printf("FAIL real V2 unlock (code=%s)\n", authCodePath.c_str());
                    ++failures;
                }
            }
        }
        if (authPath.empty() || (!stub && realStatus != 2u)) {
            std::printf("SKIP module-present cases: auth module=%s status=%u\n",
                authPath.empty() ? "(none)" : authPath.c_str(), realStatus);
            skipped = true;
        } else {
            if (stub) SetEnvironmentVariableW(L"FFF3FP_LS_AUTH_STUB_STATUS", L"2");
            const auto authWide = WideFromUtf8(authPath);
            SetEnvironmentVariableW(L"FFF3FP_LS_AUTH_MODULE", authWide.c_str());
            OpenLicensedCase(mediaPath, modulePath, "",
                FFF3FP_AUDIO_MODULE_NONE, false, "authorized module -> route opens");
            OpenLicensedCase(mediaPath, modulePath, "1",
                FFF3FP_AUDIO_MODULE_NOT_AUTHORIZED, false,
                "unauthorized module -> FFmpeg basic path");
        }
    }
    SetEnvironmentVariableW(L"FFF3FP_LS_DENY_AUTH", nullptr);
    SetEnvironmentVariableW(L"FFF3FP_LS_AUTH_MODULE", nullptr);
    SetEnvironmentVariableW(L"FFF3FP_LS_AUTH_STUB_STATUS", nullptr);
    SetEnvironmentVariableW(L"FFF3FP_LICENSED_SPATIAL_MODULE", nullptr);
    DeleteFileW(WideFromUtf8(mediaPath).c_str());

    std::printf("failures=%d\n", failures);
    if (failures != 0) return 1;
    return skipped ? 3 : 0;
}
