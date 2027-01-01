#define NOMINMAX
#include <windows.h>

#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Api/FFF.Player.AudioTap.h"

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
constexpr std::uint32_t kTapRingCapacityBytes = 8u * 1024u * 1024u;
constexpr std::uint32_t kTapReadCapacityBytes = 2u * 1024u * 1024u;
constexpr std::uint32_t kMarkerRadiusSamples = 720; // 30 ms window centred on each second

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
        // Each whole second carries a short, louder burst whose level encodes the
        // second modulo five. The tap regression decodes this marker from the
        // payload to prove its timestamp still identifies the source sample even
        // while playback rate or renderer delay changes.
        const auto markerSecond = (static_cast<std::int64_t>(frame) + kSampleRate / 2) /
            kSampleRate;
        const auto markerDistance = static_cast<std::int64_t>(frame) -
            markerSecond * kSampleRate;
        auto amplitude = kAmplitude;
        if (markerSecond >= 1 && markerSecond < kDurationSeconds &&
            markerDistance >= -static_cast<std::int64_t>(kMarkerRadiusSamples) &&
            markerDistance < static_cast<std::int64_t>(kMarkerRadiusSamples)) {
            amplitude = 14000.0 + static_cast<double>(markerSecond % 5) * 3000.0;
        }
        const double phase = kTwoPi * kToneHz * frame / kSampleRate;
        const auto sample = static_cast<std::int16_t>(std::lround(amplitude * std::sin(phase)));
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

bool TryReadTapBlock(FFF3FPHandle player, std::vector<std::uint8_t>& payload,
    FFF3FPAudioTapBlock& block, const char* const where) {
    const auto read = [&]() {
        block = {};
        block.size = sizeof(block);
        block.version = FFF3FP_AUDIO_TAP_VERSION;
        return FFF3FP_ReadAudioTap(player, payload.data(),
            static_cast<std::uint32_t>(payload.size()), &block);
    };

    auto result = read();
    if (result == FFFResult::BufferTooSmall && block.requiredBytes > payload.size()) {
        payload.resize(block.requiredBytes);
        result = read();
    }
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "%s: FFF3FP_ReadAudioTap failed: %d\n", where,
            static_cast<int>(result));
        return false;
    }
    return block.bytesWritten != 0;
}

void DrainAudioTap(FFF3FPHandle player, const char* const where) {
    std::vector<std::uint8_t> payload(kTapReadCapacityBytes);
    int emptyReads = 0;
    const auto deadline = Clock::now() + std::chrono::milliseconds(500);
    while (Clock::now() < deadline && emptyReads < 3) {
        FFF3FPAudioTapBlock block{};
        if (TryReadTapBlock(player, payload, block, where)) {
            emptyReads = 0;
        } else {
            ++emptyReads;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
}

bool WaitForTapGeneration(FFF3FPHandle player, const std::uint64_t minimumGeneration,
    const int timeoutMs, FFF3FPAudioTapBlock& reached, const char* const label) {
    std::vector<std::uint8_t> payload(kTapReadCapacityBytes);
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < deadline) {
        FFF3FPAudioTapBlock block{};
        if (TryReadTapBlock(player, payload, block, label) &&
            block.generation >= minimumGeneration) {
            reached = block;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::fprintf(stderr, "%s: timed out waiting for tap generation >= %llu\n", label,
        static_cast<unsigned long long>(minimumGeneration));
    return false;
}

int MarkerLevel(const std::vector<std::uint8_t>& payload,
    const FFF3FPAudioTapBlock& block) {
    if (block.bytesWritten == 0 || block.frames == 0 || block.channels == 0) return -1;
    const auto count = static_cast<std::size_t>(block.frames) * block.channels;
    int peak = 0;
    if (block.sampleFormat == 1 || block.sampleFormat == 6) { // S16 / S16P
        if (payload.size() < count * sizeof(std::int16_t)) return -2;
        const auto* samples = reinterpret_cast<const std::int16_t*>(payload.data());
        for (std::size_t index = 0; index < count; ++index) {
            const auto value = samples[index] < 0 ? -static_cast<int>(samples[index])
                : static_cast<int>(samples[index]);
            if (value > peak) peak = value;
        }
    } else if (block.sampleFormat == 3 || block.sampleFormat == 8) { // FLT / FLTP
        if (payload.size() < count * sizeof(float)) return -2;
        const auto* samples = reinterpret_cast<const float*>(payload.data());
        float peakSample = 0.0f;
        for (std::size_t index = 0; index < count; ++index) {
            const auto value = samples[index] < 0 ? -samples[index] : samples[index];
            if (value > peakSample) peakSample = value;
        }
        peak = static_cast<int>(peakSample * 32768.0f + 0.5f);
    } else {
        return -2;
    }
    if (peak < 12000) return -1; // ordinary 1 kHz tone, no marker in this block
    if (peak < 15500) return 0;
    if (peak < 18500) return 1;
    if (peak < 21500) return 2;
    if (peak < 24500) return 3;
    if (peak < 30000) return 4;
    return -2;
}

bool VerifyTapMarker(const std::vector<std::uint8_t>& payload,
    const FFF3FPAudioTapBlock& block, const char* const label, int& markerSecond,
    const std::int64_t expectedOffset100ns = 0) {
    const auto level = MarkerLevel(payload, block);
    if (level == -1) return true;
    if (level == -2) {
        std::fprintf(stderr, "%s: unreadable tap marker sampleFormat=%d bytes=%u\n", label,
            block.sampleFormat, block.bytesWritten);
        return false;
    }
    if (block.sampleRate == 0) return false;
    const double start = static_cast<double>(block.position100ns) / 1.0e7;
    const double end = start + static_cast<double>(block.frames) / block.sampleRate;
    const double radius = static_cast<double>(kMarkerRadiusSamples) / kSampleRate;
    const double offset = static_cast<double>(expectedOffset100ns) / 1.0e7;
    for (int second = 1; second < static_cast<int>(kDurationSeconds); ++second) {
        if (second % 5 != level) continue;
        if (start <= second + offset + radius && end >= second + offset - radius) {
            markerSecond = second;
            return true;
        }
    }
    std::fprintf(stderr,
        "%s: tap marker level=%d reported interval=[%.6f, %.6f]s is not at its source second\n",
        label, level, start, end);
    return false;
}

bool ScanTapUntilSourceMarker(FFF3FPHandle player, const std::uint64_t expectedGeneration,
    const char* const label, const int timeoutMs, const std::int64_t expectedOffset100ns = 0) {
    std::vector<std::uint8_t> payload(kTapReadCapacityBytes);
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeoutMs);
    while (Clock::now() < deadline) {
        FFF3FPAudioTapBlock block{};
        if (TryReadTapBlock(player, payload, block, label) &&
            block.generation == expectedGeneration) {
            int second = -1;
            if (!VerifyTapMarker(payload, block, label, second, expectedOffset100ns)) return false;
            if (second >= 0) {
                std::printf("source-marker %s second=%d position=%lld frames=%u bytes=%u\n",
                    label, second, static_cast<long long>(block.position100ns),
                    block.frames, block.bytesWritten);
                return true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    std::fprintf(stderr, "%s: timed out waiting for a source marker in tap payload\n", label);
    return false;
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

bool VerifyPositionContinuity(const FFF3FPSnapshot& before, const FFF3FPSnapshot& after,
    const Clock::time_point baselineTime, const char* const label);

bool ChangeDelayAndVerify(FFF3FPHandle player, const std::int64_t delay100ns,
    const char* const label) {
    // Consume blocks left by the preceding phase so "before" describes the same
    // source-time window as the debugged delay mutation, not an older buffered one.
    DrainAudioTap(player, label);
    FFF3FPSnapshot before{};
    if (!ReadSnapshot(player, before, "before-delay-change")) return false;
    FFF3FPAudioTapBlock beforeTap{};
    if (!WaitForTapGeneration(player, before.timelineGeneration, 3000, beforeTap, label))
        return false;
    const auto baselineTime = Clock::now();

    // Let the audio clock move beyond the last published snapshot. This makes a
    // re-seek to that stale snapshot observable while leaving 400 ms of jitter room.
    // Drain one block every 2 ms so the regression observes the live handoff rather
    // than an overflowed ring.
    std::vector<std::uint8_t> tapPayload(kTapReadCapacityBytes);
    const auto drainDeadline = Clock::now() + std::chrono::milliseconds(600);
    while (Clock::now() < drainDeadline) {
        FFF3FPAudioTapBlock drained{};
        (void)TryReadTapBlock(player, tapPayload, drained, label);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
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
        FFF3FPAudioTapBlock drained{};
        (void)TryReadTapBlock(player, tapPayload, drained, label);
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
    FFF3FPAudioTapBlock afterTap{};
    if (!WaitForTapGeneration(player, after.timelineGeneration, 3000, afterTap, label))
        return false;

    // WaitForTapGeneration can legitimately wait through renderer-inserted silence
    // for a positive delay. Compare continuity against a snapshot taken now, not the
    // early one that merely announced the new generation.
    FFF3FPSnapshot settled{};
    if (!ReadSnapshot(player, settled, "settled-delay-snapshot")) return false;
    if (!VerifyPositionContinuity(before, settled, baselineTime, label)) return false;

    FFF3FPSnapshot progressed{};
    const auto progressTarget = settled.position100ns + 200 * kTicksPerMillisecond;
    if (!WaitForPosition(player, progressTarget, 2500, progressed)) {
        std::fprintf(stderr, "%s: position did not continue advancing after delay change\n", label);
        return false;
    }
    if (!ScanTapUntilSourceMarker(player, progressed.timelineGeneration, label, 7000))
        return false;
    std::printf("delay=%s position=%lld->%lld tap=%lld->%lld generation=%llu->%llu\n", label,
        static_cast<long long>(before.position100ns),
        static_cast<long long>(progressed.position100ns),
        static_cast<long long>(beforeTap.position100ns),
        static_cast<long long>(afterTap.position100ns),
        static_cast<unsigned long long>(before.timelineGeneration),
        static_cast<unsigned long long>(progressed.timelineGeneration));
    return true;
}

bool ChangePlaybackRateAndVerifyTap(FFF3FPHandle player, const double rate,
    const char* const label) {
    DrainAudioTap(player, label);
    FFF3FPSnapshot before{};
    if (!ReadSnapshot(player, before, "before-rate-change")) return false;
    FFF3FPAudioTapBlock beforeTap{};
    if (!WaitForTapGeneration(player, before.timelineGeneration, 3000, beforeTap, label))
        return false;

    // Keep the live tap consumer ahead of the decoder while the rate change
    // re-anchors the tempo graph and advances the timeline generation.
    std::vector<std::uint8_t> tapPayload(kTapReadCapacityBytes);
    const auto drainDeadline = Clock::now() + std::chrono::milliseconds(400);
    while (Clock::now() < drainDeadline) {
        FFF3FPAudioTapBlock drained{};
        (void)TryReadTapBlock(player, tapPayload, drained, label);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    const auto setResult = FFF3FP_SetPlaybackRate(player, rate);
    if (setResult != FFFResult::Success) {
        std::fprintf(stderr, "%s: FFF3FP_SetPlaybackRate(%.3f) failed: %d\n", label,
            rate, static_cast<int>(setResult));
        return false;
    }

    const auto deadline = Clock::now() + std::chrono::seconds(5);
    FFF3FPSnapshot after{};
    bool generationAdvanced = false;
    while (Clock::now() < deadline) {
        if (!ReadSnapshot(player, after, "wait-rate-generation")) return false;
        FFF3FPAudioTapBlock drained{};
        (void)TryReadTapBlock(player, tapPayload, drained, label);
        if (after.state == FFF3FPState::Failed || after.state == FFF3FPState::Ended) {
            std::fprintf(stderr, "%s: playback stopped during rate change\n", label);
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

    FFF3FPAudioTapBlock afterTap{};
    if (!WaitForTapGeneration(player, after.timelineGeneration, 5000, afterTap, label))
        return false;
    if (!ScanTapUntilSourceMarker(player, after.timelineGeneration, label, 7000))
        return false;
    std::printf("rate=%s tap=%lld->%lld generation=%llu->%llu\n", label,
        static_cast<long long>(beforeTap.position100ns),
        static_cast<long long>(afterTap.position100ns),
        static_cast<unsigned long long>(before.timelineGeneration),
        static_cast<unsigned long long>(after.timelineGeneration));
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
    if (!ScanTapUntilSourceMarker(player, progressed.timelineGeneration, label, 7000,
        externalAudio ? externalOffset100ns : 0)) return false;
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

    FFF3FPAudioTapConfig tapConfig{};
    tapConfig.size = sizeof(tapConfig);
    tapConfig.version = FFF3FP_AUDIO_TAP_VERSION;
    tapConfig.ringCapacityBytes = kTapRingCapacityBytes;
    tapConfig.flags = 0; // exercise the live PCM handoff; WAV is not read-ahead eligible
    result = FFF3FP_EnableAudioTap(player.Get(), &tapConfig);
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "FFF3FP_EnableAudioTap failed: %d\n", static_cast<int>(result));
        return 1;
    }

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
    if (!ScanTapUntilSourceMarker(player.Get(), playing.timelineGeneration,
        "baseline-source-axis", 5000)) return 1;

    // Exercise the pre-spatial/pre-tempo source tap while the real session's
    // atempo graph is rebuilt. Its media timestamps must remain unscaled and on
    // the generated WAV axis at each rate.
    if (!ChangePlaybackRateAndVerifyTap(player.Get(), 0.5, "half-speed")) return 1;
    if (!ChangePlaybackRateAndVerifyTap(player.Get(), 1.0, "normal-speed")) return 1;
    if (!ChangePlaybackRateAndVerifyTap(player.Get(), 2.0, "double-speed")) return 1;
    if (!ChangePlaybackRateAndVerifyTap(player.Get(), 1.0, "restore-normal-speed")) return 1;

    if (!ChangeDelayAndVerify(player.Get(), -180 * kTicksPerMillisecond, "minus-180ms"))
        return 1;
    if (!ChangeDelayAndVerify(player.Get(), 240 * kTicksPerMillisecond, "plus-240ms"))
        return 1;
    // Stronger opposite-direction probes make an accidentally delayed tap
    // timestamp distinguishable from the normal decoder look-ahead window.
    if (!ChangeDelayAndVerify(player.Get(), -900 * kTicksPerMillisecond, "probe-minus-900ms"))
        return 1;
    if (!ChangeDelayAndVerify(player.Get(), 900 * kTicksPerMillisecond, "probe-plus-900ms"))
        return 1;
    result = FFF3FP_DisableAudioTap(player.Get());
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "FFF3FP_DisableAudioTap failed: %d\n", static_cast<int>(result));
        return 1;
    }

    // Keep the real tap enabled for the external-track phase. Its timestamps must
    // include only the explicit external media mapping, never the session output
    // delay that is being exercised while this track is active.
    result = FFF3FP_EnableAudioTap(player.Get(), &tapConfig);
    if (result != FFFResult::Success) {
        std::fprintf(stderr, "FFF3FP_EnableAudioTap for external track failed: %d\n",
            static_cast<int>(result));
        return 1;
    }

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
    if (!ScanTapUntilSourceMarker(handle, resumed.timelineGeneration,
        "external-audio-delay-keeps-tap-on-media-axis", 7000, pausedExternalOffset)) return 1;

    if (!ChangeExternalAudioWhilePlayingAndVerify(handle,
        [handle] { return FFF3FP_ClearExternalAudio(handle); },
        false, 0, "clear-external-audio")) return 1;

    std::printf("PASS audio tap metadata stays on the generated WAV source axis across "
        "rate and audio-delay changes\n");
    return 0;
}
