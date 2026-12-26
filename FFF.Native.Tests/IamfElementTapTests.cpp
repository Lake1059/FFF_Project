// Runtime check for the libiamf element tap used by the unified spatial path.
//
// The decoder's public API returns only the final rendered mix. 3FP needs the
// reconstructed IAMF elements (bed / objects / HOA) before libiamf's renderer,
// so this test opens a real IAMF file, installs the tap, and verifies that the
// callback carries non-silent per-element PCM with the expected types.

#include "pch.h"
#include "3FP/Audio/IamfAudioDecoder.h"
#include "3FP/Audio/SpatialAudioBridge.h"
#include "IamfScanFixture.h"

extern "C" {
#include <libavutil/frame.h>
}

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <exception>
#include <optional>
#include <string>
#include <vector>

namespace {

using FFFPlayer::Spatial::ElementType;
using FFFPlayer::Spatial::SpatialElement;
using FFFPlayer::Spatial::SpatialFrame;

struct TapStats {
    int frames = 0;
    std::uint64_t scannedSamples = 0;
    std::uint64_t firstNonSilentSample = UINT64_MAX;
    std::uint64_t pumps = 0;
    std::uint32_t scanSampleRate = 0;
    bool scanComplete = false;
    bool scanSampleRateChanged = false;
    float inputPeak = 0.0f;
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

constexpr std::uint64_t MaxScanSeconds = 3;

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
                for (std::uint32_t sample = 0; sample < element.frames; ++sample) {
                    const float magnitude = std::fabs(plane[sample]);
                    peak = std::max(peak, magnitude);
                    stats.inputPeak = std::max(stats.inputPeak, magnitude);
                    if (magnitude > 1.0e-6f)
                        stats.firstNonSilentSample = (std::min)(
                            stats.firstNonSilentSample, stats.scannedSamples + sample);
                }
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
        if (stats.scanComplete) return;
        if (frame.sampleRate == 0 || frame.frames == 0) return;
        if (stats.scanSampleRate == 0)
            stats.scanSampleRate = frame.sampleRate;
        else if (stats.scanSampleRate != frame.sampleRate) {
            stats.scanSampleRateChanged = true;
            return;
        }

        const auto maxSamples = MaxScanSeconds * frame.sampleRate;
        if (stats.scannedSamples >= maxSamples) {
            stats.scanComplete = true;
            return;
        }
        const auto remainingSamples = maxSamples - stats.scannedSamples;

        // Limit the final callback at the sample boundary. This keeps the scan
        // bounded even when one decoder pump produces a whole IAMF access unit.
        SpatialFrame observed = frame;
        observed.frames = static_cast<std::uint32_t>((std::min)(
            static_cast<std::uint64_t>(frame.frames), remainingSamples));
        for (auto& element : observed.elements)
            element.frames = (std::min)(element.frames, observed.frames);
        if (observed.frames == 0) return;

        InspectFrame(observed, stats);
        stats.scannedSamples += observed.frames;
        if (stats.scannedSamples >= maxSamples)
            stats.scanComplete = true;
        if (render == nullptr) return;
        std::string renderError;
        AVFrame* output = bridge.ProcessSpatialFrame(observed, renderError);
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
    constexpr int MaxPumps = 4096;
    while (!atEnd && !stats.scanComplete && pumps < MaxPumps) {
        std::vector<std::pair<AVFrame*, std::int64_t>> frames;
        if (!decoder.PumpFile(1, frames, atEnd, error)) {
            std::fprintf(stderr, "[iamf-tap] pump failed: %s (%s)\n", path, error.c_str());
            for (auto& entry : frames) av_frame_free(&entry.first);
            ++failures;
            return false;
        }
        for (auto& entry : frames) av_frame_free(&entry.first);
        ++pumps;
    }
    stats.pumps = static_cast<std::uint64_t>(pumps);
    decoder.SetSpatialFrameSink(nullptr);
    if (!atEnd && !stats.scanComplete) {
        std::fprintf(stderr, "[iamf-tap] scan budget exhausted before EOF or 3 seconds (%s)\n", path);
        ++failures;
    }
    if (stats.scanSampleRateChanged) {
        std::fprintf(stderr, "[iamf-tap] sample rate changed during bounded scan (%s)\n", path);
        ++failures;
    }
    const auto& loudness = decoder.Loudness();
    stats.loudnessDeclared = loudness.declared;
    stats.loudnessTruePeak = loudness.hasTruePeak;
    stats.integratedLkfs = loudness.integratedLkfs;
    stats.digitalPeakDbfs = loudness.digitalPeakDbfs;
    stats.truePeakDbtp = loudness.truePeakDbfs;
    stats.loudnessRange = loudness.loudnessRange;
    return true;
}

bool CheckSeekReplay(const char* path, int& failures) {
    constexpr std::int64_t target100ns = 15'000'000; // 1.5 seconds in the fixture.
    IamfAudioDecoder decoder;
    std::string error;
    if (!decoder.OpenFile(path, error) || !decoder.RestartFileAt(target100ns, error)) {
        std::fprintf(stderr, "[iamf-tap] seek replay open failed: %s\n", error.c_str());
        ++failures;
        return false;
    }
    std::int64_t firstTapPts = AV_NOPTS_VALUE;
    decoder.SetSpatialFrameSink([&firstTapPts](const SpatialFrame& frame) {
        if (firstTapPts == AV_NOPTS_VALUE && frame.frames != 0 && frame.pts != AV_NOPTS_VALUE)
            firstTapPts = frame.pts;
    });
    bool atEnd = false;
    std::int64_t firstFramePts = AV_NOPTS_VALUE;
    std::int64_t firstSampleSignature = 0;
    for (int pump = 0; pump < 512 && firstFramePts == AV_NOPTS_VALUE && !atEnd; ++pump) {
        std::vector<std::pair<AVFrame*, std::int64_t>> frames;
        if (!decoder.PumpFile(1, frames, atEnd, error)) {
            std::fprintf(stderr, "[iamf-tap] seek replay pump failed: %s\n", error.c_str());
            ++failures;
            decoder.SetSpatialFrameSink(nullptr);
            for (auto& entry : frames) av_frame_free(&entry.first);
            return false;
        }
        for (auto& entry : frames) {
            if (firstFramePts == AV_NOPTS_VALUE && entry.first != nullptr) {
                firstFramePts = entry.first->pts;
                const auto* pcm = reinterpret_cast<const std::int16_t*>(entry.first->data[0]);
                const auto samples = (std::min)(entry.first->nb_samples, 64);
                for (int sample = 0; sample < samples; ++sample)
                    firstSampleSignature += std::llabs(static_cast<long long>(pcm[sample]));
            }
            av_frame_free(&entry.first);
        }
    }
    decoder.SetSpatialFrameSink(nullptr);
    Check(firstFramePts != AV_NOPTS_VALUE, "seek replay produced a frame", failures);
    Check(firstFramePts >= target100ns, "seek replay first PCM PTS is at or after target", failures);
    Check(firstFramePts < target100ns + 500'000,
        "seek replay first PCM PTS stays within one source block", failures);
    Check(firstTapPts == AV_NOPTS_VALUE || firstTapPts >= target100ns,
        "seek replay first tap PTS is at or after target", failures);
    Check(firstSampleSignature > 0, "seek replay retained non-silent target PCM", failures);
    return firstFramePts != AV_NOPTS_VALUE && firstFramePts >= target100ns;
}

bool CheckZeroPresentation(int& failures) {
    IamfScanFixture::ScopedFixture fixture(IamfScanFixture::MakeIamfScanFixture());
    IamfAudioDecoder decoder;
    std::string error;
    if (!decoder.OpenFile(fixture.Path(), error) || !decoder.SetPresentation(
            IamfScanFixture::Presentation0) || !decoder.ConfigureFile(error)) {
        std::fprintf(stderr, "[iamf-tap] zero presentation setup failed: %s\n", error.c_str());
        ++failures;
        return false;
    }
    Check(decoder.ActivePresentationId() == IamfScanFixture::Presentation0,
        "presentation id 0 remains a valid explicit selection", failures);
    return decoder.ActivePresentationId() == IamfScanFixture::Presentation0;
}

} // namespace

int RunIamfTap(int argc, char** argv) {
    int failures = 0;
    if (argc > 4) {
        std::fprintf(stderr, "usage: IamfElementTapTests [bed.iamf [hoa.iamf [5.1.4-flac.iamf]]]\n");
        return 2;
    }
    // IPCM avoids the FLAC carriage, so this checks the tap itself rather than
    // the bundled FLAC decoder's state. The synthetic bed is only needed when
    // the caller supplies no bed file.
    std::optional<IamfScanFixture::ScopedFixture> fixture;
    if (argc < 2) fixture.emplace(IamfScanFixture::MakeIamfSessionFixture());
    const std::string bedPath = argc >= 2 ? argv[1] : fixture->Path();
    std::printf("[iamf-tap] bed material=%s\n", argc >= 2 ? "caller supplied" : "synthetic dual-element LPCM");

    TapStats bedStats;
    RenderStats bedRender;
    if (RunFile(bedPath.c_str(), bedStats, &bedRender, failures)) {
        Check(bedStats.frames > 0, "tap produced at least one frame", failures);
        Check(bedStats.elements > 0, "tap produced at least one element", failures);
        Check(bedStats.bed > 0, "IPCM content produced a bed element", failures);
        if (argc == 1)
            Check(static_cast<unsigned>(bedStats.elements) >=
                    static_cast<unsigned>(bedStats.frames) * IamfScanFixture::SessionElementCount,
                "synthetic frames retain both independent stereo beds", failures);
        Check(bedStats.anyNonSilentPcm, "element PCM is not silent", failures);
        Check(bedRender.frames == bedStats.frames,
            "every tapped frame rendered through SpatialAudioBridge", failures);
        Check(bedRender.failures == 0, "SpatialAudioBridge rejected no frame", failures);
        Check(bedRender.channels == 2, "monitor output is stereo", failures);
        Check(bedRender.peak > 1.0e-3f, "rendered monitor output is not silent", failures);
    }
    CheckSeekReplay(bedPath.c_str(), failures);
    CheckZeroPresentation(failures);
    std::printf("[iamf-tap] bed file: frames=%d scanned=%.3fs pumps=%llu inputPeak=%.6f firstNonSilent=%.6fs elements=%d bed=%d object=%d hoa=%d maxCh=%d rendered=%d ch=%d peak=%.6f\n",
        bedStats.frames,
        bedStats.scanSampleRate ? static_cast<double>(bedStats.scannedSamples) / bedStats.scanSampleRate : 0.0,
        static_cast<unsigned long long>(bedStats.pumps), static_cast<double>(bedStats.inputPeak),
        bedStats.firstNonSilentSample != UINT64_MAX && bedStats.scanSampleRate
            ? static_cast<double>(bedStats.firstNonSilentSample) / bedStats.scanSampleRate : -1.0,
        bedStats.elements, bedStats.bed, bedStats.object,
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

    if (argc >= 3) {
    const std::string scenePath = argv[2];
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
    std::printf("[iamf-tap] scene file: frames=%d scanned=%.3fs pumps=%llu inputPeak=%.6f firstNonSilent=%.6fs elements=%d bed=%d object=%d hoa=%d maxCh=%d rendered=%d ch=%d peak=%.6f\n",
        sceneStats.frames,
        sceneStats.scanSampleRate ? static_cast<double>(sceneStats.scannedSamples) / sceneStats.scanSampleRate : 0.0,
        static_cast<unsigned long long>(sceneStats.pumps), static_cast<double>(sceneStats.inputPeak),
        sceneStats.firstNonSilentSample != UINT64_MAX && sceneStats.scanSampleRate
            ? static_cast<double>(sceneStats.firstNonSilentSample) / sceneStats.scanSampleRate : -1.0,
        sceneStats.elements, sceneStats.bed, sceneStats.object,
        sceneStats.hoa, sceneStats.maxChannels, sceneRender.frames, sceneRender.channels,
        static_cast<double>(sceneRender.peak));
    PrintLoudness("scene", sceneStats);
    if (!sceneRender.lastError.empty())
        std::printf("[iamf-tap] scene render error: %s\n", sceneRender.lastError.c_str());
    for (const auto& line : sceneStats.details) std::printf("[iamf-tap] %s\n", line.c_str());
    } else {
        std::printf("[iamf-tap] SKIP real HOA fixture (supply argument 2)\n");
    }

    // Regression for libiamf's FLAC read callback: it used to ignore the
    // capacity FLAC passed and overrun the decoder buffer on this 5.1.4 file.
    if (argc >= 4) {
    TapStats flacStats;
    RenderStats flacRender;
    const std::string flacPath = argv[3];
    if (RunFile(flacPath.c_str(), flacStats, &flacRender, failures)) {
        Check(flacStats.frames > 0, "FLAC tap produced at least one frame", failures);
        Check(flacStats.bed > 0, "FLAC 5.1.4 content produced a bed element", failures);
        Check(flacStats.maxChannels >= 10, "FLAC fixture retains 5.1.4 content channels", failures);
        Check(flacStats.anyNonSilentPcm, "FLAC element PCM is not silent", failures);
        Check(flacRender.frames == flacStats.frames,
            "every 5.1.4 frame rendered through SpatialAudioBridge", failures);
        Check(flacRender.failures == 0, "SpatialAudioBridge rejected no 5.1.4 frame", failures);
        Check(flacRender.channels == 2, "5.1.4 monitor output is stereo", failures);
        Check(flacRender.peak > 1.0e-3f, "5.1.4 monitor output is not silent", failures);
    }
    std::printf("[iamf-tap] flac file: frames=%d scanned=%.3fs pumps=%llu inputPeak=%.6f firstNonSilent=%.6fs elements=%d bed=%d object=%d hoa=%d maxCh=%d rendered=%d ch=%d peak=%.6f\n",
        flacStats.frames,
        flacStats.scanSampleRate ? static_cast<double>(flacStats.scannedSamples) / flacStats.scanSampleRate : 0.0,
        static_cast<unsigned long long>(flacStats.pumps), static_cast<double>(flacStats.inputPeak),
        flacStats.firstNonSilentSample != UINT64_MAX && flacStats.scanSampleRate
            ? static_cast<double>(flacStats.firstNonSilentSample) / flacStats.scanSampleRate : -1.0,
        flacStats.elements, flacStats.bed, flacStats.object,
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
    } else {
        std::printf("[iamf-tap] SKIP real 5.1.4 FLAC fixture (supply argument 3)\n");
    }

    if (failures != 0) {
        std::fprintf(stderr, "[iamf-tap] %d failure(s)\n", failures);
        return 1;
    }
    std::printf("[iamf-tap] PASS bed/tap/normalization contract; optional real fixtures reported above\n");
    return 0;
}

int main(int argc, char** argv) {
    try {
        return RunIamfTap(argc, argv);
    } catch (const std::exception& error) {
        // Fixture creation can fail when TEMP is unavailable; report it instead
        // of terminating with an unhandled-exception status (0xC0000409).
        std::fprintf(stderr, "[iamf-tap] ERROR: %s\n", error.what());
        return 1;
    }
}
