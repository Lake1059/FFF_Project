#include "pch.h"
#include "3FP/Audio/MonitorFir.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <type_traits>
#include <vector>

namespace {
using Byte = std::uint8_t;
using U = std::uint32_t;
using Spectrum = std::complex<float>;
constexpr U Head = 64;
constexpr U MaxTaps = 65536;
constexpr std::streamoff MaxBytes = 16 * 1024 * 1024;

U Le16(const Byte* p) noexcept { return p[0] | (U(p[1]) << 8); }
U Le32(const Byte* p) noexcept { return Le16(p) | (Le16(p + 2) << 16); }

bool Fail(std::string& error, const char* reason) {
    error = reason;
    return false;
}

bool ReadLocal(const std::wstring& path, std::vector<Byte>& bytes, std::string& error) {
    if (path.empty() || path.find(L'\0') != std::wstring::npos)
        return Fail(error, "Invalid FIR path");
    const auto file = std::filesystem::absolute(path);
    const auto root = file.root_name().native();
    if (root.size() != 2 || root[1] != L':' || file.native().find(L':', 2) != std::wstring::npos)
        return Fail(error, "Expected a local FIR file");
    const auto drive = GetDriveTypeW(file.root_path().c_str());
    if ((drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE && drive != DRIVE_RAMDISK) ||
        !std::filesystem::is_regular_file(file)) return Fail(error, "Expected a local FIR file");
    std::ifstream stream(file, std::ios::binary | std::ios::ate);
    if (!stream) return Fail(error, "Cannot open FIR file");
    const std::streamoff length = stream.tellg();
    if (length < 12 || length > MaxBytes) return Fail(error, "Invalid FIR file size (16 MiB maximum)");
    bytes.resize(static_cast<std::size_t>(length));
    stream.seekg(0);
    if (!stream.read(reinterpret_cast<char*>(bytes.data()), length))
        return Fail(error, "Incomplete FIR file");
    return true;
}

struct Wave {
    const Byte* samples = nullptr;
    U channels = 0, taps = 0, width = 0;
    bool floating = false;

    bool Parse(const std::vector<Byte>& bytes, U rate, U outputs, std::string& error) {
        const auto* p = bytes.data();
        if (std::memcmp(p, "RIFF", 4) || std::memcmp(p + 8, "WAVE", 4) ||
            Le32(p + 4) != bytes.size() - 8) return Fail(error, "Expected RIFF/WAVE");
        const Byte* fmt = nullptr;
        U fmtSize = 0, dataSize = 0;
        for (std::size_t pos = 12; pos < bytes.size();) {
            if (bytes.size() - pos < 8) return Fail(error, "Truncated WAV header");
            const auto* chunk = p + pos;
            const U size = Le32(chunk + 4);
            pos += 8;
            const auto padded = std::size_t(size) + (size & 1u);
            if (padded > bytes.size() - pos) return Fail(error, "Truncated WAV chunk");
            if (!std::memcmp(chunk, "fmt ", 4)) {
                if (fmt || size < 16) return Fail(error, "Invalid WAV format chunk");
                fmt = p + pos;
                fmtSize = size;
            } else if (!std::memcmp(chunk, "data", 4)) {
                if (samples || !size) return Fail(error, "Invalid WAV data chunk");
                samples = p + pos;
                dataSize = size;
            }
            pos += padded;
        }
        if (!fmt || !samples) return Fail(error, "Missing WAV format or data");
        U tag = Le16(fmt);
        channels = Le16(fmt + 2);
        const U bits = Le16(fmt + 14);
        if (channels != 1 && channels != outputs) return Fail(error, "FIR channel count mismatch");
        if (Le32(fmt + 4) != rate) return Fail(error, "FIR sample rate mismatch");
        if (fmtSize != 16 && (fmtSize < 18 || Le16(fmt + 16) > fmtSize - 18))
            return Fail(error, "Invalid WAV extension size");
        if (tag == 0xfffe) {
            constexpr Byte suffix[] = {0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
            if (fmtSize < 40 || Le16(fmt + 16) < 22 || Le16(fmt + 18) != bits ||
                std::memcmp(fmt + 28, suffix, sizeof(suffix)))
                return Fail(error, "Invalid extensible WAV format");
            tag = Le32(fmt + 24);
        }
        floating = tag == 3;
        if (!(floating && (bits == 32 || bits == 64)) &&
            !(tag == 1 && (bits == 16 || bits == 24 || bits == 32)))
            return Fail(error, "Expected PCM16/24/32 or float32/64 WAV");
        width = bits / 8;
        const U stride = width * channels;
        if (Le16(fmt + 12) != stride || Le32(fmt + 8) != stride * rate || dataSize % stride)
            return Fail(error, "Invalid WAV frame alignment or byte rate");
        taps = dataSize / stride;
        if (taps > MaxTaps) return Fail(error, "FIR exceeds 65536 taps");
        return true;
    }

    double Read(U frame, U channel) const noexcept {
        const auto* p = samples + (frame * channels + (channels == 1 ? 0 : channel)) * width;
        if (floating) {
            if (width == 4) return std::bit_cast<float>(Le32(p));
            return std::bit_cast<double>(Le32(p) | (std::uint64_t(Le32(p + 4)) << 32));
        }
        // Left-align the signed integer in a 32-bit container before scaling.
        U raw = Le16(p);
        if (width >= 3) raw |= U(p[2]) << 16;
        if (width == 4) raw |= U(p[3]) << 24;
        return std::bit_cast<std::int32_t>(raw << (32 - width * 8)) / 2147483648.0;
    }
};

// Each tier starts exactly one partition into the IR. The contribution of the
// current input block is therefore first needed in the *next* block. Smaller
// early partitions keep the direct head short; larger late ones bound CPU cost.
struct Tier {
    U block, count, bins;
    U cursor = 0, next = 0, valid = 0;
    std::vector<Spectrum> roots, scratch, kernels, history;
    std::vector<float> output, overlap;

    void Fft(bool inverse) noexcept {
        const U n = 2 * block;
        for (U i = 1, j = 0; i < n; ++i) {
            U bit = n / 2;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) std::swap(scratch[i], scratch[j]);
        }
        for (U span = 2; span <= n; span *= 2) {
            const U half = span / 2;
            for (U start = 0; start < n; start += span) {
                for (U j = 0; j < half; ++j) {
                    const auto w = roots[j * (n / span)];
                    const auto a = scratch[start + j];
                    const auto b = scratch[start + j + half] * (inverse ? std::conj(w) : w);
                    scratch[start + j] = a + b;
                    scratch[start + j + half] = a - b;
                }
            }
        }
    }

    Tier(const std::vector<float>& ir, U size, U end)
        : block(size), count((end - 1) / size), bins(size + 1),
          roots(size), scratch(2 * size), kernels(count * bins), history(count * bins),
          output(size), overlap(size) {
        for (U i = 0; i < block; ++i) {
            const auto angle = -3.14159265358979323846 * i / block;
            roots[i] = {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
        }
        for (U i = 0; i < count; ++i) {
            const U offset = (i + 1) * block;
            std::fill(scratch.begin(), scratch.end(), Spectrum{});
            std::copy_n(ir.data() + offset, std::min(block, end - offset), scratch.data());
            Fft(false);
            std::copy_n(scratch.data(), bins, kernels.data() + i * bins);
        }
    }

    void FinishBlock() noexcept {
        std::fill(scratch.begin() + block, scratch.end(), Spectrum{});
        Fft(false);
        std::copy_n(scratch.data(), bins, history.data() + next * bins);
        std::fill_n(scratch.data(), bins, Spectrum{});
        const bool first = !valid;
        valid = std::min(count, valid + 1);
        U read = next;
        for (U k = 0; k < valid; ++k) {
            const auto* input = history.data() + read * bins;
            const auto* kernel = kernels.data() + k * bins;
            for (U b = 0; b < bins; ++b) scratch[b] += input[b] * kernel[b];
            read = read ? read - 1 : count - 1;
        }
        for (U b = 1; b < block; ++b) scratch[2 * block - b] = std::conj(scratch[b]);
        Fft(true);
        const float scale = 0.5f / block;
        for (U i = 0; i < block; ++i) {
            output[i] = scratch[i].real() * scale + (first ? 0.0f : overlap[i]);
            overlap[i] = scratch[i + block].real() * scale;
        }
        next = (next + 1) % count;
        cursor = 0;
    }

    float Push(float x) noexcept {
        const float y = valid ? output[cursor] : 0.0f;
        scratch[cursor++] = x;
        if (cursor == block) FinishBlock();
        return y;
    }
};

struct Channel {
    std::array<float, Head> taps{};
    std::array<double, Head * 2> delay{};
    U headSize = 0, cursor = 0;
    std::vector<Tier> tiers;

    explicit Channel(const std::vector<float>& ir) {
        const auto n = static_cast<U>(ir.size());
        headSize = std::min(Head, n);
        std::copy_n(ir.data(), headSize, taps.data());
        if (n > Head) tiers.emplace_back(ir, Head, std::min(n, 512u));
        if (n > 512) tiers.emplace_back(ir, 512, std::min(n, 2048u));
        if (n > 2048) tiers.emplace_back(ir, 2048, n);
    }

    double Push(double sample) noexcept {
        cursor = (cursor + Head - 1) % Head;
        delay[cursor] = delay[cursor + Head] = sample;
        double result = 0.0;
        for (U i = 0; i < headSize; ++i) result += taps[i] * delay[cursor + i];
        for (auto& tier : tiers) result += tier.Push(static_cast<float>(sample));
        return result;
    }
};
} // namespace

struct MonitorFir::State {
    U rate = 0, taps = 0;
    U matrixInputs = 0, matrixOutputs = 0;
    bool bypass = false;
    std::vector<Channel> filters;

    template<class T> void Process(T* pcm, std::size_t frames) noexcept {
        if (!pcm || bypass) return;
        for (std::size_t channel = 0; channel < filters.size(); ++channel) {
            auto& filter = filters[channel];
            for (std::size_t i = 0; i < frames; ++i) {
                auto& sample = pcm[i * filters.size() + channel];
                if constexpr (std::is_same_v<T, float>) {
                    // Keep float headroom for downstream master gain.
                    const auto x = std::isfinite(sample) ? sample : 0.0f;
                    const auto y = filter.Push(x);
                    sample = std::abs(y) <= std::numeric_limits<float>::max() ? static_cast<float>(y) : 0.0f;
                } else {
                    constexpr double scale = -static_cast<double>(std::numeric_limits<T>::min());
                    const double y = filter.Push(sample / scale) * scale;
                    sample = static_cast<T>(std::round(std::clamp(y, -scale, scale - 1.0)));
                }
            }
        }
    }
};

MonitorFir::MonitorFir() noexcept = default;
MonitorFir::~MonitorFir() = default;
MonitorFir::MonitorFir(MonitorFir&&) noexcept = default;
MonitorFir& MonitorFir::operator=(MonitorFir&&) noexcept = default;

bool MonitorFir::LoadWav(const std::wstring& path, U sampleRate, U channels, std::string& error) {
    error.clear();
    if (sampleRate < 8000 || sampleRate > 192000 || !channels || channels > 24)
        return Fail(error, "Invalid FIR endpoint format");
    try {
        std::vector<Byte> bytes;
        Wave wave;
        if (!ReadLocal(path, bytes, error) || !wave.Parse(bytes, sampleRate, channels, error)) return false;
        std::vector<std::vector<float>> responses(channels, std::vector<float>(wave.taps));
        for (U channel = 0; channel < channels; ++channel) {
            for (U i = 0; i < wave.taps; ++i) {
                const double coefficient = wave.Read(i, channel);
                if (!std::isfinite(coefficient) || std::abs(coefficient) > 8.0)
                    return Fail(error, "Invalid FIR coefficient (maximum magnitude 8)");
                responses[channel][i] = static_cast<float>(coefficient);
            }
        }
        return LoadImpulseResponses(responses, sampleRate, error);
    } catch (const std::exception&) {
        return Fail(error, "Cannot read or prepare FIR");
    }
}

bool MonitorFir::LoadImpulseResponses(const std::vector<std::vector<float>>& responses,
    U sampleRate, std::string& error) {
    error.clear();
    if (sampleRate < 8000 || sampleRate > 192000 || responses.empty() || responses.size() > 24)
        return Fail(error, "Invalid FIR endpoint format");
    try {
        auto prepared = std::make_unique<State>();
        prepared->rate = sampleRate;
        prepared->filters.reserve(responses.size());
        for (const auto& ir : responses) {
            if (ir.empty() || ir.size() > MaxTaps) return Fail(error, "Invalid FIR response length");
            double norm = 0;
            for (const float coefficient : ir) {
                if (!std::isfinite(coefficient) || std::abs(coefficient) > 8.0f)
                    return Fail(error, "Invalid FIR coefficient (maximum magnitude 8)");
                norm += std::abs(coefficient);
            }
            if (!(norm > 0 && norm <= 128)) return Fail(error, "Empty or excessive FIR (L1 limit 128)");
            prepared->filters.emplace_back(ir);
            prepared->taps = (std::max)(prepared->taps, static_cast<U>(ir.size()));
        }
        state_ = std::move(prepared);
        return true;
    } catch (const std::exception&) {
        return Fail(error, "Cannot read or prepare FIR");
    }
}

bool MonitorFir::LoadImpulseResponseMatrix(
    const std::vector<std::vector<std::vector<float>>>& responses,
    U sampleRate, std::string& error) {
    error.clear();
    if (sampleRate < 8000 || sampleRate > 192000 || responses.empty() || responses.size() > 24)
        return Fail(error, "Invalid FIR output count");
    const auto inputs = responses.front().size();
    if (!inputs || inputs > 24 || std::any_of(responses.begin(), responses.end(),
        [inputs](const auto& output) { return output.size() != inputs; }))
        return Fail(error, "Invalid FIR matrix dimensions");
    try {
        auto prepared = std::make_unique<State>();
        prepared->rate = sampleRate;
        prepared->matrixInputs = static_cast<U>(inputs);
        prepared->matrixOutputs = static_cast<U>(responses.size());
        prepared->filters.reserve(inputs * responses.size());
        for (const auto& output : responses) {
            for (const auto& ir : output) {
                if (ir.empty() || ir.size() > MaxTaps) return Fail(error, "Invalid FIR response length");
                double norm = 0;
                for (const float coefficient : ir) {
                    if (!std::isfinite(coefficient) || std::abs(coefficient) > 8.0f)
                        return Fail(error, "Invalid FIR coefficient (maximum magnitude 8)");
                    norm += std::abs(coefficient);
                }
                if (!(norm > 0 && norm <= 128)) return Fail(error, "Empty or excessive FIR (L1 limit 128)");
                prepared->filters.emplace_back(ir);
                prepared->taps = (std::max)(prepared->taps, static_cast<U>(ir.size()));
            }
        }
        state_ = std::move(prepared);
        return true;
    } catch (const std::exception&) {
        return Fail(error, "Cannot prepare FIR matrix");
    }
}

bool MonitorFir::HasFormat(U sampleRate, U channels) const noexcept {
    return state_ && state_->rate == sampleRate && state_->filters.size() == channels;
}
U MonitorFir::Taps() const noexcept { return state_ ? state_->taps : 0; }
bool MonitorFir::Bypassed() const noexcept { return !state_ || state_->bypass; }
void MonitorFir::SetBypass(bool bypass) noexcept {
    if (!state_ || state_->bypass == bypass) return;
    state_->bypass = bypass;
    Reset();
}
void MonitorFir::Reset() noexcept {
    if (!state_) return;
    for (auto& filter : state_->filters) {
        filter.delay.fill(0.0);
        filter.cursor = 0;
        // Invalidate spectral history in O(tiers); the next complete block
        // overwrites scratch, output and overlap before they can be consumed.
        for (auto& tier : filter.tiers) tier.cursor = tier.next = tier.valid = 0;
    }
}
void MonitorFir::Process(float* pcm, std::size_t frames) noexcept {
    if (state_) state_->Process(pcm, frames);
}
void MonitorFir::Process(std::int16_t* pcm, std::size_t frames) noexcept {
    if (state_) state_->Process(pcm, frames);
}
void MonitorFir::Process(std::int32_t* pcm, std::size_t frames) noexcept {
    if (state_) state_->Process(pcm, frames);
}

bool MonitorFir::ProcessMatrix(const float* const* inputs, std::size_t inputChannels,
    float* const* outputs, std::size_t outputChannels, std::size_t frames) noexcept {
    if (!state_ || state_->bypass || !state_->matrixInputs || !inputs || !outputs ||
        inputChannels != state_->matrixInputs || outputChannels != state_->matrixOutputs || !frames)
        return false;
    for (std::size_t channel = 0; channel < inputChannels; ++channel) {
        if (!inputs[channel]) return false;
    }
    for (std::size_t channel = 0; channel < outputChannels; ++channel) {
        if (!outputs[channel]) return false;
    }
    for (std::size_t frame = 0; frame < frames; ++frame) {
        for (std::size_t output = 0; output < outputChannels; ++output) {
            double sum = 0.0;
            const auto offset = output * inputChannels;
            for (std::size_t input = 0; input < inputChannels; ++input) {
                const auto sample = inputs[input][frame];
                sum += state_->filters[offset + input].Push(std::isfinite(sample) ? sample : 0.0f);
            }
            outputs[output][frame] = std::abs(sum) <= std::numeric_limits<float>::max()
                ? static_cast<float>(sum) : 0.0f;
        }
    }
    return true;
}
