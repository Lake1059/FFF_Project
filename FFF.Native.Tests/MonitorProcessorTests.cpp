#include "3FP/Audio/MonitorProcessor.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <malloc.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <thread>
#include <vector>

namespace {
thread_local bool trackAllocations = false;
thread_local std::size_t allocations = 0;
void CountAllocation() noexcept { if (trackAllocations) ++allocations; }
}
void* operator new(std::size_t size) {
    CountAllocation();
    if (auto* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void* operator new(std::size_t size, std::align_val_t alignment) {
    CountAllocation();
    if (auto* p = _aligned_malloc(size ? size : 1, static_cast<std::size_t>(alignment))) return p;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size, std::align_val_t alignment) { return ::operator new(size, alignment); }
void operator delete(void* p, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { _aligned_free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { _aligned_free(p); }

namespace {
using U = std::uint32_t;
using Config = FFF3FPMonitorProcessingConfig;
using Snapshot = FFF3FPMonitorProcessingSnapshot;
constexpr U Max = FFF3FP_MONITOR_PROCESSING_CHANNELS;
constexpr U Rate = 48000;
constexpr double Pi = 3.14159265358979323846;
constexpr float HalfDb = -6.020599913f;
int failures = 0;

void Check(bool ok, const char* label) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", label); ++failures; }
}
bool Near(double a, double b, double tolerance = 1e-6) { return std::abs(a - b) <= tolerance; }
Config Active(U request = 7) {
    auto c = MonitorProcessor::DefaultConfig(19);
    c.enabled = 1;
    c.requestId = request;
    c.fadeFrames = 16;
    c.minimumMatchFrames = 64;
    return c;
}
std::shared_ptr<MonitorProcessor> Make(const Config& c, U channels = 2, U mask = 3, U block = 37) {
    std::string error;
    auto p = MonitorProcessor::Create(c, Rate, channels, mask, block, error);
    if (!p) { std::fprintf(stderr, "Create failed: %s\n", error.c_str()); ++failures; }
    return p;
}
Snapshot Read(const MonitorProcessor& p) {
    Snapshot s{};
    p.Read(s);
    return s;
}
bool Command(MonitorProcessor& p, U action, U request, U value = 0) {
    Config c{};
    p.GetConfig(c);
    FFF3FPMonitorProcessingCommand command{sizeof(command), FFF3FP_MONITOR_PROCESSING_VERSION,
        c.generation, request, action, value};
    return p.Apply(command);
}
std::vector<float> Tone(U frames, U channels, double frequency = 1000, double level = 0.1) {
    std::vector<float> pcm(std::size_t(frames) * channels);
    for (U f = 0; f < frames; ++f)
        for (U c = 0; c < channels; ++c)
            pcm[std::size_t(f) * channels + c] = static_cast<float>(level * std::sin(2 * Pi * frequency * f / Rate));
    return pcm;
}

struct Fixture {
    wchar_t path[MAX_PATH]{};
    bool created = false;
    bool Create() {
        wchar_t dir[MAX_PATH]{};
        const auto length = GetTempPathW(MAX_PATH, dir);
        created = length && length < MAX_PATH && GetTempFileNameW(dir, L"mpr", 0, path);
        return created;
    }
    ~Fixture() { if (created) DeleteFileW(path); }
    bool Save(const std::vector<float>& taps) const {
        std::ofstream file(std::filesystem::path(path), std::ios::binary | std::ios::trunc);
        const auto put = [&](U x, U width = 4) {
            for (U i = 0; i < width; ++i) file.put(static_cast<char>(x >> (8 * i)));
        };
        file.write("RIFF", 4); put(36 + static_cast<U>(taps.size()) * 4);
        file.write("WAVEfmt ", 8); put(16); put(3, 2); put(1, 2);
        put(Rate); put(Rate * 4); put(4, 2); put(32, 2);
        file.write("data", 4); put(static_cast<U>(taps.size()) * 4);
        for (float x : taps) put(std::bit_cast<U>(x));
        file.close();
        return !!file;
    }
    void Assign(FFF3FPMonitorProcessingBranch& b, U delay = 0) const {
        b.firEnabled = 1;
        b.firDelayFrames = delay;
        for (U i = 0; path[i]; ++i) b.firPath[i] = path[i];
    }
};

void TestDisabledAndReceipts() {
    auto c = Active(77);
    c.enabled = 0;
    for (auto& b : c.branch) {
        b.matrixEnabled = 1;
        b.matrix[0] = -2;
        b.trimDb[0] = 12;
        b.delayMs[0] = 100;
    }
    auto p = Make(c);
    if (!p) return;
    auto s = Read(*p);
    Check(s.requestId == 77 && s.appliedRequest == 0 && !s.processedFrames,
        "prepared configuration is not reported applied before PCM");
    p->Process(static_cast<float*>(nullptr), 5);
    float empty = 1;
    p->Process(&empty, 0);
    Check(Read(*p).appliedRequest == 0, "null/empty Process cannot acknowledge configuration");
    const std::array<U, 12> bits{0, 0x80000000u, 0x7fc12345u, 0xffc54321u,
        0x7f800000u, 0xff800000u, 1, 0x80000001u, 0x3f800000u, 0xbf800000u, 0x3eaaaaabu, 0xbeaaaaabu};
    std::array<float, 12> floats{};
    std::memcpy(floats.data(), bits.data(), sizeof(bits));
    p->Process(floats.data(), floats.size() / 2);
    Check(!std::memcmp(floats.data(), bits.data(), sizeof(bits)), "disabled float preserves NaN payload, infinity and signed zero bytes");
    std::array<std::int16_t, 8> shorts{INT16_MIN, INT16_MAX, -1, 0, 1, 127, -128, 23145};
    auto originalShorts = shorts;
    p->Process(shorts.data(), shorts.size() / 2);
    Check(shorts == originalShorts, "disabled PCM16 is byte exact");
    std::array<std::int32_t, 8> ints{INT32_MIN, INT32_MAX, -1, 0, 1, 0x7fffff00, -123456789, 123456789};
    auto originalInts = ints;
    p->Process(ints.data(), ints.size() / 2);
    Check(ints == originalInts, "disabled PCM32 retains every valid and padding bit");
    s = Read(*p);
    Check(s.appliedRequest == 77 && s.processedFrames == 14 && !s.commonLatencyFrames,
        "first nonempty Process acknowledges disabled config without latency");
    Check(Command(*p, 1, 78, 1), "disabled branch command accepted");
    Check(Read(*p).requestId == 78 && Read(*p).appliedRequest == 77, "queued and applied receipts remain distinct");
    p->Process(ints.data(), ints.size() / 2);
    s = Read(*p);
    Check(s.appliedRequest == 78 && s.appliedFrame == 14 && s.selectedBranch == 1 && ints == originalInts,
        "disabled command applies at block boundary without DSP");
}

void TestPcmContainers() {
    auto p = Make(Active());
    if (!p) return;
    std::vector<std::int16_t> s16(65536);
    for (U i = 0; i < s16.size(); ++i) s16[i] = static_cast<std::int16_t>(static_cast<int>(i) - 32768);
    auto expected16 = s16;
    p->Process(s16.data(), s16.size() / 2);
    Check(s16 == expected16, "enabled identity preserves all PCM16 values");
    std::vector<std::int32_t> s24(32768);
    U seed = 71;
    for (auto& x : s24) { seed = seed * 1664525u + 1013904223u; x = std::bit_cast<std::int32_t>(seed & 0xffffff00u); }
    s24[0] = INT32_MIN;
    s24[1] = 0x7fffff00;
    auto expected24 = s24;
    p->Process(s24.data(), s24.size() / 2);
    Check(s24 == expected24, "24 valid bits left aligned in a 32-bit container have unity scaling");
    auto c = Active();
    for (auto& b : c.branch) for (U i = 0; i < 2; ++i) b.trimDb[i] = HalfDb;
    p = Make(c);
    if (!p) return;
    p->Process(s24.data(), s24.size() / 2);
    bool half = true;
    for (U i = 0; i < s24.size(); ++i) half &= s24[i] == expected24[i] / 2;
    Check(half, "PCM24-in-32 processing attenuates by amplitude, not packed-24 scaling");
    c = Active();
    for (auto& b : c.branch) for (U i = 0; i < 2; ++i) b.trimDb[i] = -HalfDb;
    p = Make(c);
    if (!p) return;
    std::int16_t loud16[]{20000, -20000};
    std::int32_t loud32[]{1300000000, -1300000000};
    float loudFloat[]{0.75f, -0.75f};
    p->Process(loud16, 1);
    p->Process(loud32, 1);
    p->Process(loudFloat, 1);
    Check(loud16[0] == INT16_MAX && loud16[1] == INT16_MIN && loud32[0] == INT32_MAX && loud32[1] == INT32_MIN,
        "enabled integer output saturates at container bounds");
    Check(loudFloat[0] == 1.5f && loudFloat[1] == -1.5f, "float retains headroom for downstream gain");
    Check((Read(*p).overloadMask & 16) != 0, "integer saturation is exposed");
}

void TestCrossfadeAndMailbox() {
    auto c = Active();
    auto p = Make(c);
    if (!p) return;
    auto pcm = Tone(3001, 2, 997, 0.7);
    auto original = pcm;
    p->Process(pcm.data(), 11);
    Check(Command(*p, 1, 20, 1), "select B queued");
    p->Process(pcm.data() + 22, 2990);
    Check(pcm == original, "identical A/B is exactly unchanged throughout linear crossfade and internal slices");
    auto s = Read(*p);
    Check(s.selectedBranch == 1 && !s.transitioning && s.appliedRequest == 20 && s.appliedFrame == 11,
        "branch transition and command receipt complete");
    c.branch[1].trimDb[0] = c.branch[1].trimDb[1] = HalfDb;
    p = Make(c);
    if (!p) return;
    std::array<float, 16> first{};
    first.fill(0.5f);
    Check(Command(*p, 1, 21, 1), "start partial transition");
    p->Process(first.data(), 8);
    Check(first[0] == 0.5f && first[14] < first[0] && first[14] > 0.25f && Read(*p).transitioning,
        "short fade is monotonic and preserves initial sample");
    std::array<float, 64> reverse{};
    reverse.fill(0.5f);
    Check(Command(*p, 1, 22, 0), "reverse transition queued");
    p->Process(reverse.data(), 32);
    Check(Near(reverse[0], 0.375) && reverse[0] <= reverse[2] && reverse[62] == 0.5f && !Read(*p).transitioning,
        "rapid reversal ramps from current mixture without a jump");
    p = Make(Active());
    if (!p) return;
    for (U i = 0; i < 16; ++i) Check(Command(*p, 1, 100 + i, i & 1), "bounded mailbox admits available slot");
    Check(!Command(*p, 1, 999, 1) && Read(*p).requestId == 115, "full mailbox rejects without changing requested receipt");
    float frame[]{0, 0};
    p->Process(frame, 1);
    Check(Read(*p).appliedRequest == 115 && Command(*p, 1, 116, 0), "mailbox drains exactly accepted commands");
    FFF3FPMonitorProcessingCommand stale{sizeof(stale), 1, 18, 999, 1, 1};
    Check(!p->Apply(stale), "stale generation rejected");
    stale.generation = 19; stale.action = 0;
    Check(!p->Apply(stale), "invalid action rejected");
    stale.action = 1; stale.value = 2;
    Check(!p->Apply(stale), "invalid branch rejected");
}

void TestMatching() {
    auto c = Active();
    c.branch[1].trimDb[0] = c.branch[1].trimDb[1] = -HalfDb;
    auto p = Make(c);
    if (!p) return;
    Check(Command(*p, 2, 30), "start simultaneous RMS matching");
    auto pcm = Tone(480, 2);
    p->Process(pcm.data(), 480);
    auto s = Read(*p);
    Check(s.matchState == FFF3FP_MONITOR_MATCH_MEASURING && s.measuredFrames == 480 &&
        s.matchStartFrame == 0 && s.matchEndFrame == 480 && Near(s.rmsDb[1] - s.rmsDb[0], -HalfDb, 1e-4),
        "same source segment feeds both aligned branch measurements");
    Check(Command(*p, 3, 31), "lock RMS match");
    std::array<float, 256> constant{};
    constant.fill(0.1f);
    p->Process(constant.data(), 128);
    s = Read(*p);
    Check(s.matchState == FFF3FP_MONITOR_MATCH_VALID && Near(s.matchGainDb[0], 0) &&
        Near(s.matchGainDb[1], HalfDb, 1e-4) && s.matchGainDb[0] <= 0 && s.matchGainDb[1] <= 0,
        "locked match attenuates louder branch without boosting quieter branch");
    Check(Command(*p, 1, 32, 1), "switch matched B");
    constant.fill(0.1f);
    p->Process(constant.data(), 128);
    Check(std::all_of(constant.begin(), constant.end(), [](float x) { return Near(x, 0.1); }),
        "matched branch switch retains level after gain warmup");
    Check(Command(*p, 5, 33), "external limiter report queued");
    p->Process(constant.data(), 1);
    s = Read(*p);
    Check(s.matchState == FFF3FP_MONITOR_MATCH_INVALID && (s.invalidReason & FFF3FP_MONITOR_MATCH_LIMITED),
        "external limiter invalidates locked match");
    p->Reset();
    s = Read(*p);
    Check(s.segment == 2 && s.matchState == FFF3FP_MONITOR_MATCH_INVALID &&
        (s.invalidReason & FFF3FP_MONITOR_MATCH_DISCONTINUITY) && !s.measuredFrames && Near(s.matchGainDb[1], 0),
        "discontinuity clears measurement and locked gain");
    const auto invalid = [](U frames, float value, U requiredReason) {
        auto instance = Make(Active());
        if (!instance) return;
        Check(Command(*instance, 2, 40), "start invalid-evidence test");
        std::vector<float> samples(std::size_t(frames) * 2, value);
        instance->Process(samples.data(), frames);
        Check(Command(*instance, 3, 41), "lock invalid-evidence test");
        float tail[]{0, 0};
        instance->Process(tail, 1);
        auto snap = Read(*instance);
        Check(snap.matchState == FFF3FP_MONITOR_MATCH_INVALID && (snap.invalidReason & requiredReason),
            "silence, short window, clipping or nonfinite evidence cannot form a valid match");
    };
    invalid(16, 0.1f, FFF3FP_MONITOR_MATCH_TOO_SHORT);
    invalid(128, 0, FFF3FP_MONITOR_MATCH_SILENT);
    invalid(128, 1, FFF3FP_MONITOR_MATCH_INPUT_CLIPPED);
    invalid(128, std::numeric_limits<float>::quiet_NaN(), FFF3FP_MONITOR_MATCH_NONFINITE);
    p = Make(Active());
    if (!p) return;
    Check(Command(*p, 2, 50), "headroom measurement start");
    constant.fill(0.1f);
    p->Process(constant.data(), 128);
    Check(Command(*p, 3, 51), "headroom match lock");
    p->Process(constant.data(), 128);
    constant.fill(0.95f);
    p->Process(constant.data(), 128);
    Check(Read(*p).invalidReason & FFF3FP_MONITOR_MATCH_HEADROOM, "later peak exceeding reserved headroom invalidates match");
}

void TestMatrixAndDelay() {
    auto c = Active();
    for (auto& b : c.branch) {
        b.matrixEnabled = 1;
        std::fill(std::begin(b.matrix), std::end(b.matrix), 0.0f);
        b.matrix[1] = 1;
        b.matrix[Max] = 1;
        b.trimDb[0] = HalfDb;
        b.polarityMask = 1;
        b.delayMs[0] = 3000.0f / Rate;
        b.delayMs[1] = 7000.0f / Rate;
    }
    auto p = Make(c, 2, 3, 3);
    if (!p) return;
    std::array<float, 40> pcm{};
    pcm[0] = 0.25f; pcm[1] = 0.5f;
    p->Process(pcm.data(), 20);
    bool expected = true;
    for (U i = 0; i < pcm.size(); ++i) expected &= Near(pcm[i], i == 6 ? -0.25 : (i == 15 ? 0.25 : 0));
    Check(expected, "physical matrix, trim, polarity and independent delay follow endpoint channel order");
    auto s = Read(*p);
    Check(s.relativeDelayFrames[0] == 7 && s.relativeDelayFrames[1] == 7 &&
        !s.commonLatencyFrames && !p->LatencyFrames(), "relative speaker delay is excluded from common A/V ledger");
    pcm.fill(0); pcm[0] = 0.25f; pcm[1] = 0.5f;
    p->Process(pcm.data(), 1);
    p->Reset(71);
    pcm.fill(0);
    p->Process(pcm.data(), 20);
    Check(std::all_of(pcm.begin(), pcm.end(), [](float x) { return x == 0; }) && Read(*p).segment == 71,
        "reset discards stale delayed audio without replaying it");
}

void TestBass() {
    auto c = Active();
    for (auto& b : c.branch) {
        b.layoutConfirmed = 1;
        b.smallMask = 1;
        b.subwooferMask = 4;
        b.lfeInputMask = 4;
    }
    const auto response = [&](double hz) {
        auto p = Make(c, 3, 11, 239);
        std::array<double, 3> result{};
        if (!p) return result;
        auto pcm = Tone(Rate, 3, hz, 0.2);
        for (U f = 0; f < Rate; ++f) pcm[3 * f + 1] = pcm[3 * f + 2] = 0;
        p->Process(pcm.data(), Rate);
        double input = 0;
        for (U f = Rate / 2; f < Rate; ++f) {
            const double reference = 0.2 * std::sin(2 * Pi * hz * f / Rate);
            input += reference * reference;
            result[0] += double(pcm[3 * f]) * pcm[3 * f];
            result[1] += double(pcm[3 * f + 2]) * pcm[3 * f + 2];
            const double sum = pcm[3 * f] + pcm[3 * f + 2];
            result[2] += sum * sum;
        }
        for (auto& x : result) x = std::sqrt(x / input);
        return result;
    };
    auto low = response(20), center = response(80), high = response(1000);
    Check(low[0] < 0.005 && low[1] > 0.99 && high[0] > 0.99 && high[1] < 0.001,
        "LR4 high-pass mains and low-pass redirected bass have the expected bands");
    Check(Near(center[0], 0.5, 0.002) && Near(center[1], 0.5, 0.002) && Near(center[2], 1, 0.002),
        "crossover branches sum without a magnitude hole at cutoff");
    for (auto& b : c.branch) { b.lfeGainDb = HalfDb; b.redirectedGainDb = -20; }
    auto p = Make(c, 3, 11);
    if (!p) return;
    std::array<float, 12> lfe{0, 0, 0.2f};
    p->Process(lfe.data(), 4);
    Check(Near(lfe[2], 0.1) && lfe[5] == 0 && lfe[8] == 0 && lfe[11] == 0,
        "original LFE has independent gain and is not filtered as redirected bass");
    for (auto& b : c.branch) b.subwooferMuteMask = 4;
    p = Make(c, 3, 11);
    if (!p) return;
    auto pcm = Tone(1024, 3, 20, 0.2);
    p->Process(pcm.data(), 1024);
    bool silentSub = true;
    for (U f = 0; f < 1024; ++f) silentSub &= pcm[3 * f + 2] == 0;
    Check(silentSub, "temporarily muted installed sub stays muted for original and redirected bass");
}

void TestFirAlignmentAndRealtime(const Fixture& a, const Fixture& b) {
    std::vector<float> irA(18), irB(24);
    irA[5] = irB[11] = 0.5f;
    irA[17] = irB[23] = 0.25f;
    Check(a.Save(irA) && b.Save(irB), "write local correction FIR fixtures");
    auto c = Active();
    a.Assign(c.branch[0], 5);
    b.Assign(c.branch[1], 11);
    auto p = Make(c), q = std::shared_ptr<MonitorProcessor>{};
    c.selectedBranch = 1;
    q = Make(c);
    if (!p || !q) return;
    auto s = Read(*p);
    Check(p->LatencyFrames() == 11 && s.commonLatencyFrames == 11 && s.branchLatencyFrames[0] == 5 &&
        s.branchLatencyFrames[1] == 11 && s.alignmentFrames[0] == 6 && s.alignmentFrames[1] == 0,
        "one common FIR ledger delay aligns the faster branch");
    std::array<float, 128> first{}, second{};
    first[0] = first[1] = second[0] = second[1] = 1;
    p->Process(first.data(), 64);
    q->Process(second.data(), 64);
    bool delayed = first == second;
    for (U f = 0; f < 64; ++f) for (U ch = 0; ch < 2; ++ch)
        delayed &= Near(first[2 * f + ch], f == 11 ? 0.5 : (f == 23 ? 0.25 : 0));
    Check(delayed, "declared FIR delay remains in IR and branch alignment adds it exactly once");
    c.selectedBranch = 0;
    c.branch[0].delayMs[0] = c.branch[0].delayMs[1] = 2000.0f / Rate;
    p = Make(c);
    if (!p) return;
    first.fill(0); first[0] = first[1] = 1;
    p->Process(first.data(), 64);
    Check(first[26] == 0.5f && first[50] == 0.25f && Read(*p).commonLatencyFrames == 11 &&
        Read(*p).relativeDelayFrames[0] == 2, "relative speaker delay is retained but never counted as common FIR latency");
    std::vector<float> longIr(6211);
    longIr[0] = 0.7f; longIr[64] = 0.1f; longIr[512] = 0.1f; longIr[2048] = 0.05f; longIr[6210] = 0.02f;
    Check(a.Save(longIr), "write partitioned FIR realtime fixture");
    c = Active();
    a.Assign(c.branch[0]); a.Assign(c.branch[1]);
    p = Make(c, 2, 3, 127);
    if (!p) return;
    auto floats = Tone(13000, 2);
    std::vector<std::int16_t> shorts(26000, 1024);
    std::vector<std::int32_t> ints(26000, 0x12345600);
    allocations = 0;
    trackAllocations = true;
    p->Process(floats.data(), 13000);
    p->Process(shorts.data(), 13000);
    p->Process(ints.data(), 13000);
    p->Reset();
    p->Process(floats.data(), 13000);
    trackAllocations = false;
    Check(allocations == 0, "Process and Reset allocate no heap memory across FIR tiers, scratch slices and PCM formats");
}

void TestExternalGainAndTails(const Fixture& fixture) {
    {
        auto c = Active();
        c.branch[1].trimDb[0] = c.branch[1].trimDb[1] = HalfDb;
        auto p = Make(c);
        if (!p) return;
        Check(Command(*p, 2, 101), "start external-gain match precondition");
        auto pcm = Tone(128, 2);
        p->Process(pcm.data(), 128);
        Check(Command(*p, 3, 102), "lock external-gain match precondition");
        pcm = Tone(32, 2);
        p->Process(pcm.data(), 32);
        auto s = Read(*p);
        Check(s.matchState == FFF3FP_MONITOR_MATCH_VALID && s.matchGainDb[0] < -6,
            "unequal branches have locked attenuation before gain notification");
        const auto before = s;
        allocations = 0;
        trackAllocations = true;
        p->NotifyExternalGainChange();
        trackAllocations = false;
        s = Read(*p);
        Check(!allocations && s.matchState == FFF3FP_MONITOR_MATCH_INVALID &&
            s.invalidReason == FFF3FP_MONITOR_MATCH_EXTERNAL_GAIN && !s.measuredFrames &&
            s.matchStartFrame == before.processedFrames && s.matchEndFrame == before.processedFrames &&
            s.segment == before.segment && s.processedFrames == before.processedFrames &&
            s.appliedRequest == before.appliedRequest && s.matchGainDb[0] == 0 && s.matchGainDb[1] == 0,
            "external gain clears matching evidence, keeps segment/receipt and targets unity without allocation");
        std::array<float, 32> ramp{};
        ramp.fill(0.1f);
        p->Process(ramp.data(), 16);
        Check(ramp.front() < 0.1f && ramp.back() > ramp.front() && ramp.back() < 0.1f,
            "gain notification restores unity with the configured gradual ramp");
        std::array<float, 2> after{0.1f, 0.1f};
        p->Process(after.data(), 1);
        Check(Near(after[0], 0.1f), "gain notification completes the unity ramp");
    }
    {
        auto c = Active();
        for (auto& b : c.branch) b.delayMs[0] = b.delayMs[1] = 1; // 48 frames
        c.branch[1].trimDb[0] = c.branch[1].trimDb[1] = HalfDb;
        auto p = Make(c);
        if (!p) return;
        Check(p->LatencyFrames() == 0 && p->TailFrames() == 48,
            "relative delay appears only in EOS tail, never in common latency");
        std::array<float, 256> warm{};
        p->Process(warm.data(), 128);
        const std::array<float, 2> source{0.2f, 0.2f};
        auto impulse = source;
        p->Process(impulse.data(), 1);
        p->NotifyExternalGainChange();
        auto s = Read(*p);
        Check(s.matchState == FFF3FP_MONITOR_MATCH_OFF && !s.warmed &&
            s.warmupRemainingFrames == 48, "even an inactive match guards old-gain delay history");
        Check(Command(*p, 2, 103) && Command(*p, 1, 104, 1), "start fresh match and A/B transition");
        std::array<float, 32> fade{};
        p->Process(fade.data(), 16);
        s = Read(*p);
        Check(s.selectedBranch == 1 && !s.transitioning && !s.measuredFrames &&
            s.warmupRemainingFrames == 32, "gain evidence guard does not stall A/B fades");
        std::array<float, 64> tail{};
        p->Process(tail.data(), 32);
        s = Read(*p);
        Check(s.warmed && !s.measuredFrames && Near(tail[62], 0.1f) && Near(tail[63], 0.1f),
            "gain notification retains the queued impulse and excludes the whole old-gain tail");
        auto fresh = Tone(128, 2);
        p->Process(fresh.data(), 128);
        s = Read(*p);
        Check(s.measuredFrames == 128 && s.matchStartFrame == 177 && s.matchEndFrame == 305,
            "new match window begins exactly after old-gain history drains");
        Check(Command(*p, 3, 105), "lock fresh same-epoch match");
        p->Process(fresh.data(), 1);
        Check(Read(*p).matchState == FFF3FP_MONITOR_MATCH_VALID,
            "fresh same-epoch evidence can lock after gain notification");
        impulse = source;
        p->Process(impulse.data(), 1);
        p->Reset();
        std::array<float, 100> cleared{};
        p->Process(cleared.data(), 50);
        Check(std::all_of(cleared.begin(), cleared.end(), [](float x) { return x == 0; }),
            "seek reset clears tails while external gain notification preserves them");
    }
    {
        std::vector<float> ir(65);
        ir[5] = 0.5f;
        ir.back() = 0.25f;
        Check(fixture.Save(ir), "write full-length EOS tail FIR");
        auto c = Active();
        fixture.Assign(c.branch[0], 5);
        c.branch[0].delayMs[0] = c.branch[0].delayMs[1] = 2000.0f / Rate;
        auto p = Make(c);
        if (p) {
            Check(p->LatencyFrames() == 5 && p->TailFrames() == 66,
                "EOS drain includes complete FIR, relative delay and alignment once");
            std::array<float, 2> impulse{0.5f, 0.5f};
            p->Process(impulse.data(), 1);
            std::vector<float> tail(std::size_t(p->TailFrames()) * 2);
            p->Process(tail.data(), p->TailFrames());
            Check(Near(tail[12], 0.25f) && Near(tail[130], 0.125f) && Near(tail[131], 0.125f),
                "draining TailFrames preserves the final nonzero FIR tap without truncation");
        }
        c.enabled = 0;
        auto disabled = Make(c);
        Check(disabled && !disabled->TailFrames() && !disabled->LatencyFrames(),
            "disabled correction requires no EOS drain or common latency");
    }
}

void TestDynamicGainSamples() {
    const auto exercise = []<class T>(const T level) {
        auto config = Active();
        config.branch[1].trimDb[0] = config.branch[1].trimDb[1] = HalfDb;
        auto processor = Make(config);
        if (!processor) return;
        std::array<T, 256> constant;
        constant.fill(level);
        Check(Command(*processor, 2, 301), "start match before dynamic PCM");
        processor->Process(constant.data(), 128);
        Check(Command(*processor, 3, 302), "lock match before dynamic PCM");
        constant.fill(level);
        processor->Process(constant.data(), 32);
        Check(Read(*processor).matchState == FFF3FP_MONITOR_MATCH_VALID &&
            Read(*processor).matchGainDb[0] < -6, "steady samples can establish matched attenuation");
        bool gradual = true, stateValid = true;
        allocations = 0;
        trackAllocations = true;
        for (U frame = 0; frame <= config.fadeFrames; ++frame) {
            std::array<T, 2> samples{level, level};
            processor->Process(samples.data(), 1, true);
            const auto state = Read(*processor);
            const double expected = double(level) * (0.5 + 0.5 * std::min(frame, config.fadeFrames) / config.fadeFrames);
            gradual &= Near(double(samples[0]), expected, std::max(1e-6, std::abs(double(level)) * 1e-6));
            stateValid &= state.matchState == FFF3FP_MONITOR_MATCH_INVALID &&
                state.invalidReason == FFF3FP_MONITOR_MATCH_EXTERNAL_GAIN && !state.measuredFrames &&
                state.matchGainDb[0] == 0;
        }
        trackAllocations = false;
        Check(!allocations && gradual && stateValid,
            "consumed dynamic PCM invalidates matching without restarting its bounded unity ramp in every PCM format");
        Check(Command(*processor, 2, 303) && Command(*processor, 3, 304), "queue matching during dynamic PCM");
        constant.fill(level);
        processor->Process(constant.data(), 64, true);
        auto state = Read(*processor);
        Check(state.appliedRequest == 304 && state.matchState == FFF3FP_MONITOR_MATCH_INVALID &&
            state.invalidReason == FFF3FP_MONITOR_MATCH_EXTERNAL_GAIN && !state.measuredFrames,
            "dynamic samples override queued start and lock after command consumption");
        Check(Command(*processor, 2, 305), "restart match on steady PCM");
        constant.fill(level);
        processor->Process(constant.data(), 128);
        Check(Command(*processor, 3, 306), "lock resumed steady match");
        constant.fill(level);
        processor->Process(constant.data(), 1);
        Check(Read(*processor).matchState == FFF3FP_MONITOR_MATCH_VALID,
            "steady PCM can establish a new valid measurement after dynamic gain ends");
    };
    exercise(0.125f);
    exercise(std::int16_t{4096});
    exercise(std::int32_t{0x10000000});
}

void TestValidation(const Fixture& file) {
    const auto reject = [](const Config& c, U rate = Rate, U channels = 2, U mask = 3, U block = 64) {
        std::string error;
        Check(!MonitorProcessor::Create(c, rate, channels, mask, block, error) && !error.empty(), "invalid complete configuration rejected with reason");
    };
    auto c = Active(); c.branch[0].smallMask = 1; reject(c);
    c.branch[0].layoutConfirmed = 1; reject(c);
    c.branch[0].subwooferMask = 2; reject(c, Rate, 2, 0);
    c = Active(); c.reserved[0] = 1; reject(c);
    c = Active(); c.branch[0].matrix[0] = std::numeric_limits<float>::quiet_NaN(); reject(c);
    c = Active(); c.branch[0].trimDb[0] = std::numeric_limits<float>::infinity(); reject(c);
    c = Active(); c.branch[0].subwooferMuteMask = 2; reject(c);
    c = Active(); c.branch[0].smallMask = c.branch[0].subwooferMask = 1; reject(c);
    c = Active(); c.branch[0].delayMs[0] = 501; reject(c);
    c = Active(); c.branch[0].firPath[0] = 0xd800; reject(c);
    c = Active(); c.version = 2; reject(c);
    c = Active(); reject(c, Rate, 2, 1); reject(c, 7999); reject(c, Rate, 25, 0); reject(c, Rate, 2, 3, 4097);
    c = Active(); file.Assign(c.branch[0], 6211); reject(c);
    auto p = Make(Active());
    if (p) Check(p->HasFormat(Rate, 2, 3) && !p->HasFormat(44100, 2, 3) && !p->HasFormat(Rate, 2, 0),
        "prepared format identity includes endpoint mask");
}

void TestProducerHandoff() {
    auto c = Active();
    for (auto& b : c.branch) b.delayMs[0] = b.delayMs[1] = 1;
    c.branch[1].trimDb[0] = c.branch[1].trimDb[1] = HalfDb;
    auto p = Make(c);
    if (!p) return;
    std::size_t firstAllocations = 0, resumedAllocations = 0;
    std::array<float, 2> impulse{0.2f, 0.2f};
    std::thread device([&] {
        std::array<float, 128> warm{};
        allocations = 0;
        trackAllocations = true;
        p->Process(warm.data(), 64);
        p->Process(impulse.data(), 1);
        trackAllocations = false;
        firstAllocations = allocations;
    });
    device.join(); // The stopped producer happens-before worker mutation.
    const auto before = Read(*p);
    Check(!firstAllocations && before.processedFrames == 65 && before.warmed &&
        impulse[0] == 0 && impulse[1] == 0, "first device producer retains an impulse in relative-delay history");
    Check(Command(*p, 1, 201, 1), "worker queues branch selection before resetting a stopped producer");
    allocations = 0;
    trackAllocations = true;
    p->Reset(501);
    trackAllocations = false;
    const auto reset = Read(*p);
    Check(!allocations && reset.segment == 501 && reset.processedFrames == before.processedFrames &&
        reset.requestId == 201 && reset.appliedRequest == before.appliedRequest &&
        reset.warmupRemainingFrames == 48,
        "worker reset after device join preserves cumulative position and pending command receipt");
    std::array<float, 130> silence{};
    std::thread resumedDevice([&] {
        allocations = 0;
        trackAllocations = true;
        p->Process(silence.data(), 65);
        trackAllocations = false;
        resumedAllocations = allocations;
    });
    resumedDevice.join();
    const auto after = Read(*p);
    Check(!resumedAllocations && std::all_of(silence.begin(), silence.end(), [](float x) { return x == 0; }) &&
        after.segment == 501 && after.processedFrames == 130 && after.appliedRequest == 201 &&
        after.appliedFrame == 65 && after.selectedBranch == 1 && !after.transitioning && after.warmed,
        "replacement device producer sees cleared history and applies the retained command at its first frame");
}

void TestPartitionedTailDrain(const Fixture& fixture) {
    std::vector<float> ir(6211);
    ir[5] = 0.5f; ir[63] = 0.125f; ir[511] = -0.0625f; ir[4096] = 0.03125f; ir.back() = 0.015625f;
    Check(fixture.Save(ir), "write long partitioned FIR tail fixture");
    auto c = Active();
    fixture.Assign(c.branch[0], 5);
    c.branch[0].delayMs[0] = c.branch[0].delayMs[1] = 2000.0f / Rate;
    auto p = Make(c);
    if (!p) return;
    const U frames = p->TailFrames();
    Check(frames == 6212 && p->LatencyFrames() == 5,
        "partitioned FIR tail includes relative delay while common latency remains separate");
    std::array<float, 2> impulse{0.5f, 0.5f};
    std::array<float, 226> block{};
    std::vector<float> tail(std::size_t(frames) * 2);
    allocations = 0;
    trackAllocations = true;
    p->Process(impulse.data(), 1);
    for (U offset = 0; offset < frames;) {
        const U count = std::min<U>(113, frames - offset);
        block.fill(0); // Process rewrites the scratch block, including audible tail samples.
        p->Process(block.data(), count);
        std::copy_n(block.begin(), std::size_t(count) * 2, tail.begin() + std::size_t(offset) * 2);
        offset += count;
    }
    trackAllocations = false;
    double error = 0;
    for (U f = 0; f < frames; ++f) {
        const double expected = f >= 1 && f - 1 < ir.size() ? 0.5 * ir[f - 1] : 0;
        for (U channel = 0; channel < 2; ++channel)
            error = std::max(error, std::abs(double(tail[std::size_t(f) * 2 + channel]) - expected));
    }
    const auto s = Read(*p);
    Check(!allocations && error < 1e-6 && Near(tail[tail.size() - 2], 0.0078125) &&
        Near(tail.back(), 0.0078125) && s.processedFrames == std::uint64_t(frames) + 1 &&
        s.commonLatencyFrames == 5,
        "zero-filled reusable device blocks drain every partition and the last FIR tap without allocation");
}

void TestConcurrentRead() {
    auto c = Active();
    c.branch[1].trimDb[0] = HalfDb;
    auto p = Make(c);
    if (!p) return;
    std::atomic<bool> stop{false}, good{true};
    std::thread reader([&] {
        std::uint64_t previous = 0;
        while (!stop.load(std::memory_order_acquire)) {
            auto s = Read(*p);
            Config config{};
            p->GetConfig(config);
            if (s.size != sizeof(s) || s.version != 1 || s.generation != 19 || s.channels != 2 ||
                s.processedFrames < previous || s.matchEndFrame > s.processedFrames || config.branch[1].trimDb[0] != HalfDb)
                good.store(false, std::memory_order_release);
            previous = s.processedFrames;
        }
    });
    std::array<float, 128> pcm{};
    for (U i = 0; i < 2000; ++i) {
        pcm.fill(0.1f);
        Check(Command(*p, 1, 1000 + i, i & 1), "concurrent read does not block command admission");
        p->Process(pcm.data(), 64);
    }
    stop.store(true, std::memory_order_release);
    reader.join();
    Check(good.load(std::memory_order_acquire), "concurrent Read/GetConfig sees consistent atomic snapshot and immutable config");
}
} // namespace

int main() {
    Fixture a, b;
    if (!a.Create() || !b.Create()) return 2;
    TestDisabledAndReceipts();
    TestPcmContainers();
    TestCrossfadeAndMailbox();
    TestMatching();
    TestMatrixAndDelay();
    TestBass();
    TestFirAlignmentAndRealtime(a, b);
    TestValidation(a);
    TestExternalGainAndTails(a);
    TestDynamicGainSamples();
    TestProducerHandoff();
    TestPartitionedTailDrain(a);
    TestConcurrentRead();
    std::printf("MonitorProcessorTests: %d failures\n", failures);
    return failures ? 1 : 0;
}
