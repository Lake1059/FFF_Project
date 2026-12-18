// SPDX-FileCopyrightText: 2026 1059 Studio
// SPDX-License-Identifier: MIT

// memory_pause suite: a real session opened on the local AVC fixture, sampled
// through ready / playing / paused / paused_hold / resumed / resumed_hold. The
// paused-hold window must not leak private bytes or handles, and resuming must
// keep producing frames.
#include "3FP/Api/FFF.Player.Api.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <windows.h>
#include <psapi.h>

using Clock = std::chrono::steady_clock;
using Millis = std::chrono::milliseconds;

namespace {

constexpr std::uint64_t kPauseHoldBudgetBytes = 8ull * 1024 * 1024; // 8 MiB

struct MemSample {
    std::size_t privateBytes = 0;
    std::size_t workingSetBytes = 0;
    std::uint32_t handles = 0;
};

MemSample SampleProcess() {
    MemSample sample{};
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))) {
        sample.privateBytes = counters.PrivateUsage;
        sample.workingSetBytes = counters.WorkingSetSize;
    }
    DWORD handles = 0;
    if (GetProcessHandleCount(GetCurrentProcess(), &handles)) sample.handles = handles;
    return sample;
}

void PrintSample(const char* label, const MemSample& sample) {
    std::printf("sample=%s private=%zu workingSet=%zu handles=%u\n", label,
        sample.privateBytes, sample.workingSetBytes, sample.handles);
}

std::string ExeDirectoryUtf8() {
    wchar_t exePath[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return ".";
    std::wstring wide(exePath, length);
    const auto slash = wide.find_last_of(L"\\/");
    const std::wstring dir = slash == std::wstring::npos ? L"." : wide.substr(0, slash);
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return ".";
    std::string result(bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, dir.c_str(), -1, result.data(), bytes, nullptr, nullptr);
    if (!result.empty() && result.back() == '\0') result.pop_back();
    return result;
}

std::string LocalFixturePath() {
    return ExeDirectoryUtf8() + "\\..\\assets\\slow-test.mp4";
}

bool Snapshot(FFF3FPHandle player, FFF3FPSnapshot& snapshot) {
    snapshot = {};
    snapshot.size = sizeof(snapshot);
    snapshot.version = FFF3FP_SNAPSHOT_VERSION;
    return FFF3FP_GetSnapshot(player, &snapshot) == FFFResult::Success;
}

bool WaitState(FFF3FPHandle player, FFF3FPState wanted, int timeoutMs) {
    const auto deadline = Clock::now() + Millis(timeoutMs);
    while (Clock::now() < deadline) {
        FFF3FPSnapshot snapshot{};
        if (!Snapshot(player, snapshot)) return false;
        if (snapshot.state == wanted) return true;
        if (snapshot.state == FFF3FPState::Failed) return false;
        std::this_thread::sleep_for(Millis(10));
    }
    return false;
}

void __cdecl OnPlayerEvent(void*, FFF3FPEvent, const char*) {}

} // namespace

int main() {
    FFF3FPConfiguration config{};
    config.size = sizeof(config);
    config.version = 20;
    config.decodeMode = FFF3FPDecodeMode::Cpu;
    config.colorMode = FFF3FPColorMode::MapToSdr;
    config.sdrPeakNits = 100.0f;
    config.hdrPeakNits = 1000.0f;
    config.sdrPaperWhiteNits = 100.0f;
    config.preferredAdapterIndex = -1;
    config.eventCallback = OnPlayerEvent;
    config.eventCallbackContext = nullptr;

    FFF3FPHandle player = nullptr;
    if (FFF3FP_Create(&config, &player) != FFFResult::Success || player == nullptr) {
        std::printf("FAIL create\n");
        return 1;
    }

    const std::string fixture = LocalFixturePath();
    int failures = 0;
    std::int64_t openMs = -1;
    std::int64_t pauseMs = -1;
    std::int64_t resumeMs = -1;
    std::uint64_t presentedAtPause = 0;
    std::uint64_t presentedAtResume = 0;

    MemSample readySample{};
    MemSample playingSample{};
    MemSample pausedSample{};
    MemSample pausedHoldSample{};
    MemSample resumedSample{};
    MemSample resumedHoldSample{};

    do {
        const auto openStart = Clock::now();
        if (FFF3FP_Open(player, fixture.c_str()) != FFFResult::Success ||
            !WaitState(player, FFF3FPState::Ready, 15000)) {
            std::printf("FAIL open fixture=%s\n", fixture.c_str());
            ++failures;
            break;
        }
        openMs = std::chrono::duration_cast<Millis>(Clock::now() - openStart).count();
        readySample = SampleProcess();
        PrintSample("ready", readySample);

        if (FFF3FP_Play(player) != FFFResult::Success ||
            !WaitState(player, FFF3FPState::Playing, 10000)) {
            std::printf("FAIL play\n");
            ++failures;
            break;
        }
        std::this_thread::sleep_for(Millis(500));
        playingSample = SampleProcess();
        PrintSample("playing", playingSample);

        const auto pauseStart = Clock::now();
        if (FFF3FP_Pause(player) != FFFResult::Success ||
            !WaitState(player, FFF3FPState::Paused, 10000)) {
            std::printf("FAIL pause\n");
            ++failures;
            break;
        }
        pauseMs = std::chrono::duration_cast<Millis>(Clock::now() - pauseStart).count();
        FFF3FPSnapshot pausedSnapshot{};
        Snapshot(player, pausedSnapshot);
        presentedAtPause = pausedSnapshot.presentedVideoFrames;
        pausedSample = SampleProcess();
        PrintSample("paused", pausedSample);

        // Hold the paused state: no decoder/pump work should accumulate memory
        // or handles here.
        std::this_thread::sleep_for(Millis(1500));
        pausedHoldSample = SampleProcess();
        PrintSample("paused_hold", pausedHoldSample);

        const auto resumeStart = Clock::now();
        if (FFF3FP_Play(player) != FFFResult::Success ||
            !WaitState(player, FFF3FPState::Playing, 10000)) {
            std::printf("FAIL resume\n");
            ++failures;
            break;
        }
        resumeMs = std::chrono::duration_cast<Millis>(Clock::now() - resumeStart).count();
        resumedSample = SampleProcess();
        PrintSample("resumed", resumedSample);

        std::this_thread::sleep_for(Millis(1500));
        resumedHoldSample = SampleProcess();
        PrintSample("resumed_hold", resumedHoldSample);

        FFF3FPSnapshot resumedSnapshot{};
        Snapshot(player, resumedSnapshot);
        presentedAtResume = resumedSnapshot.presentedVideoFrames;

        // Threshold: paused hold must not grow private bytes past the 8 MiB budget
        // and must not leak handles.
        const std::int64_t privateGrew = static_cast<std::int64_t>(pausedHoldSample.privateBytes) -
            static_cast<std::int64_t>(pausedSample.privateBytes);
        const std::int64_t handlesGrew = static_cast<std::int64_t>(pausedHoldSample.handles) -
            static_cast<std::int64_t>(pausedSample.handles);
        std::printf("pauseHold privateDelta=%lld bytes handleDelta=%lld\n",
            static_cast<long long>(privateGrew), static_cast<long long>(handlesGrew));
        if (privateGrew > static_cast<std::int64_t>(kPauseHoldBudgetBytes)) {
            std::printf("FAIL paused hold grew %lld private bytes (> %llu)\n",
                static_cast<long long>(privateGrew),
                static_cast<unsigned long long>(kPauseHoldBudgetBytes));
            ++failures;
        }
        if (handlesGrew > 0) {
            std::printf("FAIL paused hold leaked %lld handle(s)\n",
                static_cast<long long>(handlesGrew));
            ++failures;
        }
        if (presentedAtResume <= presentedAtPause) {
            std::printf("FAIL resumed did not produce more frames: pause=%llu resume=%llu\n",
                static_cast<unsigned long long>(presentedAtPause),
                static_cast<unsigned long long>(presentedAtResume));
            ++failures;
        }
    } while (false);

    std::printf("RESULT openMs=%lld pauseMs=%lld resumeMs=%lld framesPause=%llu framesResume=%llu\n",
        static_cast<long long>(openMs), static_cast<long long>(pauseMs),
        static_cast<long long>(resumeMs), static_cast<unsigned long long>(presentedAtPause),
        static_cast<unsigned long long>(presentedAtResume));

    FFF3FP_Close(player);
    FFF3FP_Destroy(player);

    if (failures != 0) {
        std::printf("FAIL memory pause: %d assertion(s)\n", failures);
        return 1;
    }
    std::printf("PASS memory pause no growth in paused hold\n");
    return 0;
}
