// Standalone C++20; no FFmpeg, audio device or player needed.
#include "3FP/Audio/MonitorAnalyzer.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <limits>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
int failures = 0;
void Check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "[monitor-analyzer] FAIL: %s\n", what);
        ++failures;
    }
}

bool Await(MonitorAnalyzer& a, FFF3FPMonitorAnalysis& data, unsigned generation, std::uint64_t sequence) {
    const auto until = std::chrono::steady_clock::now() + 2s;
    do {
        if (a.Read(data) && data.generation == generation && data.sequence >= sequence) return true;
        std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < until);
    return false;
}

void Transactions() {
    MonitorAnalyzer a;
    FFF3FPMonitorAnalysis data{};
    std::vector<float> pcm(4800 * 2, 0.5f);
    const auto prepare = [&] { a.Prepare(pcm.data(), 4800, 2, 48000, 32, true, 7); };
    prepare();
    a.Commit(true);
    Check(!a.Read(data), "disabled by default");
    a.SetEnabled(true);
    prepare();
    a.Commit(false);
    prepare();
    Check(!a.Read(data), "no publication before successful release");
    std::fill(pcm.begin(), pcm.end(), 0.0f); // backing memory no longer owned
    a.Commit(true);
    Check(Await(a, data, 7, 1) && data.sequence == 1 && data.outputEnd100ns == 1000000 &&
          data.size == sizeof(data) && data.version == 1 && !data.droppedBlocks &&
          data.channels == 2 && data.rate == 48000 && data.rms[0] == 0.5f && data.peakHold[1] == 0.5f &&
          data.bins == 2049 && data.pointCount == 256 && data.phase[0] == 0.5f &&
          data.correlationValid && data.correlation == 1 && data.historyCount == 1 &&
          data.historyPeak[0] == 0.5f && data.historyStart100ns[0] == 0 &&
          std::abs(data.amplitude[0] - 0.5f) < 1e-6f, "copied output and ABI shape");
    a.SetEnabled(true);
    a.Prepare(nullptr, 4800, 2, 48000, 32, true, 7);
    a.Commit(false);
    a.Prepare(pcm.data(), 65537, 2, 48000, 32, true, 7); // too large: no source read
    a.Commit(true);
    prepare();
    a.Commit(true);
    Check(Await(a, data, 7, 2) && data.droppedBlocks == 1 && data.historyCount == 2 &&
          (data.historyFlags[1] & 4) && data.historyStart100ns[1] == 70337LL * 10000000 / 48000 &&
          !data.correlationValid && data.peakHold[0] == 0, "explicit gap, clock includes drops, not failed releases");
    std::vector<std::int16_t> s16(4410, -16384);
    a.Prepare(s16.data(), 4410, 1, 44100, 16, false, 8);
    a.Commit(true);
    Check(Await(a, data, 8, 1) && data.sequence == 1 && data.historyCount == 1 &&
          data.outputEnd100ns == 1000000 && !data.droppedBlocks && data.rms[0] == 0.5f &&
          !data.pointCount && !data.correlationValid, "generation reset and signed 16-bit conversion");
    const std::int32_t s32[] = {(std::numeric_limits<std::int32_t>::min)(), 536870912};
    a.Prepare(s32, 1, 2, 96000, 32, false, 9);
    a.Commit(true);
    Check(Await(a, data, 9, 1) && data.rms[0] == 1 && data.rms[1] == 0.25f &&
          (data.historyFlags[0] & 1) && !data.bins, "signed 32-bit conversion and over flag");
    prepare();
    a.SetEnabled(false);
    a.SetEnabled(true);
    a.Commit(true);
    Check(!a.Read(data), "late commit discarded across subscription epoch");
    pcm[0] = std::numeric_limits<float>::quiet_NaN();
    prepare();
    a.Commit(true);
    pcm[0] = 0;
    for (unsigned i = 1; i <= 10; ++i) {
        prepare();
        a.Commit(true);
        Check(Await(a, data, 7, i), "quiet output consumed");
    }
    Check(data.droppedBlocks == 1 && data.historyCount == 10 && (data.historyFlags[9] & 2) &&
          data.outputEnd100ns == 11000000, "non-finite gap and continuous output silence candidate");
    a.SetEnabled(false);
    Check(!a.Read(data), "unsubscribe clears publication");
}

void ConcurrentControl() {
    MonitorAnalyzer a;
    a.SetEnabled(true);
    std::atomic<bool> bad{};
    std::jthread producer([&](std::stop_token stop) {
        std::array<float, 1024> samples{};
        samples.fill(0.25f);
        while (!stop.stop_requested()) {
            a.Prepare(samples.data(), 512, 2, 48000, 32, true, 42);
            a.Commit(true);
            std::this_thread::yield();
        }
    });
    std::jthread reader([&](std::stop_token stop) {
        FFF3FPMonitorAnalysis data{};
        while (!stop.stop_requested()) {
            if (a.Read(data) && (data.generation != 42 || data.channels != 2 || data.rms[1] != 0.25f ||
                                 data.historyCount == 0 || data.historyCount > 300)) bad.store(true);
            std::this_thread::yield();
        }
    });
    FFF3FPMonitorAnalysis data{};
    for (int i = 0; i < 5; ++i) {
        Check(Await(a, data, 42, 1), "live producer after subscribe");
        a.SetEnabled(false);
        Check(!a.Read(data), "no stale snapshot while disabled");
        a.SetEnabled(true);
    }
    Check(!bad.load(), "consistent leased snapshots");
}
} // namespace

int main() {
    Transactions();
    ConcurrentControl();
    return failures ? 1 : 0;
}
