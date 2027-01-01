#include "3FP/Audio/MonitorOutputStage.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <malloc.h>
#include <new>
#include <type_traits>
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
using Stage = MonitorOutputStage;
using Metadata = Stage::Metadata;
static_assert(std::is_trivially_copyable_v<Metadata> && std::is_standard_layout_v<Metadata>);
static_assert(sizeof(Metadata) == 32);
static_assert(noexcept(Stage::Apply(nullptr, 0, 0, 32, true, Metadata{})));
int failures = 0;
std::size_t calls = 0;

void Check(const bool ok, const char* label) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", label); ++failures; }
}

template<class T>
void Apply(T* pcm, const std::size_t frames, const std::size_t channels,
    const Metadata& metadata, const std::size_t offset = 0) {
    const auto before = allocations;
    const auto saved = metadata;
    trackAllocations = true;
    Stage::Apply(pcm, frames, channels, static_cast<std::uint16_t>(sizeof(T) * 8),
        std::is_same_v<T, float>, metadata, offset);
    trackAllocations = false;
    ++calls;
    Check(allocations == before, "Apply has no heap allocations");
    Check(metadata.masterGain == saved.masterGain && metadata.fadeStart == saved.fadeStart &&
        metadata.fadeFrames == saved.fadeFrames && metadata.fadeTotal == saved.fadeTotal &&
        metadata.gainEpoch == saved.gainEpoch, "Apply preserves captured metadata and gain epoch");
}

template<class T>
std::vector<T> Signal(const std::size_t frames, const std::size_t channels) {
    std::vector<T> result(frames * channels);
    for (std::size_t i = 0; i < result.size(); ++i) {
        if constexpr (std::is_same_v<T, float>) {
            constexpr float values[]{-0.93f, 0.81f, -0.0003f, 0.0007f, -0.0f, 0.0f, 0.125f, -0.375f};
            result[i] = values[(i * 7 + i / 11) % std::size(values)];
        } else if constexpr (sizeof(T) == 2) {
            constexpr std::int16_t values[]{-32768, 32767, -16385, 16385, -7, 7, -3, 3, -1, 1, 0, 12345, -23457};
            result[i] = values[(i * 7 + i / 11) % std::size(values)];
        } else {
            // Non-float-exact integers expose the legacy s32 quantization even
            // when a unity-gain slice has already passed the end of its fade.
            constexpr std::int32_t values[]{-1900000001, 1900000001, -123456789, 123456789,
                -16777217, 16777217, -7, 7, -3, 3, -1, 1, 0};
            result[i] = values[(i * 7 + i / 11) % std::size(values)];
        }
    }
    return result;
}

// Frozen whole-chunk arithmetic from PlayerWasapiRenderer::ApplyGain after
// realtime loudness. This oracle has no device-slice or absolute-offset logic.
template<class T>
void LegacyWholeChunk(std::vector<T>& pcm, const std::size_t channels, const Metadata& metadata) {
    if (pcm.empty()) return;
    if (metadata.masterGain == 0.0f) {
        std::memset(pcm.data(), 0, pcm.size() * sizeof(T));
        return;
    }
    if (metadata.masterGain == 1.0f && metadata.fadeFrames == 0) return;
    for (std::size_t frame = 0; frame < pcm.size() / channels; ++frame) {
        const auto ramp = frame < metadata.fadeFrames
            ? static_cast<float>(metadata.fadeStart + frame + 1) / metadata.fadeTotal : 1.0f;
        const auto effective = metadata.masterGain * std::min(ramp, 1.0f);
        for (std::size_t channel = 0; channel < channels; ++channel) {
            auto& sample = pcm[frame * channels + channel];
            if constexpr (std::is_same_v<T, float>) sample *= effective;
            else if constexpr (sizeof(T) == 2) sample = static_cast<T>(std::lround(sample * effective));
            else sample = static_cast<T>(std::llround(sample * effective));
        }
    }
}

template<class T>
bool Equal(const std::vector<T>& a, const std::vector<T>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0;
}

template<class T, std::size_t N>
void RenderSlices(std::vector<T>& pcm, const std::size_t channels, const Metadata& metadata,
    const std::array<std::size_t, N>& sizes, const std::size_t start = 0) {
    const auto frames = pcm.size() / channels;
    for (std::size_t offset = start, block = 0; offset < frames; ++block) {
        const auto count = std::min(sizes[block % N], frames - offset);
        Apply(pcm.data() + offset * channels, count, channels, metadata, offset);
        offset += count;
    }
}

template<class T>
void TestPartitionEquivalence() {
    constexpr std::size_t frames = 137, channels = 6;
    const auto input = Signal<T>(frames, channels);
    const std::array<Metadata, 5> shapes{{
        {1.0f, 0, 0, 1, 10}, {1.0f, 0, 137, 137, 11}, {1.0f, 19, 72, 91, 12},
        {1.0f, 255, 2, 257, 13}, {1.0f, 997, 137, 2000, 14}
    }};
    for (auto metadata : shapes) {
        for (const auto gain : {0.0f, -0.0f, 0.375f, 0.83f, 1.0f}) {
            metadata.masterGain = gain;
            auto expected = input;
            LegacyWholeChunk(expected, channels, metadata);
            auto whole = input, singles = input, irregular = input, large = input;
            Apply(whole.data(), frames, channels, metadata);
            RenderSlices(singles, channels, metadata, std::array<std::size_t, 1>{1});
            RenderSlices(irregular, channels, metadata, std::array<std::size_t, 6>{2, 7, 1, 11, 31, 3});
            RenderSlices(large, channels, metadata, std::array<std::size_t, 5>{53, 1, 71, 2, 5});
            Check(Equal(whole, expected), "whole chunk matches legacy samples exactly");
            Check(Equal(singles, expected), "single-frame device slices match legacy samples exactly");
            Check(Equal(irregular, expected), "irregular device slices preserve fade across splits");
            Check(Equal(large, expected), "slice crossing fade end preserves legacy samples");
        }
    }
}

template<class T>
void TestSkippedPrefix() {
    constexpr std::size_t channels = 2;
    const auto input = Signal<T>(139, channels);
    for (const float gain : {0.625f, 1.0f}) {
        const Metadata metadata{gain, 11, 73, 84, 0x123456789abcdef0ULL};
        auto expectedWhole = input;
        LegacyWholeChunk(expectedWhole, channels, metadata);
        for (const std::size_t skip : {5u, 73u, 120u}) {
            auto actual = input, expected = input;
            std::copy(expectedWhole.begin() + skip * channels, expectedWhole.end(), expected.begin() + skip * channels);
            RenderSlices(actual, channels, metadata, std::array<std::size_t, 4>{13, 1, 29, 4}, skip);
            Check(Equal(actual, expected), "skipped PCM prefix uses original absolute frame offset without touching prefix");
        }
    }
}

template<class T>
void TestQueueBoundariesAndLogicalGaps() {
    constexpr std::size_t channels = 3;
    constexpr std::array<std::size_t, 6> lengths{7, 23, 2, 67, 5, 103};
    constexpr std::array<std::size_t, 6> gaps{13, 0, 29, 3, 0, 19};
    constexpr std::array<float, 6> gains{1.0f, 0.375f, 0.0f, 1.0f, 0.83f, 1.0f};
    constexpr std::array<std::uint64_t, 6> epochs{10, 11, 11, 12, 12, 13};
    constexpr std::uint32_t fadeTotal = 97;
    std::array<Metadata, 6> metadata{};
    std::uint32_t remaining = fadeTotal;
    std::vector<T> expected, actual;
    for (std::size_t chunk = 0; chunk < lengths.size(); ++chunk) {
        const auto fade = static_cast<std::uint32_t>(std::min<std::size_t>(remaining, lengths[chunk]));
        metadata[chunk] = {gains[chunk], fadeTotal - remaining, fade, fadeTotal, epochs[chunk]};
        remaining -= fade;
        const auto input = Signal<T>(lengths[chunk], channels);
        auto reference = input;
        LegacyWholeChunk(reference, channels, metadata[chunk]);
        expected.insert(expected.end(), gaps[chunk] * channels, T{});
        actual.insert(actual.end(), gaps[chunk] * channels, T{});
        expected.insert(expected.end(), reference.begin(), reference.end());
        actual.insert(actual.end(), input.begin(), input.end());
    }
    Check(metadata[1].fadeStart == 7 && metadata[3].fadeFrames == 65 &&
        metadata[4].fadeFrames == 0, "worker fade advances through PCM including mute, independently of gaps");

    // A single simulated device buffer may consume a gap, cross an epoch, then
    // reach another chunk. Gaps never call Apply or enter the chunk's PCM offset.
    constexpr std::array<std::size_t, 6> blocks{1, 17, 9, 64, 5, 43};
    std::size_t chunk = 0, gapOffset = 0, pcmOffset = 0, timeline = 0, block = 0, crossed = 0;
    while (chunk < lengths.size()) {
        auto available = blocks[block++ % blocks.size()];
        const auto firstChunk = chunk;
        while (available > 0 && chunk < lengths.size()) {
            if (gapOffset < gaps[chunk]) {
                const auto count = std::min(available, gaps[chunk] - gapOffset);
                gapOffset += count;
                timeline += count;
                available -= count;
                continue;
            }
            const auto count = std::min(available, lengths[chunk] - pcmOffset);
            Apply(actual.data() + timeline * channels, count, channels, metadata[chunk], pcmOffset);
            pcmOffset += count;
            timeline += count;
            available -= count;
            if (pcmOffset == lengths[chunk]) { ++chunk; gapOffset = 0; pcmOffset = 0; }
        }
        if (chunk > firstChunk && available == 0 && chunk < lengths.size() && pcmOffset > 0) ++crossed;
    }
    Check(crossed > 0 && timeline * channels == actual.size(), "device schedule really crosses chunk and gap boundaries");
    Check(Equal(actual, expected), "cross-chunk device rendering preserves captured gain, fade, epoch boundaries and gaps");
}

void TestRoundingAndFadeEndpoints() {
    std::array<std::int16_t, 8> s16{1, -1, 3, -3, 5, -5, 32767, -32768};
    constexpr std::array<std::int16_t, 8> expected16{1, -1, 2, -2, 3, -3, 16384, -16384};
    std::array<std::int32_t, 10> s32{1, -1, 3, -3, 16777217, -16777217,
        123456789, -123456789, 2147483520, -2147483520};
    constexpr std::array<std::int32_t, 10> expected32{1, -1, 2, -2, 8388608, -8388608,
        61728396, -61728396, 1073741760, -1073741760};
    const Metadata half{0.5f, 0, 0, 1, 21};
    Apply(s16.data(), s16.size(), 1, half);
    Apply(s32.data(), s32.size(), 1, half);
    Check(s16 == expected16, "s16 lround preserves negative and positive half ties");
    Check(s32 == expected32, "s32 uses float multiplication then llround, including low-bit quantization");

    std::vector<float> fade(10, 1.0f);
    const Metadata fading{0.5f, 2, 3, 5, 22};
    RenderSlices(fade, 2, fading, std::array<std::size_t, 3>{1, 3, 1});
    const std::vector<float> expectedFade{0.3f, 0.3f, 0.4f, 0.4f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f, 0.5f};
    Check(Equal(fade, expectedFade), "fade begins at start+1, reaches unity, then remains at master gain");

    // This exact suffix would be wrongly left untouched by a per-slice unity
    // shortcut. The original chunk's fade forced the entire chunk through float.
    std::int32_t afterFade = 16777217;
    Apply(&afterFade, 1, 1, Metadata{1.0f, 0, 1, 1, 23}, 4);
    Check(afterFade == 16777216, "post-fade unity slice retains whole-chunk s32 rounding");
}

void TestUnityTransparencyAndMute() {
    constexpr std::array<std::uint32_t, 12> patterns{0x00000000, 0x80000000, 0x3f800000, 0xbf800000,
        0x7fc12345, 0xffc54321, 0x7f812345, 0x00000001, 0x80000001, 0x7f800000, 0xff800000, 0x7f7fffff};
    std::array<float, patterns.size()> floating{};
    std::memcpy(floating.data(), patterns.data(), sizeof(floating));
    const Metadata unity{};
    Apply(floating.data(), floating.size() / 2, 2, unity, std::numeric_limits<std::size_t>::max());
    Check(std::memcmp(floating.data(), patterns.data(), sizeof(floating)) == 0,
        "unity/no-fade float is bit-transparent for NaNs, infinities, denormals and signed zero");
    std::array<std::int32_t, 8> integers{std::numeric_limits<std::int32_t>::min(),
        std::numeric_limits<std::int32_t>::max(), 16777217, -16777217, 123456789, -123456789, 1, -1};
    const auto original = integers;
    Apply(integers.data(), integers.size() / 2, 2, unity);
    Check(integers == original, "unity/no-fade s32 preserves full precision and extrema");
    std::array<std::int16_t, 4> shorts{32767, -32768, 1, -1};
    const auto originalShorts = shorts;
    Apply(shorts.data(), 2, 2, unity);
    Check(shorts == originalShorts, "unity/no-fade s16 is bit-transparent");

    for (const float zero : {0.0f, -0.0f}) {
        auto muted = floating;
        auto muted32 = original;
        auto muted16 = originalShorts;
        const Metadata mute{zero, 13, 7, 20, 24};
        Apply(muted.data(), muted.size() / 2, 2, mute);
        Apply(muted32.data(), muted32.size() / 2, 2, mute);
        Apply(muted16.data(), muted16.size() / 2, 2, mute);
        const std::array<float, patterns.size()> zeros{};
        Check(std::memcmp(muted.data(), zeros.data(), sizeof(muted)) == 0,
            "zero master gain clears float exceptional values and signed zero to zero bytes");
        Check(muted32 == std::array<std::int32_t, 8>{} && muted16 == std::array<std::int16_t, 4>{},
            "zero master gain clears s16 and s32");
    }
}

void TestSliceBoundsAndEmptyInput() {
    std::array<float, 8> guarded{91.0f, -92.0f, 1.0f, -1.0f, 0.5f, -0.5f, 93.0f, -94.0f};
    Apply(guarded.data() + 2, 2, 2, Metadata{0.0f, 0, 0, 1, 25}, 9);
    Check(guarded == std::array<float, 8>{91.0f, -92.0f, 0.0f, 0.0f, 0.0f, 0.0f, 93.0f, -94.0f},
        "mute only clears the requested slice");
    const auto before = guarded;
    Apply(guarded.data(), 0, 2, Metadata{0.0f});
    Apply(guarded.data(), 2, 0, Metadata{0.0f});
    Apply(static_cast<float*>(nullptr), 7, 2, Metadata{0.0f});
    Check(guarded == before, "empty and null PCM do not touch storage");
}
}

int main() {
    TestPartitionEquivalence<float>();
    TestPartitionEquivalence<std::int16_t>();
    TestPartitionEquivalence<std::int32_t>();
    TestSkippedPrefix<float>();
    TestSkippedPrefix<std::int16_t>();
    TestSkippedPrefix<std::int32_t>();
    TestQueueBoundariesAndLogicalGaps<float>();
    TestQueueBoundariesAndLogicalGaps<std::int16_t>();
    TestQueueBoundariesAndLogicalGaps<std::int32_t>();
    TestRoundingAndFadeEndpoints();
    TestUnityTransparencyAndMute();
    TestSliceBoundsAndEmptyInput();
    std::printf("MonitorOutputStageTests: %d failures, %zu Apply calls, %zu tracked allocations\n",
        failures, calls, allocations);
    return failures == 0 ? 0 : 1;
}
