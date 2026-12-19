#include "3FP/Audio/AudioPipeline.h"

#include <array>
#include <cstdio>

namespace {

int failures = 0;

void Check(const bool condition, const char* message) noexcept {
    if (condition) return;
    std::fprintf(stderr, "[audio-pipeline] FAIL: %s\n", message);
    ++failures;
}

FFFPlayer::AudioPipeline::BedDisposition LegacyBedRoute(
    const int channels, const bool spatiallyProcessed, const bool mono,
    const bool plugInstalled, const int outputChannels, const bool binauralWanted,
    const int maximumPlugChannels) noexcept {
    using FFFPlayer::AudioPipeline::BedDisposition;
    if (spatiallyProcessed || mono || !plugInstalled) return BedDisposition::Native;
    if (outputChannels != 2 || !binauralWanted) return BedDisposition::Native;
    if (channels <= 0 || channels == 2) return BedDisposition::Native;
    if (channels > maximumPlugChannels) return BedDisposition::Declined;
    return BedDisposition::ProbePlug;
}

struct Pcm {
    std::array<float, 4> samples{};
};

void TestRouteEquivalence() noexcept {
    using namespace FFFPlayer::AudioPipeline;
    for (int channels = -1; channels <= 20; ++channels) {
        for (int processed = 0; processed != 2; ++processed) {
            for (int mono = 0; mono != 2; ++mono) {
                for (int installed = 0; installed != 2; ++installed) {
                    for (int outputChannels : {0, 1, 2, 6}) {
                        for (int binaural = 0; binaural != 2; ++binaural) {
                            const BedPolicy policy{mono != 0, installed != 0,
                                outputChannels, binaural != 0, 16};
                            const PcmFrameState frame{1, channels, processed != 0};
                            const auto actual = PlanBed(frame, policy);
                            const auto expected = LegacyBedRoute(channels, processed != 0,
                                mono != 0, installed != 0, outputChannels,
                                binaural != 0, 16);
                            Check(actual == expected,
                                "bed route matches the previous frame-selection rules");
                        }
                    }
                }
            }
        }
    }
    Check(PlanBed({0, 6, false}, {false, true, 2, true, 16}) ==
        BedDisposition::Native,
        "invalid empty frame is never routed into the external bed seam");
    Check(PlanBed({1, 6, false}, {false, true, 2, true, 16}) ==
        BedDisposition::ProbePlug,
        "an eligible decoded bed retains the legacy plug opportunity");
    Check(PlanBed({1, 2, true}, {false, true, 2, true, 16}) ==
        BedDisposition::Native,
        "a rendered frame cannot be placed a second time by the bed plug");

    using FFFPlayer::AudioPipeline::NativeSpatialCandidate;
    for (int frames = -1; frames <= 4; ++frames) {
        for (int channels = -1; channels <= 8; ++channels) {
            for (int processed = 0; processed != 2; ++processed) {
                for (int endpointReady = 0; endpointReady != 2; ++endpointReady) {
                    const bool expected = endpointReady != 0 && frames > 0 &&
                        channels > 2 && processed == 0;
                    Check(NativeSpatialCandidate({frames, channels, processed != 0},
                        endpointReady != 0) == expected,
                        "native bridge candidate matches previous eligibility rules");
                }
            }
        }
    }
}

void TestPcmHandoff() noexcept {
    using FFFPlayer::AudioPipeline::PreparePcm;
    Pcm source{{0.125f, -0.25f, 0.5f, -1.0f}};
    Pcm captured{};
    Pcm rendered{};
    int observed = 0;
    int transformed = 0;

    const auto handoff = PreparePcm(&source,
        [&](const Pcm* frame) noexcept {
            ++observed;
            captured = *frame;
            // The transform must see the source unchanged after observation.
            Check(frame->samples == source.samples,
                "transform receives the exact source sample sequence");
        },
        [&](Pcm* frame) noexcept -> Pcm* {
            ++transformed;
            Check(frame == &source, "transform receives the original source frame");
            rendered.samples = {frame->samples[0] + 0.1f,
                frame->samples[1] + 0.1f, frame->samples[2] + 0.1f,
                frame->samples[3] + 0.1f};
            return &rendered;
        });

    Check(observed == 1 && transformed == 1,
        "one accepted source frame is observed and transformed once");
    Check(captured.samples == source.samples,
        "source tap receives the unmodified PCM samples");
    Check(handoff.frame == &rendered && handoff.replacement == &rendered,
        "successful transform hands its output to downstream stages");
    Check(handoff.frame->samples == rendered.samples,
        "downstream receives the transform output sample sequence");
    Check(source.samples == std::array<float, 4>{0.125f, -0.25f, 0.5f, -1.0f},
        "source frame remains unmodified by the handoff coordinator");

    observed = 0;
    transformed = 0;
    const auto fallback = PreparePcm(&source,
        [&](const Pcm* frame) noexcept { ++observed; captured = *frame; },
        [&](Pcm*) noexcept -> Pcm* { ++transformed; return nullptr; });
    Check(observed == 1 && transformed == 1,
        "a failed optional transform still has one source observation");
    Check(fallback.frame == &source && fallback.replacement == nullptr,
        "failed transform preserves the original frame for PCM fallback");
    Check(fallback.frame->samples == source.samples && captured.samples == source.samples,
        "failed transform preserves the original sample sequence");

    observed = 0;
    transformed = 0;
    const auto drain = PreparePcm(static_cast<Pcm*>(nullptr),
        [&](const Pcm*) noexcept { ++observed; },
        [&](Pcm*) noexcept -> Pcm* { ++transformed; return nullptr; });
    Check(drain.frame == nullptr && drain.replacement == nullptr &&
        observed == 0 && transformed == 0,
        "drain carries no source frame and is not tapped or transformed");
}

} // namespace

int main() {
    TestRouteEquivalence();
    TestPcmHandoff();
    if (failures != 0) {
        std::fprintf(stderr, "[audio-pipeline] %d failure(s)\n", failures);
        return 1;
    }
    std::puts("[audio-pipeline] all checks passed");
    return 0;
}
