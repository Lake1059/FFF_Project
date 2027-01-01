#include "3FP/Audio/MonitorPlaybackClock.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <malloc.h>
#include <new>
#include <type_traits>
#include <utility>

namespace {
thread_local bool trackAllocations = false;
thread_local std::size_t allocationCount = 0;
void CountAllocation() noexcept { if (trackAllocations) ++allocationCount; }
}

void* operator new(const std::size_t size) {
    CountAllocation();
    if (auto* result = std::malloc(size ? size : 1)) return result;
    throw std::bad_alloc();
}
void* operator new[](const std::size_t size) { return ::operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }
void* operator new(const std::size_t size, const std::align_val_t alignment) {
    CountAllocation();
    if (auto* result = _aligned_malloc(size ? size : 1, static_cast<std::size_t>(alignment))) return result;
    throw std::bad_alloc();
}
void* operator new[](const std::size_t size, const std::align_val_t alignment) {
    return ::operator new(size, alignment);
}
void operator delete(void* pointer, std::align_val_t) noexcept { _aligned_free(pointer); }
void operator delete[](void* pointer, std::align_val_t) noexcept { _aligned_free(pointer); }
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept { _aligned_free(pointer); }
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept { _aligned_free(pointer); }

namespace {
using Clock = MonitorPlaybackClock;
using Sample = Clock::Sample;
constexpr auto MaxFrame = (std::numeric_limits<std::uint64_t>::max)();
std::size_t checks = 0;

#define CHECK(condition) do { \
    ++checks; \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #condition); \
        return false; \
    } \
} while (false)

static_assert(std::is_trivially_copyable_v<Clock::Boundary>);
static_assert(std::is_trivially_copyable_v<Sample>);
static_assert(noexcept(std::declval<Clock&>().Prepare(1)));
static_assert(noexcept(std::declval<Clock&>().Add(0, 0)));
static_assert(noexcept(std::declval<Clock&>().ConfirmPlayed(0)));
static_assert(noexcept(std::declval<const Clock&>().Read(0, 0)));
static_assert(noexcept(std::declval<Clock&>().Reset()));

bool Matches(const Sample& sample, const std::uint64_t frame,
    const std::uint32_t common, const std::uint64_t limit) {
    return sample.frame == frame && sample.commonFrames == common && sample.linearLimitFrame == limit;
}

bool TestFrameOneAt48kHz() {
    Clock clock;
    CHECK(clock.Prepare(16));
    CHECK(clock.Add(0, 0));
    CHECK(clock.Add(1, 1));
    CHECK(clock.Add(2, 0));

    // Reproduces the old lossy conversion without using it to select the graph:
    // frame 1 -> 208 ticks of 100 ns -> frame 0 at 48 kHz.
    constexpr std::uint64_t rate = 48000;
    constexpr std::uint64_t ticksPerSecond = 10000000;
    constexpr auto ticks = ticksPerSecond / rate;
    static_assert(ticks == 208 && ticks * rate / ticksPerSecond == 0);
    CHECK(Matches(clock.Read(0, 16), 0, 0, 1));
    CHECK(Matches(clock.Read(1, 16), 1, 1, 2));
    CHECK(Matches(clock.Read(2, 16), 2, 0, 16));
    clock.ConfirmPlayed(1);
    CHECK(clock.Size() == 2);
    CHECK(Matches(clock.Read(1, 16), 1, 1, 2));
    return true;
}

bool TestCoveringBoundariesAndSubmittedClamp() {
    Clock clock;
    CHECK(clock.Prepare(8));
    CHECK(clock.Add(0, 2));
    CHECK(clock.Add(8, 5));
    CHECK(clock.Add(12, 1));
    CHECK(clock.Add(20, 6));
    CHECK(Matches(clock.Read(7, 64), 7, 2, 8));
    CHECK(Matches(clock.Read(8, 64), 8, 5, 12));
    CHECK(Matches(clock.Read(11, 64), 11, 5, 12));
    CHECK(Matches(clock.Read(12, 64), 12, 1, 20));
    CHECK(Matches(clock.Read(19, 64), 19, 1, 20));
    CHECK(Matches(clock.Read(20, 64), 20, 6, 64));
    CHECK(Matches(clock.Read(1000, 32), 32, 6, 32));
    // Clamping precedes graph selection, even if the unclamped clock crossed it.
    CHECK(Matches(clock.Read(1000, 10), 10, 5, 10));
    CHECK(Matches(clock.Read(9, 10), 9, 5, 10));
    CHECK(Matches(clock.Read(1000, 0), 0, 2, 0));

    clock.Reset();
    CHECK(clock.Add(4, 2));
    CHECK(Matches(clock.Read(3, 64), 3, 0, 4));
    CHECK(Matches(clock.Read(4, 64), 4, 2, 64));
    return true;
}

bool TestConfirmedFloorSurvivesRetirement() {
    Clock clock;
    CHECK(clock.Prepare(4));
    CHECK(clock.Add(0, 3));
    CHECK(clock.Add(8, 6));
    CHECK(clock.Add(16, 2));
    CHECK(clock.Add(24, 9));
    clock.ConfirmPlayed(7);
    CHECK(clock.Size() == 4);
    CHECK(Matches(clock.Read(7, 64), 7, 3, 8));
    clock.ConfirmPlayed(8);
    CHECK(clock.Size() == 3);
    CHECK(Matches(clock.Read(8, 64), 8, 6, 16));
    CHECK(Matches(clock.Read(15, 64), 15, 6, 16));
    clock.ConfirmPlayed(15);
    CHECK(clock.Size() == 3);
    clock.ConfirmPlayed(16);
    CHECK(clock.Size() == 2);
    CHECK(Matches(clock.Read(17, 64), 17, 2, 24));
    clock.ConfirmPlayed(24);
    CHECK(clock.Size() == 1);
    CHECK(Matches(clock.Read(30, 64), 30, 9, 64));
    clock.ConfirmPlayed(MaxFrame);
    clock.ConfirmPlayed(0);
    CHECK(clock.Size() == 1);
    CHECK(Matches(clock.Read(40, 64), 40, 9, 64));
    return true;
}

bool TestSafeLinearLimitAndSeamResampling() {
    Clock clock;
    CHECK(clock.Prepare(4));
    CHECK(clock.Add(0, 0));
    CHECK(clock.Add(200, 150));
    CHECK(clock.Add(300, 5));
    const auto before = clock.Read(199, 1000);
    CHECK(Matches(before, 199, 0, 200));
    // The limit itself belongs to the new graph. A latency increase may move
    // compensated time backwards; consumers must resample at this seam.
    const auto atLimit = clock.Read(before.linearLimitFrame, 1000);
    CHECK(Matches(atLimit, 200, 150, 300));
    CHECK(atLimit.frame - atLimit.commonFrames < before.frame - before.commonFrames);
    CHECK(Matches(clock.Read(250, 275), 250, 150, 275));
    CHECK(Matches(clock.Read(299, 1000), 299, 150, 300));
    CHECK(Matches(clock.Read(300, 1000), 300, 5, 1000));
    CHECK(Matches(clock.Read(250, 250), 250, 150, 250));
    return true;
}

bool TestStartupAndSeekPlateaus() {
    Clock clock;
    CHECK(clock.Prepare(4));
    CHECK(clock.Add(0, 10));
    CHECK(clock.Add(20, 30));
    CHECK(clock.Add(50, 4));
    for (std::uint64_t frame = 0; frame < 10; ++frame)
        CHECK(Matches(clock.Read(frame, 100), frame, 10, frame));
    CHECK(Matches(clock.Read(10, 100), 10, 10, 20));
    CHECK(Matches(clock.Read(19, 100), 19, 10, 20));
    for (std::uint64_t frame = 20; frame < 30; ++frame)
        CHECK(Matches(clock.Read(frame, 100), frame, 30, frame));
    CHECK(Matches(clock.Read(30, 100), 30, 30, 50));
    CHECK(Matches(clock.Read(50, 100), 50, 4, 100));
    clock.Reset();
    CHECK(clock.Add(0, 500));
    CHECK(Matches(clock.Read(0, 1000), 0, 500, 0));
    CHECK(Matches(clock.Read(499, 1000), 499, 500, 499));
    CHECK(Matches(clock.Read(500, 1000), 500, 500, 1000));
    return true;
}

bool TestProgrammeEndExcludesTail() {
    Clock clock;
    CHECK(clock.Prepare(8));
    CHECK(clock.Add(0, 4));
    CHECK(clock.Add(40, 7));
    // The renderer has also submitted relative-delay/FIR tail frames, and the
    // tail can carry a different graph. Neither changes the real programme cap.
    CHECK(clock.Add(120, 99));
    constexpr std::uint64_t programmeEnd = 120;
    constexpr std::uint32_t lastRealCommon = 7;
    constexpr std::uint64_t submittedWithTail = 512;
    CHECK(Matches(clock.Read(119, submittedWithTail, true, programmeEnd, lastRealCommon), 119, 7, 120));
    CHECK(Matches(clock.Read(126, submittedWithTail, true, programmeEnd, lastRealCommon), 126, 99, 127));
    CHECK(Matches(clock.Read(127, submittedWithTail, true, programmeEnd, lastRealCommon), 127, 7, 127));
    const auto drained = clock.Read(submittedWithTail, submittedWithTail, true, programmeEnd, lastRealCommon);
    CHECK(Matches(drained, 127, 7, 127));
    CHECK(drained.frame - drained.commonFrames == programmeEnd);
    // Submitted audio remains an independent upper bound before full drain.
    CHECK(Matches(clock.Read(1000, 125, true, programmeEnd, lastRealCommon), 125, 99, 125));
    CHECK(Matches(clock.Read(1000, 110, true, programmeEnd, lastRealCommon), 110, 7, 110));
    CHECK(Matches(clock.Read(200, submittedWithTail), 200, 99, submittedWithTail));
    CHECK(Matches(clock.Read(1000, submittedWithTail, true, 0, 0), 0, 0, 0));
    return true;
}

bool TestProgrammeCapSaturates() {
    Clock clock;
    CHECK(clock.Prepare(1));
    CHECK(clock.Add(0, 9));
    CHECK(Matches(clock.Read(MaxFrame - 1, MaxFrame, true, MaxFrame - 3, 7),
        MaxFrame - 1, 9, MaxFrame));
    CHECK(Matches(clock.Read(MaxFrame, MaxFrame, true, MaxFrame - 3, 7), MaxFrame, 7, MaxFrame));
    CHECK(Matches(clock.Read(MaxFrame, MaxFrame - 2, true, MaxFrame - 3, 7),
        MaxFrame - 2, 9, MaxFrame - 2));
    constexpr auto maxCommon = (std::numeric_limits<std::uint32_t>::max)();
    CHECK(Matches(clock.Read(MaxFrame, MaxFrame, true, MaxFrame - 1, maxCommon),
        MaxFrame, maxCommon, MaxFrame));
    CHECK(Matches(clock.Read(MaxFrame, MaxFrame, true, MaxFrame - 3, 3), MaxFrame, 3, MaxFrame));
    return true;
}

bool TestCapacityCoalescingAndRejectedAdds() {
    Clock clock;
    CHECK(clock.Size() == 0 && clock.RemainingCapacity() == 0);
    CHECK(!clock.Add(0, 1));
    clock.ConfirmPlayed(MaxFrame);
    CHECK(Matches(clock.Read(9, 8), 8, 0, 8));
    CHECK(clock.Prepare(1));
    const auto capacity = clock.RemainingCapacity();
    CHECK(capacity >= 2);
    for (std::size_t index = 0; index < capacity; ++index)
        CHECK(clock.Add(index, static_cast<std::uint32_t>(index)));
    CHECK(clock.Size() == capacity && clock.RemainingCapacity() == 0);
    CHECK(!clock.Add(capacity, static_cast<std::uint32_t>(capacity)));
    CHECK(!clock.Add(capacity - 2, 99));
    CHECK(Matches(clock.Read(capacity - 1, capacity + 20), capacity - 1,
        static_cast<std::uint32_t>(capacity - 1), capacity + 20));
    // A full ring still accepts a redundant extension or same-frame update.
    CHECK(clock.Add(capacity + 10, static_cast<std::uint32_t>(capacity - 1)));
    CHECK(clock.Size() == capacity);
    CHECK(clock.Add(capacity - 1, static_cast<std::uint32_t>(capacity - 2)));
    CHECK(clock.Size() == capacity - 1 && clock.RemainingCapacity() == 1);
    CHECK(Matches(clock.Read(capacity - 1, capacity + 20), capacity - 1,
        static_cast<std::uint32_t>(capacity - 2), capacity + 20));
    CHECK(clock.Add(capacity, 99));
    CHECK(clock.Size() == capacity);
    CHECK(Matches(clock.Read(capacity, capacity + 20), capacity, 99, capacity));
    return true;
}

bool TestWraparoundAndBoundedRealtimeOperations() {
    Clock clock;
    CHECK(clock.Prepare(4));
    const auto capacity = clock.RemainingCapacity();
    CHECK(clock.Add(0, 0));
    const auto allocationsBefore = allocationCount;
    bool operationsOk = true;
    trackAllocations = true;
    // Keep four endpoint frames pending while retiring thousands of different
    // graphs. Check semantic coverage without reproducing ring indexing.
    for (std::uint64_t frame = 1; frame <= 4096; ++frame) {
        const auto played = frame > 4 ? frame - 4 : 0;
        clock.ConfirmPlayed(played);
        const auto common = static_cast<std::uint32_t>(frame % 7);
        if (!clock.Add(frame, common)) operationsOk = false;
        if (clock.Size() > capacity || clock.Size() + clock.RemainingCapacity() != capacity)
            operationsOk = false;
        for (auto query = played; query <= frame; ++query) {
            const auto expectedCommon = static_cast<std::uint32_t>(query % 7);
            const auto expectedLimit = query < expectedCommon ? query : query < frame ? query + 1 : frame + 20;
            if (!Matches(clock.Read(query, frame + 20), query, expectedCommon, expectedLimit)) operationsOk = false;
        }
    }
    clock.ConfirmPlayed(4096);
    if (clock.Size() != 1 || !Matches(clock.Read(4100, 4200), 4100, 1, 4200)) operationsOk = false;
    clock.Reset();
    if (clock.Size() != 0 || clock.RemainingCapacity() != capacity) operationsOk = false;
    if (!clock.Add(0, 3) || !Matches(clock.Read(3, 12), 3, 3, 12)) operationsOk = false;
    trackAllocations = false;
    CHECK(operationsOk);
    CHECK(allocationCount == allocationsBefore);
    return true;
}

bool TestPrepareFailureAndReset() {
    Clock clock;
    CHECK(clock.Prepare(3));
    const auto capacity = clock.RemainingCapacity();
    CHECK(clock.Add(0, 2));
    CHECK(clock.Add(8, 4));
    CHECK(!clock.Prepare((std::numeric_limits<std::size_t>::max)()));
    CHECK(clock.Size() == 2 && clock.Size() + clock.RemainingCapacity() == capacity);
    CHECK(Matches(clock.Read(9, 20), 9, 4, 20));
    clock.ConfirmPlayed(8);
    CHECK(clock.Add(10, 3));
    clock.Reset();
    CHECK(clock.Size() == 0 && clock.RemainingCapacity() == capacity);
    CHECK(Matches(clock.Read(9, 20), 9, 0, 20));
    CHECK(clock.Add(0, 5));
    CHECK(clock.Prepare(0));
    CHECK(clock.Size() == 0 && clock.RemainingCapacity() >= 2);
    CHECK(Matches(clock.Read(9, 20), 9, 0, 20));
    CHECK(clock.Add(0, 1));
    CHECK(Matches(clock.Read(1, 20), 1, 1, 20));
    return true;
}
}

int main() {
    struct Test final { const char* name; bool (*run)(); };
    const std::array<Test, 10> tests{{
        {"48 kHz frame-one boundary", TestFrameOneAt48kHz},
        {"covering graph and submitted clamp", TestCoveringBoundariesAndSubmittedClamp},
        {"confirmed covering floor", TestConfirmedFloorSurvivesRetirement},
        {"safe linear limit and seam resampling", TestSafeLinearLimitAndSeamResampling},
        {"startup and seek plateaus", TestStartupAndSeekPlateaus},
        {"programme EOF excludes relative-delay/FIR tail", TestProgrammeEndExcludesTail},
        {"overflow-safe programme cap", TestProgrammeCapSaturates},
        {"bounded capacity, coalescing and rejection", TestCapacityCoalescingAndRejectedAdds},
        {"ring wraparound and allocation-free operations", TestWraparoundAndBoundedRealtimeOperations},
        {"failed prepare and reset", TestPrepareFailureAndReset}
    }};
    std::size_t passed = 0;
    for (const auto& test : tests) {
        if (test.run()) {
            ++passed;
            std::printf("PASS %s\n", test.name);
        } else {
            std::printf("FAIL %s\n", test.name);
        }
    }
    std::printf("MonitorPlaybackClockTests: %zu/%zu groups passed, %zu checks\n", passed, tests.size(), checks);
    return passed == tests.size() ? 0 : 1;
}
