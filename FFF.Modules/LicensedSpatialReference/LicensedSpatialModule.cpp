// 3FP licensed-spatial reference module.
//
// This is the module-side half of the 2026-12-14 gate: the kernel classifies
// AC-3/E-AC-3/TrueHD/MLP/DTS as licensed, never opens an FFmpeg decoder for
// them, and routes the carrier here only after the module authorizes it.
//
// The module is deliberately a *reference*, not a Dolby/DTS product:
//   * It uses the LGPL FFmpeg decoders for the channel bed. It does not extract
//     Atmos/DTS:X objects (FFmpeg does not expose them through AVFrame), so it
//     reports a bed-only scene and never claims object capabilities it cannot
//     honour.
//   * IsAuthorized() asks the real V2 entitlement module
//     (FFF.HDRdp.Test.dll: ECDSA P-256 ticket + TPM vault + 22-char second
//     segment) and fails closed when that module, its export, its ticket or
//     its segment is absent. This module no longer allows a codec just because
//     FFmpeg has a decoder for it. The entitlement module is resolved from
//     FFF3FP_LS_AUTH_MODULE first, then as FFF.HDRdp.Test.dll beside the
//     player (including its Modules subdirectory), then beside this module.
//     FFF3FP_LS_DENY_AUTH=1 is a test hook for the NotAuthorized gate; neither
//     environment variable is a license mechanism.
//   * The module never touches an output device. v2 returns elements, v1
//     returns finished PCM; 3FP owns the render in both cases through its own
//     engine or its PCM router.

#include "3FP/Api/FFF.Player.LicensedSpatial.h"
#include "3FP/Api/FFF.Player.SpatialInput.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100u
#endif
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800u
#endif

namespace {

constexpr std::uint32_t kMaxChannels = FFF3FP_SI_MAX_CHANNELS;

struct FrameDeleter {
    void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;

struct Decoder {
    AVCodecContext* codec = nullptr;
    std::deque<FramePtr> frames;
    bool draining = false;
    bool eof = false;
    std::uint32_t sourceChannels = 0;
    std::uint32_t sourceRate = 0;
    std::int64_t lastPosition100ns = 0;
};

struct Stream {
    ~Stream() noexcept {
        av_channel_layout_uninit(&sourceLayout);
        av_channel_layout_uninit(&lastSourceLayout);
        av_channel_layout_uninit(&swrInputLayout);
        av_channel_layout_uninit(&swrOutputLayout);
        swr_free(&pcmSwr);
    }

    Decoder decoder;
    // v2 output is owned here and stays valid until the next read/push/seek/flush.
    std::vector<std::vector<float>> planes;
    std::vector<const float*> planePointers;
    // v1 output, same lifetime rule.
    std::vector<std::vector<float>> pcmPlanes;
    std::vector<const float*> pcmPointers;
    std::uint32_t targetChannels = 2;
    std::uint32_t targetRate = 48000;
    std::uint32_t route = FFF3FP_LS_ROUTE_PCM_BED;
    std::uint32_t sourceChannels = 0;
    std::uint32_t sourceRate = 0;
    AVChannelLayout sourceLayout{};
    AVChannelLayout lastSourceLayout{};
    SwrContext* pcmSwr = nullptr;
    AVChannelLayout swrInputLayout{};
    AVChannelLayout swrOutputLayout{};
    int swrInputFormat = -1;
    int swrInputRate = 0;
    int swrOutputRate = 0;
    bool swrConfigured = false;
    bool swrFlushed = false;
    std::vector<std::vector<float>> pendingPcmPlanes;
    std::uint32_t pendingPcmFrames = 0;
    std::uint32_t lastLayout = FFF3FP_SI_LAYOUT_UNKNOWN;
    std::uint32_t lastChannels = 0;
    std::uint32_t lastRate = 0;
    std::int64_t position100ns = 0;
    std::int64_t nextOutputPosition100ns = 0;
    bool outputTimelineValid = false;
};

bool IsSupportedCodec(const std::int32_t codecId) noexcept {
    switch (codecId) {
        case AV_CODEC_ID_AC3:
        case AV_CODEC_ID_EAC3:
        case AV_CODEC_ID_TRUEHD:
        case AV_CODEC_ID_MLP:
        case AV_CODEC_ID_DTS:
            return true;
        default:
            return false;
    }
}

bool AuthDeniedByTestHook() noexcept {
    wchar_t value[8]{};
    const auto length = GetEnvironmentVariableW(L"FFF3FP_LS_DENY_AUTH", value,
        static_cast<DWORD>(std::size(value)));
    if (length == 0 || length >= std::size(value)) return false;
    return !(value[0] == L'0' && value[1] == L'\0');
}

// ---- V2 entitlement delegation ------------------------------------------
//
// The license belongs to the product's entitlement module, not to this
// decoder. That module exports its status as a bare entry point precisely so
// an unauthorized caller can still ask without receiving the gated API table.
// Status 2 is the only authorized value; every missing piece (module, export,
// ticket, second segment) keeps the carrier refused.

constexpr std::uint32_t kEntitlementAuthorized = 2u;

using EntitlementStatusFn = std::uint32_t(__cdecl*)() noexcept;

struct EntitlementGate {
    HMODULE module = nullptr;
    EntitlementStatusFn status = nullptr;
};

std::wstring ModuleDirectory(const HMODULE module) noexcept {
    wchar_t path[32768]{};
    const auto length = GetModuleFileNameW(module, path,
        static_cast<DWORD>(std::size(path)));
    if (length == 0 || length >= std::size(path)) return {};
    std::wstring directory(path, length);
    const auto slash = directory.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return {};
    directory.resize(slash + 1);
    return directory;
}

HMODULE ThisModule() noexcept {
#pragma warning(push)
#pragma warning(disable: 4191)
    const auto address = reinterpret_cast<LPCWSTR>(&ThisModule);
#pragma warning(pop)
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
            | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, address, &module))
        return nullptr;
    return module;
}

std::wstring EntitlementModulePath() noexcept {
    wchar_t overridePath[32768]{};
    const auto overrideLength = GetEnvironmentVariableW(L"FFF3FP_LS_AUTH_MODULE",
        overridePath, static_cast<DWORD>(std::size(overridePath)));
    if (overrideLength > 0 && overrideLength < std::size(overridePath))
        return std::wstring(overridePath, overrideLength);

    // Match the player's neutral-module order so both sides load the same PE
    // and share one V2 state: program directory first, then Modules, then the
    // directory this decoder was installed into.
    const std::wstring playerDir = ModuleDirectory(nullptr);
    const std::wstring moduleDir = ModuleDirectory(ThisModule());
    std::vector<std::wstring> candidates;
    const auto addDirectory = [&candidates](const std::wstring& directory) {
        if (directory.empty()) return;
        candidates.push_back(directory + L"FFF.HDRdp.Test.dll");
        candidates.push_back(directory + L"Modules\\FFF.HDRdp.Test.dll");
    };
    addDirectory(playerDir);
    if (!moduleDir.empty() && moduleDir != playerDir) addDirectory(moduleDir);
    for (const auto& candidate : candidates) {
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
            return candidate;
    }
    return {};
}

EntitlementGate LoadEntitlementGate(const std::wstring& path) noexcept {
    if (path.empty()) return {};
    // LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR only has its documented meaning for a
    // fully qualified path; resolve an override before handing it to the loader.
    std::wstring absolute;
    const DWORD needed = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
    if (needed > 0) {
        absolute.resize(needed);
        const DWORD written = GetFullPathNameW(path.c_str(), needed,
            absolute.data(), nullptr);
        if (written > 0 && written < needed) absolute.resize(written);
        else absolute.clear();
    }
    const std::wstring& resolved = absolute.empty() ? path : absolute;
    const HMODULE module = LoadLibraryExW(resolved.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (module == nullptr) return {};
    const FARPROC entry = GetProcAddress(module,
        "FFF_ColorTransformAuthorizationStatus");
    if (entry == nullptr) {
        FreeLibrary(module);
        return {};
    }
    return EntitlementGate{module, reinterpret_cast<EntitlementStatusFn>(entry)};
}

EntitlementGate CurrentEntitlementGate() noexcept {
    // The path is re-read so tests can switch fixtures in one process. A
    // successful module is never unloaded: its status query may have started
    // the TPM auto-unlock worker, and a lease report is not worth racing.
    static std::mutex gateMutex;
    static std::wstring loadedPath;
    static EntitlementGate loaded;
    const std::wstring path = EntitlementModulePath();
    const std::lock_guard lock(gateMutex);
    if (path != loadedPath) {
        loaded = LoadEntitlementGate(path);
        loadedPath = path;
    }
    return loaded;
}

bool V2EntitlementGranted() noexcept {
    const EntitlementGate gate = CurrentEntitlementGate();
    return gate.status != nullptr && gate.status() == kEntitlementAuthorized;
}

bool ModuleAuthorized(const std::int32_t codecId) noexcept {
    return IsSupportedCodec(codecId) && !AuthDeniedByTestHook()
        && V2EntitlementGranted();
}

std::uint32_t LayoutForChannels(const std::uint32_t channels) noexcept {
    switch (channels) {
        case 1: return FFF3FP_SI_LAYOUT_MONO;
        case 2: return FFF3FP_SI_LAYOUT_STEREO;
        // A channel count cannot distinguish FL/FR/FC from FL/FR/LFE.
        case 3: return FFF3FP_SI_LAYOUT_CUSTOM;
        case 4: return FFF3FP_SI_LAYOUT_QUAD;
        case 5: return FFF3FP_SI_LAYOUT_5_0;
        case 6: return FFF3FP_SI_LAYOUT_5_1;
        case 7: return FFF3FP_SI_LAYOUT_6_1;
        case 8: return FFF3FP_SI_LAYOUT_7_1;
        case 9: return FFF3FP_SI_LAYOUT_AURO_9_1;
        case 10: return FFF3FP_SI_LAYOUT_5_1_4;
        case 12: return FFF3FP_SI_LAYOUT_7_1_4;
        case 16: return FFF3FP_SI_LAYOUT_9_1_6;
        default: return channels > 0 && channels <= 2
            ? FFF3FP_SI_LAYOUT_STEREO : FFF3FP_SI_LAYOUT_CUSTOM;
    }
}

bool HasChannelSequence(const AVChannelLayout& layout,
    const std::initializer_list<AVChannel> channels) noexcept {
    if (layout.nb_channels != static_cast<int>(channels.size())) return false;
    int index = 0;
    for (const auto channel : channels) {
        if (av_channel_layout_channel_from_index(&layout,
                static_cast<unsigned int>(index++)) != channel) return false;
    }
    return true;
}

std::uint32_t LayoutForChannelLayout(const AVChannelLayout& layout,
    const std::uint32_t fallbackChannels) noexcept {
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_CENTER}))
        return FFF3FP_SI_LAYOUT_MONO;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT}))
        return FFF3FP_SI_LAYOUT_STEREO;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_LOW_FREQUENCY})) return FFF3FP_SI_LAYOUT_2_1;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER})) return FFF3FP_SI_LAYOUT_3_0;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_BACK_LEFT, AV_CHAN_BACK_RIGHT})) return FFF3FP_SI_LAYOUT_QUAD;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER, AV_CHAN_BACK_LEFT, AV_CHAN_BACK_RIGHT}))
        return FFF3FP_SI_LAYOUT_5_0;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER, AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT,
            AV_CHAN_BACK_RIGHT})) return FFF3FP_SI_LAYOUT_5_1;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER, AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_CENTER,
            AV_CHAN_SIDE_LEFT, AV_CHAN_SIDE_RIGHT})) return FFF3FP_SI_LAYOUT_6_1;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER, AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT,
            AV_CHAN_BACK_RIGHT, AV_CHAN_SIDE_LEFT, AV_CHAN_SIDE_RIGHT}))
        return FFF3FP_SI_LAYOUT_7_1;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER, AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT,
            AV_CHAN_BACK_RIGHT, AV_CHAN_TOP_FRONT_LEFT, AV_CHAN_TOP_FRONT_RIGHT}))
        return FFF3FP_SI_LAYOUT_5_1_2;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER, AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT,
            AV_CHAN_BACK_RIGHT, AV_CHAN_TOP_FRONT_LEFT, AV_CHAN_TOP_FRONT_RIGHT,
            AV_CHAN_TOP_BACK_LEFT, AV_CHAN_TOP_BACK_RIGHT}))
        return FFF3FP_SI_LAYOUT_5_1_4;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER, AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT,
            AV_CHAN_BACK_RIGHT, AV_CHAN_SIDE_LEFT, AV_CHAN_SIDE_RIGHT,
            AV_CHAN_TOP_FRONT_LEFT, AV_CHAN_TOP_FRONT_RIGHT}))
        return FFF3FP_SI_LAYOUT_7_1_2;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER, AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT,
            AV_CHAN_BACK_RIGHT, AV_CHAN_SIDE_LEFT, AV_CHAN_SIDE_RIGHT,
            AV_CHAN_TOP_FRONT_LEFT, AV_CHAN_TOP_FRONT_RIGHT,
            AV_CHAN_TOP_BACK_LEFT, AV_CHAN_TOP_BACK_RIGHT}))
        return FFF3FP_SI_LAYOUT_7_1_4;
    if (HasChannelSequence(layout, {AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT,
            AV_CHAN_FRONT_CENTER, AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT,
            AV_CHAN_BACK_RIGHT, AV_CHAN_WIDE_LEFT, AV_CHAN_WIDE_RIGHT,
            AV_CHAN_SIDE_LEFT, AV_CHAN_SIDE_RIGHT,
            AV_CHAN_TOP_FRONT_LEFT, AV_CHAN_TOP_FRONT_RIGHT,
            AV_CHAN_TOP_BACK_LEFT, AV_CHAN_TOP_BACK_RIGHT,
            AV_CHAN_TOP_SIDE_LEFT, AV_CHAN_TOP_SIDE_RIGHT}))
        return FFF3FP_SI_LAYOUT_9_1_6;
    return layout.nb_channels > 0
        ? FFF3FP_SI_LAYOUT_CUSTOM : LayoutForChannels(fallbackChannels);
}

std::uint32_t SpeakerForAvChannel(const AVChannel channel) noexcept {
    switch (channel) {
        case AV_CHAN_FRONT_LEFT: return FFF3FP_SI_SPEAKER_FRONT_LEFT;
        case AV_CHAN_FRONT_RIGHT: return FFF3FP_SI_SPEAKER_FRONT_RIGHT;
        case AV_CHAN_FRONT_CENTER: return FFF3FP_SI_SPEAKER_FRONT_CENTER;
        case AV_CHAN_LOW_FREQUENCY: return FFF3FP_SI_SPEAKER_LOW_FREQUENCY;
        case AV_CHAN_BACK_LEFT: return FFF3FP_SI_SPEAKER_BACK_LEFT;
        case AV_CHAN_BACK_RIGHT: return FFF3FP_SI_SPEAKER_BACK_RIGHT;
        case AV_CHAN_FRONT_LEFT_OF_CENTER: return FFF3FP_SI_SPEAKER_FRONT_LEFT_OF_CENTER;
        case AV_CHAN_FRONT_RIGHT_OF_CENTER: return FFF3FP_SI_SPEAKER_FRONT_RIGHT_OF_CENTER;
        case AV_CHAN_BACK_CENTER: return FFF3FP_SI_SPEAKER_BACK_CENTER;
        case AV_CHAN_SIDE_LEFT: return FFF3FP_SI_SPEAKER_SIDE_LEFT;
        case AV_CHAN_SIDE_RIGHT: return FFF3FP_SI_SPEAKER_SIDE_RIGHT;
        case AV_CHAN_TOP_FRONT_LEFT: return FFF3FP_SI_SPEAKER_TOP_FRONT_LEFT;
        case AV_CHAN_TOP_FRONT_CENTER: return FFF3FP_SI_SPEAKER_TOP_FRONT_CENTER;
        case AV_CHAN_TOP_FRONT_RIGHT: return FFF3FP_SI_SPEAKER_TOP_FRONT_RIGHT;
        case AV_CHAN_TOP_BACK_LEFT: return FFF3FP_SI_SPEAKER_TOP_BACK_LEFT;
        case AV_CHAN_TOP_BACK_CENTER: return FFF3FP_SI_SPEAKER_TOP_BACK_CENTER;
        case AV_CHAN_TOP_BACK_RIGHT: return FFF3FP_SI_SPEAKER_TOP_BACK_RIGHT;
        case AV_CHAN_TOP_SIDE_LEFT: return FFF3FP_SI_SPEAKER_TOP_SIDE_LEFT;
        case AV_CHAN_TOP_SIDE_RIGHT: return FFF3FP_SI_SPEAKER_TOP_SIDE_RIGHT;
        case AV_CHAN_WIDE_LEFT: return FFF3FP_SI_SPEAKER_WIDE_LEFT;
        case AV_CHAN_WIDE_RIGHT: return FFF3FP_SI_SPEAKER_WIDE_RIGHT;
        case AV_CHAN_LOW_FREQUENCY_2: return FFF3FP_SI_SPEAKER_LOW_FREQUENCY_2;
        default: return FFF3FP_SI_SPEAKER_UNKNOWN;
    }
}

bool RetainFrameLayout(Stream& stream, const AVChannelLayout& layout,
    const std::uint32_t fallbackChannels) noexcept {
    AVChannelLayout copy{};
    if (av_channel_layout_copy(&copy, &layout) < 0) return false;
    av_channel_layout_uninit(&stream.lastSourceLayout);
    stream.lastSourceLayout = copy;
    stream.lastLayout = LayoutForChannelLayout(layout, fallbackChannels);
    stream.lastChannels = static_cast<std::uint32_t>(std::max(0, layout.nb_channels));
    return true;
}

bool MakeSourceLayout(const std::uint32_t channels, const std::uint32_t layoutId,
    AVChannelLayout& layout) noexcept {
    if (channels == 3 && layoutId == FFF3FP_SI_LAYOUT_3_0) {
        return av_channel_layout_from_mask(&layout,
            AV_CH_FRONT_LEFT | AV_CH_FRONT_RIGHT | AV_CH_FRONT_CENTER) == 0;
    }
    if (channels == 3 && layoutId == FFF3FP_SI_LAYOUT_2_1) {
        return av_channel_layout_from_mask(&layout,
            AV_CH_FRONT_LEFT | AV_CH_FRONT_RIGHT | AV_CH_LOW_FREQUENCY) == 0;
    }
    if (channels == 1 || channels == 2) {
        av_channel_layout_default(&layout, static_cast<int>(channels));
        return layout.nb_channels > 0;
    }
    // Larger channel counts have multiple valid speaker maps. Leave them
    // unspecified until FFmpeg supplies the actual AVChannelLayout.
    return false;
}

void ResetPcmConverter(Stream& stream) noexcept {
    swr_free(&stream.pcmSwr);
    av_channel_layout_uninit(&stream.swrInputLayout);
    av_channel_layout_uninit(&stream.swrOutputLayout);
    stream.swrInputFormat = -1;
    stream.swrInputRate = 0;
    stream.swrOutputRate = 0;
    stream.swrConfigured = false;
    stream.swrFlushed = false;
}

void ClearFrames(Decoder& decoder) noexcept {
    decoder.frames.clear();
    decoder.draining = false;
    decoder.eof = false;
}

void CloseDecoder(Decoder& decoder) noexcept {
    ClearFrames(decoder);
    if (decoder.codec != nullptr) avcodec_free_context(&decoder.codec);
}

bool DrainDecoder(Decoder& decoder) noexcept {
    if (decoder.codec == nullptr) return false;
    for (;;) {
        AVFrame* frame = av_frame_alloc();
        if (frame == nullptr) return false;
        const auto result = avcodec_receive_frame(decoder.codec, frame);
        if (result == 0) {
            decoder.frames.emplace_back(frame);
            continue;
        }
        av_frame_free(&frame);
        if (result == AVERROR(EAGAIN)) return true;
        if (result == AVERROR_EOF) {
            decoder.eof = true;
            return true;
        }
        return false;
    }
}

bool ConfigureSwr(const AVFrame* frame, SwrContext** swr,
    const AVChannelLayout& outputLayout, const int outputRate,
    const AVSampleFormat outputFormat, std::string& error) noexcept {
    if (frame == nullptr || frame->extended_data == nullptr || frame->nb_samples <= 0 ||
        frame->ch_layout.nb_channels <= 0 || frame->sample_rate <= 0) {
        error = "The decoder returned an empty or unconfigured frame.";
        return false;
    }
    AVChannelLayout inputLayout{};
    if (av_channel_layout_copy(&inputLayout, &frame->ch_layout) < 0) {
        error = "The module could not copy the decoded channel layout.";
        return false;
    }
    const auto result = swr_alloc_set_opts2(swr, &outputLayout, outputFormat, outputRate,
        &inputLayout, static_cast<AVSampleFormat>(frame->format), frame->sample_rate,
        0, nullptr);
    av_channel_layout_uninit(&inputLayout);
    if (result < 0 || *swr == nullptr) {
        error = "The module could not create a sample-rate converter.";
        swr_free(swr);
        return false;
    }
    if (swr_init(*swr) < 0) {
        error = "The module could not initialise a sample-rate converter.";
        swr_free(swr);
        return false;
    }
    return true;
}

bool ConvertFrameToPlanar(const AVFrame* frame, const std::uint32_t outputChannels,
    const std::uint32_t outputRate, const AVChannelLayout* explicitLayout,
    std::vector<std::vector<float>>& planes, std::uint32_t& frames,
    std::uint32_t& channels, std::uint32_t& rate, std::string& error) noexcept {
    if (frame == nullptr || frame->extended_data == nullptr || frame->nb_samples <= 0) {
        error = "The decoder returned an empty frame.";
        return false;
    }
    AVChannelLayout outputLayout{};
    if (explicitLayout != nullptr) {
        if (av_channel_layout_copy(&outputLayout, explicitLayout) < 0) {
            error = "The module could not copy the output channel layout.";
            return false;
        }
    } else {
        av_channel_layout_default(&outputLayout, static_cast<int>(outputChannels));
    }
    SwrContext* swr = nullptr;
    if (!ConfigureSwr(frame, &swr, outputLayout, static_cast<int>(outputRate),
            AV_SAMPLE_FMT_FLTP, error)) {
        av_channel_layout_uninit(&outputLayout);
        return false;
    }
    const auto outputChannelCount = static_cast<std::uint32_t>(
        std::max(1, outputLayout.nb_channels));
    av_channel_layout_uninit(&outputLayout);

    const auto delay = swr_get_delay(swr, frame->sample_rate);
    const auto capacity64 = av_rescale_rnd(
        delay + frame->nb_samples, outputRate, frame->sample_rate, AV_ROUND_UP);
    if (capacity64 <= 0 || capacity64 > std::numeric_limits<int>::max()) {
        swr_free(&swr);
        error = "The module could not size the output buffer.";
        return false;
    }
    const auto capacity = static_cast<int>(capacity64);
    planes.assign(outputChannelCount, std::vector<float>(static_cast<std::size_t>(capacity)));
    std::vector<std::uint8_t*> destinations(outputChannelCount);
    for (std::uint32_t channel = 0; channel < outputChannelCount; ++channel)
        destinations[channel] = reinterpret_cast<std::uint8_t*>(planes[channel].data());
    const auto converted = swr_convert(swr, destinations.data(), capacity,
        const_cast<const std::uint8_t* const*>(frame->extended_data), frame->nb_samples);
    swr_free(&swr);
    if (converted < 0) {
        error = "The module's sample-rate converter failed.";
        planes.clear();
        return false;
    }
    for (auto& plane : planes) plane.resize(static_cast<std::size_t>(converted));
    frames = static_cast<std::uint32_t>(converted);
    channels = outputChannelCount;
    rate = outputRate;
    return frames > 0;
}

bool EnsurePcmConverter(Stream& stream, const AVFrame* frame, std::string& error) noexcept {
    if (frame == nullptr || frame->extended_data == nullptr || frame->nb_samples <= 0 ||
        frame->ch_layout.nb_channels <= 0 || frame->sample_rate <= 0) {
        error = "The decoder returned an empty or unconfigured frame.";
        return false;
    }
    AVChannelLayout outputLayout{};
    av_channel_layout_default(&outputLayout, static_cast<int>(stream.targetChannels));
    if (outputLayout.nb_channels <= 0) {
        error = "The module could not configure the output channel layout.";
        return false;
    }
    const bool sameConfiguration = stream.swrConfigured &&
        stream.swrInputFormat == frame->format &&
        stream.swrInputRate == frame->sample_rate &&
        stream.swrOutputRate == static_cast<int>(stream.targetRate) &&
        av_channel_layout_compare(&stream.swrInputLayout, &frame->ch_layout) == 0 &&
        av_channel_layout_compare(&stream.swrOutputLayout, &outputLayout) == 0;
    if (sameConfiguration) {
        av_channel_layout_uninit(&outputLayout);
        return true;
    }

    ResetPcmConverter(stream);
    if (!ConfigureSwr(frame, &stream.pcmSwr, outputLayout,
            static_cast<int>(stream.targetRate), AV_SAMPLE_FMT_FLTP, error)) {
        av_channel_layout_uninit(&outputLayout);
        return false;
    }
    if (av_channel_layout_copy(&stream.swrInputLayout, &frame->ch_layout) < 0 ||
        av_channel_layout_copy(&stream.swrOutputLayout, &outputLayout) < 0) {
        av_channel_layout_uninit(&outputLayout);
        error = "The module could not retain the sample-rate converter layout.";
        ResetPcmConverter(stream);
        return false;
    }
    av_channel_layout_uninit(&outputLayout);
    stream.swrInputFormat = frame->format;
    stream.swrInputRate = frame->sample_rate;
    stream.swrOutputRate = static_cast<int>(stream.targetRate);
    stream.swrConfigured = true;
    stream.swrFlushed = false;
    return true;
}

bool FlushV1Converter(Stream& stream, std::vector<std::vector<float>>& planes,
    std::uint32_t& frames, std::uint32_t& channels, std::string& error) noexcept;

bool ConvertV1Frame(Stream& stream, const AVFrame* frame,
    std::vector<std::vector<float>>& planes, std::uint32_t& frames,
    std::uint32_t& channels, std::string& error) noexcept {
    const bool converterChanged = stream.swrConfigured &&
        (stream.swrInputFormat != frame->format ||
         stream.swrInputRate != frame->sample_rate ||
         av_channel_layout_compare(&stream.swrInputLayout, &frame->ch_layout) != 0 ||
         stream.swrOutputRate != static_cast<int>(stream.targetRate));
    if (converterChanged) {
        std::vector<std::vector<float>> tail;
        std::uint32_t tailFrames = 0, tailChannels = 0;
        if (!FlushV1Converter(stream, tail, tailFrames, tailChannels, error)) return false;
        if (tailFrames != 0) {
            stream.pendingPcmPlanes = std::move(tail);
            stream.pendingPcmFrames = tailFrames;
        }
        ResetPcmConverter(stream);
    }
    if (!EnsurePcmConverter(stream, frame, error)) return false;
    if (!RetainFrameLayout(stream, frame->ch_layout,
            static_cast<std::uint32_t>(frame->ch_layout.nb_channels))) {
        error = "The module could not retain the decoded channel map.";
        return false;
    }
    stream.lastRate = static_cast<std::uint32_t>(frame->sample_rate);
    const auto delay = swr_get_delay(stream.pcmSwr, frame->sample_rate);
    const auto capacity64 = av_rescale_rnd(delay + frame->nb_samples,
        stream.targetRate, frame->sample_rate, AV_ROUND_UP);
    if (capacity64 <= 0 || capacity64 > std::numeric_limits<int>::max()) {
        error = "The module could not size the output buffer.";
        return false;
    }
    const auto capacity = static_cast<int>(capacity64);
    channels = stream.targetChannels;
    planes.assign(channels, std::vector<float>(static_cast<std::size_t>(capacity)));
    std::vector<std::uint8_t*> destinations(channels);
    for (std::uint32_t channel = 0; channel < channels; ++channel)
        destinations[channel] = reinterpret_cast<std::uint8_t*>(planes[channel].data());
    const auto converted = swr_convert(stream.pcmSwr, destinations.data(), capacity,
        const_cast<const std::uint8_t* const*>(frame->extended_data), frame->nb_samples);
    if (converted < 0) {
        error = "The module's sample-rate converter failed.";
        planes.clear();
        return false;
    }
    for (auto& plane : planes) plane.resize(static_cast<std::size_t>(converted));
    if (stream.pendingPcmFrames != 0) {
        const auto pending = stream.pendingPcmFrames;
        for (auto& plane : stream.pendingPcmPlanes)
            plane.resize(static_cast<std::size_t>(pending + converted));
        for (std::size_t channel = 0; channel < planes.size(); ++channel)
            std::copy(planes[channel].begin(), planes[channel].end(),
                stream.pendingPcmPlanes[channel].begin() + pending);
        planes = std::move(stream.pendingPcmPlanes);
        stream.pendingPcmPlanes.clear();
        stream.pendingPcmFrames = 0;
        frames = pending + static_cast<std::uint32_t>(converted);
    } else {
        frames = static_cast<std::uint32_t>(converted);
    }
    stream.swrFlushed = false;
    return true;
}

bool FlushV1Converter(Stream& stream, std::vector<std::vector<float>>& planes,
    std::uint32_t& frames, std::uint32_t& channels, std::string& error) noexcept {
    frames = 0;
    channels = stream.targetChannels;
    planes.clear();
    if (!stream.swrConfigured || stream.pcmSwr == nullptr || stream.swrFlushed) {
        stream.swrFlushed = true;
        return true;
    }
    const auto delay = swr_get_delay(stream.pcmSwr, stream.swrInputRate);
    const auto capacity64 = std::max<std::int64_t>(1,
        av_rescale_rnd(delay, stream.swrOutputRate, stream.swrInputRate, AV_ROUND_UP));
    if (capacity64 > std::numeric_limits<int>::max()) {
        error = "The module could not size the end-of-stream buffer.";
        return false;
    }
    const auto capacity = static_cast<int>(capacity64);
    planes.assign(channels, std::vector<float>(static_cast<std::size_t>(capacity)));
    std::vector<std::uint8_t*> destinations(channels);
    for (std::uint32_t channel = 0; channel < channels; ++channel)
        destinations[channel] = reinterpret_cast<std::uint8_t*>(planes[channel].data());
    const auto converted = swr_convert(stream.pcmSwr, destinations.data(), capacity,
        nullptr, 0);
    if (converted < 0) {
        error = "The module's sample-rate converter failed while draining.";
        planes.clear();
        return false;
    }
    for (auto& plane : planes) plane.resize(static_cast<std::size_t>(converted));
    frames = static_cast<std::uint32_t>(converted);
    if (converted == 0) stream.swrFlushed = true;
    return true;
}

bool AppendPlanes(std::vector<std::vector<float>>& destination,
    const std::vector<std::vector<float>>& source, const std::uint32_t frames,
    std::uint32_t& totalFrames, std::string& error) noexcept {
    if (frames == 0) return true;
    if (totalFrames > std::numeric_limits<std::uint32_t>::max() - frames) {
        error = "The module produced too many samples in one drain.";
        return false;
    }
    if (destination.empty()) destination.resize(source.size());
    if (destination.size() != source.size()) {
        error = "The module's output channel count changed while draining.";
        return false;
    }
    for (std::size_t channel = 0; channel < source.size(); ++channel)
        destination[channel].insert(destination[channel].end(),
            source[channel].begin(), source[channel].end());
    totalFrames += frames;
    return true;
}

bool OpenDecoder(Decoder& decoder, const std::int32_t codecId,
    const std::uint32_t sourceChannels, const std::uint32_t sourceRate,
    const AVChannelLayout* const sourceLayout,
    const std::uint8_t* extradata, const std::uint32_t extradataSize,
    std::string& error) noexcept {
    const auto* codec = avcodec_find_decoder(static_cast<AVCodecID>(codecId));
    if (codec == nullptr) {
        error = "The reference module has no FFmpeg decoder for this codec.";
        return false;
    }
    decoder.codec = avcodec_alloc_context3(codec);
    if (decoder.codec == nullptr) {
        error = "The module could not allocate a decoder context.";
        return false;
    }
    decoder.sourceChannels = sourceChannels;
    decoder.sourceRate = sourceRate;
    decoder.codec->sample_rate = static_cast<int>(sourceRate == 0 ? 48000 : sourceRate);
    if (sourceLayout != nullptr && sourceLayout->nb_channels > 0) {
        if (av_channel_layout_copy(&decoder.codec->ch_layout, sourceLayout) < 0) {
            error = "The module could not retain the source channel layout.";
            CloseDecoder(decoder);
            return false;
        }
    } else if (sourceChannels == 1 || sourceChannels == 2) {
        av_channel_layout_default(&decoder.codec->ch_layout, static_cast<int>(sourceChannels));
    }
    decoder.codec->pkt_timebase = AVRational{1, 10'000'000};
    if (extradata != nullptr && extradataSize > 0) {
        const auto padded = static_cast<std::size_t>(extradataSize) + AV_INPUT_BUFFER_PADDING_SIZE;
        decoder.codec->extradata = static_cast<std::uint8_t*>(av_mallocz(padded));
        if (decoder.codec->extradata == nullptr) {
            error = "The module could not copy the codec extradata.";
            CloseDecoder(decoder);
            return false;
        }
        std::memcpy(decoder.codec->extradata, extradata, extradataSize);
        decoder.codec->extradata_size = static_cast<int>(extradataSize);
    }
    if (avcodec_open2(decoder.codec, codec, nullptr) < 0) {
        error = "The FFmpeg decoder refused this stream.";
        CloseDecoder(decoder);
        return false;
    }
    return true;
}

bool PushDecoder(Decoder& decoder, const std::uint8_t* data, const std::uint32_t size,
    const std::int64_t position100ns, std::string& error) noexcept {
    if (decoder.codec == nullptr) {
        error = "The module stream is not open.";
        return false;
    }
    if (data == nullptr && size == 0) {
        if (decoder.draining || decoder.eof) return DrainDecoder(decoder);
        decoder.draining = true;
        const auto result = avcodec_send_packet(decoder.codec, nullptr);
        if (result < 0 && result != AVERROR_EOF) {
            error = "The decoder refused the drain packet.";
            return false;
        }
        return DrainDecoder(decoder);
    }
    if (data == nullptr || size == 0) {
        error = "An access unit must contain data; only a null zero-size packet drains.";
        return false;
    }
    AVPacket* packet = av_packet_alloc();
    if (packet == nullptr) {
        error = "The module could not allocate a packet.";
        return false;
    }
    if (av_new_packet(packet, static_cast<int>(size)) < 0) {
        av_packet_free(&packet);
        error = "The module could not allocate packet storage.";
        return false;
    }
    std::memcpy(packet->data, data, size);
    packet->pts = position100ns;
    packet->dts = position100ns;
    decoder.lastPosition100ns = position100ns;
    auto result = avcodec_send_packet(decoder.codec, packet);
    av_packet_free(&packet);
    if (result == AVERROR(EAGAIN)) {
        // The host's next access unit will resync; report a buffered input rather
        // than treating a full internal queue as a corrupt bitstream.
        if (!DrainDecoder(decoder)) {
            error = "The decoder failed while draining a full input queue.";
            return false;
        }
        return true;
    }
    if (result < 0 && result != AVERROR_EOF) {
        error = "The decoder rejected this access unit.";
        return false;
    }
    return DrainDecoder(decoder);
}

bool TakeFrame(Decoder& decoder, FramePtr& frame, std::string& error) noexcept {
    if (decoder.frames.empty()) {
        if (!DrainDecoder(decoder)) {
            error = "The decoder failed while reading a frame.";
            return false;
        }
    }
    if (decoder.frames.empty()) return false;
    frame = std::move(decoder.frames.front());
    decoder.frames.pop_front();
    return true;
}

bool FillV2Frame(Stream& stream, AVFrame* frame, FFF3FP_SIFrame& output,
    std::string& error) noexcept {
    const auto suppliedSize = output.size;
    constexpr auto frameElementsOffset = offsetof(FFF3FP_SIFrame, elements);
    constexpr auto elementBaseSize = offsetof(FFF3FP_SIElement, gainDb) + sizeof(float);
    if (suppliedSize < frameElementsOffset + elementBaseSize) {
        error = "The host supplied a truncated spatial frame buffer.";
        return false;
    }
    const auto writableSize = (std::min<std::size_t>)(suppliedSize, sizeof(FFF3FP_SIFrame));
    const auto elementSize = (suppliedSize - frameElementsOffset) / FFF3FP_SI_MAX_ELEMENTS;
    if (elementSize < elementBaseSize) {
        error = "The host supplied a truncated spatial element buffer.";
        return false;
    }
    const auto channels = static_cast<std::uint32_t>(
        frame->ch_layout.nb_channels > 0 ? frame->ch_layout.nb_channels
                                         : static_cast<int>(stream.sourceChannels));
    const auto rate = static_cast<std::uint32_t>(
        frame->sample_rate > 0 ? frame->sample_rate :
            (stream.decoder.codec != nullptr && stream.decoder.codec->sample_rate > 0
                ? stream.decoder.codec->sample_rate : static_cast<int>(stream.sourceRate)));
    if (channels == 0 || channels > kMaxChannels) {
        error = "The decoder produced an unsupported channel count.";
        return false;
    }
    AVChannelLayout fallbackLayout{};
    const AVChannelLayout* sourceLayout = frame->ch_layout.nb_channels > 0
        ? &frame->ch_layout : nullptr;
    if (sourceLayout == nullptr) {
        if (stream.sourceLayout.nb_channels > 0) {
            sourceLayout = &stream.sourceLayout;
        } else if (!MakeSourceLayout(channels, LayoutForChannels(channels), fallbackLayout)) {
            error = "The decoder did not provide a usable channel layout.";
            return false;
        } else {
            sourceLayout = &fallbackLayout;
        }
    }
    AVFrame adjustedFrame{};
    const AVFrame* conversionFrame = frame;
    if (frame->sample_rate <= 0 || frame->ch_layout.nb_channels <= 0) {
        adjustedFrame = *frame;
        adjustedFrame.sample_rate = static_cast<int>(rate);
        adjustedFrame.ch_layout = *sourceLayout;
        conversionFrame = &adjustedFrame;
    }
    std::uint32_t frames = 0, convertedChannels = 0, convertedRate = 0;
    if (!ConvertFrameToPlanar(conversionFrame, channels, rate, sourceLayout,
            stream.planes, frames, convertedChannels, convertedRate, error)) {
        av_channel_layout_uninit(&fallbackLayout);
        return false;
    }
    if (!RetainFrameLayout(stream, *sourceLayout, channels)) {
        av_channel_layout_uninit(&fallbackLayout);
        error = "The module could not retain the decoded channel map.";
        return false;
    }
    av_channel_layout_uninit(&fallbackLayout);
    stream.planePointers.clear();
    for (const auto& plane : stream.planes)
        stream.planePointers.push_back(plane.data());
    stream.lastChannels = convertedChannels;
    stream.lastRate = convertedRate;

    std::memset(&output, 0, writableSize);
    output.size = suppliedSize;
    output.version = FFF3FP_SI_API_VERSION;
    output.sampleRate = convertedRate;
    output.frames = frames;
    output.preSpatialized = FFF3FP_SI_PRE_NONE;
    output.elementCount = 1;
    output.position100ns = stream.position100ns;
    auto& element = output.elements[0];
    element.size = static_cast<std::uint32_t>((std::min<std::size_t>)(
        elementSize, sizeof(element)));
    element.version = FFF3FP_SI_API_VERSION;
    element.id = 1;
    element.type = FFF3FP_SI_ELEMENT_BED;
    element.channels = convertedChannels;
    element.layout = stream.lastLayout;
    element.bedPolicy = FFF3FP_SI_BED_DIRECT;
    element.frames = frames;
    element.planar = stream.planePointers.data();
    element.position[2] = 1.0f;
    element.width = 0.0f;
    element.divergence = 0.0f;
    element.gainDb = 0.0f;
    constexpr auto mapOffset = offsetof(FFF3FP_SIElement, channelMapCount);
    if (elementSize >= mapOffset + sizeof(element.channelMapCount)) {
        const auto mapCapacity = (std::min<std::size_t>)(FFF3FP_SI_MAX_CHANNELS,
            (elementSize - mapOffset - sizeof(element.channelMapCount)) / sizeof(std::uint32_t));
        element.channelMapCount = static_cast<std::uint32_t>((std::min)(
            stream.lastSourceLayout.nb_channels, static_cast<int>(mapCapacity)));
        for (std::uint32_t channel = 0; channel < element.channelMapCount; ++channel) {
            element.channelMap[channel] = SpeakerForAvChannel(
                av_channel_layout_channel_from_index(&stream.lastSourceLayout, channel));
        }
    }
    return true;
}

void FillV1Block(Stream& stream, const std::uint32_t frames,
    const std::uint32_t channels, FFF3FP_LSPcmBlock& output) noexcept {
    stream.pcmPointers.clear();
    for (const auto& plane : stream.pcmPlanes)
        stream.pcmPointers.push_back(plane.data());

    std::memset(&output, 0, sizeof(output));
    output.size = sizeof(output);
    output.version = FFF3FP_LS_API_VERSION;
    output.channels = stream.pcmPointers.empty() ? nullptr : stream.pcmPointers.data();
    output.channelCount = channels;
    output.frames = frames;
    output.sampleRate = frames == 0 ? 0 : stream.targetRate;
    output.route = stream.route;
    output.spatialProcessed = 1;
    output.loudnessApplied = 0;
    output.limiterApplied = 0;
    if (frames != 0 && !stream.outputTimelineValid) {
        stream.nextOutputPosition100ns = stream.position100ns;
        stream.outputTimelineValid = true;
    }
    output.position100ns = stream.outputTimelineValid
        ? stream.nextOutputPosition100ns : stream.position100ns;
    if (frames != 0) {
        stream.nextOutputPosition100ns += av_rescale(
            frames, 10'000'000, stream.targetRate);
    }
}

std::int32_t IsAuthorized(void*, std::int32_t codecId) noexcept {
    return ModuleAuthorized(codecId) ? 1 : 0;
}

std::int32_t OpenV2(void*, const FFF3FP_SIOpenDesc* desc, void** stream) noexcept {
    if (desc == nullptr || stream == nullptr || desc->version != FFF3FP_SI_API_VERSION ||
        desc->size < sizeof(FFF3FP_SIOpenDesc)) return FFF3FP_SI_INVALID_ARGUMENT;
    if (!IsSupportedCodec(desc->codecId)) return FFF3FP_SI_NOT_SUPPORTED;
    if (!ModuleAuthorized(desc->codecId)) return FFF3FP_SI_NOT_AUTHORIZED;
    auto state = std::make_unique<Stream>();
    state->sourceChannels = desc->sourceChannels;
    state->sourceRate = desc->sourceSampleRate;
    // The current host may only know a three-channel count and report 3.0 by
    // convention. Do not pin that guess into FFmpeg; let the coded stream or
    // decoded AVFrame distinguish FL/FR/FC from FL/FR/LFE.
    if (desc->sourceChannels <= 3)
        (void)MakeSourceLayout(desc->sourceChannels, desc->sourceLayout, state->sourceLayout);
    state->targetChannels = desc->outputChannels == 0 ? 2 : desc->outputChannels;
    state->targetRate = desc->outputSampleRate == 0 ? 48000 : desc->outputSampleRate;
    state->lastChannels = state->sourceChannels;
    state->lastRate = state->sourceRate;
    state->lastLayout = state->sourceLayout.nb_channels > 0
        ? LayoutForChannelLayout(state->sourceLayout, state->sourceChannels)
        : (desc->sourceChannels > 2 ? FFF3FP_SI_LAYOUT_CUSTOM
            : LayoutForChannels(desc->sourceChannels));
    std::string error;
    if (!OpenDecoder(state->decoder, desc->codecId, desc->sourceChannels,
            desc->sourceSampleRate, &state->sourceLayout,
            desc->extradata, desc->extradataSize, error)) {
        return FFF3FP_SI_DECODE_ERROR;
    }
    *stream = state.release();
    return FFF3FP_SI_OK;
}

std::int32_t PushV2(void* stream, const std::uint8_t* data, std::uint32_t size,
    std::int64_t position100ns, std::uint32_t flags) noexcept {
    if (stream == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    auto& state = *static_cast<Stream*>(stream);
    if ((flags & FFF3FP_SI_PACKET_FLUSH) != 0) {
        if (state.decoder.codec != nullptr) avcodec_flush_buffers(state.decoder.codec);
        ClearFrames(state.decoder);
        ResetPcmConverter(state);
        if (data == nullptr && size == 0) {
            state.position100ns = position100ns;
            return FFF3FP_SI_OK;
        }
    }
    state.position100ns = position100ns;
    std::string error;
    if (!PushDecoder(state.decoder, data, size, position100ns, error))
        return FFF3FP_SI_DECODE_ERROR;
    return FFF3FP_SI_OK;
}

std::int32_t ReadV2(void* stream, FFF3FP_SIFrame* frame) noexcept {
    if (stream == nullptr || frame == nullptr ||
        frame->version != FFF3FP_SI_API_VERSION ||
        frame->size < offsetof(FFF3FP_SIFrame, elements) +
            offsetof(FFF3FP_SIElement, gainDb) + sizeof(float))
        return FFF3FP_SI_INVALID_ARGUMENT;
    auto& state = *static_cast<Stream*>(stream);
    FramePtr decoded;
    std::string error;
    if (!TakeFrame(state.decoder, decoded, error)) {
        if (!error.empty()) return FFF3FP_SI_DECODE_ERROR;
        if (state.decoder.eof && state.decoder.frames.empty())
            return FFF3FP_SI_END_OF_STREAM;
        frame->frames = 0;
        frame->elementCount = 0;
        return FFF3FP_SI_NEED_MORE_INPUT;
    }
    if (!FillV2Frame(state, decoded.get(), *frame, error))
        return FFF3FP_SI_DECODE_ERROR;
    return FFF3FP_SI_OK;
}

std::int32_t SeekV2(void* stream, std::int64_t position100ns) noexcept {
    if (stream == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    auto& state = *static_cast<Stream*>(stream);
    if (state.decoder.codec != nullptr) avcodec_flush_buffers(state.decoder.codec);
    ClearFrames(state.decoder);
    ResetPcmConverter(state);
    state.position100ns = position100ns;
    return FFF3FP_SI_OK;
}

std::int32_t FlushV2(void* stream) noexcept {
    if (stream == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    auto& state = *static_cast<Stream*>(stream);
    if (state.decoder.codec != nullptr) avcodec_flush_buffers(state.decoder.codec);
    ClearFrames(state.decoder);
    ResetPcmConverter(state);
    return FFF3FP_SI_OK;
}

std::int32_t GetCapabilitiesV2(void* stream, std::uint32_t* flags) noexcept {
    if (stream == nullptr || flags == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    *flags = FFF3FP_SI_CAP_SCENE;
    return FFF3FP_SI_OK;
}

std::int32_t GetLatencyV2(void* stream, std::uint32_t* frames) noexcept {
    if (stream == nullptr || frames == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    const auto& state = *static_cast<Stream*>(stream);
    *frames = state.decoder.codec != nullptr
        ? static_cast<std::uint32_t>(std::max(0, state.decoder.codec->delay)) : 0;
    return FFF3FP_SI_OK;
}

std::int32_t GetSceneV2(void* stream, FFF3FP_SIScene* scene) noexcept {
    if (stream == nullptr || scene == nullptr || scene->version != FFF3FP_SI_API_VERSION ||
        scene->size < sizeof(FFF3FP_SIScene)) return FFF3FP_SI_INVALID_ARGUMENT;
    const auto& state = *static_cast<Stream*>(stream);
    std::memset(scene, 0, sizeof(*scene));
    scene->size = sizeof(*scene);
    scene->version = FFF3FP_SI_API_VERSION;
    std::snprintf(scene->inputName, sizeof(scene->inputName), "%s",
        "3FP Licensed Spatial Reference (LGPL bed)");
    scene->capabilities = FFF3FP_SI_CAP_SCENE;
    scene->elementCount = 1;
    auto& element = scene->elements[0];
    element.id = 1;
    element.type = FFF3FP_SI_ELEMENT_BED;
    element.channels = state.lastChannels != 0 ? state.lastChannels : state.sourceChannels;
    element.layout = state.lastLayout != FFF3FP_SI_LAYOUT_UNKNOWN
        ? state.lastLayout : LayoutForChannels(element.channels);
    element.position[2] = 1.0f;
    return FFF3FP_SI_OK;
}

void CloseV2(void* stream) noexcept {
    if (stream == nullptr) return;
    auto* state = static_cast<Stream*>(stream);
    CloseDecoder(state->decoder);
    delete state;
}

std::int32_t OpenV1(void*, const FFF3FP_LSStreamDesc* desc, void** stream) noexcept {
    if (desc == nullptr || stream == nullptr || desc->version != FFF3FP_LS_API_VERSION ||
        desc->size < sizeof(FFF3FP_LSStreamDesc)) return FFF3FP_LS_INVALID_ARGUMENT;
    if (!IsSupportedCodec(desc->codecId)) return FFF3FP_LS_NOT_SUPPORTED;
    if (!ModuleAuthorized(desc->codecId)) return FFF3FP_LS_NOT_AUTHORIZED;
    auto state = std::make_unique<Stream>();
    state->sourceChannels = desc->sourceChannels;
    state->sourceRate = desc->sampleRate;
    (void)MakeSourceLayout(desc->sourceChannels, FFF3FP_SI_LAYOUT_UNKNOWN,
        state->sourceLayout);
    state->targetChannels = desc->targetChannels == 0 ? 2 : desc->targetChannels;
    state->targetRate = desc->targetSampleRate == 0 ? 48000 : desc->targetSampleRate;
    state->route = desc->route;
    state->lastChannels = desc->sourceChannels;
    state->lastRate = desc->sampleRate;
    std::string error;
    if (!OpenDecoder(state->decoder, desc->codecId, desc->sourceChannels,
            desc->sampleRate,
            state->sourceLayout.nb_channels > 0 ? &state->sourceLayout : nullptr,
            desc->extradata, desc->extradataSize, error)) {
        return FFF3FP_LS_DECODE_ERROR;
    }
    *stream = state.release();
    return FFF3FP_LS_OK;
}

std::int32_t DecodeV1(void* stream, const std::uint8_t* data, std::uint32_t size,
    std::int64_t position100ns, FFF3FP_LSPcmBlock* block) noexcept {
    if (stream == nullptr || block == nullptr ||
        block->version != FFF3FP_LS_API_VERSION ||
        block->size < sizeof(FFF3FP_LSPcmBlock)) return FFF3FP_LS_INVALID_ARGUMENT;
    auto& state = *static_cast<Stream*>(stream);
    state.position100ns = position100ns;
    if (state.targetChannels == 0 || state.targetChannels > FFF3FP_LS_MAX_CHANNELS ||
        state.targetRate == 0) return FFF3FP_LS_INVALID_ARGUMENT;
    if ((data == nullptr) != (size == 0)) return FFF3FP_LS_INVALID_ARGUMENT;
    const bool draining = data == nullptr && size == 0;
    std::string error;
    if (!PushDecoder(state.decoder, data, size, position100ns, error))
        return FFF3FP_LS_DECODE_ERROR;

    state.pcmPlanes.clear();
    std::vector<std::vector<float>> convertedPlanes;
    std::uint32_t totalFrames = 0;
    std::uint32_t outputChannels = 0;
    std::uint32_t convertedFrames = 0;

    if (!draining) {
        FramePtr decoded;
        if (!TakeFrame(state.decoder, decoded, error)) {
            if (!error.empty()) return FFF3FP_LS_DECODE_ERROR;
            FillV1Block(state, 0, 0, *block);
            return FFF3FP_LS_OK;
        }
        const auto framePosition = decoded->best_effort_timestamp != AV_NOPTS_VALUE
            ? decoded->best_effort_timestamp : decoded->pts;
        if (framePosition != AV_NOPTS_VALUE) state.position100ns = framePosition;
        if (!ConvertV1Frame(state, decoded.get(), state.pcmPlanes,
                convertedFrames, outputChannels, error))
            return FFF3FP_LS_DECODE_ERROR;
        FillV1Block(state, convertedFrames, outputChannels, *block);
        return FFF3FP_LS_OK;
    }

    // The v1 host issues one null-input call at EOF. Consume all decoder tail
    // frames and repeatedly flush the persistent resampler within that call so
    // its final delayed samples are not lost.
    for (;;) {
        FramePtr decoded;
        if (!TakeFrame(state.decoder, decoded, error)) {
            if (!error.empty()) return FFF3FP_LS_DECODE_ERROR;
            break;
        }
        const auto framePosition = decoded->best_effort_timestamp != AV_NOPTS_VALUE
            ? decoded->best_effort_timestamp : decoded->pts;
        if (framePosition != AV_NOPTS_VALUE) state.position100ns = framePosition;
        if (!ConvertV1Frame(state, decoded.get(), convertedPlanes,
                convertedFrames, outputChannels, error) ||
            !AppendPlanes(state.pcmPlanes, convertedPlanes, convertedFrames,
                totalFrames, error)) return FFF3FP_LS_DECODE_ERROR;
    }
    if (state.decoder.eof) {
        while (!state.swrFlushed) {
            if (!FlushV1Converter(state, convertedPlanes, convertedFrames,
                    outputChannels, error) ||
                !AppendPlanes(state.pcmPlanes, convertedPlanes, convertedFrames,
                    totalFrames, error)) return FFF3FP_LS_DECODE_ERROR;
            if (convertedFrames == 0) break;
        }
    }
    FillV1Block(state, totalFrames,
        totalFrames == 0 ? 0 : state.targetChannels, *block);
    return FFF3FP_LS_OK;
}

std::int32_t SetParamV1(void*, const void*) noexcept {
    return FFF3FP_LS_NOT_SUPPORTED;
}

std::int32_t GetSceneV1(void* stream, FFF3FP_LSSceneInfo* info) noexcept {
    if (stream == nullptr || info == nullptr || info->version != FFF3FP_LS_API_VERSION ||
        info->size < sizeof(FFF3FP_LSSceneInfo)) return FFF3FP_LS_INVALID_ARGUMENT;
    const auto& state = *static_cast<Stream*>(stream);
    std::memset(info, 0, sizeof(*info));
    info->size = sizeof(*info);
    info->version = FFF3FP_LS_API_VERSION;
    info->elementCount = 1;
    info->elements[0].id = 1;
    info->elements[0].type = 0;
    info->elements[0].channels = state.lastChannels != 0
        ? state.lastChannels : state.sourceChannels;
    info->elements[0].minGainDb = 0.0f;
    info->elements[0].maxGainDb = 0.0f;
    info->elements[0].defaultGainDb = 0.0f;
    info->binaural = state.targetChannels == 2 ? 1u : 0u;
    info->headTracking = 0;
    info->latencyMilliseconds = 0.0f;
    return FFF3FP_LS_OK;
}

std::int32_t FlushV1(void* stream) noexcept {
    if (stream == nullptr) return FFF3FP_LS_INVALID_ARGUMENT;
    auto& state = *static_cast<Stream*>(stream);
    if (state.decoder.codec != nullptr) avcodec_flush_buffers(state.decoder.codec);
    ClearFrames(state.decoder);
    ResetPcmConverter(state);
    state.pendingPcmPlanes.clear();
    state.pendingPcmFrames = 0;
    state.outputTimelineValid = false;
    state.nextOutputPosition100ns = 0;
    return FFF3FP_LS_OK;
}

void CloseV1(void* stream) noexcept {
    if (stream == nullptr) return;
    auto* state = static_cast<Stream*>(stream);
    CloseDecoder(state->decoder);
    delete state;
}

void DestroyContext(void*) noexcept {}

const FFF3FP_SpatialInputApi kV2Api{
    sizeof(FFF3FP_SpatialInputApi),
    FFF3FP_SI_API_VERSION,
    nullptr,
    "3FP Licensed Spatial Reference",
    IsAuthorized,
    OpenV2,
    PushV2,
    ReadV2,
    SeekV2,
    FlushV2,
    GetCapabilitiesV2,
    GetLatencyV2,
    GetSceneV2,
    CloseV2,
    DestroyContext,
};

const FFF3FP_LicensedSpatialApi kV1Api{
    sizeof(FFF3FP_LicensedSpatialApi),
    FFF3FP_LS_API_VERSION,
    nullptr,
    "3FP Licensed Spatial Reference",
    IsAuthorized,
    OpenV1,
    DecodeV1,
    SetParamV1,
    GetSceneV1,
    FlushV1,
    CloseV1,
    DestroyContext,
};

} // namespace

extern "C" __declspec(dllexport) const FFF3FP_SpatialInputApi*
FFF3FP_GetSpatialInputApi(const std::uint32_t hostVersion) noexcept {
    return hostVersion == FFF3FP_SI_API_VERSION ? &kV2Api : nullptr;
}

extern "C" __declspec(dllexport) const FFF3FP_LicensedSpatialApi*
FFF3FP_GetLicensedSpatialApi(const std::uint32_t hostVersion) noexcept {
    return hostVersion == FFF3FP_LS_API_VERSION ? &kV1Api : nullptr;
}
