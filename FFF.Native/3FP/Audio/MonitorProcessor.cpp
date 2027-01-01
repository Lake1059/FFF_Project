#include "pch.h"
#include "3FP/Audio/MonitorProcessor.h"
#include "3FP/Audio/MonitorFir.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <vector>

namespace {
using U = std::uint32_t;
constexpr U Max = FFF3FP_MONITOR_PROCESSING_CHANNELS;
constexpr U Mailbox = 16;
constexpr float FloorDb = -160.0f;
constexpr double Pi = 3.14159265358979323846;
constexpr double SilenceEnergy = 1e-12; // -120 dBFS RMS, not an LUFS gate

bool Fail(std::string& error, const char* text) { error = text; return false; }
bool Between(float x, float lo, float hi) noexcept {
    return std::isfinite(x) && x >= lo && x <= hi;
}
float Db(double amplitude) noexcept {
    return amplitude > 1e-8 ? static_cast<float>(20 * std::log10(amplitude)) : FloorDb;
}
float Gain(float db) noexcept { return static_cast<float>(std::pow(10.0, db / 20.0)); }

bool Path(const FFF3FPMonitorProcessingBranch& branch, std::wstring& path, std::string& error) {
    U length = 0;
    while (length < FFF3FP_MONITOR_PROCESSING_PATH && branch.firPath[length]) ++length;
    if (length == FFF3FP_MONITOR_PROCESSING_PATH || (branch.firEnabled && !length))
        return Fail(error, "FIR path must be nonempty and NUL-terminated UTF-16");
    for (U i = length + 1; i < FFF3FP_MONITOR_PROCESSING_PATH; ++i)
        if (branch.firPath[i]) return Fail(error, "FIR path contains data after its terminator");
    for (U i = 0; i < length; ++i) {
        const auto c = branch.firPath[i];
        if (c < 32 || c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*' ||
            (c == ':' && i != 1)) return Fail(error, "Malformed FIR path");
        if (c >= 0xd800 && c <= 0xdbff) {
            if (i + 1 >= length || branch.firPath[i + 1] < 0xdc00 || branch.firPath[i + 1] > 0xdfff)
                return Fail(error, "Malformed UTF-16 FIR path");
            ++i;
        } else if (c >= 0xdc00 && c <= 0xdfff) return Fail(error, "Malformed UTF-16 FIR path");
    }
    path.assign(branch.firPath, branch.firPath + length);
    return true;
}

bool Validate(const FFF3FPMonitorProcessingConfig& config, U rate, U channels, U mask,
    U block, std::string& error) {
    if (config.size != sizeof(config) || config.version != FFF3FP_MONITOR_PROCESSING_VERSION)
        return Fail(error, "Unsupported monitor processing configuration ABI");
    if (rate < 8000 || rate > 192000 || !channels || channels > Max ||
        !block || block > MonitorProcessor::MaximumBlockFrames || (mask && static_cast<U>(std::popcount(mask)) != channels))
        return Fail(error, "Unsupported monitor processing endpoint format or block bound");
    if (config.enabled > 1 || config.selectedBranch > 1 || config.fadeFrames > rate / 10 ||
        config.minimumMatchFrames > rate * 60 || !Between(config.headroomDb, 0, 24))
        return Fail(error, "Invalid A/B selection, fade, RMS window or headroom");
    for (const auto value : config.reserved) if (value) return Fail(error, "Reserved configuration must be zero");
    const U active = (1u << channels) - 1u;
    for (const auto& b : config.branch) {
        if (b.matrixEnabled > 1 || b.layoutConfirmed > 1 || b.firEnabled > 1 ||
            ((b.smallMask | b.subwooferMask | b.subwooferMuteMask | b.lfeInputMask | b.polarityMask) & ~active))
            return Fail(error, "Invalid branch flags or physical channel mask");
        if ((b.smallMask & b.subwooferMask) || (b.subwooferMuteMask & ~b.subwooferMask))
            return Fail(error, "A subwoofer cannot be small; muted subs must be installed subs");
        if (b.smallMask && (!b.layoutConfirmed || !b.subwooferMask || !mask))
            return Fail(error, "Bass redirection requires a confirmed layout and installed subwoofer");
        if (!Between(b.crossoverHz, 20, 300) || !Between(b.redirectedGainDb, -60, 12) ||
            !Between(b.lfeGainDb, -60, 12) || (!b.firEnabled && b.firDelayFrames))
            return Fail(error, "Invalid crossover, independent LFE/redirected gain or FIR delay");
        for (U row = 0; row < Max; ++row) {
            double norm = 0;
            for (U col = 0; col < Max; ++col) {
                const float x = b.matrix[row * Max + col];
                if (!Between(x, -4, 4)) return Fail(error, "Matrix coefficient must be finite and within +/-4");
                norm += std::abs(x);
            }
            if (norm > 8) return Fail(error, "Matrix row exceeds the L1 gain bound of 8");
            if (!Between(b.trimDb[row], -60, 12) || !Between(b.delayMs[row], 0, MonitorProcessor::MaximumDelayMs))
                return Fail(error, "Invalid physical trim or relative delay");
        }
        std::wstring path;
        if (!Path(b, path, error)) return false;
    }
    return true;
}

struct Biquad {
    double b0{}, b1{}, b2{}, a1{}, a2{}, z1{}, z2{};
    void Configure(U rate, float hz, bool high) noexcept {
        const double k = std::tan(Pi * hz / rate);
        const double norm = 1 / (1 + std::sqrt(2.0) * k + k * k);
        b0 = (high ? 1 : k * k) * norm;
        b1 = (high ? -2 : 2) * b0;
        b2 = b0;
        a1 = 2 * (k * k - 1) * norm;
        a2 = (1 - std::sqrt(2.0) * k + k * k) * norm;
    }
    float Push(float x) noexcept {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        if (std::abs(z1) < 1e-30) z1 = 0;
        if (std::abs(z2) < 1e-30) z2 = 0;
        return static_cast<float>(y);
    }
    void Reset() noexcept { z1 = z2 = 0; }
};

// A frame ring with independent channel taps. Reset invalidates history instead
// of clearing potentially large delay buffers on the audio producer.
struct Delay {
    U channels{}, capacity{1}, cursor{}, valid{};
    std::array<U, Max> frames{};
    std::vector<float> ring;
    void Prepare(U count, const std::array<U, Max>& taps) {
        channels = count;
        frames = taps;
        capacity = *std::max_element(taps.begin(), taps.begin() + count) + 1;
        if (capacity > 1) ring.resize(std::size_t(capacity) * count);
    }
    void Reset() noexcept { cursor = valid = 0; }
    void Process(float* pcm, U count) noexcept {
        if (capacity == 1) return;
        for (U f = 0; f < count; ++f) {
            valid = std::min(capacity, valid + 1);
            for (U c = 0; c < channels; ++c) {
                auto& x = pcm[std::size_t(f) * channels + c];
                ring[std::size_t(cursor) * channels + c] = x;
                const U read = (cursor + capacity - frames[c]) % capacity;
                x = frames[c] < valid ? ring[std::size_t(read) * channels + c] : 0;
            }
            cursor = (cursor + 1) % capacity;
        }
    }
};

struct Branch {
    const FFF3FPMonitorProcessingBranch* config{};
    U channels{}, relativeFrames{}, latency{}, alignment{}, warmup{};
    std::array<float, Max> calibration{};
    std::array<std::array<Biquad, 4>, Max> crossover{};
    float redirected{}, lfe{};
    Delay relative, align;
    MonitorFir fir;

    bool Prepare(const FFF3FPMonitorProcessingBranch& b, U rate, U count, std::string& error) {
        config = &b;
        channels = count;
        redirected = Gain(b.redirectedGainDb) / std::max(1, std::popcount(b.subwooferMask));
        lfe = Gain(b.lfeGainDb);
        std::array<U, Max> delays{};
        for (U c = 0; c < count; ++c) {
            calibration[c] = Gain(b.trimDb[c]) * ((b.polarityMask & (1u << c)) ? -1 : 1);
            delays[c] = static_cast<U>(std::lround(double(b.delayMs[c]) * rate / 1000));
            relativeFrames = std::max(relativeFrames, delays[c]);
            for (U i = 0; i < 4; ++i) crossover[c][i].Configure(rate, b.crossoverHz, i >= 2);
        }
        relative.Prepare(count, delays);
        if (b.firEnabled) {
            std::wstring path;
            if (!Path(b, path, error) || !fir.LoadWav(path, rate, count, error)) return false;
            if (b.firDelayFrames >= fir.Taps()) return Fail(error, "Declared FIR delay lies outside the IR");
            latency = fir.LatencyFrames() + b.firDelayFrames;
        }
        warmup = relativeFrames + (fir.Taps() ? fir.Taps() - 1 : 0);
        if (b.smallMask) warmup += static_cast<U>(std::ceil(4.0 * rate / b.crossoverHz));
        return true;
    }
    void PrepareAlignment(U common) {
        alignment = common - latency;
        std::array<U, Max> taps{};
        std::fill_n(taps.begin(), channels, alignment);
        align.Prepare(channels, taps);
        warmup += alignment;
    }
    void Reset() noexcept {
        for (auto& c : crossover) for (auto& filter : c) filter.Reset();
        relative.Reset();
        align.Reset();
        fir.Reset();
    }
    void Process(const float* input, float* output, U count) noexcept {
        const auto& b = *config;
        for (U f = 0; f < count; ++f) {
            const auto* source = input + std::size_t(f) * channels;
            auto* destination = output + std::size_t(f) * channels;
            std::array<float, Max> mains{}, original{};
            for (U row = 0; row < channels; ++row) {
                if (b.matrixEnabled) {
                    for (U col = 0; col < channels; ++col) {
                        const float x = source[col] * b.matrix[row * Max + col];
                        ((b.lfeInputMask & (1u << col)) ? original[row] : mains[row]) += x;
                    }
                } else ((b.lfeInputMask & (1u << row)) ? original[row] : mains[row]) = source[row];
            }
            float bass = 0;
            for (U c = 0; c < channels; ++c) if (b.smallMask & (1u << c)) {
                auto& filters = crossover[c];
                bass += filters[1].Push(filters[0].Push(mains[c]));
                mains[c] = filters[3].Push(filters[2].Push(mains[c]));
            }
            for (U c = 0; c < channels; ++c) {
                const float redirectedBass = (b.subwooferMask & (1u << c)) ? bass * redirected : 0;
                const float x = mains[c] + original[c] * lfe + redirectedBass;
                destination[c] = (b.subwooferMuteMask & (1u << c)) ? 0 : x * calibration[c];
            }
        }
        // Layout/bass -> physical trim/polarity -> relative delay -> correction
        // FIR -> A/B alignment. Original LFE never passes through the crossover.
        relative.Process(output, count);
        fir.Process(output, count);
        align.Process(output, count);
    }
};
} // namespace

struct MonitorProcessor::State {
    FFF3FPMonitorProcessingConfig config{};
    U rate{}, channels{}, mask{}, block{}, common{}, warmRemaining{}, evidenceRemaining{}, segment{1};
    float peakCeiling{1};
    std::array<Branch, 2> branches;
    std::vector<float> input;
    std::array<std::vector<float>, 2> output;
    std::vector<U> inputFlags;
    std::array<FFF3FPMonitorProcessingCommand, Mailbox> commands{};
    std::atomic_flag commandWriter = ATOMIC_FLAG_INIT;
    std::atomic<U> written{}, consumed{}, requested{};
    static constexpr std::size_t Words = sizeof(FFF3FPMonitorProcessingSnapshot) / sizeof(U);
    std::array<std::atomic<U>, Words> snapshot{};
    std::atomic<U> publication{};

    U selected{}, target{}, fadeRemaining{}, gainRemaining{}, applied{}, sequence{}, overload{};
    bool started{};
    U matchState{FFF3FP_MONITOR_MATCH_OFF}, invalid{};
    float mix{}, gains[2]{1, 1}, desiredGains[2]{1, 1};
    double energy[2]{}, peak[2]{}, liveEnergy[2]{}, livePeak[2]{};
    U liveFrames{};
    std::uint64_t processed{}, measured{}, start{}, end{}, appliedFrame{};

    U TailFrames() const noexcept {
        return config.enabled ? std::max(branches[0].warmup, branches[1].warmup) : 0;
    }
    U EvidenceRemaining() const noexcept { return std::max({warmRemaining, evidenceRemaining, gainRemaining, fadeRemaining}); }
    void SetGains(float a, float b) noexcept {
        if (gainRemaining == 0 && desiredGains[0] == a && desiredGains[1] == b) return;
        desiredGains[0] = a;
        desiredGains[1] = b;
        gainRemaining = config.fadeFrames;
    }
    void ClearMeasurement() noexcept {
        energy[0] = energy[1] = peak[0] = peak[1] = 0;
        measured = 0;
        start = end = processed;
        invalid = 0;
    }
    void Invalidate(U reason) noexcept {
        if (!reason || matchState == FFF3FP_MONITOR_MATCH_OFF) return;
        invalid |= reason;
        if (matchState == FFF3FP_MONITOR_MATCH_VALID) matchState = FFF3FP_MONITOR_MATCH_INVALID;
        // Retain any already locked attenuation when evidence becomes invalid;
        // discontinuity or an explicit clear/start restores unity with a ramp.
    }
    void LockMatch() noexcept {
        if (matchState != FFF3FP_MONITOR_MATCH_MEASURING) return;
        if (EvidenceRemaining()) invalid |= FFF3FP_MONITOR_MATCH_WARMING;
        if (measured < config.minimumMatchFrames) invalid |= FFF3FP_MONITOR_MATCH_TOO_SHORT;
        if (!measured || energy[0] / measured <= SilenceEnergy || energy[1] / measured <= SilenceEnergy)
            invalid |= FFF3FP_MONITOR_MATCH_SILENT;
        if (invalid) { matchState = FFF3FP_MONITOR_MATCH_INVALID; return; }
        const double quiet = std::min(energy[0], energy[1]);
        double a = std::sqrt(quiet / energy[0]), b = std::sqrt(quiet / energy[1]);
        const double ceiling = peakCeiling;
        const double reserve = std::min({1.0, ceiling / (peak[0] * a), ceiling / (peak[1] * b)});
        a *= reserve;
        b *= reserve;
        SetGains(static_cast<float>(a), static_cast<float>(b));
        matchState = FFF3FP_MONITOR_MATCH_VALID;
    }
    void ConsumeCommands() noexcept {
        U read = consumed.load(std::memory_order_relaxed);
        const U last = written.load(std::memory_order_acquire);
        while (read != last) {
            const auto command = commands[read % Mailbox];
            switch (command.action) {
            case 1:
                target = command.value;
                fadeRemaining = 0; // a new target ramps from the current mixture
                break;
            case 2:
                ClearMeasurement();
                SetGains(1, 1);
                matchState = config.enabled ? FFF3FP_MONITOR_MATCH_MEASURING : FFF3FP_MONITOR_MATCH_INVALID;
                if (!config.enabled) invalid = FFF3FP_MONITOR_MATCH_DISABLED;
                break;
            case 3: LockMatch(); break;
            case 4:
                ClearMeasurement();
                SetGains(1, 1);
                matchState = FFF3FP_MONITOR_MATCH_OFF;
                break;
            case 5: Invalidate(FFF3FP_MONITOR_MATCH_LIMITED); break;
            }
            applied = command.requestId;
            appliedFrame = processed;
            ++read;
        }
        consumed.store(read, std::memory_order_release);
    }
    void Publish() noexcept {
        FFF3FPMonitorProcessingSnapshot s{};
        s.size = sizeof(s);
        s.version = FFF3FP_MONITOR_PROCESSING_VERSION;
        s.generation = config.generation;
        s.requestId = requested.load(std::memory_order_relaxed);
        s.appliedRequest = applied;
        s.enabled = config.enabled;
        s.channels = channels;
        s.sampleRate = rate;
        s.channelMask = mask;
        s.selectedBranch = selected;
        s.targetBranch = target;
        s.transitioning = mix != static_cast<float>(target);
        s.matchState = matchState;
        s.invalidReason = invalid;
        s.segment = segment;
        s.warmed = !EvidenceRemaining();
        s.commonLatencyFrames = config.enabled ? common : 0;
        s.warmupRemainingFrames = EvidenceRemaining();
        s.processedFrames = processed;
        s.measuredFrames = measured;
        s.matchStartFrame = start;
        s.matchEndFrame = end;
        s.appliedFrame = appliedFrame;
        for (U i = 0; i < 2; ++i) {
            s.branchLatencyFrames[i] = branches[i].latency;
            s.alignmentFrames[i] = branches[i].alignment;
            s.relativeDelayFrames[i] = branches[i].relativeFrames;
            s.firTaps[i] = branches[i].fir.Taps();
            s.matchGainDb[i] = Db(desiredGains[i]);
            const double e = measured ? energy[i] / measured : (liveFrames ? liveEnergy[i] / liveFrames : 0);
            s.rmsDb[i] = Db(std::sqrt(e));
            s.peakDb[i] = Db(measured ? peak[i] : livePeak[i]);
            s.headroomDb[i] = -Db(std::max(peak[i], livePeak[i])) - s.matchGainDb[i];
        }
        s.overloadMask = overload;
        s.sequence = ++sequence;
        std::array<U, Words> words{};
        std::memcpy(words.data(), &s, sizeof(s));
        publication.fetch_add(1, std::memory_order_seq_cst);
        for (std::size_t i = 0; i < Words; ++i) snapshot[i].store(words[i], std::memory_order_seq_cst);
        publication.fetch_add(1, std::memory_order_seq_cst);
    }
    void NotifyExternalGainChange() noexcept {
        // Retain audible FIR/delay state, but exclude its previous-gain history
        // from new matching. This guard is independent of A/B fade readiness.
        evidenceRemaining = TailFrames();
        ClearMeasurement();
        if (matchState != FFF3FP_MONITOR_MATCH_OFF) {
            matchState = FFF3FP_MONITOR_MATCH_INVALID;
            invalid = FFF3FP_MONITOR_MATCH_EXTERNAL_GAIN;
        }
        SetGains(1, 1);
        Publish();
    }
    void Reset(U nextSegment) noexcept {
        segment = nextSegment ? nextSegment : segment + 1;
        for (auto& b : branches) b.Reset();
        warmRemaining = TailFrames();
        evidenceRemaining = 0;
        ClearMeasurement();
        if (matchState != FFF3FP_MONITOR_MATCH_OFF) {
            matchState = FFF3FP_MONITOR_MATCH_INVALID;
            invalid = FFF3FP_MONITOR_MATCH_DISCONTINUITY;
        }
        selected = target;
        mix = static_cast<float>(target);
        gains[0] = gains[1] = desiredGains[0] = desiredGains[1] = 1;
        gainRemaining = fadeRemaining = overload = liveFrames = 0;
        liveEnergy[0] = liveEnergy[1] = livePeak[0] = livePeak[1] = 0;
        Publish();
    }

    template<class T> void Process(T* pcm, std::size_t frames, const bool dynamicGain) noexcept {
        if (!pcm || !frames || frames > std::numeric_limits<std::size_t>::max() / channels) return;
        if (!started) {
            applied = config.requestId;
            appliedFrame = processed;
            started = true;
        }
        ConsumeCommands();
        if (dynamicGain) {
            // Commands queued against earlier steady PCM cannot restart or lock
            // a measurement on samples with a continuously changing input gain.
            evidenceRemaining = TailFrames();
            ClearMeasurement();
            if (matchState != FFF3FP_MONITOR_MATCH_OFF) {
                matchState = FFF3FP_MONITOR_MATCH_INVALID;
                invalid = FFF3FP_MONITOR_MATCH_EXTERNAL_GAIN;
            }
            if (desiredGains[0] != 1 || desiredGains[1] != 1) SetGains(1, 1);
        }
        if (!config.enabled) {
            selected = target;
            mix = static_cast<float>(target);
            processed += frames;
            Publish();
            return; // byte-exact disabled integer/float path, including NaN payloads
        }
        for (std::size_t position = 0; position < frames;) {
            const U count = static_cast<U>(std::min<std::size_t>(block, frames - position));
            auto* samples = pcm + position * channels;
            for (U f = 0; f < count; ++f) {
                U flags = 0;
                for (U c = 0; c < channels; ++c) {
                    const auto source = samples[std::size_t(f) * channels + c];
                    double x;
                    if constexpr (std::is_same_v<T, float>) {
                        x = source;
                        if (!std::isfinite(x)) { x = 0; flags |= FFF3FP_MONITOR_MATCH_NONFINITE; }
                        else if (std::abs(x) >= 1) flags |= FFF3FP_MONITOR_MATCH_INPUT_CLIPPED;
                    } else {
                        constexpr double scale = -static_cast<double>(std::numeric_limits<T>::min());
                        x = source / scale;
                        if (source == std::numeric_limits<T>::min() || source == std::numeric_limits<T>::max())
                            flags |= FFF3FP_MONITOR_MATCH_INPUT_CLIPPED;
                    }
                    input[std::size_t(f) * channels + c] = static_cast<float>(x);
                }
                inputFlags[f] = flags;
            }
            for (U i = 0; i < 2; ++i) branches[i].Process(input.data(), output[i].data(), count);
            liveEnergy[0] = liveEnergy[1] = livePeak[0] = livePeak[1] = 0;
            liveFrames = count;
            for (U f = 0; f < count; ++f) {
                U flags = inputFlags[f];
                double frameEnergy[2]{};
                for (U i = 0; i < 2; ++i) for (U c = 0; c < channels; ++c) {
                    auto& x = output[i][std::size_t(f) * channels + c];
                    if (!std::isfinite(x)) { x = 0; flags |= FFF3FP_MONITOR_MATCH_NONFINITE; }
                    const double magnitude = std::abs(double(x));
                    livePeak[i] = std::max(livePeak[i], magnitude);
                    frameEnergy[i] += double(x) * x / channels;
                    if (magnitude >= 1) { flags |= FFF3FP_MONITOR_MATCH_BRANCH_CLIPPED; overload |= 1u << i; }
                }
                if (flags & FFF3FP_MONITOR_MATCH_INPUT_CLIPPED) overload |= 4;
                if (flags & FFF3FP_MONITOR_MATCH_NONFINITE) overload |= 8;
                Invalidate(flags);
                // A just-locked match still ramps from its previous gain. Only
                // steady matched gain is evidence for the configured reserve.
                if (matchState == FFF3FP_MONITOR_MATCH_VALID && !gainRemaining) {
                    const double ceiling = peakCeiling + 1e-6;
                    for (U i = 0; i < 2; ++i) for (U c = 0; c < channels; ++c)
                        if (std::abs(double(output[i][std::size_t(f) * channels + c]) * desiredGains[i]) > ceiling)
                            Invalidate(FFF3FP_MONITOR_MATCH_HEADROOM);
                }
                if (matchState == FFF3FP_MONITOR_MATCH_MEASURING && !EvidenceRemaining()) {
                    if (!measured) start = processed + f;
                    for (U i = 0; i < 2; ++i) {
                        energy[i] += frameEnergy[i];
                        for (U c = 0; c < channels; ++c)
                            peak[i] = std::max(peak[i], std::abs(double(output[i][std::size_t(f) * channels + c])));
                    }
                    ++measured;
                    end = processed + f + 1;
                }
                for (U i = 0; i < 2; ++i) liveEnergy[i] += frameEnergy[i];
                if (!warmRemaining && mix != static_cast<float>(target) && !fadeRemaining)
                    fadeRemaining = config.fadeFrames;
                for (U c = 0; c < channels; ++c) {
                    const std::size_t index = std::size_t(f) * channels + c;
                    const double a = double(output[0][index]) * gains[0];
                    const double b = double(output[1][index]) * gains[1];
                    const double y = a + (b - a) * mix; // linear: identical branches are exactly unchanged
                    if constexpr (std::is_same_v<T, float>) samples[index] = static_cast<float>(y);
                    else {
                        constexpr double scale = -static_cast<double>(std::numeric_limits<T>::min());
                        const double scaled = std::round(y * scale);
                        if (scaled < -scale || scaled > scale - 1) {
                            overload |= 16;
                            Invalidate(FFF3FP_MONITOR_MATCH_LIMITED);
                        }
                        samples[index] = static_cast<T>(std::clamp(scaled, -scale, scale - 1));
                    }
                }
                if (warmRemaining) --warmRemaining;
                // Keep a full old-gain tail guard until steady PCM resumes.
                if (evidenceRemaining && !dynamicGain) --evidenceRemaining;
                if (fadeRemaining) {
                    mix += (static_cast<float>(target) - mix) / fadeRemaining;
                    if (!--fadeRemaining) { mix = static_cast<float>(target); selected = target; }
                }
                if (gainRemaining) {
                    for (U i = 0; i < 2; ++i) gains[i] += (desiredGains[i] - gains[i]) / gainRemaining;
                    if (!--gainRemaining) { gains[0] = desiredGains[0]; gains[1] = desiredGains[1]; }
                }
            }
            processed += count;
            position += count;
        }
        Publish();
    }
};

FFF3FPMonitorProcessingConfig MonitorProcessor::DefaultConfig(U generation) noexcept {
    FFF3FPMonitorProcessingConfig config{};
    config.size = sizeof(config);
    config.version = FFF3FP_MONITOR_PROCESSING_VERSION;
    config.generation = generation;
    config.headroomDb = 1;
    for (auto& b : config.branch) {
        b.crossoverHz = 80;
        for (U i = 0; i < Max; ++i) b.matrix[i * Max + i] = 1;
    }
    return config;
}

bool MonitorProcessor::ValidateConfig(const FFF3FPMonitorProcessingConfig& config,
    U rate, U channels, U mask, std::string& error) {
    error.clear();
    return Validate(config, rate, channels, mask, MaximumBlockFrames, error);
}

std::shared_ptr<MonitorProcessor> MonitorProcessor::Create(const FFF3FPMonitorProcessingConfig& config,
    U sampleRate, U channels, U channelMask, U maxBlockFrames, std::string& error) {
    error.clear();
    try {
        if (!Validate(config, sampleRate, channels, channelMask, maxBlockFrames, error)) return {};
        auto state = std::make_unique<State>();
        state->config = config;
        state->rate = sampleRate;
        state->channels = channels;
        state->mask = channelMask;
        state->block = maxBlockFrames;
        state->peakCeiling = Gain(-config.headroomDb);
        if (!state->config.fadeFrames) state->config.fadeFrames = std::max(1u, sampleRate / 100);
        if (!state->config.minimumMatchFrames) state->config.minimumMatchFrames = sampleRate * 2 / 5;
        for (U i = 0; i < 2; ++i) {
            if (!state->branches[i].Prepare(state->config.branch[i], sampleRate, channels, error)) return {};
            state->common = std::max(state->common, state->branches[i].latency);
        }
        for (auto& branch : state->branches) branch.PrepareAlignment(state->common);
        state->input.resize(std::size_t(maxBlockFrames) * channels);
        state->inputFlags.resize(maxBlockFrames);
        for (auto& output : state->output) output.resize(std::size_t(maxBlockFrames) * channels);
        state->selected = state->target = config.selectedBranch;
        state->mix = static_cast<float>(config.selectedBranch);
        state->requested.store(config.requestId, std::memory_order_relaxed);
        state->Reset(1);
        return std::shared_ptr<MonitorProcessor>(new MonitorProcessor(std::move(state)));
    } catch (const std::exception&) {
        error = "Cannot allocate or prepare bounded monitor processing state";
        return {};
    }
}

MonitorProcessor::MonitorProcessor(std::unique_ptr<State> state) noexcept : state_(std::move(state)) {}
MonitorProcessor::~MonitorProcessor() = default;
bool MonitorProcessor::HasFormat(U rate, U channels, U mask) const noexcept {
    return state_->rate == rate && state_->channels == channels && state_->mask == mask;
}
MonitorProcessor::U MonitorProcessor::LatencyFrames() const noexcept {
    return state_->config.enabled ? state_->common : 0;
}
MonitorProcessor::U MonitorProcessor::TailFrames() const noexcept { return state_->TailFrames(); }
void MonitorProcessor::GetConfig(FFF3FPMonitorProcessingConfig& out) const noexcept { out = state_->config; }

bool MonitorProcessor::Apply(const FFF3FPMonitorProcessingCommand& command) noexcept {
    if (command.size != sizeof(command) || command.version != FFF3FP_MONITOR_PROCESSING_VERSION ||
        command.generation != state_->config.generation || command.action < 1 || command.action > 5 ||
        (command.action == 1 && command.value > 1)) return false;
    auto& state = *state_;
    if (state.commandWriter.test_and_set(std::memory_order_acquire)) return false;
    const U write = state.written.load(std::memory_order_relaxed);
    const U read = state.consumed.load(std::memory_order_acquire);
    const bool available = write - read < Mailbox;
    if (available) {
        state.commands[write % Mailbox] = command;
        state.requested.store(command.requestId, std::memory_order_relaxed);
        state.written.store(write + 1, std::memory_order_release);
    }
    state.commandWriter.clear(std::memory_order_release);
    return available;
}
void MonitorProcessor::Read(FFF3FPMonitorProcessingSnapshot& out) const noexcept {
    std::array<U, State::Words> words{};
    for (;;) {
        const U before = state_->publication.load(std::memory_order_seq_cst);
        if (before & 1u) continue;
        for (std::size_t i = 0; i < State::Words; ++i) words[i] = state_->snapshot[i].load(std::memory_order_seq_cst);
        if (before == state_->publication.load(std::memory_order_seq_cst)) break;
    }
    std::memcpy(&out, words.data(), sizeof(out));
    out.requestId = state_->requested.load(std::memory_order_relaxed);
}
void MonitorProcessor::Reset(U segment) noexcept { state_->Reset(segment); }
void MonitorProcessor::NotifyExternalGainChange() noexcept { state_->NotifyExternalGainChange(); }
void MonitorProcessor::Process(float* pcm, std::size_t frames, const bool dynamicGain) noexcept { state_->Process(pcm, frames, dynamicGain); }
void MonitorProcessor::Process(std::int16_t* pcm, std::size_t frames, const bool dynamicGain) noexcept { state_->Process(pcm, frames, dynamicGain); }
void MonitorProcessor::Process(std::int32_t* pcm, std::size_t frames, const bool dynamicGain) noexcept { state_->Process(pcm, frames, dynamicGain); }
