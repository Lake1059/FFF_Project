// Runtime check for the libiamf element tap used by the unified spatial path.
//
// The decoder's public API returns only the final rendered mix. 3FP needs the
// reconstructed IAMF elements (bed / objects / HOA) before libiamf's renderer,
// so this test opens a real IAMF file, installs the tap, and verifies that the
// callback carries non-silent per-element PCM with the expected types.

#include "pch.h"
#include "3FP/Audio/IamfAudioDecoder.h"
#include "3FP/Audio/SpatialAudioBridge.h"

extern "C" {
#include <libavutil/frame.h>
}

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using FFFPlayer::Spatial::ElementType;
using FFFPlayer::Spatial::SpatialElement;
using FFFPlayer::Spatial::SpatialFrame;

struct TapStats {
    int frames = 0;
    int elements = 0;
    int bed = 0;
    int object = 0;
    int hoa = 0;
    int maxChannels = 0;
    bool anyNonSilentPcm = false;
    bool loudnessDeclared = false;
    bool loudnessTruePeak = false;
    float integratedLkfs = 0.0f;
    float digitalPeakDbfs = 0.0f;
    float truePeakDbtp = 0.0f;
    unsigned loudnessRange = 0;
    std::vector<std::string> details;
};

struct RenderStats {
    int frames = 0;
    int failures = 0;
    int channels = 0;
    float peak = 0.0f;
    std::string lastError;
};

void Check(const bool condition, const char* what, int& failures) {
    if (condition) return;
    std::fprintf(stderr, "[iamf-tap] FAIL: %s\n", what);
    ++failures;
}

void PrintLoudness(const char* label, const TapStats& stats) {
    std::printf(
        "[iamf-tap] %s loudness: declared=%d lkfs=%.1f digitalPeak=%.1f "
        "truePeak=%s%.1f range=%u\n",
        label, stats.loudnessDeclared ? 1 : 0,
        static_cast<double>(stats.integratedLkfs),
        static_cast<double>(stats.digitalPeakDbfs),
        stats.loudnessTruePeak ? "" : "(absent)",
        static_cast<double>(stats.truePeakDbtp), stats.loudnessRange);
}

const char* TypeName(const ElementType type) noexcept {
    switch (type) {
        case ElementType::Bed: return "bed";
        case ElementType::Object: return "object";
        case ElementType::Hoa: return "hoa";
        case ElementType::Binaural: return "binaural";
        default: return "unknown";
    }
}

// Renders one constant mono bed through a fresh bridge and returns the output
// peak. The normalised bridge applies a -6 dB metadata trim, so the two peaks
// must differ by that exact gain -- this checks the engine stage that IAMF's
// declared loudness feeds, independently of any fixture's metadata values.
float RenderConstantPeak(const bool normalized, int& failures) {
    FFFPlayer::Spatial::SpatialAudioBridge bridge;
    std::string error;
    if (!bridge.Configure(48000, 2, error)) {
        std::fprintf(stderr, "[iamf-tap] normalisation bridge configure failed: %s\n",
            error.c_str());
        ++failures;
        return 0.0f;
    }
    if (normalized) bridge.SetNormalizationGainDb(-6.0f);

    std::vector<float> pcm(256, 0.25f);
    const float* planes[1] = {pcm.data()};
    SpatialFrame frame;
    frame.sampleRate = 48000;
    frame.frames = 256;
    SpatialElement element;
    element.id = 1;
    element.type = ElementType::Bed;
    element.channels = 1;
    element.frames = 256;
    element.planar = planes;
    element.layout = FFFPlayer::Spatial::LayoutId::Mono;
    frame.elements.push_back(element);

    AVFrame* output = bridge.ProcessSpatialFrame(frame, error);
    if (output == nullptr) {
        std::fprintf(stderr, "[iamf-tap] normalisation render failed: %s\n", error.c_str());
        ++failures;
        return 0.0f;
    }
    float peak = 0.0f;
    for (int channel = 0; channel < output->ch_layout.nb_channels; ++channel) {
        const auto* plane = reinterpret_cast<const float*>(output->extended_data[channel]);
        if (plane == nullptr) continue;
        for (int sample = 0; sample < output->nb_samples; ++sample)
            peak = std::max(peak, std::fabs(plane[sample]));
    }
    av_frame_free(&output);
    return peak;
}

void InspectFrame(const SpatialFrame& frame, TapStats& stats) {
    ++stats.frames;
    for (const auto& element : frame.elements) {
        ++stats.elements;
        switch (element.type) {
            case ElementType::Bed: ++stats.bed; break;
            case ElementType::Object: ++stats.object; break;
            case ElementType::Hoa: ++stats.hoa; break;
            default: break;
        }
        stats.maxChannels = std::max(stats.maxChannels, static_cast<int>(element.channels));
        float peak = 0.0f;
        if (element.planar != nullptr) {
            for (std::uint32_t channel = 0; channel < element.channels; ++channel) {
                const auto* plane = element.planar[channel];
                if (plane == nullptr) continue;
                for (std::uint32_t sample = 0; sample < element.frames; ++sample)
                    peak = std::max(peak, std::fabs(plane[sample]));
            }
        }
        if (peak > 1.0e-6f) stats.anyNonSilentPcm = true;
        if (stats.details.size() < 32) {
            char line[160];
            std::snprintf(line, sizeof(line),
                "frame=%d id=%u type=%s ch=%u frames=%u peak=%.6f",
                stats.frames, element.id, TypeName(element.type), element.channels,
                element.frames, static_cast<double>(peak));
            stats.details.emplace_back(line);
        }
    }
}

bool RunFile(const char* path, TapStats& stats, RenderStats* render, int& failures) {
    FFFPlayer::Spatial::SpatialAudioBridge bridge;
    if (render != nullptr) {
        std::string configureError;
        if (!bridge.Configure(48000, 2, configureError)) {
            std::fprintf(stderr, "[iamf-tap] bridge configure failed: %s\n",
                configureError.c_str());
            ++failures;
            return false;
        }
    }

    IamfAudioDecoder decoder;
    std::string error;
    if (!decoder.OpenFile(path, error)) {
        std::fprintf(stderr, "[iamf-tap] open failed: %s (%s)\n", path, error.c_str());
        ++failures;
        return false;
    }
    decoder.SetSpatialFrameSink([&stats, &bridge, render](const SpatialFrame& frame) {
        InspectFrame(frame, stats);
        if (render == nullptr) return;
        std::string renderError;
        AVFrame* output = bridge.ProcessSpatialFrame(frame, renderError);
        if (output == nullptr) {
            ++render->failures;
            render->lastError = renderError;
            return;
        }
        ++render->frames;
        render->channels = output->ch_layout.nb_channels;
        for (int channel = 0; channel < output->ch_layout.nb_channels; ++channel) {
            const auto* plane = reinterpret_cast<const float*>(output->extended_data[channel]);
            if (plane == nullptr) continue;
            for (int sample = 0; sample < output->nb_samples; ++sample)
                render->peak = std::max(render->peak, std::fabs(plane[sample]));
        }
        av_frame_free(&output);
    });

    bool atEnd = false;
    int pumps = 0;
    while (!atEnd && stats.frames < 8 && pumps < 64) {
        std::vector<std::pair<AVFrame*, std::int64_t>> frames;
        if (!decoder.PumpFile(4, frames, atEnd, error)) {
            std::fprintf(stderr, "[iamf-tap] pump failed: %s (%s)\n", path, error.c_str());
            for (auto& entry : frames) av_frame_free(&entry.first);
            ++failures;
            return false;
        }
        for (auto& entry : frames) av_frame_free(&entry.first);
        ++pumps;
    }
    decoder.SetSpatialFrameSink(nullptr);
    const auto& loudness = decoder.Loudness();
    stats.loudnessDeclared = loudness.declared;
    stats.loudnessTruePeak = loudness.hasTruePeak;
    stats.integratedLkfs = loudness.integratedLkfs;
    stats.digitalPeakDbfs = loudness.digitalPeakDbfs;
    stats.truePeakDbtp = loudness.truePeakDbfs;
    stats.loudnessRange = loudness.loudnessRange;
    return true;
}

} // namespace

int main() {
    int failures = 0;
    const std::string fixtureRoot = "C:/PLAN/3FUI/30-lanes/iamf-a25/tests/data/fate/";
    // IPCM avoids the FLAC carriage, so this checks the tap itself rather than
    // the bundled FLAC decoder's state.
    const std::string bedPath = fixtureRoot + "iamf-profile-two-ipcm.iamf";

    TapStats bedStats;
    RenderStats bedRender;
    if (RunFile(bedPath.c_str(), bedStats, &bedRender, failures)) {
        Check(bedStats.frames > 0, "tap produced at least one frame", failures);
        Check(bedStats.elements > 0, "tap produced at least one element", failures);
        Check(bedStats.bed > 0, "IPCM content produced a bed element", failures);
        Check(bedStats.anyNonSilentPcm, "element PCM is not silent", failures);
        Check(bedRender.frames == bedStats.frames,
            "every tapped frame rendered through SpatialAudioBridge", failures);
        Check(bedRender.failures == 0, "SpatialAudioBridge rejected no frame", failures);
        Check(bedRender.channels == 2, "monitor output is stereo", failures);
        Check(bedRender.peak > 1.0e-3f, "rendered monitor output is not silent", failures);
    }
    std::printf("[iamf-tap] bed file: frames=%d elements=%d bed=%d object=%d hoa=%d maxCh=%d rendered=%d ch=%d peak=%.6f\n",
        bedStats.frames, bedStats.elements, bedStats.bed, bedStats.object,
        bedStats.hoa, bedStats.maxChannels, bedRender.frames, bedRender.channels,
        static_cast<double>(bedRender.peak));
    PrintLoudness("bed", bedStats);
    if (!bedRender.lastError.empty())
        std::printf("[iamf-tap] render error: %s\n", bedRender.lastError.c_str());
    for (const auto& line : bedStats.details) std::printf("[iamf-tap] %s\n", line.c_str());

    const float plainPeak = RenderConstantPeak(false, failures);
    const float normalizedPeak = RenderConstantPeak(true, failures);
    std::printf("[iamf-tap] normalization: plain=%.6f minus6dB=%.6f ratio=%.4f\n",
        static_cast<double>(plainPeak), static_cast<double>(normalizedPeak),
        plainPeak > 0.0f ? static_cast<double>(normalizedPeak / plainPeak) : 0.0);
    Check(plainPeak > 0.01f, "constant bed renders a non-silent reference", failures);
    Check(plainPeak > 0.0f && std::fabs(normalizedPeak / plainPeak - 0.5012f) < 0.02f,
        "engine applies the IAMF normalisation trim at the master stage", failures);

    const std::string scenePath =
        "C:/PLAN/3FUI/30-lanes/iamf-a25/tests/data/fate/iamf-profile-scene-single.iamf";
    TapStats sceneStats;
    RenderStats sceneRender;
    if (RunFile(scenePath.c_str(), sceneStats, &sceneRender, failures)) {
        Check(sceneStats.frames > 0, "scene tap produced at least one frame", failures);
        Check(sceneStats.hoa > 0, "scene content produced a HOA element", failures);
        Check(sceneStats.anyNonSilentPcm, "scene element PCM is not silent", failures);
        Check(sceneRender.frames == sceneStats.frames,
            "every HOA frame rendered through SpatialAudioBridge", failures);
        Check(sceneRender.failures == 0, "SpatialAudioBridge rejected no HOA frame", failures);
        Check(sceneRender.channels == 2, "HOA monitor output is stereo", failures);
        Check(sceneRender.peak > 1.0e-3f, "HOA monitor output is not silent", failures);
    }
    std::printf("[iamf-tap] scene file: frames=%d elements=%d bed=%d object=%d hoa=%d maxCh=%d rendered=%d ch=%d peak=%.6f\n",
        sceneStats.frames, sceneStats.elements, sceneStats.bed, sceneStats.object,
        sceneStats.hoa, sceneStats.maxChannels, sceneRender.frames, sceneRender.channels,
        static_cast<double>(sceneRender.peak));
    PrintLoudness("scene", sceneStats);
    if (!sceneRender.lastError.empty())
        std::printf("[iamf-tap] scene render error: %s\n", sceneRender.lastError.c_str());
    for (const auto& line : sceneStats.details) std::printf("[iamf-tap] %s\n", line.c_str());

    // Regression for libiamf's FLAC read callback: it used to ignore the
    // capacity FLAC passed and overrun the decoder buffer on this 5.1.4 file.
    TapStats flacStats;
    RenderStats flacRender;
    const std::string flacPath =
        "C:/PLAN/3FCompare/test/assets/audio-object/astronaut_5.1.4_flac.iamf";
    if (RunFile(flacPath.c_str(), flacStats, &flacRender, failures)) {
        Check(flacStats.frames > 0, "FLAC tap produced at least one frame", failures);
        Check(flacStats.bed > 0, "FLAC 5.1.4 content produced a bed element", failures);
        Check(flacStats.anyNonSilentPcm, "FLAC element PCM is not silent", failures);
        Check(flacRender.frames == flacStats.frames,
            "every 5.1.4 frame rendered through SpatialAudioBridge", failures);
        Check(flacRender.failures == 0, "SpatialAudioBridge rejected no 5.1.4 frame", failures);
        Check(flacRender.channels == 2, "5.1.4 monitor output is stereo", failures);
        Check(flacRender.peak > 1.0e-3f, "5.1.4 monitor output is not silent", failures);
    }
    std::printf("[iamf-tap] flac file: frames=%d elements=%d bed=%d object=%d hoa=%d maxCh=%d rendered=%d ch=%d peak=%.6f\n",
        flacStats.frames, flacStats.elements, flacStats.bed, flacStats.object,
        flacStats.hoa, flacStats.maxChannels, flacRender.frames, flacRender.channels,
        static_cast<double>(flacRender.peak));
    PrintLoudness("flac", flacStats);
    if (flacStats.loudnessDeclared) {
        Check(flacStats.integratedLkfs <= 0.0f && flacStats.integratedLkfs > -70.0f,
            "declared integrated loudness converts to a sane LKFS value", failures);
        Check(flacStats.digitalPeakDbfs <= 0.0f && flacStats.digitalPeakDbfs > -200.0f,
            "declared digital peak converts to a sane dBFS value", failures);
        if (flacStats.loudnessTruePeak)
            Check(flacStats.truePeakDbtp <= 0.0f && flacStats.truePeakDbtp > -200.0f,
                "declared true peak converts to a sane dBTP value", failures);
    }
    if (!flacRender.lastError.empty())
        std::printf("[iamf-tap] flac render error: %s\n", flacRender.lastError.c_str());

    if (failures != 0) {
        std::fprintf(stderr, "[iamf-tap] %d failure(s)\n", failures);
        return 1;
    }
    std::printf("[iamf-tap] PASS\n");
    return 0;
}
