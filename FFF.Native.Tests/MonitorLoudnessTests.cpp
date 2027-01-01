#include "3FP/Spatial/LoudnessMeter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <vector>

namespace {
using namespace FFFPlayer::Spatial;
int failures = 0;

void Check(bool ok, const char* message) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}

SpatialRenderBuffer Tone(unsigned rate, unsigned channels, double db) {
    SpatialRenderBuffer buffer;
    buffer.Resize(channels, rate / 10);
    buffer.Clear();
    const double gain = std::pow(10.0, db / 20.0);
    for (unsigned i = 0; i < buffer.Frames(); ++i) {
        const auto sample = static_cast<float>(gain * std::sin(6283.185307179586 * i / rate));
        buffer.Plane(0)[i] = buffer.Plane(1)[i] = sample;
    }
    return buffer;
}

// Offline reference: retain every complete window, undo the display transform,
// apply both gates exactly, and sort only here, never on the processing path.
double Energy(double lufs) { return std::pow(10.0, (lufs + 0.691) / 10.0); }
double Mean(const std::vector<double>& v) {
    return std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
}
void Gate(std::vector<double>& v, double relativeLu) {
    std::erase_if(v, [](double e) { return e <= Energy(-70); });
    if (v.empty()) return;
    const double threshold = Mean(v) * std::pow(10.0, relativeLu / 10.0);
    std::erase_if(v, [threshold](double e) { return e <= threshold; });
}

void TestGates() {
    LoudnessMeter meter;
    meter.Configure(48000, {1, 1});
    std::vector<double> blocks, shortTerms;
    unsigned ticks = 0;
    for (const double db : {-20.0, -35.0, -50.0, -80.0}) {
        const auto chunk = Tone(48000, 2, db);
        for (int i = 0; i < 120; ++i) {
            meter.Process(chunk);
            const auto s = meter.Snapshot();
            ++ticks;
            if (ticks >= 4) blocks.push_back(Energy(s.momentaryLufs));
            if (ticks >= 30 && ticks % 10 == 0) shortTerms.push_back(Energy(s.shortTermLufs));
        }
        if (db == -35.0) {
            const auto s = meter.Snapshot();
            Check(std::abs(s.integratedLufs + 20.0) < 0.15, "reject -35 LUFS except transitions");
            Check(std::abs(s.loudnessRangeLu - 15.0) < 0.1, "LRA retains -35 LUFS");
        }
    }
    Gate(blocks, -10);
    Gate(shortTerms, -20);
    std::sort(shortTerms.begin(), shortTerms.end());
    const auto s = meter.Snapshot();
    Check(s.blockCount == blocks.size(), "number of surviving 400 ms windows");
    const double reference = 10 * std::log10(Mean(blocks)) - 0.691;
    Check(std::abs(s.integratedLufs - reference) < 0.01, "integrated vs exact energy gate");
    const auto quantile = [&](double p) {
        return shortTerms[static_cast<std::size_t>(0.5 + p * (shortTerms.size() - 1))];
    };
    const double range = 10 * std::log10(quantile(0.95) / quantile(0.10));
    Check(std::abs(s.loudnessRangeLu - range) < 0.03, "LRA vs exact gated percentiles");
    Check(s.loudnessRangeLu < 16, "LRA rejects -50 LUFS via energy-domain gate");
    std::printf("I %.3f (reference %.3f), LRA %.3f (reference %.3f)\n",
        s.integratedLufs, reference, s.loudnessRangeLu, range);

    meter.Reset();
    for (const double db : {-20.0, -30.0}) {
        const auto chunk = Tone(48000, 2, db);
        for (int i = 0; i < 50; ++i) meter.Process(chunk);
    }
    // Both plateaus pass the relative gate. Their energy mean is -22.60, not -25.
    Check(std::abs(meter.Snapshot().integratedLufs + 22.60) < 0.1,
        "average retained blocks as linear energies");
}

void TestTail(unsigned rate) {
    LoudnessMeter meter;
    meter.Configure(rate, {});
    SpatialRenderBuffer buffer;
    buffer.Resize(1, 4 * (rate / 10) - 2);
    buffer.Clear();
    buffer.Plane(0)[buffer.Frames() - 1] = 0.75f;
    meter.Process(buffer);
    meter.Configure(rate, {1}); // same effective configuration, retain FIR and partial block
    buffer.Resize(1, 1);
    buffer.Plane(0)[0] = 0.75f;
    meter.Process(buffer);
    auto s = meter.Snapshot();
    Check(s.truePeakDbtp >= s.samplePeakDbfs && s.maxTruePeakDbtp >= s.samplePeakDbfs,
        "TP floor on the very last sample");
    meter.FlushTruePeak();
    s = meter.Snapshot();
    Check(!s.valid && s.blockCount == 0, "tail cannot complete a 400 ms block");
    Check(s.maxTruePeakDbtp > s.samplePeakDbfs + 1.0f, "cross-buffer peak in FIR tail");
    meter.FlushTruePeak();
    Check(meter.Snapshot().maxTruePeakDbtp == s.maxTruePeakDbtp, "idempotent tail");
    buffer.Clear();
    meter.Process(buffer);
    Check(meter.Snapshot().valid, "only one real sample was missing");
    meter.Reset();
    Check(!meter.Snapshot().valid && meter.Snapshot().maxTruePeakDbtp == -120, "explicit reset");
    buffer.Resize(1, 4 * (rate / 10));
    buffer.Clear();
    meter.Process(buffer);
    s = meter.Snapshot();
    Check(s.valid && s.integratedLufs == -120 && !s.blockCount, "complete silence vs no window");
}

void TestLayout(unsigned rate, unsigned channels) {
    LoudnessMeter whole, split;
    std::vector<float> weights(channels, 1);
    if (channels > 2) weights[3] = 0;
    whole.Configure(rate, weights);
    split.Configure(rate, weights);
    auto chunk = Tone(rate, channels, -20);
    if (channels > 2) chunk.Plane(3)[17] = 0.9f;
    SpatialRenderBuffer part;
    for (int i = 0; i < 10; ++i) {
        whole.Process(chunk);
        for (unsigned start = 0; start < chunk.Frames(); start += 137) {
            part.Resize(channels, std::min(137u, chunk.Frames() - start));
            for (unsigned c = 0; c < channels; ++c)
                std::copy_n(chunk.Plane(c) + start, part.Frames(), part.Plane(c));
            split.Configure(rate, weights);
            split.Process(part);
        }
    }
    whole.FlushTruePeak();
    split.FlushTruePeak();
    const auto a = whole.Snapshot(), b = split.Snapshot();
    Check(a.blockCount == 7 && std::abs(a.integratedLufs + 20) < 0.1,
        "dual mono 1 kHz reference, exclude LFE");
    Check(b.blockCount == a.blockCount && a.integratedLufs == b.integratedLufs &&
        a.maxTruePeakDbtp == b.maxTruePeakDbtp, "partition and same configuration invariance");
    if (channels > 2) Check(a.samplePeakDbfs > -1, "include LFE in peaks");
    weights[0] = 0;
    split.Configure(rate, weights);
    Check(!split.Snapshot().valid, "weight change resets integration");
    whole.Configure(rate * 2, weights);
    Check(!whole.Snapshot().valid, "format change resets integration");
}

void TestSegments(unsigned rate) {
    LoudnessMeter meter;
    meter.Configure(rate, {1, 1});
    const auto chunk = Tone(rate, 2, -20);
    SpatialRenderBuffer half;
    half.Resize(2, rate / 20);
    for (unsigned c = 0; c < 2; ++c)
        std::copy_n(chunk.Plane(c), half.Frames(), half.Plane(c));

    for (int segment = 0; segment < 2; ++segment) {
        for (int tick = 0; tick < 3; ++tick) meter.Process(chunk);
        const auto s = meter.Snapshot();
        Check(!s.valid && s.blockCount == 0 && s.integratedLufs == -120,
            "300 ms segments cannot combine into an integrated gate");
        meter.StartSegment();
        Check(meter.Snapshot().momentaryLufs == -120 && meter.Snapshot().shortTermLufs == -120,
            "new segment has no momentary or short-term window");
    }
    meter.Reset();
    for (int segment = 0; segment < 10; ++segment) {
        meter.Process(half);
        Check(!meter.Snapshot().valid && meter.Snapshot().blockCount == 0,
            "50 ms segments cannot combine partial 100 ms blocks");
        meter.StartSegment();
    }

    meter.Reset();
    for (int tick = 0; tick < 3; ++tick) meter.Process(chunk);
    meter.Process(half); // 350 ms, including an unfinished 100 ms block
    meter.StartSegment();
    for (int tick = 0; tick < 3; ++tick) meter.Process(chunk);
    meter.Process(half);
    Check(!meter.Snapshot().valid && meter.Snapshot().blockCount == 0,
        "discard the previous segment's 100 ms tail");
    meter.Process(half);
    Check(meter.Snapshot().valid && meter.Snapshot().blockCount == 1,
        "first integrated gate requires 400 ms in the new segment");

    meter.Reset();
    SpatialRenderBuffer impulse;
    impulse.Resize(2, 1);
    impulse.Plane(0)[0] = impulse.Plane(1)[0] = 0.9f;
    meter.Process(impulse);
    meter.StartSegment();
    auto silence = chunk;
    silence.Clear();
    for (int tick = 0; tick < 4; ++tick) meter.Process(silence);
    const auto quiet = meter.Snapshot();
    Check(quiet.valid && quiet.blockCount == 0 && quiet.momentaryLufs == -120,
        "new segment clears K-weighting filter history");
    Check(quiet.truePeakDbtp == -120 && quiet.samplePeakDbfs > -1,
        "new segment clears interpolation history but keeps sample peak hold");
}

void TestSegmentHistory(unsigned rate) {
    LoudnessMeter meter;
    meter.Configure(rate, {1, 1});
    for (const double db : {-20.0, -30.0}) {
        const auto chunk = Tone(rate, 2, db);
        for (int i = 0; i < 60; ++i) meter.Process(chunk);
        const auto before = meter.Snapshot();
        Check(before.valid && before.shortTermLufs > -40, "complete segment has M/S windows");
        meter.StartSegment();
        const auto after = meter.Snapshot();
        Check(!after.valid && after.momentaryLufs == -120 && after.shortTermLufs == -120,
            "new segment invalidates continuous windows");
        Check(after.blockCount == before.blockCount && after.integratedLufs == before.integratedLufs &&
            after.loudnessRangeLu == before.loudnessRangeLu,
            "new segment retains integrated and LRA statistics");
    }
    const auto combined = meter.Snapshot();
    Check(combined.blockCount == 114 && std::abs(combined.integratedLufs + 22.60) < 0.1 &&
        std::abs(combined.loudnessRangeLu - 10) < 0.03,
        "both complete segments contribute to global I/LRA histograms");
    // The first new 3 s window must be sampled even if the previous segment
    // ended partway through the one-second LRA sampling cadence.
    meter.Reset();
    auto chunk = Tone(rate, 2, -20);
    for (int i = 0; i < 31; ++i) meter.Process(chunk);
    meter.StartSegment();
    chunk = Tone(rate, 2, -30);
    for (int i = 0; i < 29; ++i) meter.Process(chunk);
    Check(meter.Snapshot().shortTermLufs == -120 && meter.Snapshot().loudnessRangeLu == 0,
        "short-term windows cannot cross a segment boundary");
    meter.Process(chunk);
    Check(std::abs(meter.Snapshot().loudnessRangeLu - 10) < 0.03,
        "restart LRA cadence at the first complete 3 s window");
}

void TestSegmentTruePeak(unsigned rate) {
    LoudnessMeter reference, meter;
    reference.Configure(rate, {1});
    meter.Configure(rate, {1});
    SpatialRenderBuffer tail;
    tail.Resize(1, 2);
    tail.Plane(0)[0] = tail.Plane(0)[1] = 0.75f;
    reference.Process(tail);
    meter.Process(tail);
    reference.FlushTruePeak();
    const auto drained = reference.Snapshot();
    meter.StartSegment();
    const auto next = meter.Snapshot();
    Check(next.maxTruePeakDbtp == drained.maxTruePeakDbtp &&
        next.maxTruePeakDbtp > next.samplePeakDbfs + 1 && next.samplePeakDbfs == drained.samplePeakDbfs,
        "segment boundary drains the FIR before clearing state and retains peak holds");
    Check(next.truePeakDbtp == -120, "new segment has no current-frame true peak");
    meter.StartSegment();
    Check(meter.Snapshot().maxTruePeakDbtp == next.maxTruePeakDbtp,
        "repeated segment boundary preserves the drained peak hold");
}

void TestLongRun() {
    LoudnessMeter meter;
    meter.Configure(48000, {1, 1});
    const auto chunk = Tone(48000, 2, -20);
    for (unsigned i = 0; i < 72000; ++i) meter.Process(chunk);
    const auto s = meter.Snapshot();
    Check(s.blockCount == 71997 && std::abs(s.integratedLufs + 20) < 0.1 &&
        s.loudnessRangeLu < 0.01, "two hours without history truncation");
}
} // namespace

int main(int argc, char** argv) {
    TestGates();
    for (unsigned rate : {44100u, 48000u, 96000u}) {
        TestTail(rate);
        TestSegments(rate);
        TestSegmentHistory(rate);
        TestSegmentTruePeak(rate);
        for (unsigned channels : {2u, 6u, 12u}) TestLayout(rate, channels);
    }
    if (argc > 1 && std::strcmp(argv[1], "--long") == 0) TestLongRun();
    std::printf("MonitorLoudnessTests: %d failures\n", failures);
    return failures ? 1 : 0;
}
