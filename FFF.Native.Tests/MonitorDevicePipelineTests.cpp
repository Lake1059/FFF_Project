#include "3FP/Audio/MonitorDevicePipeline.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <malloc.h>

#include <array>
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
#include <type_traits>
#include <vector>

namespace {
thread_local bool trackMemory = false;
thread_local std::size_t allocations = 0, deallocations = 0;
void CountAllocation() noexcept { if (trackMemory) ++allocations; }
void CountDeallocation(void* pointer) noexcept { if (trackMemory && pointer) ++deallocations; }
}
void* operator new(const std::size_t size) {
    CountAllocation();
    if (auto* pointer = std::malloc(size ? size : 1)) return pointer;
    throw std::bad_alloc();
}
void* operator new[](const std::size_t size) { return ::operator new(size); }
void operator delete(void* pointer) noexcept { CountDeallocation(pointer); std::free(pointer); }
void operator delete[](void* pointer) noexcept { CountDeallocation(pointer); std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { CountDeallocation(pointer); std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { CountDeallocation(pointer); std::free(pointer); }
void* operator new(const std::size_t size, const std::align_val_t alignment) {
    CountAllocation();
    if (auto* pointer = _aligned_malloc(size ? size : 1, static_cast<std::size_t>(alignment))) return pointer;
    throw std::bad_alloc();
}
void* operator new[](const std::size_t size, const std::align_val_t alignment) {
    return ::operator new(size, alignment);
}
void operator delete(void* pointer, std::align_val_t) noexcept { CountDeallocation(pointer); _aligned_free(pointer); }
void operator delete[](void* pointer, std::align_val_t) noexcept { CountDeallocation(pointer); _aligned_free(pointer); }
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept { CountDeallocation(pointer); _aligned_free(pointer); }
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept { CountDeallocation(pointer); _aligned_free(pointer); }

namespace {
using Pipeline = MonitorDevicePipeline;
using Processor = MonitorProcessor;
using Config = FFF3FPMonitorProcessingConfig;
using Snapshot = FFF3FPMonitorProcessingSnapshot;
using Metadata = MonitorOutputStage::Metadata;
using U = std::uint32_t;
constexpr U Rate = 48000, Channels = 2, Mask = 3;
constexpr float HalfDb = -6.020599913f;
std::size_t checks = 0;

#define CHECK(condition) do { \
    ++checks; \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #condition); \
        return false; \
    } \
} while (false)

static_assert(std::is_trivially_copyable_v<Metadata>);
static_assert(noexcept(std::declval<Pipeline&>().Collect()));
static_assert(noexcept(std::declval<Pipeline&>().Gap()));
static_assert(noexcept(std::declval<Pipeline&>().BeginTail()));
static_assert(noexcept(std::declval<Pipeline&>().ProcessTail(nullptr, 0, 2, 32, true)));

bool Near(const double a, const double b, const double tolerance = 1e-6) { return std::abs(a - b) <= tolerance; }
Config Active(const U request = 77) {
    auto config = Processor::DefaultConfig(19);
    config.enabled = 1;
    config.requestId = request;
    config.fadeFrames = 16;
    config.minimumMatchFrames = 64;
    return config;
}
std::shared_ptr<Processor> Make(const Config& config) {
    std::string error;
    auto processor = Processor::Create(config, Rate, Channels, Mask, 37, error);
    if (!processor) std::fprintf(stderr, "Create failed: %s\n", error.c_str());
    return processor;
}
Snapshot Read(const Processor& processor) {
    Snapshot result{};
    processor.Read(result);
    return result;
}
bool Command(Pipeline& pipeline, const U action, const U request, const U value = 0) {
    FFF3FPMonitorProcessingCommand command{sizeof(command), FFF3FP_MONITOR_PROCESSING_VERSION,
        19, request, action, value};
    return pipeline.Apply(command);
}
void Process(Pipeline& pipeline, const Pipeline::GraphRef& graph, const U segment,
    const Metadata& metadata, float* pcm, const std::size_t frames, const std::size_t offset = 0) {
    pipeline.Process(graph, segment, metadata, pcm, frames, Channels, 32, true, offset);
}
template<std::size_t Size> bool Silent(const std::array<float, Size>& samples) {
    return std::all_of(samples.begin(), samples.end(), [](float value) { return value == 0; });
}

// The fixture stays beside this standalone executable, in its isolated output directory.
struct Fixture final {
    std::filesystem::path path;
    bool created = false;
    bool Create() {
        wchar_t executable[MAX_PATH]{};
        const auto length = GetModuleFileNameW(nullptr, executable, MAX_PATH);
        if (!length || length >= MAX_PATH) return false;
        path = std::filesystem::path(executable).parent_path() /
            (L"MonitorDevicePipelineTests-" + std::to_wstring(GetCurrentProcessId()) + L".wav");
        return path.is_absolute();
    }
    ~Fixture() { if (created) DeleteFileW(path.c_str()); }
    bool Save(const std::vector<float>& taps) {
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        if (!file) return false;
        created = true;
        const auto put = [&](const U value, const U width = 4) {
            for (U index = 0; index < width; ++index) file.put(static_cast<char>(value >> (8 * index)));
        };
        file.write("RIFF", 4); put(36 + static_cast<U>(taps.size()) * 4);
        file.write("WAVEfmt ", 8); put(16); put(3, 2); put(1, 2);
        put(Rate); put(Rate * 4); put(4, 2); put(32, 2);
        file.write("data", 4); put(static_cast<U>(taps.size()) * 4);
        for (const float value : taps) put(std::bit_cast<U>(value));
        file.close();
        return !!file;
    }
    void Assign(FFF3FPMonitorProcessingBranch& branch, const U declaredDelay = 0) const {
        branch.firEnabled = 1;
        branch.firDelayFrames = declaredDelay;
        const auto name = path.native();
        for (std::size_t index = 0; index < name.size(); ++index) branch.firPath[index] = name[index];
    }
};

struct ReleaseRecord final { unsigned count = 0; std::thread::id thread; };
std::shared_ptr<Processor> Track(std::shared_ptr<Processor> owner, ReleaseRecord& record) {
    auto* pointer = owner.get();
    return std::shared_ptr<Processor>(pointer, [owner = std::move(owner), &record](Processor*) mutable noexcept {
        ++record.count;
        record.thread = std::this_thread::get_id();
        owner.reset(); // This is the final real processor owner, not only a Graph observer.
    });
}

bool TestWorkerPinsAndDeviceDrops() {
    ReleaseRecord firstRelease, secondRelease, droppedRelease;
    const auto worker = std::this_thread::get_id();
    Pipeline pipeline;
    auto first = Make(Active(1)), second = Make(Active(2)), dropped = Make(Active(3));
    CHECK(first && second && dropped);
    first = Track(std::move(first), firstRelease);
    second = Track(std::move(second), secondRelease);
    dropped = Track(std::move(dropped), droppedRelease);
    CHECK(pipeline.Install(first, Rate, Channels, Mask));
    auto firstChunk = pipeline.Capture();
    std::weak_ptr<Pipeline::Graph> firstWeak = firstChunk;
    first.reset();
    Metadata metadata;
    std::array<float, 2> samples{0.1f, -0.1f};
    std::size_t deviceAllocations = 0, deviceDeallocations = 0;
    std::thread firstDevice([&] {
        allocations = deallocations = 0;
        trackMemory = true;
        Process(pipeline, firstChunk, 11, metadata, samples.data(), 1);
        trackMemory = false;
        deviceAllocations = allocations;
        deviceDeallocations = deallocations;
    });
    firstDevice.join();
    CHECK(!deviceAllocations && !deviceDeallocations && !firstRelease.count);
    CHECK(pipeline.Install(second, Rate, Channels, Mask));
    auto secondChunk = pipeline.Capture();
    second.reset();
    CHECK(pipeline.Install(dropped, Rate, Channels, Mask));
    auto discardedChunk = pipeline.Capture();
    std::weak_ptr<Pipeline::Graph> droppedWeak = discardedChunk;
    dropped.reset();
    CHECK(pipeline.Install(secondChunk->processor, Rate, Channels, Mask));
    CHECK(pipeline.RetainedGraphs() == 3);
    std::thread replacementDevice([&] {
        allocations = deallocations = 0;
        trackMemory = true;
        Process(pipeline, secondChunk, 11, metadata, samples.data(), 1);
        firstChunk.reset();
        discardedChunk.reset(); // A queued graph can be discarded without ever becoming active.
        pipeline.ResetDevice();
        trackMemory = false;
        deviceAllocations += allocations;
        deviceDeallocations += deallocations;
    });
    replacementDevice.join();
    CHECK(!deviceAllocations && !deviceDeallocations);
    CHECK(!firstRelease.count && !secondRelease.count && !droppedRelease.count);
    CHECK(!firstWeak.expired() && !droppedWeak.expired() && pipeline.RetainedGraphs() == 3);
    pipeline.Collect();
    CHECK(firstWeak.expired() && droppedWeak.expired() && pipeline.RetainedGraphs() == 1);
    CHECK(firstRelease.count == 1 && droppedRelease.count == 1 && !secondRelease.count);
    CHECK(firstRelease.thread == worker && droppedRelease.thread == worker);
    secondChunk.reset();
    pipeline.Stop();
    CHECK(secondRelease.count == 1 && secondRelease.thread == worker && pipeline.RetainedGraphs() == 0);
    CHECK(!pipeline.ActiveId() && !pipeline.Capture() && !pipeline.TailStarted());
    return true;
}

bool TestDisabledBytesAndReceipts() {
    auto config = Active();
    config.enabled = 0;
    for (auto& branch : config.branch) {
        branch.matrixEnabled = 1;
        branch.matrix[0] = -2;
        branch.trimDb[0] = 12;
        branch.delayMs[0] = 100;
    }
    auto processor = Make(config);
    CHECK(processor);
    Pipeline pipeline;
    CHECK(pipeline.Install(processor, Rate, Channels, Mask));
    const auto graph = pipeline.Capture();
    CHECK(graph && !pipeline.PreparedEnabled() && !pipeline.ActiveEnabled());
    CHECK(Read(*processor).appliedRequest == 0 && Read(*processor).processedFrames == 0);
    Metadata metadata;
    metadata.gainEpoch = 9;
    Process(pipeline, graph, 41, metadata, nullptr, 0);
    CHECK(!pipeline.ActiveId() && !pipeline.ActiveGainEpoch() && Read(*processor).appliedRequest == 0);
    const std::array<U, 12> bits{0, 0x80000000u, 0x7fc12345u, 0xffc54321u,
        0x7f800000u, 0xff800000u, 1, 0x80000001u, 0x3f800000u, 0xbf800000u, 0x3eaaaaabu, 0xbeaaaaabu};
    std::array<float, 12> floats{};
    std::memcpy(floats.data(), bits.data(), sizeof(bits));
    Process(pipeline, graph, 41, metadata, floats.data(), floats.size() / Channels);
    CHECK(std::memcmp(floats.data(), bits.data(), sizeof(bits)) == 0);
    std::array<std::int16_t, 8> shorts{INT16_MIN, INT16_MAX, -1, 0, 1, 127, -128, 23145};
    const auto originalShorts = shorts;
    pipeline.Process(graph, 41, metadata, shorts.data(), 4, Channels, 16, false, 0);
    CHECK(std::memcmp(shorts.data(), originalShorts.data(), sizeof(shorts)) == 0);
    std::array<std::int32_t, 8> ints{INT32_MIN, INT32_MAX, -1, 0, 1, 0x7fffff01, -123456789, 123456789};
    const auto originalInts = ints;
    pipeline.Process(graph, 41, metadata, ints.data(), 4, Channels, 32, false, 0);
    CHECK(std::memcmp(ints.data(), originalInts.data(), sizeof(ints)) == 0);
    auto snapshot = Read(*processor);
    CHECK(snapshot.appliedRequest == 77 && snapshot.segment == 41 && snapshot.processedFrames == 14);
    CHECK(!pipeline.ActiveEnabled() && !pipeline.ActiveLatencyFrames() && !pipeline.ActiveTailFrames());
    CHECK(pipeline.ActiveGainEpoch() == 9 && !Pipeline::TailFrames(graph));
    CHECK(Command(pipeline, 1, 78, 1));
    CHECK(Read(*processor).requestId == 78 && Read(*processor).appliedRequest == 77);
    metadata.gainEpoch = 10;
    Process(pipeline, graph, 41, metadata, nullptr, 0);
    CHECK(Read(*processor).appliedRequest == 77 && pipeline.ActiveGainEpoch() == 9);
    pipeline.Process(graph, 41, metadata, ints.data(), 4, Channels, 32, false, 0);
    snapshot = Read(*processor);
    CHECK(snapshot.appliedRequest == 78 && snapshot.appliedFrame == 14 && snapshot.selectedBranch == 1);
    CHECK(snapshot.processedFrames == 18 && snapshot.segment == 41 && pipeline.ActiveGainEpoch() == 10);
    CHECK(std::memcmp(ints.data(), originalInts.data(), sizeof(ints)) == 0);
    CHECK(pipeline.ProcessTail(ints.data(), 4, Channels, 32, false) == 0 && pipeline.TailStarted());
    CHECK(std::memcmp(ints.data(), originalInts.data(), sizeof(ints)) == 0);
    return true;
}

bool TestQueuedBypassAndFreshRestoration(Fixture& fixture) {
    std::vector<float> taps(17);
    taps[5] = 0.5f; taps.back() = 0.25f;
    CHECK(fixture.Save(taps));
    auto config = Active();
    fixture.Assign(config.branch[0], 5);
    config.branch[0].delayMs[0] = config.branch[0].delayMs[1] = 2000.0f / Rate;
    auto processor = Make(config);
    CHECK(processor);
    Pipeline pipeline;
    CHECK(pipeline.Install(processor, Rate, Channels, Mask));
    const auto queued = pipeline.Capture();
    Metadata metadata;
    metadata.gainEpoch = 10;
    std::array<float, 2> impulse{0.5f, 0.5f};
    Process(pipeline, queued, 42, metadata, impulse.data(), 1);
    CHECK(Silent(impulse) && pipeline.ActiveLatencyFrames() == 5 && pipeline.ActiveTailFrames() == 18);
    CHECK(Read(*processor).appliedRequest == 77 && Read(*processor).processedFrames == 1);
    CHECK(Command(pipeline, 1, 78, 1));

    allocations = deallocations = 0;
    trackMemory = true;
    pipeline.SetBypassed(true);
    trackMemory = false;
    CHECK(!allocations && !deallocations && pipeline.Bypassed());
    CHECK(pipeline.PreparedEnabled() && pipeline.Capture() == queued && !pipeline.ActiveId());
    CHECK(!pipeline.ActiveEnabled() && !pipeline.ActiveLatencyFrames() && !pipeline.ActiveTailFrames());
    CHECK(!pipeline.ActiveGainEpoch() && !pipeline.TailStarted());
    const auto bypassState = Read(*processor);
    CHECK(bypassState.requestId == 78 && bypassState.appliedRequest == 77 && bypassState.processedFrames == 1);

    // These chunks were queued with an enabled graph before bypass was requested.
    // Their float payload and integer low bits remain exact at unity master gain.
    const std::array<U, 8> floatBits{0, 0x80000000u, 0x7fc12345u, 0xffc54321u,
        0x7f800000u, 0xff800000u, 0x3eaaaaabu, 0xbeaaaaabu};
    std::array<float, 8> floats{};
    std::memcpy(floats.data(), floatBits.data(), sizeof(floatBits));
    Process(pipeline, queued, 42, metadata, floats.data(), 4);
    CHECK(std::memcmp(floats.data(), floatBits.data(), sizeof(floatBits)) == 0);
    std::array<std::int32_t, 8> ints{INT32_MIN, INT32_MAX, -1, 0, 1, 0x7fffff01, -123456789, 123456789};
    const auto originalInts = ints;
    pipeline.Process(queued, 42, metadata, ints.data(), 4, Channels, 32, false, 0);
    CHECK(std::memcmp(ints.data(), originalInts.data(), sizeof(ints)) == 0);
    std::array<std::int16_t, 8> shorts{INT16_MIN, INT16_MAX, -1, 0, 1, 127, -128, 23145};
    const auto originalShorts = shorts;
    pipeline.Process(queued, 42, metadata, shorts.data(), 4, Channels, 16, false, 0);
    CHECK(std::memcmp(shorts.data(), originalShorts.data(), sizeof(shorts)) == 0);
    CHECK(Read(*processor).processedFrames == 1 && Read(*processor).appliedRequest == 77);

    // Bypass retains the master stage and the original chunk offset in its fade.
    metadata.masterGain = 0.5f;
    metadata.fadeTotal = metadata.fadeFrames = 4;
    std::array<float, 8> faded{0.5f, -0.5f, 0.5f, -0.5f, 0.5f, -0.5f, 0.5f, -0.5f};
    Process(pipeline, queued, 42, metadata, faded.data(), 2, 0);
    Process(pipeline, queued, 42, metadata, faded.data() + 4, 2, 2);
    for (U frame = 0; frame < 4; ++frame) {
        CHECK(Near(faded[frame * 2], double(frame + 1) / 16));
        CHECK(Near(faded[frame * 2 + 1], -double(frame + 1) / 16));
    }
    metadata.masterGain = 0;
    Process(pipeline, queued, 42, metadata, faded.data(), 4);
    CHECK(Silent(faded));
    const auto untouched = originalInts;
    ints = untouched;
    CHECK(pipeline.ProcessTail(ints.data(), 4, Channels, 32, false) == 0 && pipeline.TailStarted());
    CHECK(!pipeline.TailRemaining() && std::memcmp(ints.data(), untouched.data(), sizeof(ints)) == 0);

    // Restore the same queued graph and consume its pending selection command.
    // Zero PCM must not resurrect the impulse that preceded bypass.
    pipeline.SetBypassed(false);
    CHECK(!pipeline.Bypassed() && pipeline.Capture() == queued && !pipeline.TailStarted());
    metadata = {};
    metadata.gainEpoch = 11;
    std::array<float, 128> silence{};
    allocations = deallocations = 0;
    trackMemory = true;
    Process(pipeline, queued, 42, metadata, silence.data(), 64);
    trackMemory = false;
    CHECK(!allocations && !deallocations && Silent(silence));
    const auto restored = Read(*processor);
    CHECK(restored.appliedRequest == 78 && restored.appliedFrame == 1 && restored.processedFrames == 65);
    CHECK(restored.segment == 42 && restored.selectedBranch == 1 && restored.warmed);
    CHECK(pipeline.ActiveEnabled() && pipeline.ActiveLatencyFrames() == 5 && pipeline.ActiveGainEpoch() == 11);
    CHECK(pipeline.ActiveTailFrames() == 18);
    impulse.fill(0.5f);
    Process(pipeline, queued, 42, metadata, impulse.data(), 1);
    CHECK(Silent(impulse)); // The preserved branch still has its common alignment delay.
    std::array<float, 16> delayed{};
    Process(pipeline, queued, 42, metadata, delayed.data(), 8);
    CHECK(Near(delayed[8], 0.5) && Near(delayed[9], 0.5));
    pipeline.SetBypassed(true);
    pipeline.BeginTail();
    CHECK(pipeline.TailStarted() && !pipeline.TailRemaining());
    pipeline.Stop();
    CHECK(!pipeline.Bypassed() && !pipeline.Capture());
    return true;
}

bool TestGainEpochAtDeviceConsumption() {
    auto config = Active();
    for (auto& branch : config.branch) branch.delayMs[0] = branch.delayMs[1] = 8000.0f / Rate;
    config.branch[1].trimDb[0] = config.branch[1].trimDb[1] = HalfDb;
    auto processor = Make(config);
    CHECK(processor);
    Pipeline pipeline;
    CHECK(pipeline.Install(processor, Rate, Channels, Mask));
    const auto graph = pipeline.Capture();
    Metadata metadata;
    metadata.gainEpoch = 10;
    std::array<float, 16> warm{};
    Process(pipeline, graph, 52, metadata, warm.data(), 8);
    std::array<float, 128> constant;
    const auto beginMeasurement = [&](const U request) -> bool {
        CHECK(Command(pipeline, 2, request));
        constant.fill(0.1f);
        Process(pipeline, graph, 52, metadata, constant.data(), 1);
        auto state = Read(*processor);
        // Unity gains need no fade, but a prior dynamic-gain tail still drains
        // before evidence resumes. Both cases must be explicit, never silent.
        const auto warm = state.warmupRemainingFrames;
        CHECK(state.matchState == FFF3FP_MONITOR_MATCH_MEASURING && !state.invalidReason &&
            ((warm == 0 && state.measuredFrames == 1) || (warm != 0 && !state.measuredFrames)));
        if (warm != 0) {
            constant.fill(0.1f);
            Process(pipeline, graph, 52, metadata, constant.data(), warm);
            state = Read(*processor);
            CHECK(state.warmed && !state.warmupRemainingFrames && !state.measuredFrames);
        } else {
            CHECK(state.warmed && state.measuredFrames == 1);
        }
        return true;
    };
    CHECK(beginMeasurement(101));
    constant.fill(0.1f);
    Process(pipeline, graph, 52, metadata, constant.data(), 63);
    CHECK(Command(pipeline, 3, 102));
    constant.fill(0.1f);
    Process(pipeline, graph, 52, metadata, constant.data(), 32);
    const auto before = Read(*processor);
    CHECK(before.matchState == FFF3FP_MONITOR_MATCH_VALID && before.matchGainDb[0] < -6);
    CHECK(pipeline.ActiveGainEpoch() == 10 && pipeline.ActiveTailFrames() == 8);
    CHECK(pipeline.Install(processor, Rate, Channels, Mask));
    const auto queued = pipeline.Capture();
    metadata.gainEpoch = 11; // Worker has prepared a later chunk, but device has not consumed it.
    CHECK(queued == graph && Read(*processor).matchState == FFF3FP_MONITOR_MATCH_VALID);
    Process(pipeline, queued, 52, metadata, nullptr, 0);
    CHECK(pipeline.ActiveGainEpoch() == 10 && Read(*processor).processedFrames == before.processedFrames);
    std::array<float, 2> zero{};
    allocations = deallocations = 0;
    trackMemory = true;
    Process(pipeline, queued, 52, metadata, zero.data(), 1);
    trackMemory = false;
    auto snapshot = Read(*processor);
    CHECK(!allocations && !deallocations && pipeline.ActiveGainEpoch() == 11);
    CHECK(snapshot.matchState == FFF3FP_MONITOR_MATCH_INVALID &&
        snapshot.invalidReason == FFF3FP_MONITOR_MATCH_EXTERNAL_GAIN && !snapshot.measuredFrames);
    CHECK(snapshot.segment == before.segment && snapshot.processedFrames == before.processedFrames + 1 &&
        snapshot.appliedRequest == before.appliedRequest);
    const auto remaining = std::max(pipeline.ActiveTailFrames(), config.fadeFrames) - 1;
    CHECK(snapshot.warmupRemainingFrames == remaining && zero[0] > 0 && zero[1] > 0);
    constant.fill(0.1f);
    Process(pipeline, graph, 52, metadata, constant.data(), remaining);
    CHECK(Read(*processor).warmed && !Read(*processor).warmupRemainingFrames);
    CHECK(beginMeasurement(103));
    constant.fill(0.1f);
    Process(pipeline, graph, 52, metadata, constant.data(), 63);
    CHECK(Command(pipeline, 3, 104));
    constant.fill(0.1f);
    Process(pipeline, graph, 52, metadata, constant.data(), 32);
    snapshot = Read(*processor);
    CHECK(snapshot.matchState == FFF3FP_MONITOR_MATCH_VALID && snapshot.measuredFrames == 64);
    CHECK(snapshot.appliedRequest == 104 && pipeline.ActiveGainEpoch() == 11);
    metadata.dynamicGain = true; // Follow the queued samples, even with an unchanged gain epoch.
    for (U frame = 0; frame <= config.fadeFrames; ++frame) {
        std::array<float, 2> samples{0.1f, 0.1f};
        allocations = deallocations = 0;
        trackMemory = true;
        Process(pipeline, graph, 52, metadata, samples.data(), 1);
        trackMemory = false;
        snapshot = Read(*processor);
        CHECK(!allocations && !deallocations && snapshot.matchState == FFF3FP_MONITOR_MATCH_INVALID &&
            snapshot.invalidReason == FFF3FP_MONITOR_MATCH_EXTERNAL_GAIN && !snapshot.measuredFrames);
        CHECK(snapshot.warmupRemainingFrames == std::max(pipeline.ActiveTailFrames(), config.fadeFrames - frame -
            (frame < config.fadeFrames ? 1 : 0)));
        CHECK(Near(samples[0], 0.1 * (0.5 + 0.5 * std::min(frame, config.fadeFrames) / config.fadeFrames)));
    }
    CHECK(Command(pipeline, 2, 105) && Command(pipeline, 3, 106));
    constant.fill(0.1f);
    Process(pipeline, graph, 52, metadata, constant.data(), 32);
    snapshot = Read(*processor);
    CHECK(snapshot.appliedRequest == 106 && snapshot.matchState == FFF3FP_MONITOR_MATCH_INVALID &&
        snapshot.invalidReason == FFF3FP_MONITOR_MATCH_EXTERNAL_GAIN && !snapshot.measuredFrames &&
        snapshot.matchGainDb[0] == 0 && pipeline.ActiveGainEpoch() == 11);
    metadata.dynamicGain = false;
    CHECK(beginMeasurement(107)); // New steady PCM drains the old dynamic-gain tail before evidence resumes.
    constant.fill(0.1f);
    Process(pipeline, graph, 52, metadata, constant.data(), 64);
    CHECK(Command(pipeline, 3, 108));
    constant.fill(0.1f);
    Process(pipeline, graph, 52, metadata, constant.data(), 1);
    CHECK(Read(*processor).matchState == FFF3FP_MONITOR_MATCH_VALID && Read(*processor).measuredFrames == 64);
    return true;
}

bool TestPacketCapturesGraphAndStage() {
    Pipeline pipeline;
    Pipeline::Packet packet;
    MonitorPlaybackSubmission submission;
    CHECK(packet.Prepare(3) && submission.Prepare(5));
    auto firstConfig = Active(201), secondConfig = Active(202);
    for (U channel = 0; channel < Channels; ++channel) {
        firstConfig.branch[0].trimDb[channel] = HalfDb;
        secondConfig.branch[0].trimDb[channel] = 2 * HalfDb;
    }
    auto first = Make(firstConfig), second = Make(secondConfig);
    CHECK(first && second && pipeline.Install(first, Rate, Channels, Mask));
    auto firstGraph = pipeline.Capture();
    std::weak_ptr<Pipeline::Graph> firstWeak = firstGraph;
    Metadata firstStage;
    firstStage.masterGain = 0.5f;
    firstStage.fadeFrames = firstStage.fadeTotal = 4;
    firstStage.gainEpoch = 11;
    CHECK(packet.Append(firstGraph, 71, firstStage, 0, 2, 2));
    firstGraph.reset();
    CHECK(pipeline.Install(second, Rate, Channels, Mask));
    auto secondGraph = pipeline.Capture();
    std::weak_ptr<Pipeline::Graph> secondWeak = secondGraph;
    Metadata secondStage;
    secondStage.masterGain = 0.25f;
    secondStage.gainEpoch = 22;
    secondStage.dynamicGain = true;
    CHECK(Command(pipeline, 2, 203));
    CHECK(packet.Append({}, 0, {}, 2, 1, 0, true));
    CHECK(packet.Append(secondGraph, 72, secondStage, 3, 2, 0));
    CHECK(!packet.Append(secondGraph, 72, secondStage, 5, 1, 2) && packet.Size() == 3);
    secondGraph.reset();
    CHECK(pipeline.Install({}, Rate, Channels, Mask));
    pipeline.Collect();
    CHECK(!firstWeak.expired() && !secondWeak.expired() && !pipeline.Capture());
    firstStage.masterGain = secondStage.masterGain = 1; // Future worker edits cannot alter captured descriptors.
    secondStage.dynamicGain = false;
    std::array<float, 10> samples;
    samples.fill(0.4f);
    samples[4] = samples[5] = 0;
    allocations = deallocations = 0;
    trackMemory = true;
    const bool valid = pipeline.ProcessPacket(packet, submission, samples.data(), Channels, 32, true);
    packet.Reset();
    pipeline.ResetDevice();
    trackMemory = false;
    CHECK(valid && !allocations && !deallocations && !packet.Size() && submission.Frames() == 5);
    CHECK(Near(samples[0], 0.075) && Near(samples[1], 0.075) && Near(samples[2], 0.1) &&
        Near(samples[3], 0.1) && !samples[4] && !samples[5] && Near(samples[6], 0.025) &&
        Near(samples[7], 0.025) && Near(samples[8], 0.025) && Near(samples[9], 0.025));
    const auto firstState = Read(*first), secondState = Read(*second);
    CHECK(firstState.processedFrames == 2 && secondState.processedFrames == 2 && secondState.appliedRequest == 203);
    CHECK(!firstWeak.expired() && !secondWeak.expired()); // Only worker pins remain after device drops.
    pipeline.Collect();
    CHECK(firstWeak.expired() && secondWeak.expired() && !pipeline.RetainedGraphs());
    return true;
}

bool TestPacketReportsEnabledGraph() {
    Pipeline pipeline;
    Pipeline::Packet packet;
    CHECK(packet.Prepare(4));
    CHECK(!Pipeline::ShouldGateMonitorAudition(false, false, false, 0, false));
    // A device packet may have cached false before the worker starts Install.
    // The mutex-protected pending bit must keep audition gated until Install ends.
    CHECK(Pipeline::ShouldGateMonitorAudition(true, false, false, 0, false));
    CHECK(!packet.Size() && !packet.HasEnabledGraph());
    // A logical gap and ordinary PCM capture an empty graph.
    CHECK(packet.Append({}, 0, {}, 0, 2, 0, true) && !packet.HasEnabledGraph());
    CHECK(packet.Append({}, 0, {}, 2, 2, 2) && packet.Size() == 2 && !packet.HasEnabledGraph());
    // A disabled graph is byte transparent and must not count as device processing.
    auto disabledConfig = Active(301);
    disabledConfig.enabled = 0;
    auto disabled = Make(disabledConfig);
    CHECK(disabled && pipeline.Install(disabled, Rate, Channels, Mask));
    const auto disabledGraph = pipeline.Capture();
    CHECK(disabledGraph && !disabledGraph->enabled && !pipeline.PreparedEnabled());
    CHECK(packet.Append(disabledGraph, 81, {}, 4, 2, 4) && !packet.HasEnabledGraph());
    packet.Reset();
    // Only an enabled graph marks a packet as a processing packet.
    auto enabled = Make(Active(302));
    CHECK(enabled && pipeline.Install(enabled, Rate, Channels, Mask));
    const auto enabledGraph = pipeline.Capture();
    CHECK(enabledGraph && enabledGraph->enabled && pipeline.PreparedEnabled());
    CHECK(packet.Append(enabledGraph, 82, {}, 0, 2, 0) && packet.HasEnabledGraph());
    CHECK(Pipeline::ShouldGateMonitorAudition(false, pipeline.PreparedEnabled(),
        pipeline.ActiveEnabled(), 0, packet.HasEnabledGraph()));
    CHECK(packet.Append({}, 0, {}, 2, 1, 0, true) && packet.HasEnabledGraph());
    packet.Reset();
    CHECK(!packet.HasEnabledGraph());
    pipeline.Stop();
    return true;
}

bool TestSegmentsAndGaps(Fixture& fixture) {
    std::vector<float> taps(65);
    taps[5] = 0.5f;
    taps.back() = 0.25f;
    CHECK(fixture.Save(taps));
    auto config = Active();
    fixture.Assign(config.branch[0], 5);
    config.branch[0].delayMs[0] = config.branch[0].delayMs[1] = 2000.0f / Rate;
    auto processor = Make(config);
    CHECK(processor);
    Pipeline pipeline;
    CHECK(pipeline.Install(processor, Rate, Channels, Mask));
    const auto graph = pipeline.Capture();
    Metadata metadata;
    std::array<float, 2> impulse{0.5f, 0.5f};
    Process(pipeline, graph, 61, metadata, impulse.data(), 1);
    CHECK(Silent(impulse) && pipeline.ActiveTailFrames() == 66);
    std::array<float, 160> silence{};
    Process(pipeline, graph, 62, metadata, silence.data(), 80);
    CHECK(Silent(silence) && Read(*processor).segment == 62);
    impulse.fill(0.5f);
    Process(pipeline, graph, 62, metadata, impulse.data(), 1);
    pipeline.BeginTail();
    CHECK(pipeline.TailStarted() && pipeline.TailRemaining() == 66);
    std::array<float, 4> shortTailBlock{};
    CHECK(pipeline.ProcessTail(shortTailBlock.data(), 2, Channels, 32, true) == 2);
    CHECK(pipeline.TailRemaining() == 64);
    const auto framesBeforeGap = Read(*processor).processedFrames;
    allocations = deallocations = 0;
    trackMemory = true;
    pipeline.Gap();
    trackMemory = false;
    CHECK(!allocations && !deallocations && !pipeline.TailStarted() && !pipeline.TailRemaining());
    CHECK(!pipeline.ActiveId() && !pipeline.ActiveEnabled() && !pipeline.ActiveGainEpoch());
    CHECK(Read(*processor).processedFrames == framesBeforeGap);
    silence.fill(0);
    Process(pipeline, graph, 62, metadata, silence.data(), 80);
    CHECK(Silent(silence) && Read(*processor).segment == 62);
    pipeline.BeginTail();
    pipeline.CancelTail(); // Queueing another real segment cancels an already requested EOS drain.
    CHECK(!pipeline.TailStarted() && !pipeline.TailRemaining());
    pipeline.ResetDevice();
    CHECK(!pipeline.ActiveId() && !pipeline.TailStarted() && pipeline.Capture() == graph);
    return true;
}

bool TestExactPartitionedEos(Fixture& fixture) {
    std::vector<float> taps(6211);
    taps[5] = 0.5f; taps[63] = 0.125f; taps[511] = -0.0625f;
    taps[4096] = 0.03125f; taps.back() = 0.015625f;
    CHECK(fixture.Save(taps));
    auto config = Active();
    fixture.Assign(config.branch[0], 5);
    config.branch[0].delayMs[0] = config.branch[0].delayMs[1] = 2000.0f / Rate;
    auto processor = Make(config);
    CHECK(processor);
    Pipeline pipeline;
    CHECK(pipeline.Install(processor, Rate, Channels, Mask));
    const auto graph = pipeline.Capture();
    CHECK(Pipeline::TailFrames(graph) == 6212 && !pipeline.ActiveTailFrames());
    Metadata metadata;
    std::array<float, 2> impulse{0.5f, 0.5f};
    Process(pipeline, graph, 71, metadata, impulse.data(), 1);
    CHECK(Silent(impulse) && pipeline.ActiveLatencyFrames() == 5 && pipeline.ActiveTailFrames() == 6212);
    constexpr U tailFrames = 6212;
    std::vector<float> tail(std::size_t(tailFrames) * Channels);
    std::array<float, 506> block;
    block.fill(123.0f);
    CHECK(pipeline.ProcessTail(block.data(), 0, Channels, 32, true) == 0);
    CHECK(pipeline.TailStarted() && pipeline.TailRemaining() == tailFrames && block.front() == 123.0f);
    constexpr std::array<std::size_t, 6> wanted{1, 17, 113, 64, 7, 251};
    bool valid = true;
    std::size_t offset = 0, turn = 0;
    allocations = deallocations = 0;
    trackMemory = true;
    while (offset < tailFrames) {
        const auto request = wanted[turn++ % wanted.size()];
        block.fill(123.0f);
        const auto count = pipeline.ProcessTail(block.data(), request, Channels, 32, true);
        if (count != std::min(request, std::size_t(tailFrames) - offset) || !count) { valid = false; break; }
        std::copy_n(block.begin(), count * Channels, tail.begin() + offset * Channels);
        if (!std::all_of(block.begin() + count * Channels, block.end(), [](float value) { return value == 123.0f; }))
            valid = false;
        offset += count;
        pipeline.BeginTail(); // Repeated EOS notifications cannot restart or extend the drain.
        if (pipeline.TailRemaining() != tailFrames - offset) valid = false;
    }
    trackMemory = false;
    CHECK(valid && !allocations && !deallocations && offset == tailFrames);
    double error = 0;
    for (U frame = 0; frame < tailFrames; ++frame) {
        const double expected = frame >= 1 && frame - 1 < taps.size() ? 0.5 * taps[frame - 1] : 0;
        for (U channel = 0; channel < Channels; ++channel)
            error = std::max(error, std::abs(double(tail[std::size_t(frame) * Channels + channel]) - expected));
    }
    CHECK(error < 1e-6 && Near(tail[tail.size() - 2], 0.0078125) && Near(tail.back(), 0.0078125));
    CHECK(pipeline.TailStarted() && !pipeline.TailRemaining());
    CHECK(Read(*processor).processedFrames == 1 + tailFrames && Read(*processor).commonLatencyFrames == 5);
    block.fill(123.0f);
    CHECK(pipeline.ProcessTail(block.data(), 251, Channels, 32, true) == 0);
    CHECK(block.front() == 123.0f && Read(*processor).processedFrames == 1 + tailFrames);
    return true;
}

bool TestEosMasterAndStartupFade(Fixture& fixture) {
    std::vector<float> taps(17, 0.5f);
    CHECK(fixture.Save(taps));
    auto config = Active();
    fixture.Assign(config.branch[0]);
    auto processor = Make(config);
    CHECK(processor);
    Pipeline pipeline;
    CHECK(pipeline.Install(processor, Rate, Channels, Mask));
    const auto graph = pipeline.Capture();
    Metadata metadata;
    metadata.masterGain = 0.25f;
    metadata.fadeStart = 3;
    metadata.fadeFrames = 9;
    metadata.fadeTotal = 12;
    metadata.gainEpoch = 8;
    std::array<float, 8> programme{};
    programme[0] = programme[1] = 0.5f;
    pipeline.Gap();
    Process(pipeline, graph, 81, metadata, programme.data(), 1, 0);
    Process(pipeline, graph, 81, metadata, programme.data() + 2, 3, 1);
    CHECK(pipeline.ActiveGainEpoch() == 8 && pipeline.ActiveTailFrames() == 16);
    // A worker change to future metadata cannot replace the stage of consumed PCM during EOS.
    metadata.masterGain = 0.75f;
    metadata.gainEpoch = 9;
    std::array<float, 32> tail;
    tail.fill(42.0f);
    CHECK(pipeline.ProcessTail(tail.data(), 2, Channels, 32, true) == 2);
    CHECK(pipeline.ProcessTail(tail.data() + 4, 3, Channels, 32, true) == 3);
    CHECK(pipeline.ProcessTail(tail.data() + 10, 11, Channels, 32, true) == 11);
    for (U frame = 0; frame < 20; ++frame) {
        const double ramp = frame < 9 ? double(3 + frame + 1) / 12 : 1;
        const double expected = frame < taps.size() ? 0.5 * taps[frame] * 0.25 * ramp : 0;
        for (U channel = 0; channel < Channels; ++channel) {
            const float value = frame < 4 ? programme[std::size_t(frame) * Channels + channel] :
                tail[std::size_t(frame - 4) * Channels + channel];
            CHECK(Near(value, expected));
        }
    }
    CHECK(Near(tail[0], 1.0 / 24) && Near(tail[8], 0.0625) && Near(tail[10], 0.0625));
    CHECK(pipeline.ActiveGainEpoch() == 8 && !pipeline.TailRemaining() && Read(*processor).processedFrames == 20);
    return true;
}

bool TestIntegerEosAndEmptyGraph() {
    auto config = Active();
    for (auto& branch : config.branch) branch.delayMs[0] = branch.delayMs[1] = 4000.0f / Rate;
    for (const U bits : {16u, 32u}) {
        Pipeline pipeline;
        auto processor = Make(config);
        CHECK(processor && pipeline.Install(processor, Rate, Channels, Mask));
        const auto graph = pipeline.Capture();
        Metadata metadata;
        metadata.masterGain = 0.5f;
        std::array<std::int16_t, 2> first16{12000, -12000};
        std::array<std::int32_t, 2> first32{0x40000000, -0x40000000};
        void* first = bits == 16 ? static_cast<void*>(first16.data()) : static_cast<void*>(first32.data());
        pipeline.Process(graph, 91, metadata, first, 1, Channels, static_cast<std::uint16_t>(bits), false, 0);
        CHECK(pipeline.ActiveTailFrames() == 4 && !pipeline.ActiveLatencyFrames());
        std::array<std::int16_t, 12> tail16;
        std::array<std::int32_t, 12> tail32;
        tail16.fill(1234); tail32.fill(1234);
        void* tail = bits == 16 ? static_cast<void*>(tail16.data()) : static_cast<void*>(tail32.data());
        CHECK(pipeline.ProcessTail(tail, 6, Channels, static_cast<std::uint16_t>(bits), false) == 4);
        for (U sample = 0; sample < 12; ++sample) {
            const auto expected = sample == 6 ? (bits == 16 ? 6000 : 0x20000000) :
                sample == 7 ? (bits == 16 ? -6000 : -0x20000000) : sample < 8 ? 0 : 1234;
            CHECK((bits == 16 ? tail16[sample] : tail32[sample]) == expected);
        }
        CHECK(!pipeline.TailRemaining());
    }
    Pipeline pipeline;
    std::array<float, 2> samples{0.5f, -0.5f};
    Metadata metadata;
    metadata.masterGain = 0.5f;
    CHECK(pipeline.Install({}, Rate, Channels, Mask));
    CHECK(!pipeline.Capture() && !pipeline.PreparedEnabled() && !Pipeline::TailFrames({}));
    Process(pipeline, {}, 1, metadata, samples.data(), 1);
    CHECK(Near(samples[0], 0.25) && Near(samples[1], -0.25));
    CHECK(pipeline.ProcessTail(samples.data(), 1, Channels, 32, true) == 0);
    CHECK(!Command(pipeline, 1, 100, 1));
    auto processor = Make(Active());
    CHECK(processor && !pipeline.Install(processor, 44100, Channels, Mask) && !pipeline.Capture());
    return true;
}
} // namespace

int main() {
    Fixture fixture;
    if (!fixture.Create()) return 2;
    struct Test final { const char* name; bool (*run)(Fixture&); };
    const std::array<Test, 10> tests{{
        {"worker pins keep device graph drops allocation/destruction free", [](Fixture&) { return TestWorkerPinsAndDeviceDrops(); }},
        {"disabled PCM bytes and consumed-command receipts", [](Fixture&) { return TestDisabledBytesAndReceipts(); }},
        {"queued graph bypass preserves master and restores fresh history", TestQueuedBypassAndFreshRestoration},
        {"gain epoch changes only when device consumes PCM", [](Fixture&) { return TestGainEpochAtDeviceConsumption(); }},
        {"packet captures queued graph and output stage for processing outside queue lock", [](Fixture&) { return TestPacketCapturesGraphAndStage(); }},
        {"packet reports enabled processing graphs only", [](Fixture&) { return TestPacketReportsEnabledGraph(); }},
        {"segment and gap discard prior delay/FIR tails", TestSegmentsAndGaps},
        {"exact partitioned FIR EOS drain keeps final tap", TestExactPartitionedEos},
        {"EOS preserves master gain and split-chunk startup fade", TestEosMasterAndStartupFade},
        {"integer EOS output, empty graph and format rejection", [](Fixture&) { return TestIntegerEosAndEmptyGraph(); }}
    }};
    std::size_t passed = 0;
    for (const auto& test : tests) {
        const bool ok = test.run(fixture);
        if (ok) ++passed;
        std::printf("%s %s\n", ok ? "PASS" : "FAIL", test.name);
    }
    std::printf("MonitorDevicePipelineTests: %zu/%zu groups passed, %zu checks\n", passed, tests.size(), checks);
    return passed == tests.size() ? 0 : 1;
}
