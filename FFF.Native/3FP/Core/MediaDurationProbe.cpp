#include "pch.h"
#include <cerrno>
#include "3FP/Core/MediaDurationProbe.h"
#include "3FP/Core/MediaText.h"
#include "Shared/Ffmpeg/SharedFileInput.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
}

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {
using PlayerMediaText::CopyUtf8;
using PlayerMediaText::EscapeJson;
constexpr std::int64_t TicksPerSecond = 10'000'000;

// ---------------------------------------------------------------------------
// The duration rules below are verbatim copies of the ones PlayerSession.cpp
// keeps in its anonymous namespace (IsLoopAwareImageDemuxer / HasExtension /
// IsIncompleteDownloadName / EstimateDuration100ns / the growing-input branch
// of DoOpen). They are duplicated instead of shared on purpose: those helpers
// are session internals, and a listing-time probe must not link the whole
// playback session into a host that only wants a playlist column. DoOpen stays
// the authority; if a rule changes there it has to change here too, which is
// why each copy names its origin.
// ---------------------------------------------------------------------------

bool IsLoopAwareImageDemuxer(const AVInputFormat* inputFormat) noexcept {
    if (inputFormat == nullptr || inputFormat->name == nullptr) return false;
    const std::string_view name(inputFormat->name);
    return name == "gif" || name == "apng" || name == "webp_anim" || name == "jpegxl_anim";
}

bool HasExtension(const std::string_view path,
    const std::initializer_list<std::string_view> candidates) noexcept {
    const auto dot = path.find_last_of('.');
    if (dot == std::string_view::npos) return false;
    const auto extension = path.substr(dot + 1);
    for (const auto candidate : candidates) {
        if (std::equal(extension.begin(), extension.end(), candidate.begin(), candidate.end(),
            [](const char a, const char b) { return (a >= 'A' && a <= 'Z' ? a - 'A' + 'a' : a) == b; }))
            return true;
    }
    return false;
}

bool IsIncompleteDownloadName(const std::string_view path) noexcept {
    return HasExtension(path, {"xltd", "part", "crdownload", "download"});
}

std::int64_t EstimateDuration100ns(const AVFormatContext* format, bool* declared = nullptr) noexcept {
    if (declared) *declared = false;
    if (format == nullptr) return 0;
    if (format->duration > 0) {
        if (declared) *declared = true;
        return av_rescale(format->duration, 10, 1);
    }

    std::int64_t streamDuration = 0;
    std::int64_t streamBitRate = 0;
    for (unsigned index = 0; index < format->nb_streams; ++index) {
        const auto* stream = format->streams[index];
        const auto* parameters = stream->codecpar;
        if (parameters->codec_type != AVMEDIA_TYPE_VIDEO &&
            parameters->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        if ((stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) continue;

        if (stream->duration > 0 && stream->duration != AV_NOPTS_VALUE &&
            stream->time_base.num > 0 && stream->time_base.den > 0) {
            streamDuration = std::max(streamDuration,
                av_rescale_q(stream->duration, stream->time_base,
                    AVRational{1, static_cast<int>(TicksPerSecond)}));
        } else if (parameters->codec_type == AVMEDIA_TYPE_VIDEO && stream->nb_frames > 0) {
            const auto frameRate = stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0
                ? stream->avg_frame_rate : stream->r_frame_rate;
            if (frameRate.num > 0 && frameRate.den > 0) {
                streamDuration = std::max(streamDuration,
                    av_rescale_q(stream->nb_frames, av_inv_q(frameRate),
                        AVRational{1, static_cast<int>(TicksPerSecond)}));
            }
        }
        if (parameters->bit_rate > 0)
            streamBitRate += parameters->bit_rate;
    }
    if (streamDuration > 0) {
        if (declared) *declared = true;
        return streamDuration;
    }

    const auto fileSize = format->pb == nullptr ? 0 : avio_size(format->pb);
    const auto bitRate = format->bit_rate > 0 ? format->bit_rate : streamBitRate;
    if (fileSize <= 0 || bitRate <= 0) return 0;
    return av_rescale(fileSize, 8 * TicksPerSecond, bitRate);
}

// Container start time in seconds, mirroring the top-level startTimeSeconds of
// FFF3FP_ProbeSubtitleStreams (only AV_NOPTS_VALUE maps to zero).
std::string FfmpegResultSeconds(const AVFormatContext* format) {
    const auto startSeconds = format->start_time == AV_NOPTS_VALUE
        ? 0.0 : static_cast<double>(format->start_time) / static_cast<double>(AV_TIME_BASE);
    std::ostringstream value;
    value << std::fixed << std::setprecision(6) << startSeconds;
    return value.str();
}

}  // namespace

FFFResult ProbeMediaDuration(const char* localPathUtf8, char* outputUtf8,
    const std::uint32_t outputSize, std::uint32_t* requiredSize) noexcept {
    if (localPathUtf8 == nullptr || *localPathUtf8 == '\0') return FFFResult::InvalidArgument;
    AVFormatContext* format = nullptr;
    std::unique_ptr<SharedFileInput> sharedInput;
    // Same ownership notes as ProbeSubtitleStreams: avformat_close_input only
    // frees the context when it fails, and the CUSTOM_IO close leaves the
    // AVIOContext to sharedInput, which is released after the demuxer is done.
    const auto cleanup = [&] {
        if (format != nullptr) avformat_close_input(&format);
        sharedInput.reset();
    };
    try {
        std::string openError;
        sharedInput = SharedFileInput::Open(localPathUtf8, openError);
        if (sharedInput == nullptr) return FFFResult::FfmpegFailure;
        format = avformat_alloc_context();
        if (format == nullptr) {
            cleanup();
            return FFFResult::NativeFailure;
        }
        format->pb = sharedInput->Context();
        format->flags |= AVFMT_FLAG_CUSTOM_IO;
        // Duration comes from the already-open source; a nested protocol or
        // file: reference must not be followed while listing a playlist.
        format->io_open = [](AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) -> int {
            return AVERROR(EPERM);
        };
        AVDictionary* options = nullptr;
        av_dict_set(&options, "protocol_whitelist", "file,crypto,data", 0);
        av_dict_set(&options, "protocol_blacklist", "http,https,tcp,tls,udp,rtp,rtsp,srt,rist,ftp,ssh", 0);
        auto result = avformat_open_input(&format, localPathUtf8, nullptr, &options);
        av_dict_free(&options);
        if (result < 0) {
            cleanup();
            return FFFResult::FfmpegFailure;
        }
        result = avformat_find_stream_info(format, nullptr);
        if (result < 0) {
            cleanup();
            return FFFResult::FfmpegFailure;
        }

        const auto formatName = format->iformat && format->iformat->name ? format->iformat->name : "";
        const auto formatLongName = format->iformat && format->iformat->long_name ?
            format->iformat->long_name : "";
        const auto loopAware = IsLoopAwareImageDemuxer(format->iformat);
        const std::string path(localPathUtf8);
        const auto matroska = format->iformat && format->iformat->name &&
            std::string_view(format->iformat->name).find("matroska") != std::string_view::npos;
        const auto growing = matroska &&
            (IsIncompleteDownloadName(path) || sharedInput->HasWriter());
        bool declared = false;
        auto ticks = loopAware ? 0 : EstimateDuration100ns(format, &declared);
        // DoOpen zeroes a growing input's estimate so a playlist cannot grow a
        // fake total out of a bit-rate guess; only the rules above decide this.
        if (growing && !declared) ticks = 0;
        const auto known = declared;

        std::ostringstream json;
        json << "{\"format\":\"" << EscapeJson(formatName)
             << "\",\"formatLongName\":\"" << EscapeJson(formatLongName)
             << "\",\"startTimeSeconds\":" << FfmpegResultSeconds(format)
             << ",\"duration100ns\":" << ticks
             << ",\"durationKnown\":" << (known ? "true" : "false")
             << ",\"durationSeconds\":" << std::fixed << std::setprecision(6)
             << (static_cast<double>(ticks) / static_cast<double>(TicksPerSecond))
             << ",\"loopAwareImage\":" << (loopAware ? "true" : "false")
             << ",\"growingInput\":" << (growing ? "true" : "false") << "}";
        auto output = json.str();
        cleanup();
        return CopyUtf8(output, outputUtf8, outputSize, requiredSize);
    } catch (...) {
        cleanup();
        return FFFResult::NativeFailure;
    }
}