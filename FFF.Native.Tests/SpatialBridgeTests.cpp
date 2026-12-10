// Bridge test: AVFrame 5.1 -> SpatialFrame -> SpatialEngine -> AVFrame.
// This is the seam PlayerSession uses before tempo/WASAPI.

#include "3FP/Audio/SpatialAudioBridge.h"

#include <cmath>
#include <cstdio>
#include <string>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/samplefmt.h>
}

namespace {

int failures = 0;

void Check(const bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "[spatial-bridge-test] FAIL: %s\n", what);
    ++failures;
}

AVFrame* Make51Frame() {
    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) return nullptr;
    frame->format = AV_SAMPLE_FMT_FLTP;
    frame->sample_rate = 48000;
    frame->nb_samples = 16;
    av_channel_layout_default(&frame->ch_layout, 6);
    if (av_frame_get_buffer(frame, 32) < 0) {
        av_frame_free(&frame);
        return nullptr;
    }
    for (int channel = 0; channel < 6; ++channel) {
        auto* plane = reinterpret_cast<float*>(frame->extended_data[channel]);
        for (int sample = 0; sample < frame->nb_samples; ++sample) {
            plane[sample] = static_cast<float>(channel + 1);
        }
    }
    return frame;
}

} // namespace

int main() {
    using namespace FFFPlayer::Spatial;

    SpatialAudioBridge bridge;
    std::string error;
    Check(bridge.Configure(48000, 6, error), "configure 5.1 bridge");

    AVFrame* source = Make51Frame();
    Check(source != nullptr, "allocate 5.1 source frame");
    if (source != nullptr) {
        Check(bridge.ShouldProcess(source), "5.1 source enters the bridge");
        AVFrame* rendered = bridge.Process(source, 0, error);
        Check(rendered != nullptr, "bridge renders 5.1");
        if (rendered != nullptr) {
            Check(rendered->ch_layout.nb_channels == 6, "bridge keeps 5.1 output");
            Check(rendered->nb_samples == 16, "bridge keeps frame count");
            Check(reinterpret_cast<float*>(rendered->extended_data[0])[0] == 1.0f,
                "bridge preserves FL");
            Check(reinterpret_cast<float*>(rendered->extended_data[1])[0] == 2.0f,
                "bridge preserves FR");
            Check(av_dict_get(rendered->metadata, "FFF3FP_SPATIAL_PROCESSED", nullptr, 0) != nullptr,
                "bridge marks the rendered frame");
            av_frame_free(&rendered);
        }
        av_frame_free(&source);
    }

    // Host tuning rides on top of the endpoint geometry: the bridge keeps its
    // sample rate/channel count and only replaces the post-stage fields.
    {
        SpatialRenderConfig tuning;
        tuning.masterGainDb = 0.0f;
        tuning.bassManagement = true;
        tuning.bassCrossoverHz = 80.0f;
        tuning.bassGainDb = 0.0f;
        tuning.limiter = true;
        tuning.limiterThresholdDb = -1.0f;
        tuning.limiterReleaseMs = 120.0f;
        tuning.hrtfHeadWidthScale = 1.2f;
        tuning.hrtfCrossfeed = 0.1f;
        Check(bridge.ApplyTuning(tuning, error), "apply render tuning");
        const auto applied = bridge.Config();
        Check(applied.sampleRate == 48000 && applied.outputChannels == 6,
            "tuning keeps endpoint geometry");
        Check(applied.bassManagement && applied.limiter, "tuning is stored on the bridge");
        Check(applied.hrtfHeadWidthScale == 1.2f && applied.hrtfCrossfeed == 0.1f,
            "HRTF tuning is stored on the bridge");

        AVFrame* low = av_frame_alloc();
        Check(low != nullptr, "allocate low-frequency frame");
        if (low != nullptr) {
            low->format = AV_SAMPLE_FMT_FLTP;
            low->sample_rate = 48000;
            low->nb_samples = 512;
            av_channel_layout_default(&low->ch_layout, 6);
            Check(av_frame_get_buffer(low, 32) >= 0, "allocate low-frequency planes");
            for (int channel = 0; channel < 6; ++channel) {
                auto* plane = reinterpret_cast<float*>(low->extended_data[channel]);
                for (int sample = 0; sample < low->nb_samples; ++sample)
                    plane[sample] = channel == 0 ? 1.0f : 0.0f;
            }
            AVFrame* rendered = bridge.Process(low, 0, error);
            Check(rendered != nullptr, "bridge renders bass-managed frame");
            if (rendered != nullptr) {
                Check(reinterpret_cast<float*>(rendered->extended_data[3])[511] > 0.1f,
                    "bass management sends low frequency to LFE");
                Check(reinterpret_cast<float*>(rendered->extended_data[0])[511] < 0.1f,
                    "bass management removes low frequency from FL");
                av_frame_free(&rendered);
            }
            av_frame_free(&low);
        }
        // Restore defaults so the direct-copy assertions below see unity gain.
        Check(bridge.ApplyTuning(SpatialRenderConfig{}, error), "reset render tuning");
    }

    // A stereo endpoint is the automatic binaural target. A stereo source still
    // stays direct, but a 5.1 source must enter the bridge and come out 2ch.
    Check(bridge.Configure(48000, 2, error), "configure stereo bridge");
    AVFrame* stereo = av_frame_alloc();
    Check(stereo != nullptr, "allocate stereo frame");
    if (stereo != nullptr) {
        stereo->format = AV_SAMPLE_FMT_FLTP;
        stereo->sample_rate = 48000;
        stereo->nb_samples = 8;
        av_channel_layout_default(&stereo->ch_layout, 2);
        Check(av_frame_get_buffer(stereo, 32) >= 0, "allocate stereo planes");
        Check(!bridge.ShouldProcess(stereo), "stereo source stays direct");
        av_frame_free(&stereo);
    }

    AVFrame* binauralSource = Make51Frame();
    Check(binauralSource != nullptr, "allocate binaural source frame");
    if (binauralSource != nullptr) {
        Check(bridge.ShouldProcess(binauralSource), "5.1 source enters binaural bridge");
        AVFrame* binaural = bridge.Process(binauralSource, 0, error);
        Check(binaural != nullptr, "bridge renders 5.1 to binaural");
        if (binaural != nullptr) {
            Check(binaural->ch_layout.nb_channels == 2, "binaural output is stereo");
            Check(binaural->nb_samples == 16, "binaural keeps frame count");
            Check(std::isfinite(reinterpret_cast<float*>(binaural->extended_data[0])[0]) &&
                std::isfinite(reinterpret_cast<float*>(binaural->extended_data[1])[0]),
                "binaural samples are finite");
            Check(av_dict_get(binaural->metadata, "FFF3FP_SPATIAL_PROCESSED", nullptr, 0) != nullptr,
                "binaural frame is marked");
            av_frame_free(&binaural);
        }
        av_frame_free(&binauralSource);
    }

    // A module that already spatialized must not be processed twice.
    AVFrame* processed = Make51Frame();
    if (processed != nullptr) {
        av_dict_set(&processed->metadata, "FFF3FP_SPATIAL_PROCESSED", "1", 0);
        Check(!bridge.ShouldProcess(processed), "pre-spatialized frame is skipped");
        av_frame_free(&processed);
    }

    if (failures == 0) {
        std::printf("[spatial-bridge-test] PASS: AVFrame -> SpatialFrame -> AVFrame\n");
        return 0;
    }
    return 1;
}
