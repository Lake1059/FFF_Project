#pragma once

#include "3FP/Spatial/SpatialEngine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace FFFPlayer::Spatial {

// Offline only. Stage all eight trials before publishing any PCM so an invalid
// SOFA or a mid-stream fallback can never produce a partially valid test set.
inline int RenderHrtfPreview(const wchar_t* path, std::uint32_t rate, float* interleaved,
    std::uint32_t capacityFloats, wchar_t* reason, std::uint32_t reasonChars) noexcept {
    if (reason && reasonChars) reason[0] = L'\0';
    const auto fail = [&](const char* message) noexcept {
        if (reason && reasonChars) {
            if (!message || !*message) message = "HRTF preview failed";
            std::uint32_t i = 0;
            for (; i < reasonChars - 1 && message[i]; ++i)
                reason[i] = static_cast<unsigned char>(message[i]); // engine diagnostics are ASCII
            reason[i] = L'\0';
        }
        return -1;
    };
    if (rate != 44100 && rate != 48000 && rate != 96000)
        return fail("HRTF preview requires 44100, 48000 or 96000 Hz");
    constexpr std::array speakers{SpeakerId::FrontLeft, SpeakerId::FrontRight,
        SpeakerId::BackLeft, SpeakerId::BackRight, SpeakerId::TopFrontLeft,
        SpeakerId::TopFrontRight, SpeakerId::TopBackLeft, SpeakerId::TopBackRight};
    const auto stride = rate * 2u;
    const auto size = stride * speakers.size();
    if (!interleaved || capacityFloats < size) return fail("Insufficient HRTF preview buffer");
    try {
        SpatialEngine engine;
        SpatialRenderConfig config;
        config.sampleRate = rate;
        config.outputLayout = LayoutId::Stereo;
        config.outputChannels = 2;
        config.headphone = true;
        std::string error;
        if (!engine.Configure(config, error)) return fail(error.c_str());
        const bool sofa = path && *path;
        if (sofa && !engine.PrepareSofa(path, error)) return fail(error.c_str());

        // Reuse the exact same xorshift32 noise in every direction. The final
        // 200 ms drains the supported 4096-frame SOFA response even at 44.1 kHz.
        std::vector<float> noise(rate);
        std::uint32_t seed = 0x65bd7421u;
        const auto begin = rate / 20;
        const auto end = rate - rate / 5;
        const auto fade = rate / 40;
        for (auto i = begin; i < end; ++i) {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            const float ramp = static_cast<float>((std::min)({i - begin, end - 1 - i, fade})) /
                static_cast<float>(fade);
            const float envelope = ramp * ramp * (3.0f - 2.0f * ramp);
            noise[i] = (static_cast<float>(seed >> 8) / 8388608.0f - 1.0f) * 0.05f * envelope;
        }

        constexpr std::uint32_t block = 1024;
        const std::array<float, block> silence{};
        std::array<const float*, 12> planes;
        SpatialFrame frame;
        frame.sampleRate = rate;
        auto& bed = frame.elements.emplace_back();
        bed.id = 1;
        bed.layout = LayoutId::Layout7_1_4;
        bed.channels = static_cast<std::uint32_t>(planes.size());
        bed.planar = planes.data();
        SpatialRenderBuffer stereo;
        std::vector<float> pcm(size);
        std::array<double, speakers.size()> rms{};
        double target = 0.001; // -60 dBFS, shared across directions and typical models
        for (std::size_t d = 0; d < speakers.size(); ++d) {
            const auto& order = GetLayout(bed.layout).speakers;
            const auto channel = std::find(order.begin(), order.end(), speakers[d]) - order.begin();
            if (static_cast<std::size_t>(channel) >= planes.size())
                return fail("Missing virtual speaker in 7.1.4 layout");
            planes.fill(silence.data());
            auto* trial = pcm.data() + d * stride;
            double energy[2]{};
            double peak = 0;
            for (std::uint32_t offset = 0; offset < rate; offset += block) {
                frame.frames = bed.frames = (std::min)(block, rate - offset);
                planes[channel] = noise.data() + offset;
                if (!engine.Process(frame, stereo, error, false)) return fail(error.c_str());
                if (sofa) {
                    const auto status = engine.SofaStatus();
                    if (!status.active || !status.ready) return fail(status.reason.c_str());
                }
                if (stereo.Channels() != 2 || stereo.Frames() != frame.frames)
                    return fail("Incomplete binaural preview block");
                for (std::uint32_t ear = 0; ear < 2; ++ear) {
                    const auto* samples = stereo.Plane(ear);
                    for (std::uint32_t i = 0; i < frame.frames; ++i) {
                        const double sample = samples[i];
                        if (!std::isfinite(sample)) return fail("Non-finite binaural preview");
                        energy[ear] += sample * sample;
                        peak = (std::max)(peak, std::abs(sample));
                        trial[(offset + i) * 2 + ear] = samples[i];
                    }
                }
            }
            if (energy[0] <= 1e-16 || energy[1] <= 1e-16) return fail("Silent binaural preview");
            rms[d] = std::sqrt((energy[0] + energy[1]) / stride);
            target = (std::min)(target, 0.01 * rms[d] / peak);
        }
        // A single gain per pair preserves interaural level differences. Reduce
        // the common target for unusually high crest factors instead of clipping.
        for (std::size_t d = 0; d < speakers.size(); ++d) {
            const auto gain = target / rms[d];
            for (std::size_t i = d * stride; i < (d + 1) * stride; ++i)
                interleaved[i] = static_cast<float>(pcm[i] * gain);
        }
        return 0;
    } catch (...) {
        return fail("Cannot generate HRTF preview");
    }
}

} // namespace FFFPlayer::Spatial
