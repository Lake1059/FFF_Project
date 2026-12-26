#include "3FP/Audio/AudioPipeline.h"
#include "3FP/Audio/AsrAudioTap.h"

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
}

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

namespace {

int failures = 0;

void Check(const bool condition, const char* message) noexcept {
    if (condition) return;
    std::fprintf(stderr, "[audio-pipeline-avframe] FAIL: %s\n", message);
    ++failures;
}

struct FrameOwner {
    AVFrame* frame = nullptr;
    explicit FrameOwner(AVFrame* value) noexcept : frame(value) {}
    FrameOwner(const FrameOwner&) = delete;
    FrameOwner& operator=(const FrameOwner&) = delete;
    FrameOwner(FrameOwner&& other) noexcept : frame(std::exchange(other.frame, nullptr)) {}
    ~FrameOwner() { av_frame_free(&frame); }
};

FrameOwner MakeStereoFrame(const std::array<float, 4>& left,
    const std::array<float, 4>& right, const std::int64_t pts) noexcept {
    FrameOwner owner{av_frame_alloc()};
    if (owner.frame == nullptr) return owner;
    owner.frame->format = AV_SAMPLE_FMT_FLTP;
    owner.frame->sample_rate = 48'000;
    owner.frame->nb_samples = static_cast<int>(left.size());
    owner.frame->pts = pts;
    av_channel_layout_default(&owner.frame->ch_layout, 2);
    if (av_frame_get_buffer(owner.frame, 0) < 0) {
        av_frame_free(&owner.frame);
        return owner;
    }
    std::memcpy(owner.frame->extended_data[0], left.data(), sizeof(left));
    std::memcpy(owner.frame->extended_data[1], right.data(), sizeof(right));
    return owner;
}

bool CheckFrameSamples(const AVFrame* const frame,
    const std::array<float, 4>& left, const std::array<float, 4>& right) noexcept {
    if (frame == nullptr || frame->nb_samples != static_cast<int>(left.size()) ||
        frame->ch_layout.nb_channels != 2 ||
        frame->format != AV_SAMPLE_FMT_FLTP) return false;
    return std::memcmp(frame->extended_data[0], left.data(), sizeof(left)) == 0 &&
        std::memcmp(frame->extended_data[1], right.data(), sizeof(right)) == 0;
}

void TestTapSeesIngressAndOutputHandoff() noexcept {
    using FFFPlayer::AudioPipeline::PreparePcm;
    constexpr std::array<float, 4> sourceLeft{0.125f, -0.25f, 0.5f, -1.0f};
    constexpr std::array<float, 4> sourceRight{-0.75f, 0.625f, -0.125f, 0.25f};
    constexpr std::array<float, 4> renderedLeft{0.1f, 0.2f, 0.3f, 0.4f};
    constexpr std::array<float, 4> renderedRight{-0.1f, -0.2f, -0.3f, -0.4f};
    auto source = MakeStereoFrame(sourceLeft, sourceRight, 9'999);
    auto rendered = MakeStereoFrame(renderedLeft, renderedRight, 8'888);
    Check(source.frame != nullptr && rendered.frame != nullptr,
        "FFmpeg allocates source and rendered AVFrames");
    if (source.frame == nullptr || rendered.frame == nullptr) return;

    AsrAudioTap tap(FFF3FP_AUDIO_TAP_MIN_RING_BYTES);
    tap.NoteGeneration(17);
    int stage = 0;
    const auto handoff = PreparePcm(source.frame,
        [&](const AVFrame* frame) noexcept {
            Check(stage == 0, "source tap runs before the transform callback");
            stage = 1;
            tap.Produce(frame, 1'234'567);
        },
        [&](AVFrame* frame) noexcept -> AVFrame* {
            Check(stage == 1, "transform runs after the source tap");
            Check(frame == source.frame, "transform receives the source AVFrame");
            stage = 2;
            return rendered.frame;
        });

    Check(stage == 2 && tap.BlocksProduced() == 1,
        "one input AVFrame produces exactly one tap block");
    Check(handoff.frame == rendered.frame && handoff.replacement == rendered.frame,
        "downstream receives the rendered AVFrame");
    Check(CheckFrameSamples(source.frame, sourceLeft, sourceRight),
        "tap observation leaves the source AVFrame samples unchanged");
    Check(CheckFrameSamples(handoff.frame, renderedLeft, renderedRight),
        "the rendered sample planes remain the downstream payload");

    std::array<std::uint8_t, 64> payload{};
    FFF3FPAudioTapBlock block{};
    const auto consumed = tap.Consume(payload.data(), payload.size(), block);
    Check(consumed == AsrAudioTap::ConsumeResult::Ok,
        "real AsrAudioTap consumes the captured AVFrame");
    Check(block.generation == 17 && block.position100ns == 1'234'567 &&
        block.frames == 4 && block.sampleRate == 48'000 && block.channels == 2 &&
        block.sampleFormat == AV_SAMPLE_FMT_FLTP,
        "tap metadata comes from the ingress frame and session position");
    Check(block.bytesWritten == 2 * 4 * sizeof(float),
        "tap reports the exact planar PCM payload size");
    Check(std::memcmp(payload.data(), sourceLeft.data(), sizeof(sourceLeft)) == 0 &&
        std::memcmp(payload.data() + sizeof(sourceLeft), sourceRight.data(),
            sizeof(sourceRight)) == 0,
        "tap payload contains source planes, not rendered output planes");

    const auto fallback = PreparePcm(source.frame,
        [&](const AVFrame* frame) noexcept { tap.Produce(frame, 1'300'000); },
        [](AVFrame*) noexcept -> AVFrame* { return nullptr; });
    Check(fallback.frame == source.frame && fallback.replacement == nullptr,
        "a declined spatial transform preserves the source AVFrame for playback");
    Check(CheckFrameSamples(fallback.frame, sourceLeft, sourceRight),
        "fallback playback sample planes are unchanged");
    Check(tap.BlocksProduced() == 2,
        "fallback input is tapped once without retry duplication");

    const auto beforeDrain = tap.BlocksProduced();
    const auto drain = PreparePcm(static_cast<AVFrame*>(nullptr),
        [&](const AVFrame* frame) noexcept { tap.Produce(frame, 0); },
        [](AVFrame*) noexcept -> AVFrame* { return nullptr; });
    Check(drain.frame == nullptr && drain.replacement == nullptr &&
        tap.BlocksProduced() == beforeDrain,
        "null drain neither creates a tap block nor a rendered frame");
}

} // namespace

int main() {
    TestTapSeesIngressAndOutputHandoff();
    if (failures != 0) {
        std::fprintf(stderr, "[audio-pipeline-avframe] %d failure(s)\n", failures);
        return 1;
    }
    std::puts("[audio-pipeline-avframe] all checks passed");
    return 0;
}
