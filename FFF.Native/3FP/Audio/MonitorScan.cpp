#include "pch.h"
#include "3FP/Api/FFF.Player.MonitorScan.h"
#include "3FP/Spatial/LoudnessMeter.h"
#include "3FP/Spatial/SpatialEngine.h"
#include "3FP/Audio/IamfAudioDecoder.h"
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libswresample/swresample.h>
}
#include <array>
#include <cmath>
#include <filesystem>
#include <cwchar>
#include <limits>
#include <string_view>

namespace {
static_assert(sizeof(FFFScanRecord) == 48, "x64 managed scan ABI");
using Kind = FFFScanKind;
using namespace FFFPlayer::Spatial;
std::atomic_flag busy = ATOMIC_FLAG_INIT;
struct WorkerScope {
    int priority = GetThreadPriority(GetCurrentThread());
    WorkerScope() {
        if (priority > THREAD_PRIORITY_BELOW_NORMAL && priority != THREAD_PRIORITY_ERROR_RETURN)
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    }
    ~WorkerScope() {
        if (priority > THREAD_PRIORITY_BELOW_NORMAL && priority != THREAD_PRIORITY_ERROR_RETURN)
            SetThreadPriority(GetCurrentThread(), priority);
        busy.clear();
    }
};

struct Scan {
    int stream;
    double from, until, peak, quiet, duration, loud;
    FFFScanCallback callback;
    void* context;
    std::atomic_bool cancelled{false};
    AVFormatContext* format = nullptr;
    AVIOContext* file = nullptr;
    AVCodecContext* decoder = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    SwrContext* convert = nullptr;
    AVChannelLayout layout{};
    int rate = 0, sampleFormat = -1;
    double first = -1, cursor = 0, nextProgress = 0, estimate = 0;
    std::int64_t measured = 0;
    bool havePts = false, finished = false, inferred = false, gaps = false, segmentPending = false;
    SpatialRenderBuffer pcm, window;
    LoudnessMeter meter;
    int filled = 0, left = -1, right = -1;
    double windowStart = 0, lastSampleEnd = 0;
    struct Run { bool active = false; double start = 0, stop = 0, extreme = 0; };
    Run tp, silence, high, phase;

    ~Scan() {
        av_channel_layout_uninit(&layout);
        swr_free(&convert);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&decoder);
        avformat_close_input(&format);
        avio_closep(&file);
    }
    static int interrupt(void* opaque) noexcept {
        auto& self = *static_cast<Scan*>(opaque);
        const FFFScanRecord poll{Kind::Poll, -1, 0, 0, 0, 0, nullptr};
        if (!self.cancelled && self.callback(self.context, &poll)) self.cancelled = true;
        return self.cancelled ? 1 : 0;
    }
    void poll() { if (interrupt(this)) throw FFFResult::InvalidState; }
    void emit(Kind kind, double a, double b, double value, double threshold, const char* text = nullptr) {
        const FFFScanRecord record{kind, stream, a, b, value, threshold, text};
        if (cancelled || callback(context, &record)) throw FFFResult::InvalidState;
    }
    [[noreturn]] void fail(const char* reason, int code = 0) {
        poll();
        const FFFScanRecord record{Kind::Error, code, 0, 0, 0, 0, reason};
        callback(context, &record);
        throw code < 0 ? FFFResult::FfmpegFailure : FFFResult::NotSupported;
    }
    void check(int rc, const char* reason) { if (rc < 0) fail(reason, rc); }
    void validateLocal(const wchar_t* path) {
        poll();
        // Only ordinary local drive paths. Do not give a playlist, manifest,
        // external MOV reference etc. permission to open another resource.
        if (wcslen(path) < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/') ||
            wcschr(path + 2, L':')) fail("仅支持本地磁盘文件");
        const wchar_t root[] = {path[0], L':', L'\\', 0};
        const auto type = GetDriveTypeW(root);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_RAMDISK)
            fail("不支持网络、直播或不可重开的来源");
        const auto attr = GetFileAttributesW(path);
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) fail("文件不存在或不可读");
    }
    bool rawIamf(const wchar_t* path) {
        validateLocal(path);
        struct FileScope {
            HANDLE handle;
            ~FileScope() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
        } file{CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
        if (file.handle == INVALID_HANDLE_VALUE) fail("文件无法只读打开");
        std::array<std::uint8_t, 32> bytes{};
        DWORD count = 0;
        if (!ReadFile(file.handle, bytes.data(), static_cast<DWORD>(bytes.size()), &count, nullptr)) fail("文件读取失败");
        poll();
        // The sequence header is mandatory at byte zero. Inspect its magic,
        // never a filename extension or a demuxed dependent audio substream.
        if (count < 8 || (bytes[0] >> 3) != 31 || (bytes[0] & 7) != 0) return false;
        std::size_t pos = 1;
        for (unsigned i = 0; i < 8 && pos < count; ++i) {
            const auto byte = bytes[pos++];
            if (!(byte & 0x80))
                return pos + 6 <= count && std::string_view(reinterpret_cast<const char*>(bytes.data() + pos), 4) == "iamf";
        }
        return false;
    }
    void open(const wchar_t* path) {
        validateLocal(path);
        const auto utf8 = std::filesystem::path(path).u8string();
        const auto url = std::string("file:") + reinterpret_cast<const char*>(utf8.c_str());
        AVIOInterruptCB stop{interrupt, this};
        check(avio_open2(&file, url.c_str(), AVIO_FLAG_READ, &stop, nullptr), "无法只读打开文件");
        if (!(file->seekable & AVIO_SEEKABLE_NORMAL)) fail("来源不可定位");
        format = avformat_alloc_context();
        if (!format) throw std::bad_alloc();
        format->pb = file;
        format->flags |= AVFMT_FLAG_CUSTOM_IO;
        format->interrupt_callback = stop;
        format->io_open = [](AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) { return AVERROR(EACCES); };
        check(avformat_open_input(&format, url.c_str(), nullptr, nullptr), "容器无法打开或需要外部资源");
        check(avformat_find_stream_info(format, nullptr), "无法读取流信息");
        for (unsigned i = 0; i < format->nb_stream_groups; ++i)
            if (format->stream_groups[i]->type == AV_STREAM_GROUP_PARAMS_IAMF_MIX_PRESENTATION)
                fail("IAMF 呈现需独立混音，不能用单条子流替代节目");
        estimate = format->duration > 0 ? double(format->duration) / AV_TIME_BASE : 0;
        if (stream == -2) {
            bool any = false;
            for (unsigned i = 0; i < format->nb_streams; ++i) {
                const auto* s = format->streams[i];
                const auto* p = s->codecpar;
                if (p->codec_type != AVMEDIA_TYPE_AUDIO) continue;
                any = true;
                const auto* lang = av_dict_get(s->metadata, "language", nullptr, 0);
                std::string label = avcodec_get_name(p->codec_id);
                if (lang) label += std::string(" · ") + lang->value;
                stream = s->index;
                emit(Kind::Track, 0, estimate, p->sample_rate, p->ch_layout.nb_channels, label.c_str());
            }
            if (!any) fail("文件中没有音轨");
            return;
        }
        if (stream == -1) stream = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (stream < 0 || unsigned(stream) >= format->nb_streams ||
            format->streams[stream]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) fail("指定音轨不存在");
        auto* s = format->streams[stream];
        auto* codec = avcodec_find_decoder(s->codecpar->codec_id);
        if (!codec) fail("配套解码器不支持此音轨");
        decoder = avcodec_alloc_context3(codec);
        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (!decoder || !packet || !frame) throw std::bad_alloc();
        check(avcodec_parameters_to_context(decoder, s->codecpar), "音轨参数错误");
        decoder->pkt_timebase = s->time_base;
        decoder->thread_count = 1;
        check(avcodec_open2(decoder, codec, nullptr), "音轨解码器打开失败");
    }
    void configure() {
        rate = frame->sample_rate;
        sampleFormat = frame->format;
        const auto n = frame->ch_layout.nb_channels;
        if (rate < 8000 || rate > 768000 || n < 1 || n > 64) fail("采样率或声道数不受支持");
        check(av_channel_layout_copy(&layout, &frame->ch_layout), "无法复制声道布局");
        if (layout.order == AV_CHANNEL_ORDER_UNSPEC) {
            if (n > 2) fail("多声道缺少布局，无法确定响度权重");
            av_channel_layout_default(&layout, n);
        }
        if (layout.order == AV_CHANNEL_ORDER_AMBISONIC) fail("HOA 需先解码为扬声器节目");
        configureMeter();
        check(swr_alloc_set_opts2(&convert, &layout, AV_SAMPLE_FMT_FLTP, rate, &layout,
            static_cast<AVSampleFormat>(sampleFormat), rate, 0, nullptr), "无法配置浮点转换");
        check(swr_init(convert), "无法初始化浮点转换");
    }
    void configureMeter() {
        const auto n = layout.nb_channels;
        std::vector<float> weights(n, 1.0f);
        for (int i = 0; i < n; ++i) {
            switch (av_channel_layout_channel_from_index(&layout, i)) {
            case AV_CHAN_FRONT_LEFT: left = i; break;
            case AV_CHAN_FRONT_RIGHT: right = i; break;
            case AV_CHAN_LOW_FREQUENCY: case AV_CHAN_LOW_FREQUENCY_2: weights[i] = 0; break;
            case AV_CHAN_SIDE_LEFT: case AV_CHAN_SIDE_RIGHT:
            case AV_CHAN_BACK_LEFT: case AV_CHAN_BACK_RIGHT: case AV_CHAN_BACK_CENTER: weights[i] = 1.41f; break;
            case AV_CHAN_NONE: case AV_CHAN_UNKNOWN: case AV_CHAN_UNUSED: fail("无法确定声道权重");
            default: break;
            }
        }
        meter.Configure(rate, weights);
        window.Resize(n, rate / 10);
        char name[256]{};
        av_channel_layout_describe(&layout, name, sizeof(name));
        emit(Kind::Format, from, until, rate, n, name);
    }

    // One state machine per rule. 100 ms windows, release hysteresis; no
    // historical PCM/event list in the scanner. A partial last window counts
    // for its actual duration, never as another complete loudness block.
    void rule(Run& run, Kind kind, double value, double threshold, double hysteresis,
              double minimum, double stop, bool valid = true) {
        const bool below = kind == Kind::Silence || kind == Kind::Phase;
        const double delta = (value - threshold) * (below ? -1 : 1);
        if (valid && (delta > 0 || (run.active && delta >= -hysteresis))) {
            if (!run.active) run = {true, windowStart, stop, value};
            run.stop = stop;
            run.extreme = below ? std::min(run.extreme, value) : std::max(run.extreme, value);
        } else if (run.active) {
            if (run.stop - run.start + 1e-7 >= minimum)
                emit(kind, run.start, run.stop, run.extreme, threshold);
            run.active = false;
        }
    }
    void closeRuns() {
        rule(tp, Kind::Peak, 0, peak, 0, 0, 0, false);
        rule(silence, Kind::Silence, 0, quiet, 0, duration, 0, false);
        rule(high, Kind::Loud, 0, loud, 0, 0, 0, false);
        rule(phase, Kind::Phase, 0, -0.5, 0, 0.5, 0, false);
    }
    void measure() {
        if (!filled) return;
        poll();
        window.Resize(layout.nb_channels, filled);
        double amplitude = 0, xx = 0, yy = 0, xy = 0;
        for (int c = 0; c < layout.nb_channels; ++c) {
            const auto* p = window.Plane(c);
            for (int i = 0; i < filled; ++i) {
                if (!std::isfinite(p[i])) fail("音轨含无效浮点样本");
                amplitude = std::max(amplitude, std::abs(double(p[i])));
            }
        }
        if (left >= 0 && right >= 0) {
            for (int i = 0; i < filled; ++i) {
                const double x = window.Plane(left)[i], y = window.Plane(right)[i];
                xx += x*x; yy += y*y; xy += x*y;
            }
        }
        meter.Process(window);
        segmentPending = true;
        measured += filled;
        const auto snap = meter.Snapshot();
        const auto stop = windowStart + double(filled) / rate;
        lastSampleEnd = stop;
        rule(tp, Kind::Peak, snap.truePeakDbtp, peak, 0.2, 0, stop);
        rule(silence, Kind::Silence, 20 * std::log10(std::max(1e-6, amplitude)), quiet, 1, duration, stop);
        rule(high, Kind::Loud, snap.momentaryLufs, loud, 0.5, 0, stop, snap.valid);
        const bool audible = std::min(xx, yy) > filled * 1e-6;
        rule(phase, Kind::Phase, audible ? xy / std::sqrt(xx * yy) : 0, -0.5, 0.1, 0.5, stop, audible);
        filled = 0;
        window.Resize(layout.nb_channels, rate / 10);
    }
    void finishSegment() {
        measure();
        if (segmentPending) {
            meter.FlushTruePeak();
            rule(tp, Kind::Peak, meter.Snapshot().truePeakDbtp, peak, 0.2, 0, lastSampleEnd);
            segmentPending = false;
        }
        closeRuns();
    }
    void consume() {
        if (!rate) configure();
        if (rate != frame->sample_rate || sampleFormat != frame->format ||
            layout.nb_channels != frame->ch_layout.nb_channels ||
            (frame->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC && av_channel_layout_compare(&layout, &frame->ch_layout)))
            fail("区间内音频格式变化，请分段检查");
        if (frame->flags & AV_FRAME_FLAG_CORRUPT || frame->decode_error_flags) fail("解码报告损坏的音频帧");
        const auto* s = format->streams[stream];
        const auto ts = frame->best_effort_timestamp;
        const double tick = av_q2d(s->time_base);
        const double origin = format->start_time == AV_NOPTS_VALUE ? 0 : double(format->start_time) / AV_TIME_BASE;
        double start = cursor;
        if (ts != AV_NOPTS_VALUE) start = ts * tick - origin;
        else inferred = true;
        const double tolerance = std::max(1.1 * tick, 2.0 / rate);
        if (havePts && std::abs(start - cursor) <= tolerance) start = cursor;
        if (start < cursor && havePts) fail("音轨时间戳回退，无法可靠定位");
        if (start > cursor + tolerance && start > from) {
            const double a = std::max(from, cursor), b = until ? std::min(start, until) : start;
            if (b > a) {
                finishSegment();
                meter.StartSegment();
                gaps = true;
                emit(Kind::Gap, a, b, b - a, tolerance);
            }
        }
        havePts = true;
        cursor = start + double(frame->nb_samples) / rate;
        if (cursor >= nextProgress) {
            emit(Kind::Progress, cursor, until ? until : estimate, 0, 0);
            nextProgress = cursor + 1;
        }
        if (until && cursor >= until - 1e-10) finished = true;
        if (cursor <= from || (until && start >= until)) return;
        auto cut = [&](double t) { return int(std::clamp(std::ceil((t - start) * rate - 1e-5), 0.0, double(frame->nb_samples))); };
        int pos = cut(from);
        const int end = until ? cut(until) : frame->nb_samples;
        if (pos >= end) return;
        if (first < 0) first = start + double(pos) / rate;
        pcm.Resize(layout.nb_channels, frame->nb_samples);
        std::array<uint8_t*,64> out{};
        std::array<const uint8_t*,64> in{};
        for (int i = 0; i < layout.nb_channels; ++i) {
            out[i] = reinterpret_cast<uint8_t*>(pcm.Plane(i));
            if (!i || av_sample_fmt_is_planar(static_cast<AVSampleFormat>(sampleFormat))) in[i] = frame->extended_data[i];
        }
        // Same layout and rate, only sample format conversion: no SWR delay.
        if (swr_convert(convert, out.data(), frame->nb_samples, in.data(), frame->nb_samples) != frame->nb_samples)
            fail("浮点格式转换样本数异常");
        consumePcm(start, pos, end);
    }
    void consumePcm(const double start, int pos, const int end) {
        while (pos < end) {
            if (!filled) windowStart = start + double(pos) / rate;
            const int count = std::min(end - pos, rate / 10 - filled);
            for (int c = 0; c < layout.nb_channels; ++c)
                std::copy_n(pcm.Plane(c) + pos, count, window.Plane(c) + filled);
            filled += count; pos += count;
            if (filled == rate / 10) measure();
        }
    }
    void decode(AVPacket* input) {
        check(avcodec_send_packet(decoder, input), "无法提交音频包");
        while (!finished) {
            poll();
            const int rc = avcodec_receive_frame(decoder, frame);
            if (rc == AVERROR_EOF || rc == AVERROR(EAGAIN)) break;
            check(rc, "音频解码失败");
            consume();
            av_frame_unref(frame);
        }
    }
    void consumeReference(const SpatialFrame& source) {
        poll();
        if (finished) return;
        std::string error;
        if (!SpatialEngine::RenderProgrammeReference(source, pcm, error, true)) fail(error.c_str());
        // Only the explicit decoder postprocessor tail may lack element PCM.
        // It is outside the source-domain Programme and adds no coverage.
        if (source.decoderPostProcessTail && source.elements.empty()) return;
        if (source.preSpatialized != PreSpatializedMode::None || pcm.Channels() != 12 ||
            !source.frames || pcm.Frames() != source.frames || source.pts < 0)
            fail("IAMF 节目参考帧的布局、样本数或时间戳无效");
        if (!rate) {
            rate = static_cast<int>(source.sampleRate);
            if (rate < 8000 || rate > 768000) fail("IAMF 节目采样率不受支持");
            // SpatialEngine's reference order is FL FR FC LFE BL BR SL SR
            // TFL TFR TBL TBR, exactly FFmpeg's native 7.1.4 order.
            check(av_channel_layout_from_string(&layout, "7.1.4"), "无法配置节目参考声道布局");
            configureMeter();
        }
        if (source.sampleRate != static_cast<std::uint32_t>(rate))
            fail("区间内 IAMF 节目采样率变化，请分段检查");
        double start = double(source.pts) / 10'000'000;
        const double tolerance = 2.0 / rate;
        if (havePts && std::abs(start - cursor) <= tolerance) start = cursor;
        if (havePts && start < cursor) fail("IAMF 节目时间戳回退，无法可靠定位");
        if (start > cursor + tolerance && start > from) {
            const double a = std::max(from, cursor), b = until ? std::min(start, until) : start;
            if (b > a) {
                finishSegment();
                meter.StartSegment();
                gaps = true;
                emit(Kind::Gap, a, b, b - a, tolerance);
            }
        }
        havePts = true;
        cursor = start + double(source.frames) / rate;
        if (cursor >= nextProgress) {
            emit(Kind::Progress, cursor, until, 0, 0);
            nextProgress = cursor + 1;
        }
        if (until && cursor >= until - 1e-10) finished = true;
        if (cursor <= from || (until && start >= until)) return;
        const auto cut = [&](double time) {
            return static_cast<int>(std::clamp(std::ceil((time - start) * rate - 1e-5),
                0.0, double(source.frames)));
        };
        const int pos = cut(from), end = until ? cut(until) : static_cast<int>(source.frames);
        if (pos >= end) return;
        if (first < 0) first = start + double(pos) / rate;
        consumePcm(start, pos, end);
    }
    void iamf(const wchar_t* path, const std::uint32_t* selected) {
        if (!rawIamf(path)) fail("当前仅支持原始 OBU IAMF 文件；容器内 IAMF 尚不能独立扫描");
        if (!IamfAudioDecoder::Available()) fail("配套内核没有 IAMF 解码能力");
        IamfAudioDecoder source;
        source.SetFileCancellationProbe([this]() { return interrupt(this) != 0; });
        const auto utf8 = std::filesystem::path(path).u8string();
        std::string error;
        if (!source.OpenFile(std::string(reinterpret_cast<const char*>(utf8.c_str())), error) ||
            !source.ConfigureFile(error)) fail(error.c_str());
        const auto count = source.PresentationCount();
        if (!count || count > static_cast<std::uint32_t>((std::numeric_limits<int>::max)()))
            fail("IAMF 未提供可扫描的完整 Presentation");
        bool found = false;
        for (std::uint32_t i = 0; i < count; ++i) {
            poll();
            IamfPresentationInfo info;
            if (!source.GetPresentationInfo(i, info)) fail("无法读取 IAMF Presentation 信息");
            if (selected && info.id != *selected) continue;
            found = true;
            stream = static_cast<int>(i);
            const auto label = std::string("IAMF Presentation ") + std::to_string(info.id);
            emit(Kind::Presentation, 0, 0, info.id, info.elementCount, label.c_str());
            if (selected) break;
        }
        if (!selected) return;
        if (!found || !source.SetPresentation(*selected) || source.ActivePresentationId() != *selected)
            fail("指定 IAMF Presentation 不存在或无法选中");
        emit(Kind::Reference, from, until, SpatialEngine::ProgrammeReferenceVersion, 2,
            "Programme source PCM / authored element + submix gain / fixed 7.1.4");
        // The tap callback must not throw across libiamf's C stack. Keep the
        // failure and use the decoder's cancellation probe to stop this batch.
        std::exception_ptr tapFailure;
        source.SetSpatialFrameSink([&](const SpatialFrame& frame) {
            if (tapFailure || finished) return;
            try {
                if (frame.presentation.presentationId != *selected)
                    fail("IAMF 解码帧的 Presentation 与请求不一致");
                consumeReference(frame);
            } catch (...) { tapFailure = std::current_exception(); }
        });
        source.SetFileCancellationProbe([&]() { return tapFailure || interrupt(this) != 0; });
        struct FrameBatch {
            std::vector<std::pair<AVFrame*, std::int64_t>> frames;
            ~FrameBatch() { for (auto& item : frames) av_frame_free(&item.first); }
        };
        bool atEnd = false;
        while (!finished && !atEnd) {
            poll();
            FrameBatch batch;
            const bool ok = source.PumpFile(1, batch.frames, atEnd, error);
            if (tapFailure) std::rethrow_exception(tapFailure);
            if (!ok) fail(error.c_str());
        }
        source.SetSpatialFrameSink({});
        source.SetFileCancellationProbe({});
        summarize("source-samples");
    }
    void summarize(const char* timing = nullptr) {
        finishSegment();
        if (!measured) fail("指定区间没有可解码音频");
        const auto snap = meter.Snapshot();
        if (!timing) timing = inferred ? (gaps ? "estimated+gaps" : "estimated") : (gaps ? "gaps" : "pts");
        emit(Kind::Summary, first, lastSampleEnd, snap.integratedLufs, snap.loudnessRangeLu, timing);
        emit(Kind::Summary, double(measured) / rate, snap.blockCount, snap.maxTruePeakDbtp, snap.samplePeakDbfs, "peaks");
        poll();
    }
    void run() {
        // Sequential pre-roll preserves priming, skip-samples and packet state.
        // Samples outside the requested range never enter the meter.
        while (!finished) {
            poll();
            const int rc = av_read_frame(format, packet);
            if (rc == AVERROR_EOF) {
                check(file->error, "文件读取中断");
                decode(nullptr);
                break;
            }
            check(rc, "文件读取失败");
            if (packet->stream_index == stream) decode(packet);
            av_packet_unref(packet);
        }
        summarize();
    }
};
} // namespace

FFFResult FFF3FP_MonitorScan(const wchar_t* path, std::int32_t stream, double begin, double end,
    double peakDbtp, double silenceDbfs, double silenceSeconds, double momentaryLufs,
    FFFScanCallback callback, void* context) noexcept {
    if (!path || !callback || stream < -2 || !(begin >= 0 && std::isfinite(begin)) ||
        !(end == 0 || (end > begin && std::isfinite(end))) || !(peakDbtp >= -60 && peakDbtp <= 12) ||
        !(silenceDbfs >= -119 && silenceDbfs <= 0) || !(silenceSeconds >= 0.1 && silenceSeconds <= 3600) ||
        !(momentaryLufs >= -70 && momentaryLufs <= 12)) return FFFResult::InvalidArgument;
    if (busy.test_and_set()) return FFFResult::ResourceExhausted;
    WorkerScope scope;
    try {
        Scan scan{stream, begin, end, peakDbtp, silenceDbfs, silenceSeconds, momentaryLufs, callback, context};
        scan.open(path);
        if (stream != -2) scan.run();
        return FFFResult::Success;
    } catch (FFFResult result) { return result; }
      catch (...) { return FFFResult::NativeFailure; }
}

FFFResult FFF3FP_MonitorScanSources(const wchar_t* path,
    FFFScanCallback callback, void* context) noexcept {
    if (!path || !callback) return FFFResult::InvalidArgument;
    if (busy.test_and_set()) return FFFResult::ResourceExhausted;
    WorkerScope scope;
    try {
        Scan scan{-2, 0, 0, -1, -60, 0.5, -15, callback, context};
        if (scan.rawIamf(path)) scan.iamf(path, nullptr);
        else scan.open(path);
        return FFFResult::Success;
    } catch (FFFResult result) { return result; }
      catch (...) { return FFFResult::NativeFailure; }
}

FFFResult FFF3FP_MonitorScanPresentation(const wchar_t* path,
    std::uint32_t presentationId, double begin, double end, double peakDbtp,
    double silenceDbfs, double silenceSeconds, double momentaryLufs,
    FFFScanCallback callback, void* context) noexcept {
    if (!path || !callback || !(begin >= 0 && std::isfinite(begin)) ||
        !(end == 0 || (end > begin && std::isfinite(end))) || !(peakDbtp >= -60 && peakDbtp <= 12) ||
        !(silenceDbfs >= -119 && silenceDbfs <= 0) || !(silenceSeconds >= 0.1 && silenceSeconds <= 3600) ||
        !(momentaryLufs >= -70 && momentaryLufs <= 12)) return FFFResult::InvalidArgument;
    if (busy.test_and_set()) return FFFResult::ResourceExhausted;
    WorkerScope scope;
    try {
        Scan scan{-1, begin, end, peakDbtp, silenceDbfs, silenceSeconds, momentaryLufs, callback, context};
        scan.iamf(path, &presentationId);
        return FFFResult::Success;
    } catch (FFFResult result) { return result; }
      catch (...) { return FFFResult::NativeFailure; }
}
