// Device-free. Optional first argument: absolute path to a supported SOFA file.
#include "3FP/Spatial/HrtfPreview.h"

#include <cstdio>

namespace {
using FFFPlayer::Spatial::RenderHrtfPreview;
int failures = 0;
void Check(bool ok, const char* description) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", description);
        ++failures;
    }
}

void Inspect(const std::vector<float>& pcm, std::uint32_t rate, bool sofa) {
    const auto stride = rate * 2;
    double reference = 0;
    float peak = 0;
    for (unsigned d = 0; d < 8; ++d) {
        const auto* trial = pcm.data() + stride * d;
        double energy[2]{};
        float edgePeak = 0;
        for (unsigned i = 0; i < stride; ++i) {
            const auto sample = trial[i];
            peak = (std::max)(peak, std::abs(sample));
            energy[i % 2] += static_cast<double>(sample) * sample;
            if (i < stride / 100 || i >= stride - stride / 100)
                edgePeak = (std::max)(edgePeak, std::abs(sample));
        }
        const double rms = std::sqrt((energy[0] + energy[1]) / stride);
        if (!d) reference = rms;
        Check(std::isfinite(rms) && energy[0] > 0 && energy[1] > 0, "finite audio in both ears");
        Check(std::abs(rms - reference) < 1e-8, "matched stereo RMS");
        Check(edgePeak < 1e-7f, "quiet start and drained tail");
        if (!sofa) Check(energy[d % 2] > energy[1 - d % 2], "left/right order and ear contrast");
        for (unsigned prior = 0; prior < d; ++prior)
            Check(!std::equal(trial, trial + stride, pcm.data() + stride * prior), "distinct directions");
    }
    Check(peak <= 0.01f, "safe peak");
    std::printf("%s %u Hz RMS %.8f peak %.8f\n", sofa ? "SOFA" : "parametric", rate, reference, peak);
}
}

int wmain(int argc, wchar_t** argv) {
    constexpr std::uint32_t rate = 48000, size = rate * 16;
    std::vector<float> pcm(size, 42.0f);
    wchar_t reason[256]{};
    Check(RenderHrtfPreview(nullptr, rate, nullptr, size, nullptr, 0) != 0, "null output");
    Check(RenderHrtfPreview(nullptr, UINT32_MAX, pcm.data(), size, reason, 1) != 0 && !reason[0], "invalid rate");
    Check(RenderHrtfPreview(nullptr, rate, pcm.data(), size - 1, reason, 256) != 0 && reason[0], "short buffer");
    Check(std::all_of(pcm.begin(), pcm.end(), [](float v) { return v == 42.0f; }), "no partial writes");
    Check(RenderHrtfPreview(L"", rate, pcm.data(), size, reason, 256) == 0 && !reason[0], "default renderer");
    Inspect(pcm, rate, false);
    std::vector<float> repeat(size);
    Check(RenderHrtfPreview(nullptr, rate, repeat.data(), size, nullptr, 0) == 0 && repeat == pcm,
        "repeatable parametric trials");
    // 三档采样率都要跑参数化路径；损坏 SOFA 也必须逐档拒绝且不写入半成品。
    for (const auto otherRate : {44100u, 48000u, 96000u}) {
        const auto capacity = otherRate * 16;
        std::vector<float> other(capacity + 1, 42.0f);
        Check(RenderHrtfPreview(nullptr, otherRate, other.data(), capacity, reason, 256) == 0 &&
            other.back() == 42.0f, "alternate rate and exact output bounds");
        Inspect(other, otherRate, false);
        std::vector<float> bad(capacity, 42.0f);
        reason[0] = 0;
        Check(RenderHrtfPreview(L"relative.sofa", otherRate, bad.data(), capacity, reason, 256) != 0 && reason[0],
            "bad SOFA must not fall back at every rate");
        Check(std::all_of(bad.begin(), bad.end(), [](float v) { return v == 42.0f; }), "bad SOFA writes nothing");
    }
    if (argc > 1) {
        // 真实 SOFA 在 44.1/48/96 kHz 都必须可渲染、可复现，且不同于参数化默认模型。
        for (const auto sofaRate : {44100u, 48000u, 96000u}) {
            const auto capacity = sofaRate * 16;
            std::vector<float> trial(capacity);
            if (RenderHrtfPreview(argv[1], sofaRate, trial.data(), capacity, reason, 256) != 0) {
                std::fprintf(stderr, "SOFA preview failed at %u Hz: %ls\n", sofaRate, reason);
                ++failures;
                continue;
            }
            Inspect(trial, sofaRate, true);
            std::vector<float> plain(capacity);
            Check(RenderHrtfPreview(nullptr, sofaRate, plain.data(), capacity, reason, 256) == 0,
                "parametric reference for SOFA comparison");
            Check(trial != plain, "SOFA differs from default");
            std::vector<float> again(capacity);
            Check(RenderHrtfPreview(argv[1], sofaRate, again.data(), capacity, nullptr, 0) == 0 && again == trial,
                "repeatable SOFA trials");
        }
    }
    return failures ? 1 : 0;
}
