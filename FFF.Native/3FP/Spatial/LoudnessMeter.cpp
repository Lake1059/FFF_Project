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
    filter.b0 = static_cast<float>(1.0 / a0);
    filter.b1 = static_cast<float>(-2.0 / a0);
    filter.b2 = static_cast<float>(1.0 / a0);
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

std::vector<float> Sorted(const std::vector<float>& values) {
    auto sorted = values;
    std::sort(sorted.begin(), sorted.end());
    return sorted;
}

} // namespace

void LoudnessMeter::Configure(const std::uint32_t sampleRate,
    const std::vector<float>& channelWeights) {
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

void LoudnessMeter::Reset() noexcept {
    blockFilled_ = 0;
    blockEnergy_ = 0.0;
    frameSamples_ = 0;
    framePeak_ = 0.0f;
    frameTruePeak_ = 0.0f;
    samplePeakHold_ = 0.0f;
    truePeakHold_ = 0.0f;
    for (auto& channel : channels_) channel = ChannelState{};
    energyRing_.fill(0.0);
    energyWrite_ = 0;
    energyCount_ = 0;
    blockSequence_ = 0;
    momentaryRing_.fill(0.0);
    momentaryWrite_ = 0;
    momentaryCount_ = 0;
    integratedBlocks_.clear();
    shortTermHistory_.clear();
    lraTick_ = 0;
    momentaryLufs_ = kSilenceLufs;
    shortTermLufs_ = kSilenceLufs;
    integratedLufs_ = kSilenceLufs;
    loudnessRangeLu_ = 0.0f;
}

void LoudnessMeter::PushBlock(const double energy) noexcept {
    energyRing_[energyWrite_] = energy;
    energyWrite_ = (energyWrite_ + 1) % energyRing_.size();
    energyCount_ = std::min<std::uint32_t>(energyCount_ + 1,
        static_cast<std::uint32_t>(energyRing_.size()));
    ++blockSequence_;

    momentaryRing_[momentaryWrite_] = energy;
    momentaryWrite_ = (momentaryWrite_ + 1) % momentaryRing_.size();
    momentaryCount_ = std::min<std::uint32_t>(momentaryCount_ + 1,
        static_cast<std::uint32_t>(momentaryRing_.size()));

    if (momentaryCount_ == momentaryRing_.size()) {
        double sum = 0.0;
        for (const auto value : momentaryRing_) sum += value;
        momentaryLufs_ = EnergyToLufs(sum / static_cast<double>(momentaryRing_.size()));
    }

    if (energyCount_ == energyRing_.size()) {
        double sum = 0.0;
        for (const auto value : energyRing_) sum += value;
        shortTermLufs_ = EnergyToLufs(sum / static_cast<double>(energyRing_.size()));
        ++lraTick_;
        if (lraTick_ >= 10) {
            lraTick_ = 0;
            if (shortTermLufs_ > -70.0f) shortTermHistory_.push_back(shortTermLufs_);
        }
    }

    // A new 400 ms integrated block every four 100 ms blocks.
    if (momentaryCount_ == momentaryRing_.size() && blockSequence_ % 4u == 0u) {
        double sum = 0.0;
        for (const auto value : momentaryRing_) sum += value;
        const auto lufs = EnergyToLufs(sum / static_cast<double>(momentaryRing_.size()));
        if (lufs > -70.0f) integratedBlocks_.push_back(lufs);
    }
    UpdateLoudness();
}

void LoudnessMeter::UpdateLoudness() noexcept {
    if (integratedBlocks_.empty()) {
        integratedLufs_ = kSilenceLufs;
    } else {
        double sum = 0.0;
        for (const auto value : integratedBlocks_) sum += value;
        const auto firstGate = static_cast<float>(sum / integratedBlocks_.size()) - 10.0f;
        const auto threshold = std::max(-70.0f, firstGate);
        double gatedSum = 0.0;
        std::uint32_t gatedCount = 0;
        for (const auto value : integratedBlocks_) {
            if (value > threshold) {
                gatedSum += value;
                ++gatedCount;
            }
        }
        integratedLufs_ = gatedCount > 0
            ? static_cast<float>(gatedSum / gatedCount) : kSilenceLufs;
    }

    if (shortTermHistory_.size() < 2) {
        loudnessRangeLu_ = 0.0f;
        return;
    }
    double sum = 0.0;
    for (const auto value : shortTermHistory_) sum += value;
    const auto relativeGate = static_cast<float>(sum / shortTermHistory_.size()) - 20.0f;
    const auto gate = std::max(-70.0f, relativeGate);
    std::vector<float> gated;
    gated.reserve(shortTermHistory_.size());
    for (const auto value : shortTermHistory_) {
        if (value > gate) gated.push_back(value);
    }
    if (gated.size() < 2) {
        loudnessRangeLu_ = 0.0f;
        return;
    }
    const auto sorted = Sorted(gated);
    const auto lowIndex = static_cast<std::size_t>(
        std::floor(0.10 * static_cast<double>(sorted.size() - 1)));
    const auto highIndex = static_cast<std::size_t>(
        std::floor(0.95 * static_cast<double>(sorted.size() - 1)));
    loudnessRangeLu_ = std::max(0.0f, sorted[highIndex] - sorted[lowIndex]);
}

void LoudnessMeter::Process(const SpatialRenderBuffer& buffer) noexcept {
    if (sampleRate_ == 0 || blockFrames_ == 0 || buffer.Empty()) return;
    framePeak_ = 0.0f;
    frameTruePeak_ = 0.0f;

    for (std::uint32_t frame = 0; frame < buffer.Frames(); ++frame) {
        for (std::uint32_t channel = 0; channel < buffer.Channels(); ++channel) {
            const auto* plane = buffer.Plane(channel);
            if (plane == nullptr) continue;
            const auto input = plane[frame];
            const auto magnitude = std::fabs(input);
            framePeak_ = std::max(framePeak_, magnitude);
            samplePeakHold_ = std::max(samplePeakHold_, magnitude);

            auto& state = channels_[std::min<std::size_t>(channel, channels_.size() - 1)];
            state.truePeakHistory[state.truePeakWrite] = input;
            for (std::uint32_t phase = 0; phase < 4; ++phase) {
                float interpolated = 0.0f;
                for (std::uint32_t tap = 0; tap < 13; ++tap) {
                    const auto index = (state.truePeakWrite + 13 - tap) % 13;
                    interpolated += truePeakCoefficients_[phase][tap] *
                        state.truePeakHistory[index];
                }
                frameTruePeak_ = std::max(frameTruePeak_, std::fabs(interpolated));
            }
            state.truePeakWrite = (state.truePeakWrite + 1) % 13;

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
    frameSamples_ += buffer.Frames();
}

LoudnessSnapshot LoudnessMeter::Snapshot() const noexcept {
    LoudnessSnapshot snapshot;
    snapshot.valid = energyCount_ >= momentaryRing_.size();
    snapshot.channelCount = static_cast<std::uint32_t>(channels_.size());
    snapshot.blockCount = static_cast<std::uint32_t>(integratedBlocks_.size());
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
