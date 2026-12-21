#include "pch.h"
#include "3FP/Core/AvifIlocShim.h"
#include "3FP/Core/PlayerSession.h"
#include "3FP/Audio/AsrAudioTap.h"
#include "3FP/Audio/WasapiRenderer.h"
#include "3FP/Prefetch/PrefetchService.h"
#include "3FP/Render/TimedTextStrokeStyle.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace {
int checks = 0;
void Check(bool value, const char* name) {
    if (!value) throw std::runtime_error(name);
    ++checks;
    std::printf("PASS %s\n", name);
}
void TimedTextStrokeStyleTests() {
    const auto properties = fff::render::TimedTextStrokeStyleProperties();
    Check(properties.lineJoin == D2D1_LINE_JOIN_ROUND && properties.miterLimit == 1.0f,
        "timed-text outline uses round joins to avoid glyph spikes");
}
using Bytes = std::vector<std::uint8_t>;
void UInt(Bytes& bytes, std::uint64_t value, int width) {
    for (int i = width - 1; i >= 0; --i) bytes.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
}
void Join(Bytes& a, const Bytes& b) { a.insert(a.end(), b.begin(), b.end()); }
Bytes Box(const char* type, Bytes body, bool extended = false) {
    Bytes result;
    UInt(result, extended ? 1 : body.size() + 8, 4);
    result.insert(result.end(), type, type + 4);
    if (extended) UInt(result, body.size() + 16, 8);
    Join(result, body);
    return result;
}
Bytes Avif(int version, bool extended, bool zeroWidth = false, bool tooMany = false) {
    Bytes ftyp{'a','v','i','f',0,0,0,0};
    Bytes result = Box("ftyp", ftyp, extended);
    Bytes iloc{static_cast<std::uint8_t>(version),0,0,0,static_cast<std::uint8_t>(zeroWidth ? 0 : 0x44),0};
    UInt(iloc, tooMany ? 2 : 1, version < 2 ? 2 : 4);
    for (int item = 0; item < (tooMany ? 2 : 1); ++item) {
        UInt(iloc, item + 1, version < 2 ? 2 : 4);
        if (version > 0) UInt(iloc, 0, 2);
        UInt(iloc, 0, 2);
        UInt(iloc, tooMany ? 40000 : 2, 2);
        if (!zeroWidth) {
            for (int extent = 0; extent < (tooMany ? 40000 : 2); ++extent) {
                UInt(iloc, tooMany ? 0 : extent * 4, 4);
                UInt(iloc, 4, 4);
            }
        }
    }
    Bytes meta(4, 0);
    Join(meta, Box("iloc", iloc, extended));
    Join(result, Box("meta", meta, extended));
    Join(result, Box("mdat", Bytes(8, 0)));
    if (!zeroWidth && !tooMany) {
        // Point the two extents at actual media bytes, not container metadata.
        const auto offset = result.size() - 8;
        const auto field = (extended ? 24 : 16) + (extended ? 16 : 8) + 4 +
            (extended ? 16 : 8) + 6 + (version < 2 ? 2 : 4) +
            (version < 2 ? 2 : 4) + (version ? 2 : 0) + 4;
        for (int e = 0; e < 2; ++e) for (int b = 0; b < 4; ++b)
            result[field + e * 8 + b] = static_cast<std::uint8_t>((offset + e * 4) >> ((3 - b) * 8));
    }
    return result;
}
void AvifTests() {
    for (int version = 0; version <= 2; ++version) for (bool extended : {false, true}) {
        auto bytes = Avif(version, extended);
        const auto before = bytes;
        std::string detail;
        // Behavioral contract: a layered AVIF stores the primary item as several extents, and
        // FFmpeg's mov demuxer refuses iloc extent_count>1. The repair must collapse that to
        // exactly one extent (mergedExtents==1) WITHOUT growing or shrinking the file (in-place
        // rewrite) and WITHOUT leaving the file identical (bytes must actually change).
        std::int32_t merged = -1;
        Check(AvifIlocShim::RepairInPlace(bytes, detail, &merged), "AVIF ordinary/extended v0-v2 repair");
        Check(bytes.size() == before.size() && bytes != before, "AVIF repair rewrites the container in place (same size, changed bytes)");
        Check(merged == 1, "AVIF layered primary item collapsed to a single extent");
        auto repaired = bytes;
        Check(!AvifIlocShim::RepairInPlace(bytes, detail) && bytes == repaired, "AVIF already single extent unchanged");
    }
    std::vector<Bytes> malformed{Avif(0, false, true), Avif(2, true, false, true)};
    Bytes backwards;
    UInt(backwards, 1, 4);
    backwards.insert(backwards.end(), {'f','r','e','e'});
    UInt(backwards, UINT64_MAX, 8);
    Join(backwards, Avif(0, false));
    malformed.push_back(backwards);
    for (std::uint64_t size : {0ull, 8ull, 15ull, 0x8000000000000000ull, UINT64_MAX}) {
        auto box = backwards;
        for (int b = 0; b < 8; ++b) box[8 + b] = static_cast<std::uint8_t>(size >> ((7-b)*8));
        malformed.push_back(box);
    }
    auto valid = Avif(0, true);
    for (std::size_t length = 0; length < valid.size(); ++length)
        malformed.emplace_back(valid.begin(), valid.begin() + length);
    for (auto bytes : malformed) {
        const auto original = bytes;
        std::string detail;
        Check(!AvifIlocShim::RepairInPlace(bytes, detail) && bytes == original, "malformed AVIF rejected unchanged");
    }
}
}

struct PlayerSecurityRegression {
    struct AudioFrameDeleter {
        void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
    };
    struct AudioPacketDeleter {
        void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
    };
    using AudioFrame = std::unique_ptr<AVFrame, AudioFrameDeleter>;
    using AudioPacket = std::unique_ptr<AVPacket, AudioPacketDeleter>;
    struct AudioChunkSnapshot {
        Bytes bytes;
        std::size_t offset;
        std::size_t silenceBytes;
        bool operator==(const AudioChunkSnapshot& other) const {
            return bytes == other.bytes && offset == other.offset && silenceBytes == other.silenceBytes;
        }
    };
    using AudioQueueSnapshot = std::vector<AudioChunkSnapshot>;
    static void Ac4PassthroughMapping() {
        AVCodecParameters parameters{};
        parameters.codec_id = AV_CODEC_ID_AC4;
        AVStream stream{};
        stream.codecpar = &parameters;
        Check(PlayerSession::PassthroughCodecIdFor(&stream) == FFF3FP_PT_CODEC_TYPE6,
            "AC-4 maps to the licensed passthrough family");
    }
    static void ExternalLicensedFallbackStaysScoped() {
        FFF3FPConfiguration config{};
        config.size = sizeof(config);
        PlayerSession session(config);
        StopWorker(session);

        AVCodecParameters parameters{};
        parameters.codec_type = AVMEDIA_TYPE_AUDIO;
        parameters.codec_id = AV_CODEC_ID_AC3;
        AVStream stream{};
        stream.codecpar = &parameters;
        AVStream* streams[] = {&stream};
        AVFormatContext externalFormat{};
        externalFormat.nb_streams = 1;
        externalFormat.streams = streams;

        session.licensedNativeFallbackActive_.store(true, std::memory_order_release);
        AVCodecContext* decoder = nullptr;
        std::string reason;
        const auto result = session.OpenDecoder(&externalFormat, 0, false, &decoder,
            -1, nullptr, false, nullptr, &reason);
        Check(result == FFFResult::NotSupported && decoder == nullptr &&
            reason == "This audio codec is authorization-gated; the kernel does not open a decoder for it.",
            "primary licensed fallback cannot authorize an external audio decoder");
    }
    static void ConfigurePcmOutput(PlayerWasapiRenderer& renderer) {
        // Deliberately never call Start: these tests need neither WASAPI nor an endpoint.
        renderer.outputSampleRate_ = 48000;
        renderer.outputChannels_ = 2;
        renderer.outputChannelMask_ = AV_CH_LAYOUT_STEREO;
        renderer.outputBitsPerSample_ = 32;
        renderer.outputValidBitsPerSample_ = 32;
        renderer.outputBlockAlign_ = 8;
        renderer.outputFloat_ = true;
        renderer.clockOutputRate_ = 48000;
    }
    static AudioFrame NonzeroAudioFrame(const int samples, const int pattern,
        const int sampleRate = 48000) {
        AudioFrame frame(av_frame_alloc());
        if (!frame) throw std::runtime_error("audio regression frame allocation failed");
        frame->format = AV_SAMPLE_FMT_FLT;
        frame->sample_rate = sampleRate;
        frame->nb_samples = samples;
        av_channel_layout_default(&frame->ch_layout, 2);
        if (av_frame_get_buffer(frame.get(), 0) < 0)
            throw std::runtime_error("audio regression sample allocation failed");
        auto* values = reinterpret_cast<float*>(frame->data[0]);
        for (int index = 0; index < samples * 2; ++index) {
            const auto magnitude = static_cast<float>((index * 7 + pattern * 11) % 63 + 1) / 128.0f;
            values[index] = (index & 1) ? -magnitude : magnitude;
        }
        return frame;
    }
    static AudioFrame SixChannelBedFrame(const int samples, const int pattern) {
        AudioFrame frame(av_frame_alloc());
        if (!frame) throw std::runtime_error("audio bed regression frame allocation failed");
        frame->format = AV_SAMPLE_FMT_FLTP;
        frame->sample_rate = 44100;
        frame->nb_samples = samples;
        av_channel_layout_default(&frame->ch_layout, 6);
        if (av_frame_get_buffer(frame.get(), 0) < 0)
            throw std::runtime_error("audio bed regression sample allocation failed");
        for (int channel = 0; channel < 6; ++channel) {
            auto* values = reinterpret_cast<float*>(frame->extended_data[channel]);
            for (int sample = 0; sample < samples; ++sample) {
                const auto phase = (sample * (channel * 2 + 3) + pattern * 17 + channel * 11) % 101;
                values[sample] = static_cast<float>(phase - 50) / 256.0f;
            }
        }
        return frame;
    }
    static Bytes AudioPayload(const AVFrame* frame) {
        const auto size = static_cast<std::size_t>(frame->nb_samples) * 2 * sizeof(float);
        return Bytes(frame->data[0], frame->data[0] + size);
    }
    static AudioQueueSnapshot AudioQueue(PlayerWasapiRenderer& renderer) {
        std::lock_guard lock(renderer.mutex_);
        AudioQueueSnapshot result;
        for (const auto& chunk : renderer.queue_)
            result.push_back({chunk.bytes, chunk.offset, chunk.silenceBytes});
        return result;
    }
    static Bytes QueuedAudioPayload(const AudioQueueSnapshot& queue) {
        Bytes result;
        for (const auto& chunk : queue)
            result.insert(result.end(), chunk.bytes.begin() + chunk.offset, chunk.bytes.end());
        return result;
    }
    static std::size_t QueuedAudioSilence(const AudioQueueSnapshot& queue) {
        std::size_t result = 0;
        for (const auto& chunk : queue) result += chunk.silenceBytes;
        return result;
    }
    struct BedPlugProbe {
        std::array<bool, 8> decline{};
        std::uint32_t supportsCalls = 0;
        std::uint32_t renderCalls = 0;
        bool validBed = true;
    };
    static std::int32_t BedPlugSupports(void* const opaque,
        const FFF3FPAudioBedDescription* const bed) noexcept {
        auto* probe = static_cast<BedPlugProbe*>(opaque);
        if (probe == nullptr || bed == nullptr) return 0;
        ++probe->supportsCalls;
        probe->validBed = probe->validBed && bed->sampleRate == 44100u && bed->channelCount == 6u;
        return 1;
    }
    static std::int32_t BedPlugRender(void* const opaque, const FFF3FPAudioBedFrame* const frame,
        float* const left, float* const right, const std::uint32_t capacity) noexcept {
        auto* probe = static_cast<BedPlugProbe*>(opaque);
        if (probe == nullptr || frame == nullptr || left == nullptr || right == nullptr ||
            frame->frameCount > capacity || probe->renderCalls >= probe->decline.size()) return -1;
        const auto call = probe->renderCalls++;
        if (probe->decline[call]) return 0;
        const auto leftMarker = 0.25f + static_cast<float>(call) * 0.03125f;
        const auto rightMarker = -0.25f - static_cast<float>(call) * 0.03125f;
        std::fill_n(left, frame->frameCount, leftMarker);
        std::fill_n(right, frame->frameCount, rightMarker);
        return static_cast<std::int32_t>(frame->frameCount);
    }
    static void SetRegressionRematrixOptions(SwrContext* const context) {
        if (av_opt_set_double(context, "rematrix_maxval", 0.95, 0) < 0 ||
            av_opt_set_double(context, "center_mix_level", 0.707107, 0) < 0 ||
            av_opt_set_double(context, "surround_mix_level", 0.707107, 0) < 0 ||
            av_opt_set_double(context, "lfe_mix_level", 0.0, 0) < 0)
            throw std::runtime_error("could not set the renderer's verified resampler options");
    }
    static std::vector<float> IndependentlyFoldBed(const AVFrame* const frame) {
        AVChannelLayout stereo{};
        av_channel_layout_default(&stereo, 2);
        SwrContext* context = nullptr;
        const auto allocated = swr_alloc_set_opts2(&context, &stereo, AV_SAMPLE_FMT_FLTP,
            frame->sample_rate, &frame->ch_layout, AV_SAMPLE_FMT_FLTP, frame->sample_rate,
            0, nullptr);
        av_channel_layout_uninit(&stereo);
        if (allocated < 0 || context == nullptr) {
            if (context != nullptr) swr_free(&context);
            throw std::runtime_error("independent 5.1 fold resampler allocation failed");
        }
        try {
            SetRegressionRematrixOptions(context);
            if (swr_init(context) < 0) throw std::runtime_error("independent 5.1 fold resampler init failed");
            const auto capacity = swr_get_out_samples(context, frame->nb_samples);
            if (capacity <= 0) throw std::runtime_error("independent 5.1 fold capacity was empty");
            std::vector<float> folded(static_cast<std::size_t>(capacity) * 2);
            std::array<std::uint8_t*, 2> output{
                reinterpret_cast<std::uint8_t*>(folded.data()),
                reinterpret_cast<std::uint8_t*>(folded.data() + capacity)};
            std::array<const std::uint8_t*, 6> input{};
            for (std::size_t channel = 0; channel < input.size(); ++channel)
                input[channel] = frame->extended_data[channel];
            const auto frames = swr_convert(context, output.data(), capacity,
                input.data(), frame->nb_samples);
            if (frames != frame->nb_samples)
                throw std::runtime_error("independent same-rate 5.1 fold changed the frame count");
            std::vector<float> interleaved(static_cast<std::size_t>(frames) * 2);
            for (int index = 0; index < frames; ++index) {
                interleaved[static_cast<std::size_t>(index) * 2] = folded[index];
                interleaved[static_cast<std::size_t>(index) * 2 + 1] = folded[capacity + index];
            }
            swr_free(&context);
            return interleaved;
        } catch (...) {
            swr_free(&context);
            throw;
        }
    }
    static std::vector<float> SingleResamplerReference(
        const std::vector<AudioFrame>& frames, const BedPlugProbe& probe) {
        AVChannelLayout stereo{};
        av_channel_layout_default(&stereo, 2);
        SwrContext* context = nullptr;
        const auto allocated = swr_alloc_set_opts2(&context, &stereo, AV_SAMPLE_FMT_FLT,
            48000, &stereo, AV_SAMPLE_FMT_FLTP, 44100, 0, nullptr);
        av_channel_layout_uninit(&stereo);
        if (allocated < 0 || context == nullptr) {
            if (context != nullptr) swr_free(&context);
            throw std::runtime_error("independent final stereo resampler allocation failed");
        }
        std::vector<float> result;
        try {
            SetRegressionRematrixOptions(context);
            if (swr_init(context) < 0) throw std::runtime_error("independent final stereo resampler init failed");
            for (std::size_t frameIndex = 0; frameIndex < frames.size(); ++frameIndex) {
                const auto* frame = frames[frameIndex].get();
                std::vector<float> left(static_cast<std::size_t>(frame->nb_samples));
                std::vector<float> right(static_cast<std::size_t>(frame->nb_samples));
                if (probe.decline[frameIndex]) {
                    const auto fallback = IndependentlyFoldBed(frame);
                    for (int sample = 0; sample < frame->nb_samples; ++sample) {
                        left[sample] = fallback[static_cast<std::size_t>(sample) * 2];
                        right[sample] = fallback[static_cast<std::size_t>(sample) * 2 + 1];
                    }
                } else {
                    std::fill(left.begin(), left.end(), 0.25f + static_cast<float>(frameIndex) * 0.03125f);
                    std::fill(right.begin(), right.end(), -0.25f - static_cast<float>(frameIndex) * 0.03125f);
                }
                const auto capacity = swr_get_out_samples(context, frame->nb_samples);
                if (capacity <= 0) throw std::runtime_error("independent final stereo capacity was empty");
                std::vector<float> converted(static_cast<std::size_t>(capacity) * 2);
                std::array<const std::uint8_t*, 2> input{
                    reinterpret_cast<const std::uint8_t*>(left.data()),
                    reinterpret_cast<const std::uint8_t*>(right.data())};
                std::uint8_t* output[] = {reinterpret_cast<std::uint8_t*>(converted.data())};
                const auto produced = swr_convert(context, output, capacity, input.data(), frame->nb_samples);
                if (produced < 0) throw std::runtime_error("independent final stereo conversion failed");
                result.insert(result.end(), converted.begin(),
                    converted.begin() + static_cast<std::size_t>(produced) * 2);
            }
            while (true) {
                const auto capacity = swr_get_out_samples(context, 0);
                if (capacity < 0) throw std::runtime_error("independent final stereo drain capacity failed");
                if (capacity == 0) break;
                std::vector<float> converted(static_cast<std::size_t>(capacity) * 2);
                std::uint8_t* output[] = {reinterpret_cast<std::uint8_t*>(converted.data())};
                const auto produced = swr_convert(context, output, capacity, nullptr, 0);
                if (produced < 0) throw std::runtime_error("independent final stereo drain failed");
                if (produced == 0) break;
                result.insert(result.end(), converted.begin(),
                    converted.begin() + static_cast<std::size_t>(produced) * 2);
            }
            swr_free(&context);
            return result;
        } catch (...) {
            swr_free(&context);
            throw;
        }
    }
    static void AudioBedPlugResamplerSequence(const std::array<bool, 8>& decline,
        const std::size_t frameCount, const char* const label) {
        PlayerWasapiRenderer renderer(L"");
        ConfigurePcmOutput(renderer);
        BedPlugProbe probe{};
        probe.decline = decline;
        FFF3FPAudioRenderPlug plug{};
        plug.size = sizeof(plug);
        plug.version = FFF3FP_AUDIO_PLUG_VERSION;
        plug.context = &probe;
        plug.name = "SecurityRegression bed marker";
        plug.supports = &BedPlugSupports;
        plug.render = &BedPlugRender;
        renderer.SetAudioRenderPlug(&plug);

        std::vector<AudioFrame> input;
        input.reserve(frameCount);
        for (std::size_t index = 0; index < frameCount; ++index) {
            input.push_back(SixChannelBedFrame(441, static_cast<int>(index + 1)));
            Check(renderer.Enqueue(input.back().get(), AV_NOPTS_VALUE) == FFFResult::Success,
                "5.1 FLTP bed frame enters the live renderer conversion path");
        }
        Check(renderer.Finish() == FFFResult::Success, "bed plug renderer Finish drains the final-rate history");

        const auto actualBytes = QueuedAudioPayload(AudioQueue(renderer));
        const auto actualCount = actualBytes.size() / (2 * sizeof(float));
        const auto reference = SingleResamplerReference(input, probe);
        Check(actualBytes.size() == reference.size() * sizeof(float),
            "bed plug output frame total matches independent single-resampler reference");
        bool close = actualCount == reference.size() / 2;
        for (std::size_t index = 0; close && index < reference.size(); ++index) {
            float sample = 0.0f;
            std::memcpy(&sample, actualBytes.data() + index * sizeof(float), sizeof(float));
            close = std::abs(sample - reference[index]) <= 1.0e-5f;
        }
        Check(close, label);
        const auto expectedFrames = static_cast<std::uint64_t>(frameCount) * 480u;
        Check(actualCount == expectedFrames && renderer.producedTimelineFrames_ == expectedFrames,
            "bed plug Finish preserves total 44.1-to-48 kHz media frames");
        Check(renderer.Buffered100ns() == static_cast<std::int64_t>(expectedFrames) * 10'000'000 / 48000,
            "bed plug Finish reports the matching output duration");
        const auto expectedRendered = static_cast<std::uint64_t>(std::count(
            decline.begin(), decline.begin() + frameCount, false));
        Check(probe.supportsCalls == 1 && probe.validBed && probe.renderCalls == frameCount &&
            renderer.PlugFramesRendered() == expectedRendered && renderer.PlugFramesDeclined() == 0,
            "accepted 5.1 bed exercises complete render and per-frame decline accounting");
        Check(!renderer.thread_.joinable() && !renderer.running_.load(),
            "bed plug real resampler regression never starts WASAPI");
    }
    static void AudioBedPlugResampler() {
        AudioBedPlugResamplerSequence({true, true, true, true, false, false, false, false},
            4, "all per-frame declines match independently folded 5.1 through one final resampler");
        AudioBedPlugResamplerSequence({false, true, false, true, true, false, false, false},
            6, "alternating plug markers and folded 5.1 match one continuous final resampler");
    }
    static void SimulatePcmConsumption(PlayerWasapiRenderer& renderer, std::size_t bytes) {
        // Explicit queue-consumption simulation, not a WASAPI render-thread test.
        // Mirror its offset/accounting/recycling operations and use the real pressure helper.
        std::lock_guard lock(renderer.mutex_);
        if (bytes > renderer.residentBytes_ || bytes % renderer.outputBlockAlign_ != 0)
            throw std::runtime_error("invalid simulated PCM consumption");
        const auto consumed = bytes;
        while (bytes != 0) {
            auto& chunk = renderer.queue_.front();
            if (chunk.silenceBytes != 0)
                throw std::runtime_error("PCM-only consumption simulation encountered a logical gap");
            const auto take = (std::min)(bytes, chunk.bytes.size() - chunk.offset);
            chunk.offset += take;
            bytes -= take;
            if (chunk.offset == chunk.bytes.size()) {
                renderer.CacheReusableBufferLocked(chunk.bytes);
                renderer.queue_.pop_front();
            }
        }
        renderer.queuedBytes_ -= consumed;
        renderer.residentBytes_ -= consumed;
        renderer.UpdatePcmPressureLocked();
    }
    static bool ReusableCacheFits(PlayerWasapiRenderer& renderer) {
        std::lock_guard lock(renderer.mutex_);
        std::uint64_t capacity = 0;
        for (const auto& bytes : renderer.reusableBuffers_) {
            if (bytes.capacity() == 0 || bytes.capacity() > renderer.reusableBufferTargetBytes_)
                return false;
            capacity += bytes.capacity();
        }
        return renderer.reusableBuffers_.size() <= renderer.reusableBufferTargetCount_ &&
            capacity <= renderer.reusableBufferCapacityLimit_;
    }
    static void AudioPoolOversizedBatch() {
        PlayerWasapiRenderer renderer(L"");
        ConfigurePcmOutput(renderer);
        renderer.SetPcmBudgetBytes(256, 128);
        auto frame = NonzeroAudioFrame(512, 1);
        const auto expected = AudioPayload(frame.get());
        Check(renderer.Enqueue(frame.get(), 0) == FFFResult::Success,
            "PCM batch larger than budget is accepted in full");
        const auto queue = AudioQueue(renderer);
        Check(queue.size() == 1 && QueuedAudioPayload(queue) == expected,
            "oversized PCM batch retains every nonzero input sample byte");
        Check(QueuedAudioSilence(queue) == 0 && renderer.ResidentPcmBytes() == expected.size(),
            "oversized PCM remains resident rather than becoming logical silence");
        Check(renderer.Buffered100ns() == 512LL * 10'000'000 / 48000 && renderer.PcmFeedBlocked(),
            "oversized PCM keeps buffered duration and blocks the next producer batch");
        Check(renderer.PcmCapRejectedFrames() == 0 && renderer.PcmPoolCompactedFrames() == 0,
            "PCM pressure never records rejection or silence compaction");
        renderer.SetPcmBudgetBytes(0, 0);
        Check(!renderer.PcmFeedBlocked() && renderer.PcmHardCapBytes() == 0 && AudioQueue(renderer) == queue,
            "zero budget clears pressure without changing queued PCM");
        Check(!renderer.thread_.joinable() && !renderer.running_.load(),
            "PCM regression renderer has no started WASAPI thread");
    }
    static void AudioPoolBudgetDecrease() {
        PlayerWasapiRenderer renderer(L"");
        ConfigurePcmOutput(renderer);
        renderer.SetPcmBudgetBytes(16384, 4096);
        Bytes expected;
        for (int pattern = 1; pattern <= 3; ++pattern) {
            auto frame = NonzeroAudioFrame(512, pattern);
            Join(expected, AudioPayload(frame.get()));
            Check(renderer.Enqueue(frame.get(), AV_NOPTS_VALUE) == FFFResult::Success,
                "ordered real PCM frame enters the renderer queue");
        }
        const auto queue = AudioQueue(renderer);
        const auto resident = renderer.ResidentPcmBytes();
        const auto buffered = renderer.Buffered100ns();
        Check(queue.size() == 3 && QueuedAudioPayload(queue) == expected && !renderer.PcmFeedBlocked(),
            "distinct PCM frames retain byte content and order before budget decrease");
        renderer.SetPcmBudgetBytes(1024, 512);
        Check(AudioQueue(renderer) == queue && QueuedAudioPayload(AudioQueue(renderer)) == expected,
            "budget decrease preserves each queued PCM chunk byte and its order");
        Check(renderer.ResidentPcmBytes() == resident && renderer.Buffered100ns() == buffered &&
            QueuedAudioSilence(AudioQueue(renderer)) == 0,
            "budget decrease preserves resident PCM and logical buffered duration");
        Check(renderer.PcmFeedBlocked() && renderer.PcmHardCapBytes() == 1024 &&
            renderer.PcmPoolCompactedFrames() == 0 && renderer.PcmCapRejectedFrames() == 0,
            "budget decrease latches pressure with no PCM replacement or rejection");
        SimulatePcmConsumption(renderer, resident);
        Check(renderer.ResidentPcmBytes() == 0 && renderer.Buffered100ns() == 0 &&
            !renderer.PcmFeedBlocked() && AudioQueue(renderer).empty(),
            "simulated consumption drains all preserved PCM and clears pressure");
        Check(renderer.reusableBuffers_.empty() && ReusableCacheFits(renderer),
            "oversized consumed chunks are not retained in the smaller idle cache");
    }
    static void AudioPoolPressureHysteresis() {
        PlayerWasapiRenderer renderer(L"");
        ConfigurePcmOutput(renderer);
        renderer.SetPcmBudgetBytes(4096, 1024);
        auto first = NonzeroAudioFrame(384, 4);
        auto second = NonzeroAudioFrame(192, 5);
        Bytes expected = AudioPayload(first.get());
        Join(expected, AudioPayload(second.get()));
        Check(renderer.Enqueue(first.get(), 0) == FFFResult::Success && !renderer.PcmFeedBlocked(),
            "PCM below high watermark leaves feed open");
        Check(renderer.Enqueue(second.get(), AV_NOPTS_VALUE) == FFFResult::Success && renderer.PcmFeedBlocked(),
            "PCM crossing high watermark latches feed pressure");
        SimulatePcmConsumption(renderer, 1024);
        expected.erase(expected.begin(), expected.begin() + 1024);
        Check(renderer.ResidentPcmBytes() == 3584 && renderer.PcmFeedBlocked() &&
            QueuedAudioPayload(AudioQueue(renderer)) == expected,
            "simulated consumption below high preserves PCM suffix and keeps pressure above low");
        SimulatePcmConsumption(renderer, 2560);
        expected.erase(expected.begin(), expected.begin() + 2560);
        Check(renderer.ResidentPcmBytes() == 1024 && !renderer.PcmFeedBlocked() &&
            QueuedAudioPayload(AudioQueue(renderer)) == expected,
            "simulated consumption reaching low releases pressure without changing remaining samples");
        auto middle = NonzeroAudioFrame(128, 6);
        Check(renderer.Enqueue(middle.get(), AV_NOPTS_VALUE) == FFFResult::Success &&
            renderer.ResidentPcmBytes() == 2048 && !renderer.PcmFeedBlocked(),
            "PCM between watermarks stays open after low-water release");
        auto high = NonzeroAudioFrame(256, 7);
        Check(renderer.Enqueue(high.get(), AV_NOPTS_VALUE) == FFFResult::Success &&
            renderer.ResidentPcmBytes() == 4096 && renderer.PcmFeedBlocked(),
            "PCM exactly at high watermark relatches pressure");
        renderer.SetPcmBudgetBytes(8192, 0);
        Check(!renderer.PcmFeedBlocked() && renderer.ResidentPcmBytes() == 4096,
            "raising budget releases pressure using the default three-quarter low watermark");
    }
    static void AudioPoolCacheTrim() {
        PlayerWasapiRenderer renderer(L"");
        ConfigurePcmOutput(renderer);
        renderer.SetPcmBudgetBytes(0, 0);
        {
            std::lock_guard lock(renderer.mutex_);
            for (const auto size : {256u, 2048u, 4096u}) {
                Bytes idle(size, 0x5a);
                renderer.CacheReusableBufferLocked(idle);
            }
        }
        Check(renderer.reusableBuffers_.size() == 3 && ReusableCacheFits(renderer),
            "idle cache initially retains three reusable buffers within the unbounded-policy cache limits");
        renderer.SetPcmBudgetBytes(1024, 0);
        Check(renderer.reusableBuffers_.size() == 1 && ReusableCacheFits(renderer),
            "budget decrease immediately trims idle buffer capacity size and count");
        const auto retained = renderer.reusableBuffers_.size();
        Bytes oversized(2048, 0x7b);
        const auto original = oversized;
        {
            std::lock_guard lock(renderer.mutex_);
            renderer.CacheReusableBufferLocked(oversized);
        }
        Check(renderer.reusableBuffers_.size() == retained && oversized == original && ReusableCacheFits(renderer),
            "idle-cache return refuses an oversized buffer without exceeding the new limits");
        Check(renderer.ResidentPcmBytes() == 0 && renderer.Buffered100ns() == 0 && !renderer.PcmFeedBlocked(),
            "idle reusable capacity contributes neither resident PCM nor buffering pressure");
    }
    static void AudioPoolLogicalGapAndReset() {
        PlayerWasapiRenderer renderer(L"");
        ConfigurePcmOutput(renderer);
        renderer.SetPcmBudgetBytes(1024, 512);
        auto frame = NonzeroAudioFrame(64, 8);
        const auto expected = AudioPayload(frame.get());
        Check(renderer.Enqueue(frame.get(), 10'000'000) == FFFResult::Success,
            "PCM following a one-second PTS gap is accepted");
        const auto queue = AudioQueue(renderer);
        Check(queue.size() == 1 && QueuedAudioPayload(queue) == expected &&
            QueuedAudioSilence(queue) == 48000u * 8u,
            "PTS gap is logical silence preceding unchanged real PCM");
        Check(renderer.ResidentPcmBytes() == expected.size() && !renderer.PcmFeedBlocked() &&
            renderer.Buffered100ns() == 48064LL * 10'000'000 / 48000,
            "logical gap affects buffered duration without consuming resident PCM budget");
        auto next = NonzeroAudioFrame(64, 9);
        Check(renderer.Enqueue(next.get(), AV_NOPTS_VALUE) == FFFResult::Success && renderer.PcmFeedBlocked(),
            "real PCM after a logical gap alone reaches the pressure watermark");
        renderer.Reset(5'000'000);
        Check(AudioQueue(renderer).empty() && renderer.ResidentPcmBytes() == 0 &&
            renderer.Buffered100ns() == 0 && !renderer.PcmFeedBlocked() && renderer.PcmHardCapBytes() == 1024,
            "Reset discards old PCM and logical gaps and clears pressure while retaining budget");
        auto afterReset = NonzeroAudioFrame(64, 10);
        Check(renderer.Enqueue(afterReset.get(), 5'000'000) == FFFResult::Success &&
            QueuedAudioPayload(AudioQueue(renderer)) == AudioPayload(afterReset.get()) &&
            QueuedAudioSilence(AudioQueue(renderer)) == 0 && !renderer.PcmFeedBlocked(),
            "post-Reset queue contains only new nonzero PCM at the new timeline anchor");
    }
    static void AudioPoolFinishTail() {
        PlayerWasapiRenderer reference(L""), limited(L"");
        ConfigurePcmOutput(reference);
        ConfigurePcmOutput(limited);
        limited.SetPcmBudgetBytes(64, 32);
        auto frame = NonzeroAudioFrame(1024, 11, 44100);
        Check(reference.Enqueue(frame.get(), 0) == FFFResult::Success &&
            limited.Enqueue(frame.get(), 0) == FFFResult::Success,
            "real 44.1 kHz PCM enters reference and small-budget 48 kHz resamplers");
        const auto before = AudioQueue(limited);
        const auto beforeBytes = QueuedAudioPayload(before);
        Check(!beforeBytes.empty() && before == AudioQueue(reference) && limited.PcmFeedBlocked(),
            "resampled PCM is identical under budget pressure before Finish");
        Check(reference.Finish() == FFFResult::Success && limited.Finish() == FFFResult::Success,
            "Finish successfully drains both real resamplers");
        const auto finished = AudioQueue(limited);
        const auto finishedBytes = QueuedAudioPayload(finished);
        Check(finished.size() > before.size() && finishedBytes.size() > beforeBytes.size() &&
            std::equal(beforeBytes.begin(), beforeBytes.end(), finishedBytes.begin()),
            "Finish appends genuine delayed PCM without rewriting the queued prefix");
        Check(finished == AudioQueue(reference) && QueuedAudioSilence(finished) == 0,
            "Finish tail and all queued sample bytes match the unbounded reference with no silence replacement");
        Check(limited.ResidentPcmBytes() == finishedBytes.size() && limited.PcmFeedBlocked() &&
            limited.Buffered100ns() == static_cast<std::int64_t>(finishedBytes.size() / 8) * 10'000'000 / 48000 &&
            limited.PcmPoolCompactedFrames() == 0 && limited.PcmCapRejectedFrames() == 0,
            "Finish preserves full resident tail duration and pressure without compaction or rejection");
        const auto buffered = limited.Buffered100ns();
        Check(limited.Finish() == FFFResult::Success && AudioQueue(limited) == finished &&
            limited.Buffered100ns() == buffered,
            "repeated Finish does not append duplicate PCM or change buffered duration");
    }
    static void AudioPoolSessionPreroll() {
        FFF3FPConfiguration config{};
        config.size = sizeof(config);
        PlayerSession session(config);
        StopWorker(session);
        Check(session.AudioNeedsData(), "session without a renderer still needs audio data");
        session.audioRenderer_ = std::make_unique<PlayerWasapiRenderer>(L"");
        auto& renderer = *session.audioRenderer_;
        ConfigurePcmOutput(renderer);
        session.audioTargetBuffer100ns_ = 10'000'000;
        renderer.SetPcmBudgetBytes(256, 128);
        auto frame = NonzeroAudioFrame(64, 12);
        Check(renderer.Enqueue(frame.get(), 0) == FFFResult::Success &&
            renderer.Buffered100ns() < session.audioTargetBuffer100ns_ && !session.AudioNeedsData(),
            "session honors resident PCM pressure even below its duration target");
        renderer.SetPcmBudgetBytes(0, 0);
        Check(session.AudioNeedsData(), "session resumes audio production when PCM pressure is disabled");
        session.audioTargetBuffer100ns_ = renderer.Buffered100ns();
        Check(!session.AudioNeedsData(), "session stops audio production exactly at its duration target");
        session.audioTargetBuffer100ns_ = 10'000'000;

        const auto queue = AudioQueue(renderer);
        const auto buffered = renderer.Buffered100ns();
        const auto resident = renderer.ResidentPcmBytes();
        const auto armPreroll = [&] {
            session.state_.store(FFF3FPState::Playing);
            session.playbackPreroll_ = true;
            session.audioBlockedUntilVideoFrame_ = true;
            session.audioResumePendingAfterVideoFrame_ = true;
            renderer.SetPaused(true);
        };
        const auto appendPacket = [&](const int size, const unsigned char pattern) {
            auto* packet = av_packet_alloc();
            if (packet == nullptr || av_new_packet(packet, size) < 0) {
                av_packet_free(&packet);
                throw std::runtime_error("audio preroll regression packet allocation failed");
            }
            std::memset(packet->data, pattern, size);
            session.pendingAudioPackets_.push_back(packet);
            session.pendingAudioPacketBytes_ += static_cast<std::size_t>(size);
        };
        for (int index = 0; index < 511; ++index) appendPacket(8, static_cast<unsigned char>(index));
        armPreroll();
        session.ResolveAudioPrerollPressure();
        Check(session.playbackPreroll_ && session.audioBlockedUntilVideoFrame_ && renderer.paused_.load(),
            "audio preroll keeps waiting below both packet bounds");
        appendPacket(8, 0xff);
        session.state_.store(FFF3FPState::Paused);
        session.ResolveAudioPrerollPressure();
        Check(session.playbackPreroll_ && renderer.paused_.load(),
            "full audio packet queue does not release a user-paused session");
        session.state_.store(FFF3FPState::Playing);
        session.keyframeSeekPending_ = true;
        Check(!session.AudioNeedsData(),
            "unresolved keyframe seek suppresses new audio decoder production");
        session.ResolveAudioPrerollPressure();
        Check(session.playbackPreroll_ && session.audioBlockedUntilVideoFrame_ && renderer.paused_.load(),
            "full audio packet queue preserves the gate until the keyframe target is authoritative");
        session.keyframeSeekPending_ = false;

        auto* videoPacket = av_packet_alloc();
        if (videoPacket == nullptr) throw std::runtime_error("preroll video packet allocation failed");
        session.pendingVideoPackets_.push_back(videoPacket);
        session.ResolveAudioPrerollPressure();
        Check(session.playbackPreroll_ && renderer.paused_.load(),
            "pending video packet prevents the audio-first preroll fallback");
        session.pendingVideoPackets_.pop_front();
        av_packet_free(&videoPacket);
        auto* videoFrame = av_frame_alloc();
        if (videoFrame == nullptr) throw std::runtime_error("preroll video frame allocation failed");
        session.videoFrameQueue_.push_back(videoFrame);
        session.ResolveAudioPrerollPressure();
        Check(session.playbackPreroll_ && renderer.paused_.load(),
            "decoded video frame prevents the audio-first preroll fallback");
        session.videoFrameQueue_.pop_front();
        av_frame_free(&videoFrame);

        const auto packets = session.pendingAudioPackets_;
        session.ResolveAudioPrerollPressure();
        Check(!session.playbackPreroll_ && !session.audioBlockedUntilVideoFrame_ &&
            !session.audioResumePendingAfterVideoFrame_ && !renderer.paused_.load(),
            "512 retained audio packets release preroll and device pause without awaiting video");
        bool packetsIntact = packets == session.pendingAudioPackets_ &&
            session.pendingAudioPacketBytes_ == 512u * 8u;
        for (std::size_t index = 0; index < packets.size(); ++index) {
            const auto* packet = packets[index];
            const auto expected = static_cast<unsigned char>(index == 511 ? 0xff : index);
            packetsIntact = packetsIntact && packet->size == 8;
            for (int byte = 0; byte < packet->size; ++byte)
                packetsIntact = packetsIntact && packet->data[byte] == expected;
        }
        Check(packetsIntact && AudioQueue(renderer) == queue && renderer.ResidentPcmBytes() == resident &&
            renderer.Buffered100ns() == buffered,
            "packet-bound fallback preserves every compressed packet and every queued PCM byte");
        bool commandRan = false;
        Check(session.Enqueue([&commandRan] { commandRan = true; }),
            "audio-first fallback still accepts a session command");
        Commands(session); // Explicit worker-command simulation; the real worker is stopped.
        Check(commandRan && session.commands_.empty(),
            "simulated worker can execute commands after audio-first fallback");

        while (!session.pendingAudioPackets_.empty()) {
            auto* packet = session.pendingAudioPackets_.front();
            session.pendingAudioPackets_.pop_front();
            av_packet_free(&packet);
        }
        session.pendingAudioPacketBytes_ = 0;
        appendPacket(8 * 1024 * 1024 - 1, 0x6d);
        armPreroll();
        session.ResolveAudioPrerollPressure();
        Check(session.playbackPreroll_ && renderer.paused_.load(),
            "a single retained packet below 8 MiB leaves normal preroll active");
        auto* packet = session.pendingAudioPackets_.front();
        if (av_grow_packet(packet, 1) < 0)
            throw std::runtime_error("audio preroll byte-bound packet growth failed");
        packet->data[packet->size - 1] = 0x6d;
        ++session.pendingAudioPacketBytes_;
        const Bytes packetBytes(packet->data, packet->data + packet->size);
        session.ResolveAudioPrerollPressure();
        Check(!session.playbackPreroll_ && !session.audioBlockedUntilVideoFrame_ && !renderer.paused_.load() &&
            session.pendingAudioPackets_.size() == 1 && session.pendingAudioPackets_.front() == packet &&
            session.pendingAudioPacketBytes_ == 8u * 1024u * 1024u &&
            packetBytes == Bytes(packet->data, packet->data + packet->size) && AudioQueue(renderer) == queue,
            "8 MiB packet-byte bound releases preroll without dropping compressed data or PCM");
        session.DoClose();
    }
    static void AudioPoolQueueAudioFrameGate() {
        FFF3FPConfiguration config{};
        config.size = sizeof(config);
        PlayerSession session(config);
        StopWorker(session);
        session.format_ = avformat_alloc_context();
        if (session.format_ == nullptr) throw std::runtime_error("gate test format allocation failed");
        session.format_->start_time = 0;
        auto* audio = avformat_new_stream(session.format_, nullptr);
        auto* video = avformat_new_stream(session.format_, nullptr);
        if (audio == nullptr || video == nullptr) throw std::runtime_error("gate test stream allocation failed");
        audio->codecpar->codec_type = AVMEDIA_TYPE_AUDIO;
        audio->codecpar->codec_id = AV_CODEC_ID_PCM_F32LE;
        audio->time_base = AVRational{1, 48000};
        audio->start_time = 0;
        video->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
        video->time_base = AVRational{1, 25};
        video->start_time = 0;
        session.audioStream_ = audio->index;
        session.videoStream_ = video->index;
        session.seekTarget100ns_ = -1;
        session.state_.store(FFF3FPState::Playing);
        session.audioRenderer_ = std::make_unique<PlayerWasapiRenderer>(L"");
        auto& renderer = *session.audioRenderer_;
        ConfigurePcmOutput(renderer);
        session.playbackPreroll_ = true;
        session.audioBlockedUntilVideoFrame_ = true;
        session.audioResumePendingAfterVideoFrame_ = true;
        renderer.SetPaused(true);
        Check(session.ShouldDelayAudioUntilVideoFrame() && renderer.paused_.load(),
            "direct QueueAudioFrame test starts with a genuine first-video audio gate");
        const auto decoded = session.snapshot_.decodedAudioFrames;
        auto first = NonzeroAudioFrame(64, 13);
        first->pts = first->best_effort_timestamp = 0;
        Bytes expected = AudioPayload(first.get());
        session.QueueAudioFrame(first.get(), session.format_, session.audioStream_);
        Check(QueuedAudioPayload(AudioQueue(renderer)) == expected &&
            renderer.ResidentPcmBytes() == expected.size() && QueuedAudioSilence(AudioQueue(renderer)) == 0 &&
            session.snapshot_.decodedAudioFrames == decoded + 1,
            "QueueAudioFrame retains every nonzero PCM sample while first-video gate is active");
        auto next = NonzeroAudioFrame(64, 14);
        next->pts = next->best_effort_timestamp = 64;
        Join(expected, AudioPayload(next.get()));
        session.QueueAudioFrame(next.get(), session.format_, session.audioStream_);
        Check(AudioQueue(renderer).size() == 2 && QueuedAudioPayload(AudioQueue(renderer)) == expected &&
            renderer.Buffered100ns() == 128LL * 10'000'000 / 48000 &&
            session.snapshot_.decodedAudioFrames == decoded + 2,
            "successive gated QueueAudioFrame calls keep both real PCM frames in order");
        Check(session.ShouldDelayAudioUntilVideoFrame() && session.playbackPreroll_ &&
            session.audioResumePendingAfterVideoFrame_ && renderer.paused_.load() && !renderer.thread_.joinable(),
            "QueueAudioFrame preserves device pause and gate without starting WASAPI");
        session.DoClose();
    }
    static AudioPacket PcmPacket(const AVFrame* frame, const int streamIndex, const std::int64_t pts) {
        const auto bytes = AudioPayload(frame);
        AudioPacket packet(av_packet_alloc());
        if (!packet || av_new_packet(packet.get(), static_cast<int>(bytes.size())) < 0)
            throw std::runtime_error("real PCM regression packet allocation failed");
        std::memcpy(packet->data, bytes.data(), bytes.size());
        packet->stream_index = streamIndex;
        packet->pts = packet->dts = pts;
        packet->duration = frame->nb_samples;
        return packet;
    }
    static void AudioPoolDecoderResume(const bool external) {
        std::printf("PCM decoder continuation lane: %s\n", external ? "external" : "internal");
        FFF3FPConfiguration config{};
        config.size = sizeof(config);
        PlayerSession session(config);
        StopWorker(session);
        auto*& owner = external ? session.externalFormat_ : session.format_;
        auto*& decoder = external ? session.externalAudioDecoder_ : session.audioDecoder_;
        auto& pending = external ? session.externalAudioDecoderOutputPending_ : session.audioDecoderOutputPending_;
        auto& streamIndex = external ? session.externalAudioStream_ : session.audioStream_;
        owner = avformat_alloc_context();
        if (owner == nullptr) throw std::runtime_error("PCM decoder regression format allocation failed");
        owner->start_time = 0;
        auto* stream = avformat_new_stream(owner, nullptr);
        if (stream == nullptr) throw std::runtime_error("PCM decoder regression stream allocation failed");
        stream->time_base = AVRational{1, 48000};
        stream->start_time = 0;
        streamIndex = stream->index;
        const auto* codec = avcodec_find_decoder(AV_CODEC_ID_PCM_F32LE);
        Check(codec != nullptr, "real PCM_F32LE decoder is available");
        decoder = avcodec_alloc_context3(codec);
        if (decoder == nullptr) throw std::runtime_error("PCM decoder context allocation failed");
        decoder->sample_rate = 48000;
        decoder->sample_fmt = AV_SAMPLE_FMT_FLT;
        decoder->block_align = 8;
        decoder->pkt_timebase = stream->time_base;
        av_channel_layout_default(&decoder->ch_layout, 2);
        Check(avcodec_open2(decoder, codec, nullptr) >= 0,
            "real PCM_F32LE decoder opens for 48 kHz stereo samples");
        if (avcodec_parameters_from_context(stream->codecpar, decoder) < 0)
            throw std::runtime_error("PCM decoder regression stream parameters failed");
        session.seekTarget100ns_ = -1;
        session.state_.store(FFF3FPState::Playing);
        session.audioRenderer_ = std::make_unique<PlayerWasapiRenderer>(L"");
        auto& renderer = *session.audioRenderer_;
        ConfigurePcmOutput(renderer);
        session.audioTargetBuffer100ns_ = 64LL * 10'000'000 / 48000;
        auto first = NonzeroAudioFrame(64, 15);
        auto firstPacket = PcmPacket(first.get(), streamIndex, 0);
        Check(session.DecodePacket(decoder, firstPacket.get(), false, owner) == FFFResult::Success && pending,
            "real PCM DecodePacket pauses further receive after filling the duration target");
        const auto firstQueue = AudioQueue(renderer);
        Check(QueuedAudioPayload(firstQueue) == AudioPayload(first.get()) &&
            renderer.Buffered100ns() == session.audioTargetBuffer100ns_ && !session.AudioNeedsData(),
            "real PCM decoder output fills the target with exact source sample bytes");
        const auto decoded = session.snapshot_.decodedAudioFrames;
        Check(!session.PumpPendingAudioOutput() && pending && AudioQueue(renderer) == firstQueue &&
            session.snapshot_.decodedAudioFrames == decoded,
            "full audio queue prevents pending decoder receive without replaying PCM");
        SimulatePcmConsumption(renderer, renderer.ResidentPcmBytes());
        Check(session.AudioNeedsData() && renderer.ResidentPcmBytes() == 0 && renderer.Buffered100ns() == 0,
            "simulated consumption reopens real PCM decoder admission");
        Check(session.PumpPendingAudioOutput() && !pending && AudioQueue(renderer).empty() &&
            session.snapshot_.decodedAudioFrames == decoded,
            "pending decoder resumes with receiveOnly and clears the marker on ordinary EAGAIN");
        AudioFrame probe(av_frame_alloc());
        if (!probe) throw std::runtime_error("PCM receive probe frame allocation failed");
        Check(avcodec_receive_frame(decoder, probe.get()) == AVERROR(EAGAIN),
            "receiveOnly leaves the real decoder waiting for a packet rather than at EOS");
        auto second = NonzeroAudioFrame(64, 16);
        auto secondPacket = PcmPacket(second.get(), streamIndex, 64);
        Check(session.DecodePacket(decoder, secondPacket.get(), false, owner) == FFFResult::Success && pending &&
            session.snapshot_.decodedAudioFrames == decoded + 1,
            "real PCM decoder accepts the next packet after receiveOnly without an accidental EOS");
        const auto secondQueue = AudioQueue(renderer);
        Check(QueuedAudioPayload(secondQueue) == AudioPayload(second.get()) && secondQueue.size() == 1,
            "next decoded PCM packet has exact new samples with no replay of the consumed packet");
        session.FlushDecoderContext(decoder);
        Check(!pending && AudioQueue(renderer) == secondQueue,
            "FlushDecoderContext clears pending receive without rewriting queued PCM");
        SimulatePcmConsumption(renderer, renderer.ResidentPcmBytes());
        auto third = NonzeroAudioFrame(64, 17);
        auto thirdPacket = PcmPacket(third.get(), streamIndex, 128);
        Check(session.DecodePacket(decoder, thirdPacket.get(), false, owner) == FFFResult::Success && pending &&
            QueuedAudioPayload(AudioQueue(renderer)) == AudioPayload(third.get()),
            "real PCM decoder accepts fresh input and relatches pending after Flush");
        const auto thirdQueue = AudioQueue(renderer);
        Check(session.DecodePacket(decoder, nullptr, false, owner) == FFFResult::Success && !pending &&
            AudioQueue(renderer) == thirdQueue,
            "genuine EOS completes the decoder receive loop even while PCM duration is full");
        Check(avcodec_receive_frame(decoder, probe.get()) == AVERROR_EOF,
            "only the genuine nullptr-packet drain puts the real PCM decoder at EOS");
        session.FlushDecoderContext(decoder);
        SimulatePcmConsumption(renderer, renderer.ResidentPcmBytes());
        auto fourth = NonzeroAudioFrame(64, 18);
        auto fourthPacket = PcmPacket(fourth.get(), streamIndex, 192);
        Check(session.DecodePacket(decoder, fourthPacket.get(), false, owner) == FFFResult::Success && pending &&
            QueuedAudioPayload(AudioQueue(renderer)) == AudioPayload(fourth.get()),
            "Flush resets genuine decoder EOS so a later real PCM packet still decodes");
        const auto fourthQueue = AudioQueue(renderer);
        session.FreeDecoderContext(&decoder);
        Check(decoder == nullptr && !pending && AudioQueue(renderer) == fourthQueue,
            "FreeDecoderContext clears the correct pending marker and retains already queued PCM");
        Check(!renderer.thread_.joinable() && !renderer.running_.load(),
            "real codec continuation regression never starts a WASAPI device thread");
        session.DoClose();
    }
    static void AudioPool() {
        AudioPoolOversizedBatch();
        AudioPoolBudgetDecrease();
        AudioPoolPressureHysteresis();
        AudioPoolCacheTrim();
        AudioPoolLogicalGapAndReset();
        AudioPoolFinishTail();
        AudioPoolSessionPreroll();
        AudioPoolQueueAudioFrameGate();
        AudioPoolDecoderResume(false);
        AudioPoolDecoderResume(true);
        AudioBedPlugResampler();
        AudioOutputSourcePredicate();
        ExternalAudioDrainWithoutRenderer();
        IamfFilePumpBudget();
    }
    static void IamfFilePumpBudget() {
        using Budget = IamfAudioDecoder::FilePumpBudget;
        static_assert(Budget::MaxDecoderCalls == 64);
        static_assert(Budget::MaxInputBytes == 256u * 1024u);

        Budget callLimit{};
        bool zeroByteCallsAccepted = true;
        for (std::size_t call = 0; call < Budget::MaxDecoderCalls; ++call)
            zeroByteCallsAccepted = callLimit.TryBeginCall(0) && zeroByteCallsAccepted;
        Check(zeroByteCallsAccepted && callLimit.decoderCalls == Budget::MaxDecoderCalls &&
            callLimit.inputBytes == 0 && callLimit.Exhausted(),
            "zero-byte IAMF decode attempts still consume the per-pump call budget");
        Check(!callLimit.TryBeginCall(0) && callLimit.decoderCalls == Budget::MaxDecoderCalls,
            "IAMF pump rejects the call immediately beyond its exact 64-call limit");

        Budget byteLimit{};
        Check(byteLimit.RemainingInputBytes() == Budget::MaxInputBytes &&
            byteLimit.LimitInput(Budget::MaxInputBytes + 1) == Budget::MaxInputBytes,
            "IAMF input clamp exposes the exact 256 KiB per-pump boundary");
        Check(!byteLimit.TryBeginCall(Budget::MaxInputBytes + 1) &&
            byteLimit.decoderCalls == 0 && byteLimit.inputBytes == 0,
            "IAMF pump rejects a chunk one byte above the input budget without charging it");
        Check(byteLimit.TryBeginCall(Budget::MaxInputBytes) &&
            byteLimit.decoderCalls == 1 && byteLimit.inputBytes == Budget::MaxInputBytes &&
            byteLimit.RemainingInputBytes() == 0 && byteLimit.Exhausted(),
            "IAMF pump accepts one chunk exactly at the 256 KiB limit");
        Check(!byteLimit.TryBeginCall(1) && byteLimit.decoderCalls == 1 &&
            byteLimit.inputBytes == Budget::MaxInputBytes,
            "IAMF pump rejects input beyond the exact byte limit without changing counters");

        const auto fillOnePump = [](Budget& budget) {
            bool accepted = true;
            constexpr auto chunkBytes = Budget::MaxInputBytes / Budget::MaxDecoderCalls;
            for (std::size_t call = 0; call < Budget::MaxDecoderCalls; ++call) {
                const auto limited = budget.LimitInput(chunkBytes);
                accepted = budget.TryBeginCall(limited) && limited == chunkBytes && accepted;
            }
            return accepted;
        };
        Budget firstPump{};
        Check(fillOnePump(firstPump) && firstPump.decoderCalls == Budget::MaxDecoderCalls &&
            firstPump.inputBytes == Budget::MaxInputBytes && firstPump.Exhausted(),
            "IAMF pump accumulates chunk bytes and decoder calls to both exact limits");
        Budget nextPump{};
        Check(nextPump.decoderCalls == 0 && nextPump.inputBytes == 0 &&
            nextPump.RemainingInputBytes() == Budget::MaxInputBytes && fillOnePump(nextPump) &&
            nextPump.decoderCalls == Budget::MaxDecoderCalls &&
            nextPump.inputBytes == Budget::MaxInputBytes && nextPump.Exhausted(),
            "a new IAMF pump budget resets cumulative chunk and call accounting");
    }
    static std::string SpatialMockModulePath() {
        std::array<wchar_t, 32768> executable{};
        const auto length = GetModuleFileNameW(nullptr, executable.data(),
            static_cast<DWORD>(executable.size()));
        if (length == 0 || length >= executable.size())
            throw std::runtime_error("could not resolve the security regression executable path");
        std::wstring path(executable.data(), length);
        const auto separator = path.find_last_of(L"\\/");
        if (separator == std::wstring::npos)
            throw std::runtime_error("security regression executable path has no directory");
        path.resize(separator + 1);
        path += L"SpatialMockModule.dll";
        const auto bytes = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1,
            nullptr, 0, nullptr, nullptr);
        if (bytes <= 1) throw std::runtime_error("could not encode the spatial mock module path");
        std::string utf8(static_cast<std::size_t>(bytes), '\0');
        if (WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, utf8.data(), bytes,
            nullptr, nullptr) != bytes)
            throw std::runtime_error("could not encode the spatial mock module path");
        utf8.resize(static_cast<std::size_t>(bytes - 1));
        return utf8;
    }
    static void AudioOutputSourcePredicate() {
        // Predicate coverage only: this does not simulate a physical device resume.
        FFF3FPConfiguration config{};
        config.size = sizeof(config);
        PlayerSession session(config);
        StopWorker(session);
        Check(!session.HasAudioOutputSource(), "empty session has no audio output source");

        session.audioDecoder_ = avcodec_alloc_context3(nullptr);
        Check(session.audioDecoder_ != nullptr && session.HasAudioOutputSource(),
            "internal FFmpeg decoder owns an output source");
        avcodec_free_context(&session.audioDecoder_);
        session.externalAudioDecoder_ = avcodec_alloc_context3(nullptr);
        Check(session.externalAudioDecoder_ != nullptr && session.HasAudioOutputSource(),
            "external FFmpeg decoder owns an output source");
        avcodec_free_context(&session.externalAudioDecoder_);

        session.iamfDecoder_ = std::make_unique<IamfAudioDecoder>();
        Check(session.HasAudioOutputSource(), "IAMF decoder owner counts as an audio source");
        session.iamfDecoder_.reset();
        session.licensedSpatialPending_ = true;
        Check(session.HasAudioOutputSource(), "pending licensed spatial stream counts as an audio source");
        session.licensedSpatialPending_ = false;

        session.ptLane_.Arm();
        Check(session.HasAudioOutputSource(), "armed passthrough track counts as an audio source");
        session.ptLane_.Disarm();
        session.ptLane_.Arm();
        session.ptLane_.MarkEngaged(FFF3FP_PT_CODEC_TYPE2);
        Check(session.HasAudioOutputSource(), "engaged passthrough track counts as an audio source");
        session.ptLane_.Disarm();

        const auto modulePath = SpatialMockModulePath();
        std::string error;
        session.licensedSpatial_ = std::make_unique<FFFPlayer::Spatial::LicensedSpatialHost>();
        Check(session.licensedSpatial_->Open(modulePath, error), "v1 spatial test module loads");
        Check(session.licensedSpatial_->Loaded() && !session.licensedSpatial_->HasStream() &&
            !session.HasAudioOutputSource(), "loaded v1 module without an open stream is not an audio source");
        FFF3FP_LSStreamDesc v1{};
        v1.size = sizeof(v1);
        v1.version = FFF3FP_LS_API_VERSION;
        v1.codecId = 0x15003;
        v1.sampleRate = 48000;
        v1.sourceChannels = 6;
        v1.targetChannels = 2;
        v1.targetSampleRate = 48000;
        v1.route = FFF3FP_LS_ROUTE_PCM_BINAURAL;
        Check(session.licensedSpatial_->OpenStream(v1, error) && session.HasAudioOutputSource(),
            "open v1 spatial stream owns an audio output source");
        session.licensedSpatial_.reset();

        session.spatialInput_ = std::make_unique<FFFPlayer::Spatial::SpatialInputHost>();
        Check(session.spatialInput_->Open(modulePath, error), "v2 spatial input test module loads");
        Check(session.spatialInput_->Loaded() && !session.spatialInput_->HasStream() &&
            !session.HasAudioOutputSource(), "loaded v2 module without an open stream is not an audio source");
        FFF3FP_SIOpenDesc v2{};
        v2.size = sizeof(v2);
        v2.version = FFF3FP_SI_API_VERSION;
        v2.codecId = 0x15003;
        v2.sourceSampleRate = 48000;
        v2.sourceChannels = 6;
        v2.sourceLayout = FFF3FP_SI_LAYOUT_5_1;
        v2.outputSampleRate = 48000;
        v2.outputChannels = 2;
        v2.outputLayout = FFF3FP_SI_LAYOUT_STEREO;
        v2.headphone = 1;
        Check(session.spatialInput_->OpenStream(v2, error) && session.HasAudioOutputSource(),
            "open v2 spatial input stream owns an audio output source");
        session.spatialInput_.reset();
    }
    static void ExternalAudioDrainWithoutRenderer() {
        FFF3FPConfiguration config{};
        config.size = sizeof(config);
        PlayerSession session(config);
        StopWorker(session);
        AVFormatContext externalFormat{};
        AVCodecContext externalDecoder{};
        session.externalFormat_ = &externalFormat;
        session.externalAudioDecoder_ = &externalDecoder;
        session.externalAudioInputEnded_ = true;
        session.externalAudioSourceDrained_ = true;
        session.audioOutputFinalizationStarted_ = true;
        session.tempoDrained_ = true;
        session.PumpExternalAudio();
        Check(session.externalAudioDrained_,
            "external audio EOF completes without dereferencing an unavailable renderer");
        session.externalAudioDecoder_ = nullptr;
        session.externalFormat_ = nullptr;
    }
    using EventRecord = std::pair<FFF3FPEvent, std::string>;
    static void __cdecl CaptureEvent(void* context, const FFF3FPEvent type,
        const char* detail) {
        auto* events = static_cast<std::vector<EventRecord>*>(context);
        events->emplace_back(type, detail != nullptr ? detail : "");
    }
    static void StopWorker(PlayerSession& s) {
        { std::lock_guard lock(s.mutex_); s.terminate_ = true; }
        s.commandCondition_.notify_all();
        s.worker_.join();
        s.terminate_ = false;
    }
    static void Commands(PlayerSession& s) {
        std::deque<PlayerSession::Command> pending;
        { std::lock_guard lock(s.mutex_); pending.swap(s.commands_); }
        for (auto& command : pending) command();
    }
    static void Paths(const std::string& local) {
        for (const auto* prefix : {"\\/", "/\\", "\\\\", "//", "\\\\?\\UNC\\", "\\\\.\\"}) {
            std::string normalized, error;
            Check(!PlayerSession::NormalizeLocalPath((std::string(prefix) + "invalid.example/share/file.mp4").c_str(), normalized, error), "native UNC aliases rejected");
        }
        std::string normalized, error;
        Check(PlayerSession::NormalizeLocalPath(local.c_str(), normalized, error), "native local path accepted");
    }
    static void DirectReadResume() {
        std::vector<EventRecord> events;
        FFF3FPConfiguration config{};
        config.size = sizeof(config);
        config.eventCallback = &CaptureEvent;
        config.eventCallbackContext = &events;
        PlayerSession s(config);
        StopWorker(s);
        events.clear(); // Ignore the worker's shutdown state event.

        s.state_.store(FFF3FPState::Playing);
        s.audioResumePendingAfterVideoFrame_ = true;
        s.inputCachePaused_ = true;
        s.inputStarvedSinceMs_ = 123;
        s.ResumeInputAfterDirectRead(true, 0);
        s.ResumeInputAfterDirectRead(true, 0);
        Check(!s.inputCachePaused_ && s.inputStarvedSinceMs_ == 0,
            "direct read success clears buffering pause and starvation timer");
        Check(!s.audioResumePendingAfterVideoFrame_,
            "direct read recovery reapplies the playing audio gate");
        Check(events.size() == 1 && events[0].first == FFF3FPEvent::OperationCompleted &&
            events[0].second == "{\"operation\":\"buffering\",\"active\":false}",
            "direct read recovery emits buffering inactive exactly once");

        s.inputCachePaused_ = true;
        s.inputStarvedSinceMs_ = 234;
        s.ResumeInputAfterDirectRead(false, 0);
        Check(s.inputCachePaused_ && s.inputStarvedSinceMs_ == 234 && events.size() == 1,
            "pump read does not release buffering pause");

        s.inputCachePaused_ = true;
        s.inputStarvedSinceMs_ = 345;
        s.ResumeInputAfterDirectRead(false, 0);
        Check(s.inputCachePaused_ && s.inputStarvedSinceMs_ == 345 && events.size() == 1,
            "cache read does not release buffering pause");

        s.inputCachePaused_ = true;
        s.inputStarvedSinceMs_ = 456;
        s.ResumeInputAfterDirectRead(true, -1);
        Check(s.inputCachePaused_ && s.inputStarvedSinceMs_ == 456 && events.size() == 1,
            "failed direct read does not release buffering pause");

        s.inputCachePaused_ = false;
        s.inputStarvedSinceMs_ = 567;
        s.ResumeInputAfterDirectRead(true, 0);
        Check(!s.inputCachePaused_ && s.inputStarvedSinceMs_ == 567 && events.size() == 1,
            "unpaused direct read does not reset state or emit buffering event");
    }
    static void Tap() {
        FFF3FPConfiguration config{};
        config.size = sizeof(config);
        PlayerSession s(config);
        StopWorker(s);
        const auto* codec = avcodec_find_decoder(AV_CODEC_ID_PCM_F32LE);
        s.audioDecoder_ = avcodec_alloc_context3(codec);
        s.audioDecoder_->sample_rate = 48000;
        av_channel_layout_default(&s.audioDecoder_->ch_layout, 2);
        Check(avcodec_open2(s.audioDecoder_, codec, nullptr) == 0, "shadow PCM decoder opened");
        std::uint8_t pcm[16 * sizeof(float) + AV_INPUT_BUFFER_PADDING_SIZE]{};
        for (int i = 0; i < 100; ++i) {
            Check(s.EnableAudioTap(nullptr) == FFFResult::Success, "tap enable");
            Commands(s);
            std::weak_ptr<AsrAudioTap> old = s.asrTapWorker_;
            Check(s.audioRenderer_ == nullptr, "shadow lane without PCM renderer");
            Check(s.EnableAudioTap(nullptr) == FFFResult::Success, "tap replacement queued");
            Check(!old.expired(), "worker owns old tap until command");
            s.FeedAsrShadow(pcm, 16 * sizeof(float), 0, 0);
            Check(s.asrTapWorker_->BlocksProduced() == 1, "retired tap still produces safely");
            Commands(s);
            Check(old.expired(), "retired tap released after command");
            old = s.asrTapWorker_;
            s.DisableAudioTap();
            s.EnableAudioTap(nullptr);
            Check(!old.expired(), "disable retains tap until queued uninstall");
            Commands(s);
            Check(old.expired() && s.asrTapWorker_ != nullptr, "disable-enable command ordering");
            s.DisableAudioTap(); Commands(s);
            Check(s.asrTapWorker_ == nullptr, "tap disabled");
        }
        s.DoClose();
    }
    static void Tempo() {
        const auto low = std::numeric_limits<std::int64_t>::min() + 1;
        const auto high = std::numeric_limits<std::int64_t>::max();
        for (const auto [position, origin] : std::vector<std::pair<std::int64_t, std::int64_t>>{
            {0, 0}, {-100, 0}, {-10000000, 0}, {AV_NOPTS_VALUE, 0},
            {0, high}, {low, 0}, {low, high}, {low, high - 9999998}}) {
            FFF3FPConfiguration config{}; config.size = sizeof(config);
            PlayerSession s(config); StopWorker(s);
            s.playbackRate_.store(1.25);
            s.tempoOrigin_.store(origin);
            auto* frame = av_frame_alloc();
            Check(frame != nullptr, "tempo frame allocated");
            frame->format = AV_SAMPLE_FMT_FLT; frame->sample_rate = 48000; frame->nb_samples = 16;
            av_channel_layout_default(&frame->ch_layout, 2);
            Check(av_frame_get_buffer(frame, 0) >= 0, "tempo frame buffer allocated");
            std::memset(frame->data[0], 0, 16 * 2 * sizeof(float));
            Check(s.TempoAudio(frame, position, 0) == FFFResult::Success, "tempo timestamp boundary accepted without invalid trim");
            av_frame_free(&frame);
            s.DoClose();
        }
    }

    static void Seek(const std::string& path) {
        for (bool skip : {true, false}) {
            SetEnvironmentVariableW(L"FFF_SEEK_SKIP", skip ? L"1" : L"0");
            FFF3FPConfiguration config{}; config.size = sizeof(config);
            PlayerSession s(config); StopWorker(s);
            Check(avformat_open_input(&s.format_, path.c_str(), nullptr, nullptr) == 0 &&
                avformat_find_stream_info(s.format_, nullptr) >= 0, "seek fixture open");
            s.videoStream_ = av_find_best_stream(s.format_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
            Check(s.videoStream_ >= 0, "seek fixture video stream");
            auto* codec = avcodec_find_decoder(s.format_->streams[s.videoStream_]->codecpar->codec_id);
            s.videoDecoder_ = avcodec_alloc_context3(codec);
            avcodec_parameters_to_context(s.videoDecoder_, s.format_->streams[s.videoStream_]->codecpar);
            // An unopened GPU context deterministically exercises send-packet failure
            // and the real CPU fallback, including its nested seek.
            auto* original = s.videoDecoder_;
            s.snapshot_.decodeMode = FFF3FPDecodeMode::Gpu;
            s.snapshot_.position100ns = 0;
            s.seekTarget100ns_ = 100000000;
            s.appliedSkipRung_ = 1;
            s.DecodeUntilSeekTarget(false);
            Check(s.videoDecoder_ != original && s.snapshot_.decodeMode == FFF3FPDecodeMode::Cpu, "seek executes real GPU-to-CPU replacement");
            Check(s.videoDecoder_->skip_frame == (skip ? AVDISCARD_NONREF : AVDISCARD_DEFAULT), "seek restores live decoder discard policy");
            s.seekTarget100ns_ = 100000000;
            s.DecodeUntilSeekTarget(false);
            Check(s.seekTarget100ns_ < 0, "CPU seek drains EOF without pending target");
            s.DoClose(); // The fixture stopped the real worker before installing this input.
        }
        SetEnvironmentVariableW(L"FFF_SEEK_SKIP", nullptr);
    }
};

namespace FFFPrefetch {
AVFrame* SecurityDecodeStill(const std::string&, std::uint64_t, bool);
std::uint64_t SecurityFrameBytes(const AVFrame*);
struct PrefetchSecurityRegression {
    static void Run(const std::string& root) {
        auto& service = PrefetchService::Instance();
        {
            std::lock_guard lock(service.mutex_);
            service.ReleaseAllLocked();
            const auto budget = service.budgetBytes_;
            service.budgetBytes_ = 100;
            Check(!service.EnforceBudgetLocked(0), "zero-sized frame rejected");
            Check(!service.EnforceBudgetLocked(101) && !service.EnforceBudgetLocked(UINT64_MAX), "oversized and overflowing admission rejected");
            Check(service.EnforceBudgetLocked(100), "exact cache budget accepted");
            PrefetchService::StillEntry entry{}; entry.bytes = 80;
            service.stills_["old"] = entry; service.cachedBytes_ = 80;
            Check(service.EnforceBudgetLocked(30) && service.cachedBytes_ == 0 && service.stills_.empty(), "cache evicts before admission");
            service.budgetBytes_ = budget;
        }
        for (const auto* name : {"small.bmp", "4k.bmp", "8k.bmp", "small.png", "small.jpg", "small.webp", "small.tiff", "small.avif"}) {
            auto* frame = SecurityDecodeStill(root + "/" + name, 256ull * 1024 * 1024, false);
            Check(frame != nullptr, "ordinary still prefetched");
            Check(SecurityFrameBytes(frame) > 0 && SecurityFrameBytes(frame) <= 256ull * 1024 * 1024, "prefetch actual allocation charged");
            av_frame_free(&frame);
        }
        auto* tooLarge = SecurityDecodeStill(root + "/8k.bmp", 16ull * 1024 * 1024, false);
        Check(tooLarge == nullptr, "oversized decode refused before frame allocation");
        auto* cancelled = SecurityDecodeStill(root + "/small.bmp", 256ull * 1024 * 1024, true);
        Check(cancelled == nullptr, "cancelled still decode refused");
        auto* tagged = SecurityDecodeStill(root + "/small.bmp", 256ull * 1024 * 1024, false);
        Check(tagged != nullptr, "side data fixture decoded");
        const auto pixels = SecurityFrameBytes(tagged);
        Check(av_frame_new_side_data(tagged, AV_FRAME_DATA_ICC_PROFILE, 32768) != nullptr, "ICC side data allocated");
        Check(SecurityFrameBytes(tagged) >= pixels + 32768, "ICC allocation included in frame charge");
        {
            std::lock_guard lock(service.mutex_);
            const auto budget = service.budgetBytes_;
            service.budgetBytes_ = pixels + 16384;
            Check(!service.EnforceBudgetLocked(SecurityFrameBytes(tagged)), "oversized side data cannot enter cache");
            service.budgetBytes_ = budget;
            Check(service.EnforceBudgetLocked(SecurityFrameBytes(tagged)), "ordinary ICC frame fits normal budget");
        }
        av_frame_free(&tagged);
    }
};
}

extern "C" __declspec(dllexport) int FFF3FP_RunSecurityRegression(const char* root) {
    try {
        checks = 0;
        TimedTextStrokeStyleTests();
        AvifTests();
        PlayerSecurityRegression::Ac4PassthroughMapping();
        PlayerSecurityRegression::ExternalLicensedFallbackStaysScoped();
        PlayerSecurityRegression::Paths(std::string(root) + "/small.bmp");
        PlayerSecurityRegression::DirectReadResume();
        PlayerSecurityRegression::AudioPool();
        PlayerSecurityRegression::Tap();
        PlayerSecurityRegression::Tempo();
        PlayerSecurityRegression::Seek(std::string(root) + "/seek.mp4");
        FFFPrefetch::PrefetchSecurityRegression::Run(root);
        std::printf("Native security regression: %d passed\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
}

extern "C" __declspec(dllexport) int FFF3FP_RunAudioRouteRegression() {
    try {
        checks = 0;
        PlayerSecurityRegression::Ac4PassthroughMapping();
        PlayerSecurityRegression::ExternalLicensedFallbackStaysScoped();
        std::printf("Audio route regression: %d passed\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
}

extern "C" __declspec(dllexport) int FFF3FP_RunInputPauseRegression() {
    try {
        checks = 0;
        PlayerSecurityRegression::DirectReadResume();
        std::printf("Input pause recovery regression: %d passed\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
}

extern "C" __declspec(dllexport) int FFF3FP_RunAudioPoolRegression() {
    try {
        checks = 0;
        PlayerSecurityRegression::AudioPool();
        std::printf("Audio PCM pool regression: %d passed\n", checks);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAIL %s\n", error.what());
        return 1;
    }
}
