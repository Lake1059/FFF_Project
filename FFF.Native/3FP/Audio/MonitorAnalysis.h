#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <vector>

// Single analysis worker, one instance per measurement point. Never call from
// a device callback. Copy results before publishing; references are borrowed.
// PCM at media rate, not time-stretched audio. All amplitudes are linear FS.
class MonitorAnalysis final {
public:
    using Time = std::int64_t;
    static constexpr Time Second = 10'000'000;
    static constexpr Time BucketDuration = Second / 10;
    static constexpr unsigned MaxChannels = 32;
    static constexpr unsigned FftSize = 4096, Hop = FftSize / 2, Bins = Hop + 1;
    static constexpr unsigned PhasePoints = 256;
    static constexpr std::size_t HistoryCapacity = 15 * 60 * 10;
    static constexpr std::size_t EventCapacity = 1024;

    struct Rules {
        float peak = 1.0f;       // sample peak >= threshold, NOT true peak
        float silence = 0.0001f; // all channels <= threshold, -80 dBFS
        Time silenceDuration = Second;
    };
    struct Point { float left, right; };
    struct Snapshot {
        std::uint64_t segment{}, sequence{}, windows{};
        unsigned channels{}, rate{};
        Time start100ns{}, end100ns{}; // last Process block, end exclusive
        std::array<double, MaxChannels> meanSquare{}; // channel order, not objects
        std::array<float, MaxChannels> peak{}, peakHold{};
        std::uint64_t overSamples{}; // across channels in this segment
        Time windowStart100ns{}, windowEnd100ns{}; // windows != 0: latest full FFT
        double binHz{};
        std::array<double, Bins> amplitude{}, amplitudeHold{}; // channel 0
        bool correlationValid{};
        double correlation{};
        unsigned pointCount{}; // zero for mono or no complete window
        std::array<Point, PhasePoints> points{}; // first two channels, raw L/R
    };
    struct Bucket {
        std::uint64_t segment{};
        Time start100ns{}, end100ns{};
        unsigned frames{}, channels{}, rate{}, peakChannel{};
        float peak{};
        double meanSquare{}; // unweighted across all samples, not LUFS
        bool over{}, silenceCandidate{}; // qualified or continuing in this bucket
    };
    enum class Kind { SamplePeak, Silence };
    struct Event {
        Kind kind{};
        std::uint64_t segment{};
        Time start100ns{}, end100ns{};
        float threshold{}, peak{}; // max observed amplitude in contiguous run
        unsigned peakChannel{};
    };

    MonitorAnalysis() : history_(HistoryCapacity), events_(EventCapacity), fft_(FftSize) {
        for (unsigned i = 0; i < Hop; ++i)
            roots_[i] = std::polar(1.0, -2.0 * std::numbers::pi * i / FftSize);
    }

    const Snapshot& Latest() const noexcept { return out_; }
    // Oldest first; the last bucket and active event can still grow.
    std::size_t HistorySize() const noexcept { return historyCount_; }
    const Bucket* HistoryAt(std::size_t i) const noexcept {
        return i < historyCount_ ? &history_[(historyHead_ + i) % HistoryCapacity] : nullptr;
    }
    std::size_t EventSize() const noexcept { return eventCount_; }
    const Event* EventAt(std::size_t i) const noexcept {
        return i < eventCount_ ? &events_[(eventHead_ + i) % EventCapacity] : nullptr;
    }

    void StartSegment() noexcept {
        out_ = {};
        fill_ = cursor_ = remainder_ = 0;
        newBucket_ = true;
        bucketTicks_ = 0;
        quiet_ = active_ = false;
    }
    void Reset() noexcept {
        StartSegment();
        historyHead_ = historyCount_ = eventHead_ = eventCount_ = 0;
        segment_ = sequence_ = 0;
    }
    bool SetRules(Rules rules) noexcept {
        if (!std::isfinite(rules.peak) || !std::isfinite(rules.silence) ||
            rules.silence < 0 || rules.peak <= rules.silence || rules.silenceDuration <= 0) return false;
        rules_ = rules;
        StartSegment();
        return true;
    }
    void SetVisualization(bool enabled) noexcept {
        if (enabled == visualize_) return;
        visualize_ = enabled;
        fill_ = cursor_ = 0;
        out_.windows = out_.pointCount = 0;
        out_.correlationValid = false;
        out_.amplitudeHold.fill(0);
    }

    // First-frame PTS. Allow one sample of rounding jitter. Explicitly call
    // StartSegment for track/layout changes and known missing blocks. Invalid
    // input rejects the whole block without updating measurements.
    bool Process(const float* pcm, std::size_t frames, unsigned channels, unsigned rate,
                 Time mediaPts100ns) noexcept {
        if (!pcm || !frames || channels == 0 || channels > MaxChannels ||
            rate < 8000 || rate > 768000 || frames > (std::numeric_limits<std::size_t>::max)() / channels ||
            frames > static_cast<std::size_t>((std::numeric_limits<Time>::max)() / Second) ||
            mediaPts100ns == (std::numeric_limits<Time>::min)()) return false;
        const auto jitter = static_cast<std::uint64_t>((Second + rate - 1) / rate);
        const auto [earlier, later] = std::minmax(mediaPts100ns, out_.end100ns);
        const auto gap = static_cast<std::uint64_t>(later) - static_cast<std::uint64_t>(earlier);
        const bool restart = channels != out_.channels || rate != out_.rate || gap > jitter;
        const Time start = restart ? mediaPts100ns : out_.end100ns;
        if (start > (std::numeric_limits<Time>::max)() - static_cast<Time>(frames) * Second / rate - 1)
            return false;
        for (std::size_t i = 0; i < frames * channels; ++i)
            if (!std::isfinite(pcm[i])) return false;
        if (restart) {
            StartSegment();
            out_.segment = ++segment_;
            out_.channels = channels;
            out_.rate = rate;
            out_.binHz = static_cast<double>(rate) / FftSize;
        }
        out_.sequence = ++sequence_;
        out_.start100ns = out_.end100ns = start;
        out_.peak.fill(0);
        out_.meanSquare.fill(0);
        for (std::size_t f = 0; f < frames; ++f, pcm += channels) {
            const Time t = out_.end100ns;
            remainder_ += static_cast<unsigned>(Second);
            out_.end100ns += remainder_ / rate;
            remainder_ %= rate;
            float peak = 0;
            unsigned index = 0;
            double power = 0;
            for (unsigned c = 0; c < channels; ++c) {
                const float a = std::abs(pcm[c]);
                const double square = static_cast<double>(a) * a;
                power += square;
                out_.meanSquare[c] += square;
                out_.peak[c] = (std::max)(out_.peak[c], a);
                if (a >= rules_.peak) ++out_.overSamples;
                if (a > peak) { peak = a; index = c; }
            }
            Record(t, peak, index, power / channels);
            if (visualize_) {
                ring_[cursor_] = {pcm[0], channels > 1 ? pcm[1] : 0.0f};
                times_[cursor_] = t;
                cursor_ = (cursor_ + 1) % FftSize;
                if (++fill_ == FftSize) {
                    AnalyzeWindow();
                    fill_ -= Hop;
                }
            }
        }
        for (unsigned c = 0; c < channels; ++c) {
            out_.meanSquare[c] /= static_cast<double>(frames);
            out_.peakHold[c] = (std::max)(out_.peakHold[c], out_.peak[c]);
        }
        return true;
    }

private:
    template<class T>
    static T& Append(std::vector<T>& data, std::size_t& head, std::size_t& count) noexcept {
        if (count == data.size()) head = (head + 1) % data.size();
        else ++count;
        return data[(head + count - 1) % data.size()] = T{};
    }

    void Record(Time t, float peak, unsigned channel, double power) noexcept {
        if (newBucket_) {
            auto& b = Append(history_, historyHead_, historyCount_);
            b.segment = out_.segment;
            b.start100ns = t;
            b.channels = out_.channels;
            b.rate = out_.rate;
            newBucket_ = false;
            bucketPower_ = 0;
        }
        auto& b = history_[(historyHead_ + historyCount_ - 1) % HistoryCapacity];
        b.end100ns = out_.end100ns;
        b.meanSquare = (bucketPower_ += power) / ++b.frames;
        if (peak > b.peak) { b.peak = peak; b.peakChannel = channel; }
        // Carry fractional-sample overshoot even for rates not divisible by 10.
        bucketTicks_ += b.end100ns - t;
        if (bucketTicks_ >= BucketDuration) {
            bucketTicks_ -= BucketDuration;
            newBucket_ = true;
        }
        const bool silent = peak <= rules_.silence;
        const bool over = peak >= rules_.peak;
        b.over |= over;
        if (!silent && !over) { active_ = quiet_ = false; return; }
        if (quiet_ != silent || !active_) {
            run_ = {silent ? Kind::Silence : Kind::SamplePeak, out_.segment, t, t,
                    silent ? rules_.silence : rules_.peak, peak, channel};
            active_ = true;
            quiet_ = silent;
            published_ = false;
        }
        run_.end100ns = b.end100ns;
        if (peak > run_.peak) { run_.peak = peak; run_.peakChannel = channel; }
        if (silent && run_.end100ns - run_.start100ns < rules_.silenceDuration) return;
        b.silenceCandidate |= silent;
        if (!published_) {
            Append(events_, eventHead_, eventCount_) = run_;
            published_ = true;
        } else events_[(eventHead_ + eventCount_ - 1) % EventCapacity] = run_;
    }

    void AnalyzeWindow() noexcept {
        ++out_.windows;
        out_.windowStart100ns = times_[cursor_];
        out_.windowEnd100ns = out_.end100ns;
        out_.pointCount = out_.channels > 1 ? PhasePoints : 0;
        double ll = 0, rr = 0, lr = 0;
        // Periodic Hann (sum N/2), bit-reversed input for radix-2 DIT.
        for (unsigned i = 0, j = 0; i < FftSize; ++i) {
            const auto p = ring_[(cursor_ + i) % FftSize];
            const double l = p.left, r = p.right;
            ll += l * l; rr += r * r; lr += l * r;
            // Consecutive points avoid aliasing a coherent tone to a single dot.
            if (i >= FftSize - PhasePoints) out_.points[i - (FftSize - PhasePoints)] = p;
            const double cosine = i < Hop ? roots_[i].real() : -roots_[i - Hop].real();
            fft_[j] = l * (0.5 - 0.5 * cosine);
            unsigned bit = Hop;
            while (j & bit) { j ^= bit; bit >>= 1; }
            j ^= bit;
        }
        constexpr double floorPower = FftSize * 1e-10; // -100 dBFS RMS per side
        out_.correlationValid = ll > floorPower && rr > floorPower;
        out_.correlation = out_.correlationValid ? std::clamp(lr / std::sqrt(ll * rr), -1.0, 1.0) : 0;
        for (unsigned span = 2; span <= FftSize; span *= 2) {
            const unsigned half = span / 2;
            for (unsigned base = 0; base < FftSize; base += span) {
                for (unsigned k = 0; k < half; ++k) {
                    const auto odd = fft_[base + k + half] * roots_[k * (FftSize / span)];
                    fft_[base + k + half] = fft_[base + k] - odd;
                    fft_[base + k] += odd;
                }
            }
        }
        for (unsigned k = 0; k < Bins; ++k) {
            const double scale = (k == 0 || k == Hop ? 2.0 : 4.0) / FftSize;
            out_.amplitude[k] = std::abs(fft_[k]) * scale;
            out_.amplitudeHold[k] = (std::max)(out_.amplitudeHold[k], out_.amplitude[k]);
        }
    }

    Snapshot out_{};
    Rules rules_{};
    std::uint64_t segment_{}, sequence_{};
    std::vector<Bucket> history_;
    std::vector<Event> events_;
    std::size_t historyHead_{}, historyCount_{}, eventHead_{}, eventCount_{};
    Event run_{};
    bool newBucket_ = true, active_{}, quiet_{}, published_{}, visualize_ = true;
    double bucketPower_{};
    Time bucketTicks_{};
    unsigned remainder_{}, cursor_{}, fill_{};
    std::array<Point, FftSize> ring_{};
    std::array<Time, FftSize> times_{};
    std::array<std::complex<double>, Hop> roots_{};
    std::vector<std::complex<double>> fft_;
};
