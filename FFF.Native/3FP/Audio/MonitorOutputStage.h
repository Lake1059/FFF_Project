#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

// The worker captures this stage before queueing a chunk. The device applies it
// after pre-master DSP, using the PCM offset within that original chunk. Logical
// silence before a chunk does not consume its startup fade or its PCM offset.
class MonitorOutputStage final {
public:
    struct Metadata final {
        float masterGain{1.0f};
        std::uint32_t fadeStart{};
        std::uint32_t fadeFrames{};
        std::uint32_t fadeTotal{1};
        std::uint64_t gainEpoch{};
        bool dynamicGain{}; // This PCM passed through upstream realtime normalization.
    };

    // Supports interleaved float32, s16 and s32 PCM. metadata.fadeTotal is at
    // least one; fadeFrames belongs to the whole original chunk, not this slice.
    // gainEpoch is carried for the caller's DSP notification and is not changed.
    static void Apply(void* pcm, const std::size_t frames, const std::size_t channels,
        const std::uint16_t bitsPerSample, const bool isFloat, const Metadata& metadata,
        const std::size_t absoluteFrameOffset = 0) noexcept {
        if (pcm == nullptr || frames == 0 || channels == 0) return;
        if ((isFloat && bitsPerSample != 32) ||
            (!isFloat && bitsPerSample != 16 && bitsPerSample != 32)) return;

        const auto gain = metadata.masterGain;
        if (gain == 0.0f) {
            std::memset(pcm, 0, frames * channels * (bitsPerSample / 8));
            return;
        }
        // Keep the legacy whole-chunk decision even when this slice is past the
        // ramp: s32 -> float -> llround at unity can still change low sample bits.
        if (gain == 1.0f && metadata.fadeFrames == 0) return;

        const auto fadeFrames = absoluteFrameOffset < metadata.fadeFrames
            ? std::min(frames, static_cast<std::size_t>(metadata.fadeFrames) - absoluteFrameOffset)
            : 0;
        const auto effectiveGain = [&](const std::size_t frame) noexcept {
            const auto ramp = frame < fadeFrames
                ? static_cast<float>(metadata.fadeStart + absoluteFrameOffset + frame + 1) / metadata.fadeTotal
                : 1.0f;
            return gain * std::min(ramp, 1.0f);
        };
        if (isFloat) {
            auto* samples = static_cast<float*>(pcm);
            for (std::size_t frame = 0; frame < frames; ++frame) {
                const auto effective = effectiveGain(frame);
                for (std::size_t channel = 0; channel < channels; ++channel)
                    samples[frame * channels + channel] *= effective;
            }
        } else if (bitsPerSample == 16) {
            auto* samples = static_cast<std::int16_t*>(pcm);
            for (std::size_t frame = 0; frame < frames; ++frame) {
                const auto effective = effectiveGain(frame);
                for (std::size_t channel = 0; channel < channels; ++channel)
                    samples[frame * channels + channel] = static_cast<std::int16_t>(
                        std::lround(samples[frame * channels + channel] * effective));
            }
        } else {
            auto* samples = static_cast<std::int32_t*>(pcm);
            for (std::size_t frame = 0; frame < frames; ++frame) {
                const auto effective = effectiveGain(frame);
                for (std::size_t channel = 0; channel < channels; ++channel)
                    samples[frame * channels + channel] = static_cast<std::int32_t>(
                        std::llround(samples[frame * channels + channel] * effective));
            }
        }
    }
};
