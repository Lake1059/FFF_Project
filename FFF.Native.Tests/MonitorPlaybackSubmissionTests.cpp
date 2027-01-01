#include "3FP/Audio/MonitorPlaybackSubmission.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <malloc.h>
#include <new>
#include <utility>

namespace {
thread_local bool trackAllocations = false;
thread_local bool failNextAllocation = false;
thread_local std::size_t allocationCount = 0;

void BeforeAllocation() {
    if (trackAllocations) ++allocationCount;
    if (failNextAllocation) {
        failNextAllocation = false;
        throw std::bad_alloc();
    }
}
}

void* operator new(const std::size_t size) {
    BeforeAllocation();
    if (auto* result = std::malloc(size ? size : 1)) return result;
    throw std::bad_alloc();
}
void* operator new[](const std::size_t size) { return ::operator new(size); }
void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }
void* operator new(const std::size_t size, const std::align_val_t alignment) {
    BeforeAllocation();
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
using Submission = MonitorPlaybackSubmission;
using Clock = MonitorPlaybackClock;
using Sample = Clock::Sample;
constexpr auto MaxFrame = (std::numeric_limits<std::uint64_t>::max)();
constexpr auto MaxSize = (std::numeric_limits<std::size_t>::max)();
std::size_t checks = 0;

#define CHECK(condition) do { \
    ++checks; \
    if (!(condition)) { \
        std::fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #condition); \
        return false; \
    } \
} while (false)

static_assert(noexcept(std::declval<Submission&>().Prepare(1)));
static_assert(noexcept(std::declval<Submission&>().Reset()));
static_assert(noexcept(std::declval<Submission&>().Append(1, 0, true)));
static_assert(noexcept(std::declval<const Submission&>().Frames()));
static_assert(noexcept(std::declval<const Submission&>().Size()));
static_assert(noexcept(std::declval<const Submission&>().Commit(true,
    std::declval<Clock&>(), 0, std::declval<std::uint64_t&>(), std::declval<std::uint32_t&>())));

bool Matches(const Sample& sample, const std::uint64_t frame,
    const std::uint32_t common, const std::uint64_t limit) noexcept {
    return sample.frame == frame && sample.commonFrames == common && sample.linearLimitFrame == limit;
}
bool SameSample(const Sample& left, const Sample& right) noexcept {
    return Matches(left, right.frame, right.commonFrames, right.linearLimitFrame);
}

// Failure tests place every pending and published boundary inside this range.
// Comparing coverage as well as size detects replacement of an existing entry.
struct ClockState final {
    std::size_t size{}, remaining{};
    std::array<Sample, 512> samples{};
    Sample atLastFrame{}, atMaximum{};
};
ClockState Capture(const Clock& clock) noexcept {
    ClockState state;
    state.size = clock.Size();
    state.remaining = clock.RemainingCapacity();
    for (std::size_t index = 0; index < state.samples.size(); ++index)
        state.samples[index] = clock.Read(index, MaxFrame);
    state.atLastFrame = clock.Read(MaxFrame - 1, MaxFrame);
    state.atMaximum = clock.Read(MaxFrame, MaxFrame);
    return state;
}
bool Unchanged(const Clock& clock, const ClockState& before) noexcept {
    if (clock.Size() != before.size || clock.RemainingCapacity() != before.remaining) return false;
    for (std::size_t index = 0; index < before.samples.size(); ++index)
        if (!SameSample(clock.Read(index, MaxFrame), before.samples[index])) return false;
    return SameSample(clock.Read(MaxFrame - 1, MaxFrame), before.atLastFrame) &&
        SameSample(clock.Read(MaxFrame, MaxFrame), before.atMaximum);
}

bool TestUnpreparedAndZeroCapacity() {
    Submission submission;
    Clock clock;
    std::uint64_t programmeEnd = 91;
    std::uint32_t lastCommon = 7;
    CHECK(submission.Frames() == 0 && submission.Size() == 0);
    CHECK(submission.Append(0, 500, true));
    CHECK(!submission.Append(1, 500, true));
    CHECK(submission.Commit(true, clock, MaxFrame, programmeEnd, lastCommon));
    CHECK(submission.Commit(false, clock, MaxFrame, programmeEnd, lastCommon));
    CHECK(programmeEnd == 91 && lastCommon == 7 && clock.Size() == 0);
    CHECK(submission.Prepare(0));
    CHECK(submission.Append(0, 99, true));
    CHECK(!submission.Append(1, 99, true));
    CHECK(submission.Frames() == 0 && submission.Size() == 0);
    CHECK(submission.Commit(true, clock, 10, programmeEnd, lastCommon));
    CHECK(programmeEnd == 91 && lastCommon == 7 && clock.Size() == 0);
    CHECK(submission.Prepare(4));
    CHECK(submission.Append(4, 3, true));
    CHECK(!submission.Append(1, 4, true));
    CHECK(submission.Frames() == 4 && submission.Size() == 1);
    return true;
}

bool TestProgrammeGapAndNonzeroOrigin() {
    Submission submission;
    Clock clock;
    CHECK(submission.Prepare(16));
    CHECK(clock.Prepare(16));
    CHECK(clock.Add(0, 2));
    constexpr std::uint64_t firstFrame = 48000;
    std::uint64_t programmeEnd = firstFrame;
    std::uint32_t lastCommon = 2;
    CHECK(submission.Append(4, 5, true));
    CHECK(submission.Append(3, 0, true)); // A logical gap advances programme time with zero latency.
    CHECK(submission.Append(2, 7, true));
    CHECK(submission.Append(5, 19, false));
    CHECK(submission.Frames() == 14 && submission.Size() == 4);
    CHECK(clock.Size() == 1 && programmeEnd == firstFrame && lastCommon == 2);
    CHECK(Matches(clock.Read(firstFrame + 10, firstFrame + 14), firstFrame + 10, 2, firstFrame + 14));
    CHECK(submission.Commit(true, clock, firstFrame, programmeEnd, lastCommon));
    CHECK(programmeEnd == firstFrame + 9 && lastCommon == 7);
    CHECK(clock.Size() == 5);
    CHECK(Matches(clock.Read(firstFrame - 1, firstFrame + 14), firstFrame - 1, 2, firstFrame));
    for (std::uint64_t frame = 0; frame < 14; ++frame) {
        const auto common = frame < 4 ? 5u : frame < 7 ? 0u : frame < 9 ? 7u : 19u;
        const auto next = frame < 4 ? 4u : frame < 7 ? 7u : frame < 9 ? 9u : 14u;
        CHECK(Matches(clock.Read(firstFrame + frame, firstFrame + 14),
            firstFrame + frame, common, firstFrame + next));
    }
    CHECK(Matches(clock.Read(firstFrame + 99, firstFrame + 14), firstFrame + 14, 19, firstFrame + 14));
    return true;
}

bool TestGapIsTheLastProgrammeBoundary() {
    Submission submission;
    Clock clock;
    CHECK(submission.Prepare(16));
    CHECK(clock.Prepare(16));
    CHECK(submission.Append(4, 12, true));
    CHECK(submission.Append(3, 0, true));
    CHECK(submission.Append(5, 80, false));
    std::uint64_t programmeEnd = 0;
    std::uint32_t lastCommon = 99;
    CHECK(submission.Commit(true, clock, 100, programmeEnd, lastCommon));
    CHECK(programmeEnd == 107 && lastCommon == 0);
    CHECK(Matches(clock.Read(106, 112, true, programmeEnd, lastCommon), 106, 0, 107));
    CHECK(Matches(clock.Read(107, 112, true, programmeEnd, lastCommon), 107, 0, 107));
    CHECK(Matches(clock.Read(112, 112, true, programmeEnd, lastCommon), 107, 0, 107));
    CHECK(Matches(clock.Read(108, 112), 108, 80, 112));
    return true;
}

bool TestTailDoesNotAdvanceProgrammeEnd() {
    Submission submission;
    Clock clock;
    CHECK(submission.Prepare(32));
    CHECK(clock.Prepare(32));
    CHECK(submission.Append(8, 3, true));
    CHECK(submission.Append(6, 77, false));
    std::uint64_t programmeEnd = 0;
    std::uint32_t lastCommon = 0;
    CHECK(submission.Commit(true, clock, 100, programmeEnd, lastCommon));
    CHECK(programmeEnd == 108 && lastCommon == 3);
    CHECK(Matches(clock.Read(107, 114, true, programmeEnd, lastCommon), 107, 3, 108));
    CHECK(Matches(clock.Read(108, 114, true, programmeEnd, lastCommon), 108, 77, 111));
    CHECK(Matches(clock.Read(110, 114, true, programmeEnd, lastCommon), 110, 77, 111));
    CHECK(Matches(clock.Read(111, 114, true, programmeEnd, lastCommon), 111, 3, 111));
    submission.Reset();
    CHECK(submission.Append(10, 91, false));
    CHECK(submission.Commit(true, clock, 114, programmeEnd, lastCommon));
    CHECK(programmeEnd == 108 && lastCommon == 3);
    CHECK(Matches(clock.Read(114, 124), 114, 91, 124));
    const auto drained = clock.Read(124, 124, true, programmeEnd, lastCommon);
    CHECK(Matches(drained, 111, 3, 111));
    CHECK(drained.frame - drained.commonFrames == programmeEnd);
    return true;
}

bool TestFailedReleasePublishesNothing() {
    Submission submission;
    Clock clock;
    CHECK(submission.Prepare(16));
    CHECK(clock.Prepare(16));
    CHECK(clock.Add(0, 1));
    CHECK(clock.Add(100, 9));
    CHECK(submission.Append(4, 20, true));
    CHECK(submission.Append(3, 0, true));
    CHECK(submission.Append(5, 30, false));
    const auto before = Capture(clock);
    std::uint64_t programmeEnd = 107;
    std::uint32_t lastCommon = 9;
    CHECK(submission.Commit(false, clock, 200, programmeEnd, lastCommon));
    CHECK(Unchanged(clock, before));
    CHECK(programmeEnd == 107 && lastCommon == 9);
    CHECK(submission.Frames() == 12 && submission.Size() == 3);
    // A failed release ignores even an otherwise overflowing submission origin.
    CHECK(submission.Commit(false, clock, MaxFrame, programmeEnd, lastCommon));
    CHECK(Unchanged(clock, before));
    CHECK(programmeEnd == 107 && lastCommon == 9);
    CHECK(submission.Commit(true, clock, 200, programmeEnd, lastCommon));
    CHECK(programmeEnd == 207 && lastCommon == 0 && clock.Size() == 5);
    CHECK(Matches(clock.Read(200, 212), 200, 20, 204));
    CHECK(Matches(clock.Read(204, 212), 204, 0, 207));
    CHECK(Matches(clock.Read(207, 212), 207, 30, 212));
    return true;
}

bool TestResetIsolatesDiscardedAndEmptyPackets() {
    Submission submission;
    Clock clock;
    CHECK(submission.Prepare(12));
    CHECK(clock.Prepare(16));
    CHECK(clock.Add(0, 2));
    std::uint64_t programmeEnd = 42;
    std::uint32_t lastCommon = 2;
    CHECK(submission.Append(5, 31, true));
    CHECK(submission.Append(4, 44, false));
    CHECK(submission.Commit(false, clock, 100, programmeEnd, lastCommon));
    submission.Reset();
    CHECK(submission.Frames() == 0 && submission.Size() == 0);
    const auto emptyClock = Capture(clock);
    CHECK(submission.Commit(true, clock, 100, programmeEnd, lastCommon));
    CHECK(Unchanged(clock, emptyClock) && programmeEnd == 42 && lastCommon == 2);
    CHECK(submission.Append(2, 7, false));
    CHECK(submission.Commit(true, clock, 100, programmeEnd, lastCommon));
    CHECK(programmeEnd == 42 && lastCommon == 2);
    CHECK(clock.Size() == 2);
    CHECK(Matches(clock.Read(100, 102), 100, 7, 102));
    submission.Reset();
    CHECK(submission.Append(1, 6, true));
    CHECK(submission.Commit(true, clock, 102, programmeEnd, lastCommon));
    CHECK(programmeEnd == 103 && lastCommon == 6);
    CHECK(Matches(clock.Read(102, 103), 102, 6, 103));
    submission.Reset();
    const auto completedClock = Capture(clock);
    CHECK(submission.Commit(true, clock, MaxFrame, programmeEnd, lastCommon));
    CHECK(Unchanged(clock, completedClock) && programmeEnd == 103 && lastCommon == 6);
    return true;
}

bool TestCapacityFailureHasNoPartialCommit() {
    Submission submission;
    Clock clock;
    CHECK(submission.Prepare(8));
    CHECK(clock.Prepare(0));
    const auto capacity = clock.RemainingCapacity();
    CHECK(capacity >= 2 && capacity < 32);
    for (std::size_t index = 0; index + 1 < capacity; ++index)
        CHECK(clock.Add(index * 2, static_cast<std::uint32_t>(index + 1)));
    CHECK(clock.RemainingCapacity() == 1);
    CHECK(submission.Append(2, 70, true));
    CHECK(submission.Append(1, 80, true));
    const auto before = Capture(clock);
    std::uint64_t programmeEnd = 19;
    std::uint32_t lastCommon = 2;
    CHECK(!submission.Commit(true, clock, 100, programmeEnd, lastCommon));
    CHECK(Unchanged(clock, before));
    CHECK(programmeEnd == 19 && lastCommon == 2);
    CHECK(submission.Frames() == 3 && submission.Size() == 2);
    CHECK(submission.Commit(false, clock, 100, programmeEnd, lastCommon));
    CHECK(Unchanged(clock, before) && programmeEnd == 19 && lastCommon == 2);
    // Retiring the preceding boundary admits the entire unchanged packet.
    clock.ConfirmPlayed(99);
    CHECK(clock.RemainingCapacity() >= 2);
    CHECK(submission.Commit(true, clock, 100, programmeEnd, lastCommon));
    CHECK(programmeEnd == 103 && lastCommon == 80);
    CHECK(Matches(clock.Read(100, 103), 100, 70, 102));
    CHECK(Matches(clock.Read(102, 103), 102, 80, 103));
    Clock unprepared;
    const auto noStorage = Capture(unprepared);
    programmeEnd = 11;
    lastCommon = 4;
    CHECK(!submission.Commit(true, unprepared, 100, programmeEnd, lastCommon));
    CHECK(Unchanged(unprepared, noStorage) && programmeEnd == 11 && lastCommon == 4);
    return true;
}

bool TestOverflowAndOutOfOrderOriginsAreAtomic() {
    Submission submission;
    Clock clock;
    CHECK(submission.Prepare(4));
    CHECK(clock.Prepare(8));
    CHECK(clock.Add(0, 1));
    CHECK(clock.Add(20, 2));
    CHECK(submission.Append(2, 3, true));
    CHECK(submission.Append(2, 5, false));
    const auto before = Capture(clock);
    std::uint64_t programmeEnd = 24;
    std::uint32_t lastCommon = 2;
    CHECK(!submission.Commit(true, clock, MaxFrame - 3, programmeEnd, lastCommon));
    CHECK(Unchanged(clock, before) && programmeEnd == 24 && lastCommon == 2);
    CHECK(!submission.Commit(true, clock, 19, programmeEnd, lastCommon));
    CHECK(Unchanged(clock, before) && programmeEnd == 24 && lastCommon == 2);
    CHECK(submission.Commit(true, clock, MaxFrame - 4, programmeEnd, lastCommon));
    CHECK(programmeEnd == MaxFrame - 2 && lastCommon == 3);
    CHECK(Matches(clock.Read(MaxFrame - 5, MaxFrame), MaxFrame - 5, 2, MaxFrame - 4));
    CHECK(Matches(clock.Read(MaxFrame - 4, MaxFrame), MaxFrame - 4, 3, MaxFrame - 2));
    CHECK(Matches(clock.Read(MaxFrame - 2, MaxFrame), MaxFrame - 2, 5, MaxFrame));
    CHECK(Matches(clock.Read(MaxFrame, MaxFrame), MaxFrame, 5, MaxFrame));
    CHECK(Matches(clock.Read(MaxFrame, MaxFrame, true, programmeEnd, lastCommon), MaxFrame, 3, MaxFrame));
    return true;
}

bool TestEveryFrameBoundaryIncludingFrameOne() {
    Submission submission;
    Clock clock;
    constexpr std::size_t frames = 64;
    constexpr std::size_t realFrames = 56;
    constexpr std::uint64_t firstFrame = 48000;
    constexpr std::array<std::uint32_t, 4> common{{0, 3, 8, 1}};
    CHECK(submission.Prepare(frames));
    CHECK(clock.Prepare(frames));
    for (std::size_t index = 0; index < frames; ++index)
        CHECK(submission.Append(1, common[index % common.size()], index < realFrames));
    CHECK(submission.Frames() == frames && submission.Size() == frames);
    std::uint64_t programmeEnd = 0;
    std::uint32_t lastCommon = 0;
    CHECK(submission.Commit(true, clock, firstFrame, programmeEnd, lastCommon));
    CHECK(programmeEnd == firstFrame + realFrames && lastCommon == common[(realFrames - 1) % common.size()]);
    CHECK(clock.Size() == frames);
    for (std::size_t index = 0; index < frames; ++index)
        CHECK(Matches(clock.Read(firstFrame + index, firstFrame + frames),
            firstFrame + index, common[index % common.size()], firstFrame + index + 1));
    clock.Reset();
    submission.Reset();
    CHECK(submission.Append(1, 0, true));
    CHECK(submission.Append(1, 1, true));
    CHECK(submission.Append(1, 0, true));
    CHECK(submission.Commit(true, clock, 0, programmeEnd, lastCommon));
    // At 48 kHz, frame 1 rounds to 208 ticks and back to frame 0. Selection must stay in frames.
    CHECK(Matches(clock.Read(0, 3), 0, 0, 1));
    CHECK(Matches(clock.Read(1, 3), 1, 1, 2));
    CHECK(Matches(clock.Read(2, 3), 2, 0, 3));
    CHECK(programmeEnd == 3 && lastCommon == 0);
    return true;
}

bool TestCoalescingAndRejectedAppendPreserveProgramme() {
    Submission submission;
    Clock clock;
    CHECK(submission.Prepare(5));
    CHECK(clock.Prepare(8));
    CHECK(submission.Append(2, 4, true));
    CHECK(submission.Append(2, 4, false));
    CHECK(submission.Frames() == 4 && submission.Size() == 1);
    CHECK(!submission.Append(2, 97, true));
    CHECK(submission.Frames() == 4 && submission.Size() == 1);
    CHECK(submission.Append(0, 99, true));
    CHECK(submission.Frames() == 4 && submission.Size() == 1);
    CHECK(submission.Append(1, 9, false));
    CHECK(submission.Frames() == 5 && submission.Size() == 2);
    std::uint64_t programmeEnd = 0;
    std::uint32_t lastCommon = 0;
    CHECK(submission.Commit(true, clock, 200, programmeEnd, lastCommon));
    CHECK(programmeEnd == 202 && lastCommon == 4);
    CHECK(Matches(clock.Read(203, 205), 203, 4, 204));
    CHECK(Matches(clock.Read(204, 205), 204, 9, 205));
    return true;
}

bool TestFailedPreparePreservesPendingPacket() {
    Submission submission;
    Clock clock;
    CHECK(submission.Prepare(6));
    CHECK(clock.Prepare(16));
    CHECK(submission.Append(3, 8, true));
    CHECK(submission.Append(2, 9, false));
    CHECK(!submission.Prepare(MaxSize));
    CHECK(submission.Frames() == 5 && submission.Size() == 2);
    failNextAllocation = true;
    const auto prepared = submission.Prepare(12);
    const auto failureWasConsumed = !failNextAllocation;
    failNextAllocation = false;
    CHECK(!prepared && failureWasConsumed);
    CHECK(submission.Frames() == 5 && submission.Size() == 2);
    CHECK(submission.Append(1, 9, false));
    CHECK(!submission.Append(1, 10, true));
    std::uint64_t programmeEnd = 0;
    std::uint32_t lastCommon = 0;
    CHECK(submission.Commit(true, clock, 1000, programmeEnd, lastCommon));
    CHECK(programmeEnd == 1003 && lastCommon == 8);
    CHECK(Matches(clock.Read(1000, 1006), 1000, 8, 1003));
    CHECK(Matches(clock.Read(1003, 1006), 1003, 9, 1006));
    CHECK(submission.Prepare(2));
    CHECK(submission.Frames() == 0 && submission.Size() == 0);
    CHECK(submission.Append(2, 77, false));
    CHECK(!submission.Append(1, 77, false));
    CHECK(submission.Commit(true, clock, 1006, programmeEnd, lastCommon));
    CHECK(programmeEnd == 1003 && lastCommon == 8);
    CHECK(Matches(clock.Read(1006, 1008), 1006, 77, 1008));
    return true;
}

bool TestRealtimeOperationsNeverAllocate() {
    Submission submission;
    Clock clock;
    Clock unprepared;
    CHECK(submission.Prepare(8));
    CHECK(clock.Prepare(16));
    CHECK(clock.Add(0, 0));
    const auto capacity = clock.RemainingCapacity() + clock.Size();
    const auto allocationsBefore = allocationCount;
    std::uint64_t submitted = 1000;
    std::uint64_t programmeEnd = 999;
    std::uint32_t lastCommon = 0;
    bool operationsOk = true;
    std::size_t releases = 0;
    std::size_t discarded = 0;
    trackAllocations = true;
    for (std::uint64_t packet = 0; packet < 4096; ++packet) {
        clock.ConfirmPlayed(submitted - 8);
        submission.Reset();
        for (std::uint64_t frame = 0; frame < 8; ++frame) {
            const auto common = static_cast<std::uint32_t>((packet + frame) % 13 + 1);
            if (!submission.Append(1, common, frame < 6)) operationsOk = false;
        }
        if (submission.Frames() != 8 || submission.Size() != 8) operationsOk = false;
        if (submission.Append(1, 99, true) || !submission.Append(0, 99, true)) operationsOk = false;
        const auto oldEnd = programmeEnd;
        const auto oldCommon = lastCommon;
        const auto oldSize = clock.Size();
        const auto releaseSucceeded = packet % 5 != 0;
        if (!submission.Commit(releaseSucceeded, clock, submitted, programmeEnd, lastCommon)) operationsOk = false;
        if (!releaseSucceeded) {
            ++discarded;
            if (programmeEnd != oldEnd || lastCommon != oldCommon || clock.Size() != oldSize) operationsOk = false;
        } else {
            ++releases;
            if (programmeEnd != submitted + 6 || lastCommon != (packet + 5) % 13 + 1) operationsOk = false;
            for (std::uint64_t frame = 0; frame < 8; ++frame) {
                const auto common = static_cast<std::uint32_t>((packet + frame) % 13 + 1);
                if (!Matches(clock.Read(submitted + frame, submitted + 8),
                    submitted + frame, common, submitted + frame + 1)) operationsOk = false;
            }
            submitted += 8;
        }
        if (clock.Size() > capacity || clock.Size() + clock.RemainingCapacity() != capacity) operationsOk = false;
    }
    submission.Reset();
    clock.Reset();
    if (submission.Frames() != 0 || submission.Size() != 0 || clock.Size() != 0) operationsOk = false;
    if (!submission.Append(8, 4, true)) operationsOk = false;
    const auto oldEnd = programmeEnd;
    const auto oldCommon = lastCommon;
    if (submission.Commit(true, unprepared, 0, programmeEnd, lastCommon)) operationsOk = false;
    if (submission.Commit(true, clock, MaxFrame, programmeEnd, lastCommon)) operationsOk = false;
    if (!submission.Commit(false, clock, MaxFrame, programmeEnd, lastCommon)) operationsOk = false;
    if (programmeEnd != oldEnd || lastCommon != oldCommon || clock.Size() != 0) operationsOk = false;
    trackAllocations = false;
    CHECK(operationsOk);
    CHECK(releases == 3276 && discarded == 820);
    CHECK(allocationCount == allocationsBefore);
    std::printf("  realtime: %zu released, %zu discarded packets, %zu allocations\n",
        releases, discarded, allocationCount - allocationsBefore);
    return true;
}
}

int main() {
    struct Test final { const char* name; bool (*run)(); };
    const std::array<Test, 12> tests{{
        {"unprepared and zero-capacity submission", TestUnpreparedAndZeroCapacity},
        {"programme, gap, common boundaries and nonzero origin", TestProgrammeGapAndNonzeroOrigin},
        {"logical gap remains last programme boundary", TestGapIsTheLastProgrammeBoundary},
        {"mixed and tail-only packets preserve programme EOF", TestTailDoesNotAdvanceProgrammeEnd},
        {"failed ReleaseBuffer publishes no clock or receipt", TestFailedReleasePublishesNothing},
        {"Reset isolates discarded and empty packets", TestResetIsolatesDiscardedAndEmptyPackets},
        {"capacity rejection has no partial commit", TestCapacityFailureHasNoPartialCommit},
        {"overflow and out-of-order origins are atomic", TestOverflowAndOutOfOrderOriginsAreAtomic},
        {"every-frame boundaries including 48 kHz frame one", TestEveryFrameBoundaryIncludingFrameOne},
        {"coalescing, zero frames and rejected Append", TestCoalescingAndRejectedAppendPreserveProgramme},
        {"failed Prepare preserves pending packet", TestFailedPreparePreservesPendingPacket},
        {"bounded realtime operations allocate nothing", TestRealtimeOperationsNeverAllocate}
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
    std::printf("MonitorPlaybackSubmissionTests: %zu/%zu groups passed, %zu checks\n",
        passed, tests.size(), checks);
    return passed == tests.size() ? 0 : 1;
}
