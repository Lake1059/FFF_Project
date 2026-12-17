#define NOMINMAX
#include <windows.h>

#include "3FP/Api/FFF.Player.Api.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t kSampleRate = 48000;
constexpr std::uint32_t kChannels = 2;
constexpr std::uint32_t kBitsPerSample = 16;
constexpr std::uint32_t kDurationSeconds = 30;
constexpr std::int64_t kTicksPerMillisecond = 10000;
constexpr std::int64_t kOneSecond = 10'000'000;
constexpr std::int64_t kPositionTolerance = 400 * kTicksPerMillisecond;

void AppendU16(std::vector<std::uint8_t>& bytes, const std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value));
    bytes.push_back(static_cast<std::uint8_t>(value >> 8));
}

void AppendU32(std::vector<std::uint8_t>& bytes, const std::uint32_t value) {
    AppendU16(bytes, static_cast<std::uint16_t>(value));
    AppendU16(bytes, static_cast<std::uint16_t>(value >> 16));
}

void AppendFourCc(std::vector<std::uint8_t>& bytes, const char* const value) {
    for (int index = 0; index < 4; ++index)
        bytes.push_back(static_cast<std::uint8_t>(value[index]));
}

std::vector<std::uint8_t> MakePcmWave() {
    constexpr std::uint32_t bytesPerSample = kBitsPerSample / 8;
    constexpr std::uint32_t blockAlign = kChannels * bytesPerSample;
    constexpr std::uint32_t dataBytes = kSampleRate * kDurationSeconds * blockAlign;
    constexpr std::uint32_t byteRate = kSampleRate * blockAlign;

    std::vector<std::uint8_t> bytes;
    bytes.reserve(44u + dataBytes);
    AppendFourCc(bytes, "RIFF");
    AppendU32(bytes, 36u + dataBytes);
    AppendFourCc(bytes, "WAVE");
    AppendFourCc(bytes, "fmt ");
    AppendU32(bytes, 16);
    AppendU16(bytes, 1); // WAVE_FORMAT_PCM
    AppendU16(bytes, kChannels);
    AppendU32(bytes, kSampleRate);
    AppendU32(bytes, byteRate);
    AppendU16(bytes, static_cast<std::uint16_t>(blockAlign));
    AppendU16(bytes, static_cast<std::uint16_t>(kBitsPerSample));
    AppendFourCc(bytes, "data");
    AppendU32(bytes, dataBytes);

    constexpr double kToneHz = 1000.0;
    constexpr double kAmplitude = 8000.0;
    constexpr double kTwoPi = 6.28318530717958647692;
    for (std::uint32_t frame = 0; frame < kSampleRate * kDurationSeconds; ++frame) {
        const double phase = kTwoPi * kToneHz * frame / kSampleRate;
        const auto sample = static_cast<std::int16_t>(std::lround(kAmplitude * std::sin(phase)));
        const auto pcm = static_cast<std::uint16_t>(sample);
        AppendU16(bytes, pcm);
        AppendU16(bytes, pcm);
    }
    return bytes;
}

bool ToUtf8(const std::wstring& wide, std::string& utf8) {
    const int required = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
        wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (required <= 1) return false;
    std::string buffer(static_cast<std::size_t>(required), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.c_str(), -1,
        buffer.data(), required, nullptr, nullptr) != required) {
        utf8.clear();
        return false;
    }
    buffer.resize(static_cast<std::size_t>(required - 1));
    utf8 = std::move(buffer);
    return true;
}

class TempWave final {
public:
    ~TempWave() {
        if (!path_.empty()) DeleteFileW(path_.c_str());
    }

    bool Create(std::string& pathUtf8) {
        wchar_t tempDirectory[MAX_PATH]{};
        const DWORD directoryLength = GetTempPathW(MAX_PATH, tempDirectory);
        if (directoryLength == 0 || directoryLength >= MAX_PATH) {
            std::fprintf(stderr, "GetTempPathW failed: %lu\n", GetLastError());
            return false;
        }

        wchar_t tempName[MAX_PATH]{};
        if (GetTempFileNameW(tempDirectory, L"3ad", 0, tempName) == 0) {
            std::fprintf(stderr, "GetTempFileNameW failed: %lu\n", GetLastError());
            return false;
        }
        auto wavePath = std::filesystem::path(tempName);
        wavePath.replace_extension(L".wav");
        if (!MoveFileW(tempName, wavePath.c_str())) {
            const DWORD error = GetLastError();
            DeleteFileW(tempName);
            std::fprintf(stderr, "MoveFileW temporary WAV failed: %lu\n", error);
            return false;
        }
        path_ = wavePath.wstring();

        const auto bytes = MakePcmWave();
        HANDLE file = CreateFileW(path_.c_str(), GENERIC_WRITE, 0, nullptr,
            TRUNCATE_EXISTING, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "CreateFileW WAV failed: %lu\n", GetLastError());
            return false;
        }
        DWORD written = 0;
        const BOOL writeOk = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()),
            &written, nullptr);
        const DWORD writeError = writeOk ? ERROR_SUCCESS : GetLastError();
        CloseHandle(file);
        if (!writeOk || written != bytes.size()) {
            std::fprintf(stderr, "WriteFile WAV failed: error=%lu written=%lu expected=%zu\n",
                writeError, written, bytes.size());
            return false;
        }
        if (!ToUtf8(path_, pathUtf8)) {
            std::fprintf(stderr, "Could not convert temporary WAV path to UTF-8\n");
            return false;
        }
        return true;
    }

private:
    std::wstring path_;
};

class Player final {
public:
    ~Player() {
        if (handle_ != nullptr) {
            (void)FFF3FP_Close(handle_);
            (void)FFF3FP_Destroy(handle_);
        }
    }

    FFFResult Create() {
        FFF3FPConfiguration config{};
        config.size = sizeof(config);
        config.version = 20;
        config.decodeMode = FFF3FPDecodeMode::Cpu;
        config.colorMode = FFF3FPColorMode::MapToSdr;
        config.sdrPeakNits = 100.0f;
        config.hdrPeakNits = 1000.0f;
        config.sdrPaperWhiteNits = 100.0f;
        config.preferredAdapterIndex = -1;
        return FFF3FP_Create(&config, &handle_);
    }

    FFF3FPHandle Get() const { return handle_; }

private:
    FFF3FPHandle handle_ = nullptr;
};

bool ReadSnapshot(FFF3FPHandle player, FFF3FPSnapshot& snapshot, const char* const where) {
    snapshot = {};
    snapshot.size = sizeof(snapshot);
    snapshot.version = 25;
    const auto result = FFF3FP_GetSnapshot(player, &snapshot);
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "%s: FFF3FP_GetSnapshot failed: %d\n",
            where, static_cast<int>(result));
        return false;
    }
    return true;
}

bool WaitForState(FFF3FPHandle player, const FFF3FPState wanted, const int timeoutMs) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < deadline) {
        FFF3FPSnapshot snapshot{};
        if (!ReadSnapshot(player, snapshot, "wait-state")) return false;
        if (snapshot.state == wanted) return true;
        if (snapshot.state == FFF3FPState::Failed) {
            std::fprintf(stderr, "player entered Failed while waiting for state %u\n",
                static_cast<unsigned>(wanted));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::fprintf(stderr, "timed out waiting for player state %u\n",
        static_cast<unsigned>(wanted));
    return false;
}

bool WaitForPosition(FFF3FPHandle player, const std::int64_t target100ns,
    const int timeoutMs, FFF3FPSnapshot& reached) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < deadline) {
        FFF3FPSnapshot snapshot{};
        if (!ReadSnapshot(player, snapshot, "wait-position")) return false;
        if (snapshot.state == FFF3FPState::Failed || snapshot.state == FFF3FPState::Ended) {
            std::fprintf(stderr, "playback stopped at position=%lld before target=%lld\n",
                static_cast<long long>(snapshot.position100ns),
                static_cast<long long>(target100ns));
            return false;
        }
        if (snapshot.position100ns >= target100ns) {
            reached = snapshot;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::fprintf(stderr, "timed out waiting for media position >= %lld\n",
        static_cast<long long>(target100ns));
    return false;
}

bool ChangeDelayAndVerify(FFF3FPHandle player, const std::int64_t delay100ns,
    const char* const label) {
    FFF3FPSnapshot before{};
    if (!ReadSnapshot(player, before, "before-delay-change")) return false;
    const auto baselineTime = Clock::now();

    // Let the audio clock move beyond the last published snapshot. This makes a
    // re-seek to that stale snapshot observable while leaving 400 ms of jitter room.
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    const auto setResult = FFF3FP_SetAudioDelay(player, delay100ns);
    if (setResult != FFFResult::Success) {
        std::fprintf(stderr, "%s: FFF3FP_SetAudioDelay(%lld) failed: %d\n", label,
            static_cast<long long>(delay100ns), static_cast<int>(setResult));
        return false;
    }

    const auto deadline = Clock::now() + std::chrono::seconds(3);
    FFF3FPSnapshot after{};
    bool generationAdvanced = false;
    while (Clock::now() < deadline) {
        if (!ReadSnapshot(player, after, "wait-delay-generation")) return false;
        if (after.state == FFF3FPState::Failed || after.state == FFF3FPState::Ended) {
            std::fprintf(stderr, "%s: playback stopped during delay change\n", label);
            return false;
        }
        if (after.timelineGeneration > before.timelineGeneration) {
            generationAdvanced = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!generationAdvanced) {
        std::fprintf(stderr, "%s: timelineGeneration did not increase from %llu\n", label,
            static_cast<unsigned long long>(before.timelineGeneration));
        return false;
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - baselineTime).count() / 100;
    const auto minimumPosition = before.position100ns + elapsed - kPositionTolerance;
    if (after.position100ns < minimumPosition) {
        std::fprintf(stderr,
            "%s: position regressed to stale snapshot: before=%lld after=%lld minimum=%lld "
            "generation=%llu->%llu\n",
            label, static_cast<long long>(before.position100ns),
            static_cast<long long>(after.position100ns), static_cast<long long>(minimumPosition),
            static_cast<unsigned long long>(before.timelineGeneration),
            static_cast<unsigned long long>(after.timelineGeneration));
        return false;
    }

    FFF3FPSnapshot progressed{};
    const auto progressTarget = after.position100ns + 200 * kTicksPerMillisecond;
    if (!WaitForPosition(player, progressTarget, 2500, progressed)) {
        std::fprintf(stderr, "%s: position did not continue advancing after delay change\n", label);
        return false;
    }
    std::printf("delay=%s position=%lld->%lld generation=%llu->%llu\n", label,
        static_cast<long long>(before.position100ns),
        static_cast<long long>(progressed.position100ns),
        static_cast<unsigned long long>(before.timelineGeneration),
        static_cast<unsigned long long>(progressed.timelineGeneration));
    return true;
}

bool WaitForTimelineSnapshot(FFF3FPHandle player, const std::uint64_t previousGeneration,
    const FFF3FPState expectedState, const bool externalAudio,
    const std::int64_t externalOffset100ns, const bool checkAudioDelay,
    const std::int64_t audioDelay100ns, const int timeoutMs,
    FFF3FPSnapshot& reached, const char* const label) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < deadline) {
        FFF3FPSnapshot snapshot{};
        if (!ReadSnapshot(player, snapshot, label)) return false;
        if (snapshot.state == FFF3FPState::Failed || snapshot.state == FFF3FPState::Ended) {
            std::fprintf(stderr, "%s: playback stopped while waiting for timeline update\n", label);
            return false;
        }
        if (snapshot.timelineGeneration > previousGeneration &&
            snapshot.state == expectedState &&
            snapshot.isExternalAudio == static_cast<std::uint32_t>(externalAudio) &&
            snapshot.externalAudioOffset100ns == externalOffset100ns &&
            (!checkAudioDelay || snapshot.audioDelay100ns == audioDelay100ns)) {
            reached = snapshot;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::fprintf(stderr,
        "%s: timed out waiting for generation>%llu state=%u external=%u offset=%lld%s\n",
        label, static_cast<unsigned long long>(previousGeneration),
        static_cast<unsigned>(expectedState), static_cast<unsigned>(externalAudio),
        static_cast<long long>(externalOffset100ns),
        checkAudioDelay ? " and audio delay" : "");
    return false;
}

bool VerifyPositionContinuity(const FFF3FPSnapshot& before, const FFF3FPSnapshot& after,
    const Clock::time_point baselineTime, const char* const label) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now() - baselineTime).count() / 100;
    const auto minimumPosition = before.position100ns + elapsed - kPositionTolerance;
    if (after.position100ns < minimumPosition) {
        std::fprintf(stderr,
            "%s: position regressed during audio mutation: before=%lld after=%lld minimum=%lld "
            "generation=%llu->%llu\n",
            label, static_cast<long long>(before.position100ns),
            static_cast<long long>(after.position100ns), static_cast<long long>(minimumPosition),
            static_cast<unsigned long long>(before.timelineGeneration),
            static_cast<unsigned long long>(after.timelineGeneration));
        return false;
    }
    return true;
}

template<typename Action>
bool ChangeExternalAudioWhilePlayingAndVerify(FFF3FPHandle player, Action action,
    const bool externalAudio, const std::int64_t externalOffset100ns,
    const char* const label) {
    FFF3FPSnapshot before{};
    if (!ReadSnapshot(player, before, "before-external-audio-change")) return false;
    if (before.state != FFF3FPState::Playing) {
        std::fprintf(stderr, "%s: expected Playing before change, got state=%u\n", label,
            static_cast<unsigned>(before.state));
        return false;
    }
    const auto baselineTime = Clock::now();
    // Make a rewind to the last published audio-only snapshot observable.
    std::this_thread::sleep_for(std::chrono::milliseconds(600));

    const auto result = action();
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "%s: API call failed: %d\n", label, static_cast<int>(result));
        return false;
    }

    FFF3FPSnapshot after{};
    if (!WaitForTimelineSnapshot(player, before.timelineGeneration, FFF3FPState::Playing,
        externalAudio, externalOffset100ns, false, 0, 5000, after, label)) return false;
    if (!VerifyPositionContinuity(before, after, baselineTime, label)) return false;

    FFF3FPSnapshot progressed{};
    if (!WaitForPosition(player, after.position100ns + 200 * kTicksPerMillisecond,
        2500, progressed)) {
        std::fprintf(stderr, "%s: position did not continue advancing\n", label);
        return false;
    }
    std::printf("%s position=%lld->%lld generation=%llu->%llu external=%u offset=%lld\n",
        label, static_cast<long long>(before.position100ns),
        static_cast<long long>(progressed.position100ns),
        static_cast<unsigned long long>(before.timelineGeneration),
        static_cast<unsigned long long>(progressed.timelineGeneration),
        progressed.isExternalAudio,
        static_cast<long long>(progressed.externalAudioOffset100ns));
    return true;
}

bool VerifyPausedPosition(FFF3FPHandle player, const std::int64_t expectedPosition100ns,
    const char* const label) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(300);
    while (Clock::now() < deadline) {
        FFF3FPSnapshot snapshot{};
        if (!ReadSnapshot(player, snapshot, label)) return false;
        if (snapshot.state != FFF3FPState::Paused) {
            std::fprintf(stderr, "%s: paused operation changed state to %u\n", label,
                static_cast<unsigned>(snapshot.state));
            return false;
        }
        const auto drift = snapshot.position100ns - expectedPosition100ns;
        if (drift > kPositionTolerance || drift < -kPositionTolerance) {
            std::fprintf(stderr, "%s: paused position drifted: expected=%lld actual=%lld\n",
                label, static_cast<long long>(expectedPosition100ns),
                static_cast<long long>(snapshot.position100ns));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}
} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);

    TempWave fixture;
    std::string pathUtf8;
    if (!fixture.Create(pathUtf8)) return 1;
    std::printf("fixture ready: %s\n", pathUtf8.c_str());

    Player player;
    const auto createResult = player.Create();
    if (createResult != FFFResult::Success || player.Get() == nullptr) {
        std::fprintf(stderr, "FFF3FP_Create failed: %d\n", static_cast<int>(createResult));
        return 1;
    }
    std::printf("player created\n");

    auto result = FFF3FP_Open(player.Get(), pathUtf8.c_str());
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "FFF3FP_Open failed: %d\n", static_cast<int>(result));
        return 1;
    }
    std::printf("open queued\n");
    if (!WaitForState(player.Get(), FFF3FPState::Ready, 10000)) return 1;
    std::printf("player ready\n");

    result = FFF3FP_Play(player.Get());
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "FFF3FP_Play failed: %d\n", static_cast<int>(result));
        return 1;
    }
    std::printf("play queued\n");
    if (!WaitForState(player.Get(), FFF3FPState::Playing, 3000)) return 1;

    FFF3FPSnapshot playing{};
    if (!WaitForPosition(player.Get(), kOneSecond, 10000, playing)) return 1;
    std::printf("playback passed 1s: position=%lld generation=%llu\n",
        static_cast<long long>(playing.position100ns),
        static_cast<unsigned long long>(playing.timelineGeneration));

    if (!ChangeDelayAndVerify(player.Get(), -180 * kTicksPerMillisecond, "minus-180ms"))
        return 1;
    if (!ChangeDelayAndVerify(player.Get(), -170 * kTicksPerMillisecond, "minus-170ms"))
        return 1;

    constexpr std::int64_t firstExternalOffset = 120 * kTicksPerMillisecond;
    constexpr std::int64_t replacementExternalOffset = -80 * kTicksPerMillisecond;
    constexpr std::int64_t firstChangedOffset = -30 * kTicksPerMillisecond;
    constexpr std::int64_t secondChangedOffset = 15 * kTicksPerMillisecond;
    const auto handle = player.Get();
    if (!ChangeExternalAudioWhilePlayingAndVerify(handle,
        [handle, &pathUtf8, firstExternalOffset] {
            return FFF3FP_LoadExternalAudio(handle, pathUtf8.c_str(), -1,
                firstExternalOffset);
        }, true, firstExternalOffset, "load-external-audio")) return 1;
    if (!ChangeExternalAudioWhilePlayingAndVerify(handle,
        [handle, &pathUtf8, replacementExternalOffset] {
            return FFF3FP_LoadExternalAudio(handle, pathUtf8.c_str(), -1,
                replacementExternalOffset);
        }, true, replacementExternalOffset, "replace-external-audio")) return 1;
    if (!ChangeExternalAudioWhilePlayingAndVerify(handle,
        [handle, firstChangedOffset] {
            return FFF3FP_SetExternalAudioOffset(handle, firstChangedOffset);
        },
        true, firstChangedOffset, "external-offset-minus-30ms")) return 1;
    if (!ChangeExternalAudioWhilePlayingAndVerify(handle,
        [handle, secondChangedOffset] {
            return FFF3FP_SetExternalAudioOffset(handle, secondChangedOffset);
        },
        true, secondChangedOffset, "external-offset-plus-15ms")) return 1;

    result = FFF3FP_Pause(handle);
    if (result != FFFResult::Success || !WaitForState(handle, FFF3FPState::Paused, 3000)) {
        std::fprintf(stderr, "FFF3FP_Pause failed or playback did not pause: %d\n",
            static_cast<int>(result));
        return 1;
    }
    FFF3FPSnapshot paused{};
    if (!ReadSnapshot(handle, paused, "before-paused-audio-changes")) return 1;
    if (paused.state != FFF3FPState::Paused) {
        std::fprintf(stderr, "expected Paused before setters, got state=%u\n",
            static_cast<unsigned>(paused.state));
        return 1;
    }

    constexpr std::int64_t pausedExternalOffset = -125 * kTicksPerMillisecond;
    result = FFF3FP_SetExternalAudioOffset(handle, pausedExternalOffset);
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "SetExternalAudioOffset while paused failed: %d\n",
            static_cast<int>(result));
        return 1;
    }
    FFF3FPSnapshot pausedOffset{};
    if (!WaitForTimelineSnapshot(handle, paused.timelineGeneration, FFF3FPState::Paused,
        true, pausedExternalOffset, false, 0, 3000, pausedOffset,
        "paused-external-offset")) return 1;
    if (!VerifyPausedPosition(handle, paused.position100ns, "paused-external-offset")) return 1;

    constexpr std::int64_t pausedAudioDelay = -140 * kTicksPerMillisecond;
    result = FFF3FP_SetAudioDelay(handle, pausedAudioDelay);
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "SetAudioDelay while paused failed: %d\n", static_cast<int>(result));
        return 1;
    }
    FFF3FPSnapshot pausedDelay{};
    if (!WaitForTimelineSnapshot(handle, pausedOffset.timelineGeneration,
        FFF3FPState::Paused, true, pausedExternalOffset, true, pausedAudioDelay,
        3000, pausedDelay, "paused-internal-audio-delay")) return 1;
    if (!VerifyPausedPosition(handle, paused.position100ns, "paused-internal-audio-delay"))
        return 1;

    result = FFF3FP_Play(handle);
    if (result != FFFResult::Success || !WaitForState(handle, FFF3FPState::Playing, 3000)) {
        std::fprintf(stderr, "FFF3FP_Play after paused setters failed: %d\n",
            static_cast<int>(result));
        return 1;
    }
    FFF3FPSnapshot resumed{};
    if (!WaitForPosition(handle, paused.position100ns + 200 * kTicksPerMillisecond,
        3000, resumed)) return 1;
    if (resumed.isExternalAudio != 1 ||
        resumed.externalAudioOffset100ns != pausedExternalOffset ||
        resumed.audioDelay100ns != pausedAudioDelay) {
        std::fprintf(stderr,
            "resume lost audio settings: external=%u offset=%lld delay=%lld\n",
            resumed.isExternalAudio, static_cast<long long>(resumed.externalAudioOffset100ns),
            static_cast<long long>(resumed.audioDelay100ns));
        return 1;
    }

    if (!ChangeExternalAudioWhilePlayingAndVerify(handle,
        [handle] { return FFF3FP_ClearExternalAudio(handle); },
        false, 0, "clear-external-audio")) return 1;

    std::printf("PASS audio delay and external-track changes preserve playback position and pause state\n");
    return 0;
}
