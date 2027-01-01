#include "3FP/Audio/MonitorFir.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

namespace {
using Bytes = std::vector<std::uint8_t>;
using U = std::uint32_t;
int failures = 0;
void Check(bool ok, const char* label) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", label);
        ++failures;
    }
}

struct Fixture {
    wchar_t path[MAX_PATH]{};
    bool created = false;
    bool Create() {
        wchar_t dir[MAX_PATH]{};
        const auto length = GetTempPathW(MAX_PATH, dir);
        created = length && length < MAX_PATH && GetTempFileNameW(dir, L"fir", 0, path);
        return created;
    }
    ~Fixture() { if (created) DeleteFileW(path); }
    bool Save(const Bytes& bytes) const {
        std::ofstream file(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        file.close();
        return !!file;
    }
};

void Put(Bytes& bytes, U value, U width = 4) {
    for (U i = 0; i < width; ++i) bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}
Bytes Wave(const std::vector<float>& ir, U channels = 1, U pcmWidth = 0, bool extended = false) {
    const U width = pcmWidth ? pcmWidth : 4;
    const U length = static_cast<U>(ir.size()) * width;
    Bytes bytes{'R','I','F','F'};
    Put(bytes, 36 + length + (length & 1) + (extended ? 24 : 0));
    bytes.insert(bytes.end(), {'W','A','V','E','f','m','t',' '});
    Put(bytes, extended ? 40 : 16);
    Put(bytes, extended ? 0xfffe : (pcmWidth ? 1 : 3), 2);
    Put(bytes, channels, 2);
    Put(bytes, 48000);
    Put(bytes, 48000 * channels * width);
    Put(bytes, channels * width, 2);
    Put(bytes, width * 8, 2);
    if (extended) {
        Put(bytes, 22, 2); Put(bytes, width * 8, 2); Put(bytes, 0);
        Put(bytes, pcmWidth ? 1 : 3);
        bytes.insert(bytes.end(), {0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71});
    }
    bytes.insert(bytes.end(), {'d','a','t','a'});
    Put(bytes, length);
    for (const float v : ir) {
        if (pcmWidth) {
            const auto sample = static_cast<std::int32_t>(std::ldexp(v, static_cast<int>(width * 8) - 1));
            Put(bytes, static_cast<U>(sample), width);
        } else Put(bytes, std::bit_cast<U>(v));
    }
    if (length & 1) bytes.push_back(0);
    return bytes;
}

void TestConvolution(const Fixture& file) {
    constexpr U taps = 6211, frames = 13410;
    std::vector<float> ir(2 * taps);
    const std::vector<U> active{0, 1, 63, 64, 65, 127, 128, 511, 512, 513,
        1024, 2047, 2048, 2049, 4095, 4096, 6144, taps - 1};
    for (const auto k : active) {
        ir[2 * k] = k == 0 ? 0.75f : 0.02f;
        ir[2 * k + 1] = k < 64 ? 0.0f : -0.05f;
    }
    MonitorFir filter;
    std::string error;
    Check(file.Save(Wave(ir, 2, 0, true)) && filter.LoadWav(file.path, 48000, 2, error),
        "load extensible stereo WAV");
    Check(filter.HasFormat(48000, 2) && !filter.HasFormat(44100, 2) &&
        filter.Taps() == taps && !filter.Bypassed() && !filter.LatencyFrames(), "format contract");
    std::vector<float> input(2 * frames);
    U seed = 19;
    for (auto& x : input) {
        seed = seed * 1664525u + 1013904223u;
        x = static_cast<float>(seed >> 16) / 65536.0f - 0.5f;
    }
    auto actual = input;
    for (U pos = 0; pos < frames;) {
        const U size = std::min(frames - pos, (pos * 7) % 241 + 1);
        filter.Process(actual.data() + 2 * pos, size);
        pos += size;
    }
    double peakError = 0;
    for (U i = 0; i < frames; ++i) {
        for (U c = 0; c < 2; ++c) {
            double ref = 0;
            for (const auto k : active) if (k <= i)
                ref += double(ir[2 * k + c]) * input[2 * (i - k) + c];
            peakError = std::max(peakError, std::abs(ref - actual[2 * i + c]));
        }
    }
    std::printf("FIR peak error vs direct convolution: %.9g\n", peakError);
    Check(peakError < 1e-5, "partition boundaries, overlap, channel independence and designed delay");
    filter.Reset();
    filter.Process(input.data(), frames);
    Check(input == actual, "reset and block partition invariance");
    filter.SetBypass(true);
    filter.Process(input.data(), frames);
    Check(input == actual, "bit-exact bypass");
    filter.SetBypass(false);
    std::fill(input.begin(), input.end(), 0.0f);
    filter.Process(input.data(), frames);
    Check(std::all_of(input.begin(), input.end(), [](float x) { return x == 0; }),
        "no stale tails after bypass");
}

void TestFormats(const Fixture& file) {
    MonitorFir filter;
    std::string error;
    Check(filter.Bypassed() && filter.Taps() == 0, "default bypass");
    for (const U width : {2u, 3u, 4u}) {
        Check(file.Save(Wave({-0.5f}, 1, width)) && filter.LoadWav(file.path, 48000, 2, error),
            "PCM mono broadcast");
        std::int16_t shorts[]{400, -600};
        filter.Process(shorts, 1);
        Check(shorts[0] == -200 && shorts[1] == 300, "signed PCM coefficients");
    }
    Check(file.Save(Wave({2})) && filter.LoadWav(file.path, 48000, 2, error), "positive gain");
    std::int16_t s16[]{20000, -20000};
    std::int32_t s32[]{1300000000, -1300000000};
    float floats[]{0.75f, -0.75f};
    filter.Process(s16, 1);
    filter.Process(s32, 1);
    filter.Process(floats, 1);
    Check(s16[0] == INT16_MAX && s16[1] == INT16_MIN && s32[0] == INT32_MAX && s32[1] == INT32_MIN,
        "saturate integer formats");
    Check(floats[0] == 1.5f && floats[1] == -1.5f, "float keeps master gain headroom");
}

void TestRejection(const Fixture& file) {
    MonitorFir filter;
    std::string error;
    Check(file.Save(Wave({0, 1})) && filter.LoadWav(file.path, 48000, 1, error), "seed delay");
    float x = 0.375f;
    filter.Process(&x, 1);
    Check(x == 0, "no trimming");
    const auto reject = [&](const Bytes& data, U rate = 48000, U channels = 1) {
        Check(file.Save(data) && !filter.LoadWav(file.path, rate, channels, error) && !error.empty(),
            "invalid IR rejected");
    };
    reject(Wave({1}), 44100);
    reject(Wave({1}), 48000, 25);
    reject(Wave({1, 1}, 2));
    reject(Wave({0}));
    reject(Wave({std::numeric_limits<float>::infinity()}));
    reject(Wave({std::numeric_limits<float>::quiet_NaN()}));
    reject(Wave({9}));
    reject(Wave(std::vector<float>(129, 1)));
    reject(Wave(std::vector<float>(65537, 0.0001f)));
    auto bytes = Wave({1});
    bytes[32] = 1; // bad frame alignment
    reject(bytes);
    bytes = Wave({1});
    bytes[43] = 255; // chunk extends beyond EOF
    reject(bytes);
    bytes.pop_back();
    reject(bytes);
    filter.Process(&x, 1);
    Check(x == 0.375f && filter.Taps() == 2, "failed load preserves old filter and history");
}
} // namespace

int main() {
    Fixture file;
    if (!file.Create()) return 2;
    TestConvolution(file);
    TestFormats(file);
    TestRejection(file);
    std::printf("MonitorFirTests: %d failures\n", failures);
    return failures ? 1 : 0;
}
