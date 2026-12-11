#pragma once

#include "3FP/Spatial/SpatialTypes.h"

#include <array>
#include <cstdint>
#include <vector>

namespace FFFPlayer::Spatial {

// Programme loudness + true-peak measurement for the final monitor output.
// Implements the ITU-R BS.1770 K-weighting / gating chain and a 4x
// windowed-sinc true-peak detector. It measures the real output; it never
// changes gain.
struct LoudnessBiquad {
    float b0 = 1.0f;
    float b1 = 0.0f;
    float b2 = 0.0f;
    float a1 = 0.0f;
    float a2 = 0.0f;

    float Process(const float input, float& z1, float& z2) const noexcept {
        const auto output = b0 * input + z1;
        z1 = b1 * input - a1 * output + z2;
        z2 = b2 * input - a2 * output;
        return output;
    }
};

struct LoudnessSnapshot {
    bool valid = false;
    std::uint32_t channelCount = 0;
    std::uint32_t blockCount = 0;   // 400 ms blocks included in the integrated gate
    float momentaryLufs = -120.0f;  // 400 ms
    float shortTermLufs = -120.0f;  // 3 s
    float integratedLufs = -120.0f;
    float loudnessRangeLu = 0.0f;
    float truePeakDbtp = -120.0f;   // last processed frame
    float maxTruePeakDbtp = -120.0f;
    float samplePeakDbfs = -120.0f; // max since reset
};

class LoudnessMeter {
public:
    void Configure(std::uint32_t sampleRate, const std::vector<float>& channelWeights);
    void Reset() noexcept;
    void Process(const SpatialRenderBuffer& buffer) noexcept;
    LoudnessSnapshot Snapshot() const noexcept;

private:
    struct ChannelState {
        float shelfZ1 = 0.0f;
        float shelfZ2 = 0.0f;
        float highPassZ1 = 0.0f;
        float highPassZ2 = 0.0f;
        std::array<float, 13> truePeakHistory{};
        std::uint32_t truePeakWrite = 0;
    };

    void PushBlock(double energy) noexcept;
    void UpdateLoudness() noexcept;

    std::uint32_t sampleRate_ = 0;
    std::uint32_t blockFrames_ = 0;
    std::uint32_t blockFilled_ = 0;
    double blockEnergy_ = 0.0;
    std::uint32_t frameSamples_ = 0;
    float framePeak_ = 0.0f;
    float frameTruePeak_ = 0.0f;
    float samplePeakHold_ = 0.0f;
    float truePeakHold_ = 0.0f;

    LoudnessBiquad shelf_{};
    LoudnessBiquad highPass_{};
    std::array<std::array<float, 13>, 4> truePeakCoefficients_{};
    std::vector<float> weights_;
    std::vector<ChannelState> channels_;

    std::array<double, 30> energyRing_{}; // 100 ms blocks
    std::uint32_t energyWrite_ = 0;
    std::uint32_t energyCount_ = 0;
    std::uint32_t blockSequence_ = 0;

    std::array<double, 4> momentaryRing_{}; // last four 100 ms blocks
    std::uint32_t momentaryWrite_ = 0;
    std::uint32_t momentaryCount_ = 0;

    std::vector<float> integratedBlocks_; // 400 ms block loudness
    std::vector<float> shortTermHistory_; // 1 s updates for LRA
    std::uint32_t lraTick_ = 0;

    float momentaryLufs_ = -120.0f;
    float shortTermLufs_ = -120.0f;
    float integratedLufs_ = -120.0f;
    float loudnessRangeLu_ = 0.0f;
};

} // namespace FFFPlayer::Spatial
