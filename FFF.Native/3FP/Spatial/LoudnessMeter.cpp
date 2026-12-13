#include "pch.h"

#include "3FP/Spatial/LoudnessMeter.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace FFFPlayer::Spatial {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr float kSilenceLufs = -120.0f;

float EnergyToLufs(const double energy) noexcept {
    if (!(energy > 1.0e-12) || !std::isfinite(energy)) return kSilenceLufs;
    return static_cast<float>(-0.691 + 10.0 * std::log10(energy));
}

float LinearToDb(const float value) noexcept {
    if (!(value > 1.0e-9f) || !std::isfinite(value)) return kSilenceLufs;
    return 20.0f * std::log10(value);
}

LoudnessBiquad MakeHighShelf(const double sampleRate) noexcept {
    // ITU-R BS.1770 pre-filter, derived from its analog prototype so it works
    // at 44.1/48/88.2/96 kHz instead of carrying only the 48 kHz constants.
    constexpr double f0 = 1681.974450955533;
    constexpr double gainDb = 3.999843853973347;
    constexpr double q = 0.7071752369554196;
    const auto k = std::tan(kPi * f0 / sampleRate);
    const auto vh = std::pow(10.0, gainDb / 20.0);
    const auto vb = std::pow(vh, 0.4996667741545416);
    const auto a0 = 1.0 + k / q + k * k;
    LoudnessBiquad filter;
    filter.b0 = static_cast<float>((vh + vb * k / q + k * k) / a0);
    filter.b1 = static_cast<float>(2.0 * (k * k - vh) / a0);
    filter.b2 = static_cast<float>((vh - vb * k / q + k * k) / a0);
    filter.a1 = static_cast<float>(2.0 * (k * k - 1.0) / a0);
    filter.a2 = static_cast<float>((1.0 - k / q + k * k) / a0);
    return filter;
}

LoudnessBiquad MakeHighPass(const double sampleRate) noexcept {
    // RLB high-pass from BS.1770.
    constexpr double f0 = 38.13547087602444;
    constexpr double q = 0.5003270373238773;
    const auto k = std::tan(kPi * f0 / sampleRate);
    const auto a0 = 1.0 + k / q + k * k;
    LoudnessBiquad filter;
    // BS.1770 specifies a unity leading numerator, not a normalised high-pass.
    filter.b0 = 1.0f;
    filter.b1 = -2.0f;
    filter.b2 = 1.0f;
    filter.a1 = static_cast<float>(2.0 * (k * k - 1.0) / a0);
    filter.a2 = static_cast<float>((1.0 - k / q + k * k) / a0);
    return filter;
}

std::array<std::array<float, 13>, 4> MakeTruePeakCoefficients() noexcept {
    // 4x polyphase interpolation. 13 taps per phase keeps phase 0 an exact
    // identity while still giving the fractional phases enough windowed sinc
    // support to catch inter-sample peaks.
    constexpr int phases = 4;
    constexpr int taps = 13;
    constexpr int center = taps / 2;
    std::array<std::array<float, taps>, phases> coefficients{};
    for (int phase = 0; phase < phases; ++phase) {
        const auto fraction = static_cast<double>(phase) / phases;
        double sum = 0.0;
        for (int tap = 0; tap < taps; ++tap) {
            const auto offset = fraction - static_cast<double>(tap - center);
            const auto sinc = std::fabs(offset) < 1.0e-12
                ? 1.0 : std::sin(kPi * offset) / (kPi * offset);
            const auto window = 0.42 - 0.5 * std::cos(2.0 * kPi * tap / (taps - 1)) +
                0.08 * std::cos(4.0 * kPi * tap / (taps - 1));
            coefficients[phase][tap] = static_cast<float>(sinc * window);
            sum += coefficients[phase][tap];
        }
        if (std::fabs(sum) > 1.0e-12) {
            for (auto& value : coefficients[phase]) value = static_cast<float>(value / sum);
        }
    }
    return coefficients;
}

} // namespace

void LoudnessMeter::EnergyHistory::Add(const double energy, const float lufs) noexcept {
    if (lufs <= -70.0f) return;
    const auto bin = std::min(bins - 1, static_cast<unsigned>((lufs + 70.0) * binsPerLu));
    for (auto node = bins + bin; node != 0; node /= 2) {
        tree[node].sum += energy;
        ++tree[node].count;
    }
}

LoudnessMeter::EnergyStats LoudnessMeter::EnergyHistory::Gated(const double ratio) const noexcept {
    const auto threshold = tree[1].Mean() * ratio;
    const auto gate = EnergyToLufs(threshold);
    if (gate <= -70.0f) return tree[1];
    // Sum complete louder subtrees and decide the boundary using its mean.
    const auto bin = std::min(bins - 1, static_cast<unsigned>((gate + 70.0) * binsPerLu));
    auto node = bins + bin;
    EnergyStats result;
    if (tree[node].Mean() > threshold) result = tree[node];
    for (; node > 1; node /= 2) {
        if ((node & 1u) == 0) {
            result.sum += tree[node + 1].sum;
            result.count += tree[node + 1].count;
        }
    }
    return result;
}

float LoudnessMeter::EnergyHistory::Percentile(const std::uint64_t gatedCount,
    const double fraction) const noexcept {
    // The gated population is a suffix of the sorted absolute-gated population.
    auto rank = tree[1].count - gatedCount + static_cast<std::uint64_t>(
        fraction * static_cast<double>(gatedCount - 1) + 0.5);
    unsigned node = 1;
    while (node < bins) {
        node *= 2;
        if (rank >= tree[node].count) {
            rank -= tree[node].count;
            ++node;
        }
    }
    return EnergyToLufs(tree[node].Mean());
}

void LoudnessMeter::Configure(const std::uint32_t sampleRate,
    const std::vector<float>& channelWeights) {
    if (sampleRate == 0) {
        sampleRate_ = 0;
        channels_.clear();
        weights_.clear();
        Reset();
        return;
    }
    const bool sameWeights = channelWeights.empty()
        ? weights_.size() == 1 && weights_[0] == 1.0f : weights_ == channelWeights;
    if (sampleRate == sampleRate_ && sameWeights) return;

    integratedBlocks_.tree.resize(2 * EnergyHistory::bins);
    shortTermHistory_.tree.resize(2 * EnergyHistory::bins);
    sampleRate_ = sampleRate;
    blockFrames_ = std::max(1u, sampleRate / 10u);
    weights_ = channelWeights;
    if (weights_.empty()) weights_.assign(1, 1.0f);
    channels_.assign(weights_.size(), ChannelState{});
    shelf_ = MakeHighShelf(static_cast<double>(sampleRate));
    highPass_ = MakeHighPass(static_cast<double>(sampleRate));
    truePeakCoefficients_ = MakeTruePeakCoefficients();
    Reset();
}

void LoudnessMeter::ResetContinuousState() noexcept {
    blockFilled_ = 0;
    blockEnergy_ = 0.0;
    truePeakPending_ = false;
    frameTruePeak_ = 0.0f;
    for (auto& channel : channels_) channel = ChannelState{};
    energyRing_.fill(0.0);
    energyWrite_ = 0;
    energyCount_ = 0;
    momentaryRing_.fill(0.0);
    momentaryWrite_ = 0;
    momentaryCount_ = 0;
    lraTick_ = 0;
    momentaryLufs_ = kSilenceLufs;
    shortTermLufs_ = kSilenceLufs;
}

void LoudnessMeter::Reset() noexcept {
    ResetContinuousState();
    samplePeakHold_ = 0.0f;
    truePeakHold_ = 0.0f;
    std::fill(integratedBlocks_.tree.begin(), integratedBlocks_.tree.end(), EnergyStats{});
    std::fill(shortTermHistory_.tree.begin(), shortTermHistory_.tree.end(), EnergyStats{});
    gatedBlockCount_ = 0;
    integratedLufs_ = kSilenceLufs;
    loudnessRangeLu_ = 0.0f;
}

void LoudnessMeter::StartSegment() noexcept {
    FlushTruePeak();
    ResetContinuousState();
}

void LoudnessMeter::PushBlock(const double energy) noexcept {
    energyRing_[energyWrite_] = energy;
    energyWrite_ = (energyWrite_ + 1) % energyRing_.size();
    energyCount_ = std::min<std::uint32_t>(energyCount_ + 1,
        static_cast<std::uint32_t>(energyRing_.size()));

    momentaryRing_[momentaryWrite_] = energy;
    momentaryWrite_ = (momentaryWrite_ + 1) % momentaryRing_.size();
    momentaryCount_ = std::min<std::uint32_t>(momentaryCount_ + 1,
        static_cast<std::uint32_t>(momentaryRing_.size()));

    if (momentaryCount_ == momentaryRing_.size()) {
        double sum = 0.0;
        for (const auto value : momentaryRing_) sum += value;
        const double mean = sum / momentaryRing_.size();
        momentaryLufs_ = EnergyToLufs(mean);
        integratedBlocks_.Add(mean, momentaryLufs_);
        const auto gated = integratedBlocks_.Gated(0.1); // -10 LU
        integratedLufs_ = EnergyToLufs(gated.Mean());
        gatedBlockCount_ = static_cast<std::uint32_t>(std::min<std::uint64_t>(
            gated.count, std::numeric_limits<std::uint32_t>::max()));
    }

    if (energyCount_ == energyRing_.size()) {
        double sum = 0.0;
        for (const auto value : energyRing_) sum += value;
        const double mean = sum / energyRing_.size();
        shortTermLufs_ = EnergyToLufs(mean);
        // First complete 3 s window, then every second (EBU Tech 3342).
        if (lraTick_ == 0) {
            shortTermHistory_.Add(mean, shortTermLufs_);
            const auto count = shortTermHistory_.Gated(0.01).count; // -20 LU
            loudnessRangeLu_ = count < 2 ? 0.0f : shortTermHistory_.Percentile(count, 0.95)
                - shortTermHistory_.Percentile(count, 0.10);
        }
        lraTick_ = (lraTick_ + 1) % 10;
    }
}

void LoudnessMeter::PushTruePeak(ChannelState& state, const float input) noexcept {
    // Phase zero is an integer sample: measure it immediately, without FIR delay.
    frameTruePeak_ = std::max(frameTruePeak_, std::fabs(input));
    state.truePeakHistory[state.truePeakWrite] = input;
    for (std::uint32_t phase = 1; phase < 4; ++phase) {
        float interpolated = 0.0f;
        for (std::uint32_t tap = 0; tap < 13; ++tap) {
            const auto index = (state.truePeakWrite + 13 - tap) % 13;
            interpolated += truePeakCoefficients_[phase][tap] * state.truePeakHistory[index];
        }
        frameTruePeak_ = std::max(frameTruePeak_, std::fabs(interpolated));
    }
    state.truePeakWrite = (state.truePeakWrite + 1) % 13;
}

void LoudnessMeter::FlushTruePeak() noexcept {
    if (!truePeakPending_) return;
    for (auto& channel : channels_) {
        for (std::size_t i = 1; i < channel.truePeakHistory.size(); ++i)
            PushTruePeak(channel, 0.0f);
    }
    truePeakHold_ = std::max(truePeakHold_, frameTruePeak_);
    truePeakPending_ = false;
}

void LoudnessMeter::Process(const SpatialRenderBuffer& buffer) noexcept {
    if (sampleRate_ == 0 || blockFrames_ == 0 || buffer.Empty()) return;
    frameTruePeak_ = 0.0f;

    for (std::uint32_t frame = 0; frame < buffer.Frames(); ++frame) {
        for (std::uint32_t channel = 0; channel < buffer.Channels(); ++channel) {
            const auto* plane = buffer.Plane(channel);
            if (plane == nullptr) continue;
            const auto input = plane[frame];
            samplePeakHold_ = std::max(samplePeakHold_, std::fabs(input));
            auto& state = channels_[std::min<std::size_t>(channel, channels_.size() - 1)];
            PushTruePeak(state, input);

            auto filtered = shelf_.Process(input, state.shelfZ1, state.shelfZ2);
            filtered = highPass_.Process(filtered, state.highPassZ1, state.highPassZ2);
            const auto weight = channel < weights_.size() ? weights_[channel] : 1.0f;
            blockEnergy_ += static_cast<double>(filtered) * filtered * weight;
        }

        ++blockFilled_;
        if (blockFilled_ >= blockFrames_) {
            PushBlock(blockEnergy_ / static_cast<double>(blockFrames_));
            blockFilled_ = 0;
            blockEnergy_ = 0.0;
        }
    }

    truePeakHold_ = std::max(truePeakHold_, frameTruePeak_);
    truePeakPending_ = true;
}

LoudnessSnapshot LoudnessMeter::Snapshot() const noexcept {
    LoudnessSnapshot snapshot;
    snapshot.valid = energyCount_ >= momentaryRing_.size();
    snapshot.channelCount = static_cast<std::uint32_t>(channels_.size());
    snapshot.blockCount = gatedBlockCount_;
    snapshot.momentaryLufs = momentaryLufs_;
    snapshot.shortTermLufs = shortTermLufs_;
    snapshot.integratedLufs = integratedLufs_;
    snapshot.loudnessRangeLu = loudnessRangeLu_;
    snapshot.truePeakDbtp = LinearToDb(frameTruePeak_);
    snapshot.maxTruePeakDbtp = LinearToDb(truePeakHold_);
    snapshot.samplePeakDbfs = LinearToDb(samplePeakHold_);
    return snapshot;
}

} // namespace FFFPlayer::Spatial
