#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

// Self-contained IAMF regression material. No downloaded media, codec encoder,
// or checked-in binary is needed. The two presentations use the same LPCM audio
// element and differ only in the output mix gain (0 dB / -12 dB).
namespace IamfScanFixture {
inline constexpr std::uint32_t SampleRate = 48000;
inline constexpr std::uint32_t Channels = 2;
inline constexpr std::uint32_t FramesPerBlock = 960;
inline constexpr std::uint32_t DurationSeconds = 5;
inline constexpr std::uint32_t Presentation0 = 0;
inline constexpr std::uint32_t Presentation1 = 1;
inline constexpr float PresentationGainDifferenceDb = 12.0f;

namespace Detail {
using Bytes = std::vector<std::uint8_t>;

inline void Leb128(Bytes& out, std::uint32_t value) {
    do {
        auto byte = static_cast<std::uint8_t>(value & 0x7fu);
        value >>= 7u;
        if (value != 0) byte |= 0x80u;
        out.push_back(byte);
    } while (value != 0);
}

inline void Be16(Bytes& out, const std::int16_t value) {
    const auto bits = static_cast<std::uint16_t>(value);
    out.push_back(static_cast<std::uint8_t>(bits >> 8u));
    out.push_back(static_cast<std::uint8_t>(bits));
}

inline void Be32(Bytes& out, const std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>(value >> 24u));
    out.push_back(static_cast<std::uint8_t>(value >> 16u));
    out.push_back(static_cast<std::uint8_t>(value >> 8u));
    out.push_back(static_cast<std::uint8_t>(value));
}

inline void Obu(Bytes& out, const std::uint8_t type, const Bytes& payload) {
    out.push_back(static_cast<std::uint8_t>(type << 3u));
    Leb128(out, static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
}

inline void MixGain(Bytes& out, const std::uint32_t parameterId,
                    const std::int16_t defaultGainQ78) {
    Leb128(out, parameterId);
    Leb128(out, SampleRate);
    out.push_back(0x80); // param_definition_mode = 1, no parameter blocks.
    Be16(out, defaultGainQ78);
}

inline void Presentation(Bytes& out, const std::uint32_t id,
                         const std::int16_t outputGainQ78) {
    Bytes payload;
    Leb128(payload, id);
    Leb128(payload, 0); // count_label
    Leb128(payload, 1); // num_sub_mixes
    Leb128(payload, 1); // num_audio_elements
    Leb128(payload, 0); // audio_element_id
    payload.push_back(0); // headphones_rendering_mode + reserved
    Leb128(payload, 0); // rendering_config_extension_size
    MixGain(payload, 100 + id * 2, 0); // element_mix_gain
    MixGain(payload, 101 + id * 2, outputGainQ78);
    Leb128(payload, 1); // num_layouts
    payload.push_back(0x80); // loudspeakers SS convention, sound system A
    payload.push_back(0); // info_type (no optional loudness fields)
    Be16(payload, -23 * 256); // declared integrated loudness, Q7.8
    Be16(payload, -10 * 256); // declared digital peak, Q7.8
    Obu(out, 2, payload);
}
} // namespace Detail

inline std::vector<std::uint8_t> MakeIamfScanFixture() {
    using namespace Detail;
    Bytes out;
    out.reserve(static_cast<std::size_t>(SampleRate) * Channels *
                DurationSeconds * sizeof(std::int16_t) + 4096);

    Obu(out, 31, {'i', 'a', 'm', 'f', 1, 1}); // Base profile.

    Bytes codec = {0, 'i', 'p', 'c', 'm'};
    Leb128(codec, FramesPerBlock);
    Be16(codec, 0); // audio_roll_distance
    codec.push_back(1); // little endian LPCM
    codec.push_back(16);
    Be32(codec, SampleRate);
    Obu(out, 0, codec);

    // One stereo layer, one coupled substream, no element parameters.
    Obu(out, 1, {0, 0, 0, 1, 0, 0, 0x20, 0x10, 1, 1});
    Presentation(out, Presentation0, 0);
    Presentation(out, Presentation1, -12 * 256);

    constexpr double pi = 3.1415926535897932384626433832795;
    const auto blocks = SampleRate * DurationSeconds / FramesPerBlock;
    Bytes pcm;
    pcm.reserve(static_cast<std::size_t>(FramesPerBlock) * Channels * 2);
    for (std::uint32_t block = 0; block < blocks; ++block) {
        Obu(out, 4, {}); // temporal delimiter
        pcm.clear();
        for (std::uint32_t frame = 0; frame < FramesPerBlock; ++frame) {
            const double time = static_cast<double>(block * FramesPerBlock + frame) /
                                SampleRate;
            const double signal[Channels] = {
                0.16 * std::sin(2.0 * pi * 1000.0 * time),
                0.12 * std::sin(2.0 * pi * 1300.0 * time)
            };
            for (const double value : signal) {
                const auto sample = static_cast<std::int16_t>(std::lround(value * 32767.0));
                const auto bits = static_cast<std::uint16_t>(sample);
                pcm.push_back(static_cast<std::uint8_t>(bits));
                pcm.push_back(static_cast<std::uint8_t>(bits >> 8u));
            }
        }
        Obu(out, 6, pcm); // implicit audio_substream_id = 0
    }
    return out;
}
} // namespace IamfScanFixture
