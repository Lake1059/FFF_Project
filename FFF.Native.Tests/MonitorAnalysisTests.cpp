// Standalone C++20 test; include directory: FFF.Native. No device or FFmpeg.
#include "3FP/Audio/MonitorAnalysis.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <numbers>
#include <vector>

namespace {
using A = MonitorAnalysis;
int failures = 0;
void Check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[monitor-analysis] FAIL: %s\n", what);
    }
}
bool Near(double a, double b) { return std::abs(a - b) < 1e-6; }

void SpectrumAndPhase() {
    A a;
    constexpr unsigned n = A::FftSize, bin = 85;
    std::vector<float> pcm(2 * (n + A::Hop));
    for (unsigned rate : {44100u, 48000u, 96000u}) {
        for (int phase : {1, -1, 0}) {
            a.Reset();
            for (unsigned i = 0; i < n + A::Hop; ++i) {
                const double angle = 2 * std::numbers::pi * bin * i / n;
                pcm[2*i] = static_cast<float>(0.5 * std::sin(angle));
                pcm[2*i+1] = static_cast<float>(0.25 * (phase ? phase * std::sin(angle) : std::cos(angle)));
            }
            const auto original = pcm;
            const auto& s = a.Latest();
            constexpr A::Time start = 7 * A::Second;
            Check(a.Process(pcm.data(), n-1, 2, rate, start) && !s.windows, "no padded window");
            Check(a.Process(pcm.data()+2*(n-1), 1, 2, rate, start + (n-1)*A::Second/rate)
                  && s.windows == 1, "first complete window");
            Check(a.Process(pcm.data()+2*n, A::Hop, 2, rate, start + n*A::Second/rate)
                  && s.windows == 2 && s.windowStart100ns == start + A::Hop*A::Second/rate
                  && s.windowEnd100ns == start + (n+A::Hop)*A::Second/rate, "50 percent overlap and timestamps");
            Check(Near(s.binHz, double(rate)/n) && Near(s.amplitude[bin], 0.5)
                  && Near(s.amplitude[bin+1], 0.25) && Near(s.amplitude[bin-2], 0), "Hann gain and sidelobes");
            Check(s.correlationValid && Near(s.correlation, phase), "inverted, aligned, quadrature");
            Check(s.pointCount == A::PhasePoints && s.points.back().right == pcm.back(), "raw phase points");
            Check(Near(s.meanSquare[0], 0.125) && Near(s.meanSquare[1], 0.03125), "per-channel energy");
            Check(original == pcm, "input remains bit-identical");
        }
    }
    a.Reset();
    std::vector<float> mono(n);
    for (unsigned i = 0; i < n; ++i) mono[i] = (i & 1) ? 0.25f : 0.75f;
    Check(a.Process(mono.data(), n, 1, 48000, 0) && Near(a.Latest().amplitude[0], 0.5)
          && Near(a.Latest().amplitude[A::Hop], 0.25) && !a.Latest().pointCount
          && !a.Latest().correlationValid, "DC/Nyquist scaling and mono");
    std::vector<float> quiet(n * 2, 1e-7f);
    Check(a.Process(quiet.data(), n, 2, 48000, 0) && !a.Latest().correlationValid,
          "near silence is not perfect correlation");
    a.SetVisualization(false);
    Check(a.Process(quiet.data(), n, 2, 48000, n*A::Second/48000) && !a.Latest().windows
          && a.HistorySize() == 3, "unsubscribed FFT, history continues");
    a.SetVisualization(true);
    Check(a.Process(quiet.data(), n-1, 2, 48000, 2*n*A::Second/48000) && !a.Latest().windows,
          "resubscription requires fresh samples");
}

void HistoryAndEvents() {
    A a;
    constexpr unsigned rate = 48000, channels = 12;
    std::vector<float> pcm((rate+3)*channels);
    pcm[11] = -1.25f;
    pcm[channels+4] = 1.5f;
    pcm[(rate+2)*channels] = 0.1f;
    Check(a.Process(pcm.data(), 1, channels, rate, 0), "first over");
    Check(a.Process(pcm.data()+channels, rate, channels, rate, A::Second/rate)
          && a.EventSize() == 1, "short by one sample, not silence yet");
    Check(a.Process(pcm.data()+(rate+1)*channels, 2, channels, rate, (rate+1)*A::Second/rate), "end silence");
    const auto* peak = a.EventAt(0);
    const auto* silence = a.EventAt(1);
    Check(peak && peak->kind == A::Kind::SamplePeak && peak->peakChannel == 4 && peak->peak == 1.5f
          && peak->end100ns == 2*A::Second/rate && a.Latest().overSamples == 2
          && a.Latest().peakHold[11] == 1.25f, "merged over, strongest channel and hold");
    Check(silence && silence->kind == A::Kind::Silence && silence->start100ns == 2*A::Second/rate
          && silence->end100ns - silence->start100ns == A::Second, "continuous all-channel silence");
    const auto* first = a.HistoryAt(0);
    const auto* last = a.HistoryAt(10);
    Check(first && first->frames == rate/10 && first->over && first->peak == 1.5f
          && Near(first->meanSquare, (1.25*1.25 + 1.5*1.5)/(4800*12)), "bucket energy and extrema");
    Check(last && last->frames == 3 && last->silenceCandidate && !a.HistoryAt(11), "partial bucket");
    Check(a.Process(pcm.data(), rate/10, channels, rate, 0) && a.Latest().segment == 2
          && a.HistorySize() == 12 && a.HistoryAt(11)->frames == rate/10, "seek preserves prior segment");
    a.Reset();
    Check(!a.HistorySize() && !a.EventSize() && !a.Latest().sequence, "reset");
    Check(a.SetRules({0.5f, 0.01f, A::Second/2}) && !a.SetRules({0.01f, 0.5f, 1}), "rule validation");
    a.SetVisualization(false);
    const float sample = 0.5f;
    for (std::size_t i = 0; i < A::HistoryCapacity+2; ++i) {
        a.StartSegment();
        Check(a.Process(&sample, 1, 1, rate, static_cast<A::Time>(i)), "segment append");
    }
    Check(a.HistorySize() == A::HistoryCapacity && a.HistoryAt(0)->start100ns == 2
          && a.EventSize() == A::EventCapacity && a.EventAt(0)->start100ns ==
          static_cast<A::Time>(A::HistoryCapacity+2-A::EventCapacity), "bounded chronological rings");
    const auto seq = a.Latest().sequence;
    const float invalid[] = {0.0f, std::numeric_limits<float>::quiet_NaN()};
    Check(!a.Process(invalid, 2, 1, rate, 0) && !a.Process(nullptr, 1, 1, rate, 0)
          && !a.Process(&sample, 1, 33, rate, 0) && !a.Process(&sample, 1, 1, 0, 0)
          && a.Latest().sequence == seq, "invalid blocks rejected atomically");
}
} // namespace

int main() {
    SpectrumAndPhase();
    HistoryAndEvents();
    return failures ? 1 : 0;
}
