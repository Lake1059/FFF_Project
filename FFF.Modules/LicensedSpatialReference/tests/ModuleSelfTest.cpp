#include "3FP/Api/FFF.Player.LicensedSpatial.h"
#include "3FP/Api/FFF.Player.SpatialInput.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
}

#define NOMINMAX
#include <windows.h>

#include <algorithm>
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
    if (condition) {
        std::printf("PASS %s\n", label);
    } else {
        std::printf("FAIL %s\n", label);
        ++failures;
    }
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

void SetEnvironmentUtf8(const wchar_t* name, const std::string& value) {
    const auto wide = WideFromUtf8(value);
    SetEnvironmentVariableW(name, value.empty() ? nullptr : wide.c_str());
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

struct EncodedAc3 {
    std::vector<std::uint8_t> extradata;
    std::vector<std::vector<std::uint8_t>> packets;
};

void AppendPacket(EncodedAc3& output, const AVPacket* packet) {
    if (packet == nullptr || packet->data == nullptr || packet->size <= 0) return;
    output.packets.emplace_back(packet->data, packet->data + packet->size);
}

bool EncodeAc3(EncodedAc3& output, std::string& error,
    const AVChannelLayout* requestedLayout = nullptr) {
    const auto* codec = avcodec_find_encoder(AV_CODEC_ID_AC3);
    if (codec == nullptr) {
        error = "FFmpeg 没有 AC-3 编码器，无法生成模块自测素材。";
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
    if (requestedLayout != nullptr) {
        if (av_channel_layout_copy(&context->ch_layout, requestedLayout) < 0) {
            avcodec_free_context(&context);
            error = "无法复制 AC-3 测试声道布局。";
            return false;
        }
    } else {
        av_channel_layout_default(&context->ch_layout, 6);
    }
    if (avcodec_open2(context, codec, nullptr) < 0) {
        avcodec_free_context(&context);
        error = "AC-3 编码器打开失败。";
        return false;
    }
    if (context->extradata != nullptr && context->extradata_size > 0) {
        output.extradata.assign(context->extradata,
            context->extradata + context->extradata_size);
    }

    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) {
        avcodec_free_context(&context);
        error = "无法分配 AC-3 测试帧。";
        return false;
    }
    frame->nb_samples = context->frame_size > 0 ? context->frame_size : 1536;
    frame->format = context->sample_fmt;
    frame->sample_rate = context->sample_rate;
    av_channel_layout_copy(&frame->ch_layout, &context->ch_layout);
    if (av_frame_get_buffer(frame, 0) < 0) {
        av_frame_free(&frame);
        avcodec_free_context(&context);
        error = "无法分配 AC-3 测试帧缓冲。";
        return false;
    }

    for (int pass = 0; pass < 2; ++pass) {
        if (av_frame_make_writable(frame) < 0) {
            error = "AC-3 测试帧不可写。";
            break;
        }
        for (int channel = 0; channel < frame->ch_layout.nb_channels; ++channel) {
            auto* plane = reinterpret_cast<float*>(frame->extended_data[channel]);
            const auto frequency = 220.0 * (channel + 1);
            for (int sample = 0; sample < frame->nb_samples; ++sample) {
                const auto t = static_cast<double>(sample) / frame->sample_rate;
                plane[sample] = static_cast<float>(0.08 * std::sin(2.0 * Pi * frequency * t));
            }
        }
        if (avcodec_send_frame(context, frame) < 0) {
            error = "AC-3 编码器拒绝测试帧。";
            break;
        }
        for (;;) {
            AVPacket* packet = av_packet_alloc();
            if (packet == nullptr) break;
            const auto receive = avcodec_receive_packet(context, packet);
            if (receive == 0) {
                AppendPacket(output, packet);
            }
            av_packet_free(&packet);
            if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF) break;
            if (receive < 0) break;
        }
    }
    avcodec_send_frame(context, nullptr);
    for (;;) {
        AVPacket* packet = av_packet_alloc();
        if (packet == nullptr) break;
        const auto receive = avcodec_receive_packet(context, packet);
        if (receive == 0) {
            AppendPacket(output, packet);
        }
        av_packet_free(&packet);
        if (receive == AVERROR(EAGAIN) || receive == AVERROR_EOF) break;
        if (receive < 0) break;
    }
    av_frame_free(&frame);
    avcodec_free_context(&context);
    if (output.packets.empty()) {
        error = "AC-3 编码器没有输出码流。";
        return false;
    }
    return true;
}

void FillOpenV2(FFF3FP_SIOpenDesc& desc, const EncodedAc3& input,
    const std::uint32_t channels = 6,
    const std::uint32_t layout = FFF3FP_SI_LAYOUT_5_1) {
    desc = {};
    desc.size = sizeof(desc);
    desc.version = FFF3FP_SI_API_VERSION;
    desc.codecId = AV_CODEC_ID_AC3;
    desc.sourceSampleRate = 48000;
    desc.sourceChannels = channels;
    desc.sourceLayout = layout;
    desc.outputSampleRate = 48000;
    desc.outputChannels = channels;
    desc.outputLayout = layout;
    desc.extradata = input.extradata.empty() ? nullptr : input.extradata.data();
    desc.extradataSize = static_cast<std::uint32_t>(input.extradata.size());
}

void FillOpenV1(FFF3FP_LSStreamDesc& desc, const EncodedAc3& input,
    const std::uint32_t targetRate = 48000) {
    desc = {};
    desc.size = sizeof(desc);
    desc.version = FFF3FP_LS_API_VERSION;
    desc.codecId = AV_CODEC_ID_AC3;
    desc.sampleRate = 48000;
    desc.sourceChannels = 6;
    desc.targetChannels = 2;
    desc.targetSampleRate = targetRate;
    desc.route = FFF3FP_LS_ROUTE_PCM_BINAURAL;
    desc.extradata = input.extradata.empty() ? nullptr : input.extradata.data();
    desc.extradataSize = static_cast<std::uint32_t>(input.extradata.size());
}

bool TestV2(const FFF3FP_SpatialInputApi* api, const EncodedAc3& input) {
    FFF3FP_SIOpenDesc desc{};
    FillOpenV2(desc, input);
    void* stream = nullptr;
    if (api->open_stream(api->context, &desc, &stream) != FFF3FP_SI_OK || stream == nullptr) {
        std::printf("FAIL v2 open_stream\n");
        ++failures;
        return false;
    }
    std::uint32_t capabilities = 0;
    Check(api->get_capabilities(stream, &capabilities) == FFF3FP_SI_OK &&
        (capabilities & FFF3FP_SI_CAP_SCENE) != 0, "v2 capabilities");

    std::uint32_t totalFrames = 0;
    for (const auto& packet : input.packets) {
        const auto push = api->push_packet(stream, packet.data(),
            static_cast<std::uint32_t>(packet.size()), 0, 0);
        if (push != FFF3FP_SI_OK) {
            std::printf("FAIL v2 push_packet result=%d\n", push);
            ++failures;
            break;
        }
        FFF3FP_SIFrame frame{};
        frame.size = sizeof(frame);
        frame.version = FFF3FP_SI_API_VERSION;
        const auto read = api->read_frame(stream, &frame);
        if (read == FFF3FP_SI_NEED_MORE_INPUT || read == FFF3FP_SI_END_OF_STREAM) continue;
        if (read != FFF3FP_SI_OK) {
            std::printf("FAIL v2 read_frame result=%d\n", read);
            ++failures;
            break;
        }
        if (frame.frames == 0 || frame.elementCount < 1 || frame.elements[0].channels != 6 ||
            frame.elements[0].planar == nullptr || frame.elements[0].planar[0] == nullptr) {
            std::printf("FAIL v2 frame shape frames=%u elements=%u channels=%u\n",
                frame.frames, frame.elementCount, frame.elements[0].channels);
            ++failures;
            break;
        }
        const auto& map = frame.elements[0];
        const bool mapOk = map.channelMapCount == 6 &&
            map.channelMap[0] == FFF3FP_SI_SPEAKER_FRONT_LEFT &&
            map.channelMap[1] == FFF3FP_SI_SPEAKER_FRONT_RIGHT &&
            map.channelMap[2] == FFF3FP_SI_SPEAKER_FRONT_CENTER &&
            map.channelMap[3] == FFF3FP_SI_SPEAKER_LOW_FREQUENCY &&
            map.channelMap[4] == FFF3FP_SI_SPEAKER_SIDE_LEFT &&
            map.channelMap[5] == FFF3FP_SI_SPEAKER_SIDE_RIGHT;
        Check(mapOk, "v2 preserves decoded speaker map");
        if (!mapOk) break;
        float energy = 0.0f;
        for (std::uint32_t sample = 0; sample < std::min<std::uint32_t>(frame.frames, 256); ++sample)
            energy += std::fabs(frame.elements[0].planar[0][sample]);
        if (energy <= 0.0f) {
            std::printf("FAIL v2 frame is silent\n");
            ++failures;
            break;
        }
        totalFrames += frame.frames;
    }
    Check(totalFrames > 0, "v2 decoded a non-empty bed");
    api->close_stream(stream);
    return totalFrames > 0;
}

bool TestV2ThreeChannelLayout(const FFF3FP_SpatialInputApi* api,
    const std::uint32_t layoutId, const std::uint64_t channelMask,
    const std::uint32_t expectedThirdSpeaker, const char* label) {
    AVChannelLayout requestedLayout{};
    if (av_channel_layout_from_mask(&requestedLayout, channelMask) < 0) {
        Check(false, label);
        return false;
    }
    EncodedAc3 input;
    std::string error;
    const bool encoded = EncodeAc3(input, error, &requestedLayout);
    av_channel_layout_uninit(&requestedLayout);
    if (!encoded) {
        std::printf("FAIL %s fixture: %s\n", label, error.c_str());
        Check(false, label);
        return false;
    }

    FFF3FP_SIOpenDesc desc{};
    FillOpenV2(desc, input, 3, layoutId);
    void* stream = nullptr;
    if (api->open_stream(api->context, &desc, &stream) != FFF3FP_SI_OK || stream == nullptr) {
        Check(false, label);
        return false;
    }

    FFF3FP_SIScene scene{};
    scene.size = sizeof(scene);
    scene.version = FFF3FP_SI_API_VERSION;
    const bool sceneOk = api->get_scene(stream, &scene) == FFF3FP_SI_OK &&
        scene.elementCount == 1 && scene.elements[0].channels == 3 &&
        scene.elements[0].layout == layoutId;
    Check(sceneOk, label);

    bool frameOk = false;
    for (const auto& packet : input.packets) {
        if (api->push_packet(stream, packet.data(),
                static_cast<std::uint32_t>(packet.size()), 0, 0) != FFF3FP_SI_OK)
            break;
        FFF3FP_SIFrame frame{};
        frame.size = sizeof(frame);
        frame.version = FFF3FP_SI_API_VERSION;
        const auto read = api->read_frame(stream, &frame);
        if (read == FFF3FP_SI_NEED_MORE_INPUT || read == FFF3FP_SI_END_OF_STREAM)
            continue;
        if (read != FFF3FP_SI_OK || frame.frames == 0 || frame.elementCount != 1)
            break;
        const auto& element = frame.elements[0];
        frameOk = element.channels == 3 && element.layout == layoutId &&
            element.channelMapCount == 3 &&
            element.channelMap[0] == FFF3FP_SI_SPEAKER_FRONT_LEFT &&
            element.channelMap[1] == FFF3FP_SI_SPEAKER_FRONT_RIGHT &&
            element.channelMap[2] == expectedThirdSpeaker;
        break;
    }
    Check(frameOk, label);
    api->close_stream(stream);
    return sceneOk && frameOk;
}

bool TestV1(const FFF3FP_LicensedSpatialApi* api, const EncodedAc3& input) {
    FFF3FP_LSStreamDesc desc{};
    FillOpenV1(desc, input);
    void* stream = nullptr;
    if (api->open_stream(api->context, &desc, &stream) != FFF3FP_LS_OK || stream == nullptr) {
        std::printf("FAIL v1 open_stream\n");
        ++failures;
        return false;
    }
    FFF3FP_LSPcmBlock block{};
    block.size = sizeof(block);
    block.version = FFF3FP_LS_API_VERSION;
    const auto& packet = input.packets.front();
    const auto result = api->decode_render(stream, packet.data(),
        static_cast<std::uint32_t>(packet.size()), 0, &block);
    const bool ok = result == FFF3FP_LS_OK && block.frames > 0 && block.channelCount == 2 &&
        block.channels != nullptr && block.channels[0] != nullptr &&
        block.route == FFF3FP_LS_ROUTE_PCM_BINAURAL && block.spatialProcessed == 1;
    Check(ok, "v1 finished-PCM decode");
    if (!ok) {
        std::printf("v1 shape result=%d frames=%u channels=%u route=%u\n",
            result, block.frames, block.channelCount, block.route);
        ++failures;
    }
    api->close_stream(stream);
    return ok;
}

bool TestV1Resample(const FFF3FP_LicensedSpatialApi* api, const EncodedAc3& input) {
    FFF3FP_LSStreamDesc desc{};
    FillOpenV1(desc, input, 44100);
    void* stream = nullptr;
    if (api->open_stream(api->context, &desc, &stream) != FFF3FP_LS_OK || stream == nullptr) {
        Check(false, "v1 persistent resampler open");
        return false;
    }
    FFF3FP_LSPcmBlock block{};
    block.size = sizeof(block);
    block.version = FFF3FP_LS_API_VERSION;
    bool blocksOk = true;
    std::uint32_t firstFrames = 0;
    std::int64_t firstPosition = 0;
    std::int64_t secondPosition = 0;
    const auto packetCount = (std::min<std::size_t>)(input.packets.size(), 2);
    for (std::size_t index = 0; index < packetCount; ++index) {
        const auto& packet = input.packets[index];
        const auto result = api->decode_render(stream, packet.data(),
            static_cast<std::uint32_t>(packet.size()),
            static_cast<std::int64_t>(index) * 20'000'000, &block);
        blocksOk = blocksOk && result == FFF3FP_LS_OK && block.frames > 0 &&
            block.sampleRate == 44100 && block.channelCount == 2;
        if (index == 0) {
            firstFrames = block.frames;
            firstPosition = block.position100ns;
        } else {
            secondPosition = block.position100ns;
        }
    }
    Check(packetCount == 2 && blocksOk && firstFrames > 0,
        "v1 persistent resampler keeps nonzero 44.1k blocks");
    const auto expectedSecond = firstPosition + av_rescale(firstFrames, 10'000'000, 44100);
    Check(secondPosition >= expectedSecond - 2 && secondPosition <= expectedSecond + 2,
        "v1 persistent resampler keeps a continuous output timeline");

    const auto drain = api->decode_render(stream, nullptr, 0, 40'000'000, &block);
    const bool tail = drain == FFF3FP_LS_OK && block.sampleRate == 44100 && block.frames > 0;
    Check(tail, "v1 persistent resampler drains delayed tail");
    Check(!tail || block.position100ns >= secondPosition,
        "v1 resampler tail starts after prior output");
    const auto repeated = api->decode_render(stream, nullptr, 0, 40'000'000, &block);
    Check(repeated == FFF3FP_LS_OK && block.frames == 0,
        "v1 repeated EOF does not duplicate resampler tail");
    api->close_stream(stream);
    return blocksOk && secondPosition >= expectedSecond - 2 &&
        secondPosition <= expectedSecond + 2 && tail && repeated == FFF3FP_LS_OK && block.frames == 0;
}

bool TestV1FlushReset(const FFF3FP_LicensedSpatialApi* api, const EncodedAc3& input) {
    FFF3FP_LSStreamDesc desc{};
    FillOpenV1(desc, input);
    void* stream = nullptr;
    if (api->open_stream(api->context, &desc, &stream) != FFF3FP_LS_OK || stream == nullptr) {
        Check(false, "v1 flush reset open");
        return false;
    }
    FFF3FP_LSPcmBlock block{};
    block.size = sizeof(block);
    block.version = FFF3FP_LS_API_VERSION;
    const auto& packet = input.packets.front();
    const auto first = api->decode_render(stream, packet.data(),
        static_cast<std::uint32_t>(packet.size()), 0, &block);
    const bool firstOk = first == FFF3FP_LS_OK && block.frames > 0;
    Check(firstOk, "v1 flush reset initial decode");
    const auto flushed = api->flush(stream);
    Check(flushed == FFF3FP_LS_OK, "v1 flush resets decoder and resampler");
    const std::int64_t seekPosition = 50'000'000;
    const auto second = api->decode_render(stream, packet.data(),
        static_cast<std::uint32_t>(packet.size()), seekPosition, &block);
    const bool secondOk = second == FFF3FP_LS_OK && block.frames > 0 &&
        block.position100ns >= seekPosition - 2 &&
        block.position100ns <= seekPosition + 2;
    Check(secondOk, "v1 flush resets output timeline");
    api->close_stream(stream);
    return firstOk && flushed == FFF3FP_LS_OK && secondOk;
}

} // namespace

int main(int argc, char** argv) {
    const std::string modulePath = argc > 1 ? argv[1]
        : ExeDirectoryUtf8() + "\\FFF.Player.LicensedSpatial.dll";
    const std::string authStubPath = argc > 2 ? argv[2]
        : ExeDirectoryUtf8() + "\\FFF.LSAuthStub.dll";
    const std::string realAuthPath = argc > 3 ? argv[3] : "";
    const std::string authCodePath = argc > 4 ? argv[4] : "";

    const auto modulePathWide = WideFromUtf8(modulePath);
    HMODULE module = LoadLibraryW(modulePathWide.c_str());
    if (module == nullptr) {
        std::printf("FAIL LoadLibrary %s error=%lu\n", modulePath.c_str(), GetLastError());
        return 1;
    }
    auto getV2 = reinterpret_cast<FFF3FP_SIGetApiFn>(
        GetProcAddress(module, FFF3FP_SI_MODULE_ENTRY));
    auto getV1 = reinterpret_cast<FFF3FP_LSGetApiFn>(
        GetProcAddress(module, FFF3FP_LS_MODULE_ENTRY));
    if (getV2 == nullptr || getV1 == nullptr) {
        std::printf("FAIL module entry points\n");
        FreeLibrary(module);
        return 1;
    }
    const auto* v2 = getV2(FFF3FP_SI_API_VERSION);
    const auto* v1 = getV1(FFF3FP_LS_API_VERSION);
    Check(v2 != nullptr && v2->size == sizeof(FFF3FP_SpatialInputApi), "v2 ABI table");
    Check(v1 != nullptr && v1->size == sizeof(FFF3FP_LicensedSpatialApi), "v1 ABI table");
    if (v2 == nullptr || v1 == nullptr) {
        FreeLibrary(module);
        return 1;
    }

    EncodedAc3 input;
    std::string encodeError;
    if (!EncodeAc3(input, encodeError)) {
        std::printf("FAIL fixture: %s\n", encodeError.c_str());
        FreeLibrary(module);
        return 1;
    }

    // A missing entitlement module is a refusal, not a reason to allow the
    // codec: that is the whole point of moving the placeholder out.
    SetEnvironmentUtf8(L"FFF3FP_LS_AUTH_MODULE", authStubPath + ".missing");
    Check(v2->is_authorized(v2->context, AV_CODEC_ID_AAC) == 0,
        "AAC is not a licensed carrier");
    Check(v2->is_authorized(v2->context, AV_CODEC_ID_AC3) == 0,
        "missing V2 entitlement module refuses AC-3");
    FFF3FP_SIOpenDesc refusedDesc{};
    FillOpenV2(refusedDesc, input);
    void* refusedStream = nullptr;
    Check(v2->open_stream(v2->context, &refusedDesc, &refusedStream)
            == FFF3FP_SI_NOT_AUTHORIZED && refusedStream == nullptr,
        "v2 open refuses a missing entitlement module");
    FFF3FP_LSStreamDesc refusedV1Desc{};
    FillOpenV1(refusedV1Desc, input);
    void* refusedV1Stream = nullptr;
    Check(v1->open_stream(v1->context, &refusedV1Desc, &refusedV1Stream)
            == FFF3FP_LS_NOT_AUTHORIZED && refusedV1Stream == nullptr,
        "v1 open refuses a missing entitlement module");

    const auto stubWide = WideFromUtf8(authStubPath);
    if (GetFileAttributesW(stubWide.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::printf("FAIL auth stub missing: %s\n", authStubPath.c_str());
        FreeLibrary(module);
        return 1;
    }
    SetEnvironmentUtf8(L"FFF3FP_LS_AUTH_MODULE", authStubPath);

    SetEnvironmentVariableW(L"FFF3FP_LS_AUTH_STUB_STATUS", L"1");
    Check(v2->is_authorized(v2->context, AV_CODEC_ID_AC3) == 0,
        "V2 status 1 refuses AC-3");

    SetEnvironmentVariableW(L"FFF3FP_LS_AUTH_STUB_STATUS", L"2");
    Check(v2->is_authorized(v2->context, AV_CODEC_ID_AC3) != 0,
        "V2 status 2 authorizes AC-3");
    TestV2(v2, input);
    TestV2ThreeChannelLayout(v2, FFF3FP_SI_LAYOUT_3_0,
        AV_CH_FRONT_LEFT | AV_CH_FRONT_RIGHT | AV_CH_FRONT_CENTER,
        FFF3FP_SI_SPEAKER_FRONT_CENTER,
        "v2 preserves explicit 3.0 FL/FR/FC layout");
    TestV2ThreeChannelLayout(v2, FFF3FP_SI_LAYOUT_2_1,
        AV_CH_FRONT_LEFT | AV_CH_FRONT_RIGHT | AV_CH_LOW_FREQUENCY,
        FFF3FP_SI_SPEAKER_LOW_FREQUENCY,
        "v2 preserves explicit 2.1 FL/FR/LFE layout");
    TestV1(v1, input);
    TestV1Resample(v1, input);
    TestV1FlushReset(v1, input);

    // The deny hook stays useful as a gate test even when the entitlement
    // module says yes.
    SetEnvironmentVariableW(L"FFF3FP_LS_DENY_AUTH", L"1");
    Check(v2->is_authorized(v2->context, AV_CODEC_ID_AC3) == 0,
        "denied module reports NotAuthorized");
    FFF3FP_SIOpenDesc deniedDesc{};
    FillOpenV2(deniedDesc, input);
    void* deniedStream = nullptr;
    const auto deniedOpen = v2->open_stream(v2->context, &deniedDesc, &deniedStream);
    Check(deniedOpen == FFF3FP_SI_NOT_AUTHORIZED && deniedStream == nullptr,
        "v2 open refuses unauthorized module");
    FFF3FP_LSStreamDesc deniedV1Desc{};
    FillOpenV1(deniedV1Desc, input);
    void* deniedV1Stream = nullptr;
    Check(v1->open_stream(v1->context, &deniedV1Desc, &deniedV1Stream)
            == FFF3FP_LS_NOT_AUTHORIZED && deniedV1Stream == nullptr,
        "v1 open refuses unauthorized module");
    SetEnvironmentVariableW(L"FFF3FP_LS_DENY_AUTH", nullptr);
    SetEnvironmentVariableW(L"FFF3FP_LS_AUTH_STUB_STATUS", nullptr);

    // Optional on-machine interop: pass the real FFF.HDRdp.Test.dll as argv[3]
    // and, when the vault has not persisted the second segment, the vendor's
    // 22-character code file as argv[4]. The code itself is never printed. The
    // unlock and the playback happen in this process, which is the same shape
    // as the product flow: Authenticate, then open the carrier.
    if (!realAuthPath.empty()) {
        SetEnvironmentUtf8(L"FFF3FP_LS_AUTH_MODULE", realAuthPath);
        const auto realWide = WideFromUtf8(realAuthPath);
        HMODULE real = LoadLibraryW(realWide.c_str());
        if (real == nullptr) {
            std::printf("FAIL real entitlement module %s error=%lu\n",
                realAuthPath.c_str(), GetLastError());
            ++failures;
        } else {
            using StatusFn = std::uint32_t(__cdecl*)() noexcept;
            using AuthenticateFn = int(__cdecl*)(const char*) noexcept;
            if (!authCodePath.empty()) {
                const std::string code = ReadAuthCode(authCodePath);
                const auto authEntry = GetProcAddress(real,
                    "FFF_ColorTransformAuthenticate");
                if (code.empty() || authEntry == nullptr) {
                    std::printf("FAIL real V2 code file or Authenticate export\n");
                    ++failures;
                } else {
                    const auto authenticate =
                        reinterpret_cast<AuthenticateFn>(authEntry);
                    const int accepted = authenticate(code.c_str());
                    std::printf("INFO real V2 Authenticate result=%d\n", accepted);
                    Check(accepted != 0, "real V2 second segment accepted");
                }
            }
            const auto entry = GetProcAddress(real,
                "FFF_ColorTransformAuthorizationStatus");
            const std::uint32_t status = entry != nullptr
                ? reinterpret_cast<StatusFn>(entry)() : 0u;
            const bool authorized = status == 2u;
            std::printf("INFO real V2 entitlement status=%u\n", status);
            Check((v2->is_authorized(v2->context, AV_CODEC_ID_AC3) != 0)
                    == authorized,
                "module decision follows the real V2 entitlement");
            if (authorized) {
                TestV2(v2, input);
                TestV2ThreeChannelLayout(v2, FFF3FP_SI_LAYOUT_3_0,
                    AV_CH_FRONT_LEFT | AV_CH_FRONT_RIGHT | AV_CH_FRONT_CENTER,
                    FFF3FP_SI_SPEAKER_FRONT_CENTER,
                    "v2 preserves explicit 3.0 FL/FR/FC layout");
                TestV2ThreeChannelLayout(v2, FFF3FP_SI_LAYOUT_2_1,
                    AV_CH_FRONT_LEFT | AV_CH_FRONT_RIGHT | AV_CH_LOW_FREQUENCY,
                    FFF3FP_SI_SPEAKER_LOW_FREQUENCY,
                    "v2 preserves explicit 2.1 FL/FR/LFE layout");
                TestV1(v1, input);
                TestV1Resample(v1, input);
                TestV1FlushReset(v1, input);
            }
            FreeLibrary(real);
        }
    }

    SetEnvironmentVariableW(L"FFF3FP_LS_AUTH_MODULE", nullptr);
    FreeLibrary(module);
    std::printf("failures=%d\n", failures);
    return failures == 0 ? 0 : 1;
}
