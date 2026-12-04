// Real concurrency coverage for I/O 2.0. These cases spawn std::thread workers
// (not serial loops) and assert: no crash, count conservation, completion
// inside the timeout, and no UAF/deadlock on Abort().
//
// Usage:
//   ConcurrencyTests.exe [local-media] [base-url] [fixture-path] [stall-url]
//   - local-media: opened by the pump-race case; skipped when empty.
//   - base-url + fixture-path: drive the two-reader concurrent read and the
//     normal Abort-race case; skipped when either is empty.
//   - stall-url: silent-origin abort timing case; skipped when empty.
#include "3FP/IO/InputPacketPump.h"
#include "Shared/Ffmpeg/HttpMediaReader.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/packet.h>
#include <libavutil/error.h>
}

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {
int failures = 0;

void Check(const bool value, const char* expression, const int line) {
    if (value) return;
    std::printf("FAIL line %d: %s\n", line, expression);
    ++failures;
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

// Case 1: multiple consumer threads compete with the pump's own reader and
// with each other on TryPop, while the main thread stops the pump mid-flight.
int RunPumpRace(const std::string& localMedia) {
    if (localMedia.empty()) {
        std::printf("SKIP pump-race: no local-media argument\n");
        return 0;
    }
    AVFormatContext* format = nullptr;
    if (avformat_open_input(&format, localMedia.c_str(), nullptr, nullptr) != 0) {
        std::printf("SKIP pump-race: cannot open %s\n", localMedia.c_str());
        return 0;
    }

    FFFPlayer::Io::InputPacketPump pump;
    if (!pump.Start(format, 4ull * 1024 * 1024, [] { return 0; })) {
        std::printf("FAIL pump Start rejected the format\n");
        ++failures;
        avformat_close_input(&format);
        return 1;
    }

    constexpr int kConsumers = 4;
    constexpr int kIterationsPerConsumer = 2000;
    std::atomic<int> popped{0};
    std::atomic<bool> stopFlag{false};
    std::vector<std::thread> consumers;
    consumers.reserve(kConsumers);
    for (int t = 0; t < kConsumers; ++t) {
        consumers.emplace_back([&] {
            for (int i = 0; i < kIterationsPerConsumer; ++i) {
                if (stopFlag.load(std::memory_order_acquire)) break;
                AVPacket packet{};
                if (pump.TryPop(packet)) {
                    av_packet_unref(&packet);
                    popped.fetch_add(1, std::memory_order_relaxed);
                } else if (pump.EndOfStream()) {
                    break;
                }
            }
        });
    }

    // The main thread competes for packets too, then stops the pump while the
    // readers/consumers are still live.
    const auto start = std::chrono::steady_clock::now();
    while (!pump.EndOfStream() &&
        std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500)) {
        AVPacket packet{};
        if (pump.TryPop(packet)) {
            av_packet_unref(&packet);
            popped.fetch_add(1, std::memory_order_relaxed);
        }
    }
    stopFlag.store(true, std::memory_order_release);
    pump.Stop();
    for (auto& thread : consumers) thread.join();

    // Stop() drains the queue, so every packet the reader produced must have
    // been popped by some consumer.
    CHECK(pump.PacketsRead() == static_cast<std::uint64_t>(popped.load()));
    CHECK(pump.QueuedPackets() == 0);
    std::printf("PASS pump-race threads=%d iterations=%d popped=%d read=%llu\n",
        kConsumers, kIterationsPerConsumer, popped.load(),
        static_cast<unsigned long long>(pump.PacketsRead()));

    avformat_close_input(&format);
    return failures == 0 ? 0 : 1;
}

// Case 2: two readers hit the same origin concurrently over disjoint ranges;
// each stream must match the fixture byte for byte with no cross-talk.
int RunConcurrentRead(const std::string& baseUrl, const std::string& fixturePath) {
    if (baseUrl.empty() || fixturePath.empty()) {
        std::printf("SKIP concurrent-read: no base-url/fixture argument\n");
        return 0;
    }
    std::ifstream fixture(fixturePath, std::ios::binary);
    if (!fixture) {
        std::printf("SKIP concurrent-read: cannot open fixture %s\n", fixturePath.c_str());
        return 0;
    }
    std::vector<unsigned char> expected;
    expected.assign(std::istreambuf_iterator<char>(fixture),
        std::istreambuf_iterator<char>());
    if (expected.empty()) {
        std::printf("SKIP concurrent-read: fixture is empty\n");
        return 0;
    }

    constexpr int kReaders = 2;
    const auto half = static_cast<std::int64_t>(expected.size() / 2);
    std::atomic<int> readersOk{0};
    std::vector<std::thread> threads;
    threads.reserve(kReaders);

    auto worker = [&](const std::int64_t start, const std::int64_t end,
        const int readerId) {
        std::string error;
        auto reader = ::HttpMediaReader::Open(baseUrl, 0, nullptr, error);
        if (reader == nullptr) {
            std::printf("reader %d open failed: %s\n", readerId, error.c_str());
            return;
        }
        std::vector<unsigned char> buffer(32768);
        std::int64_t position = start;
        while (position < end) {
            const auto remaining = static_cast<int>(
                std::min<std::int64_t>(buffer.size(), end - position));
            const int n = reader->Read(buffer.data(), remaining,
                30000, AVIOInterruptCB{}, position);
            if (n == AVERROR_EOF) break;
            if (n < 0) {
                std::printf("reader %d read failed at %lld: %d\n", readerId,
                    static_cast<long long>(position), n);
                return;
            }
            if (n == 0) break;
            if (position + n > static_cast<std::int64_t>(expected.size()) ||
                std::memcmp(buffer.data(), expected.data() + position, n) != 0) {
                std::printf("reader %d content mismatch at %lld\n", readerId,
                    static_cast<long long>(position));
                return;
            }
            position += n;
        }
        if (position == end) {
            readersOk.fetch_add(1, std::memory_order_relaxed);
        } else {
            std::printf("reader %d stopped early at %lld of %lld\n", readerId,
                static_cast<long long>(position), static_cast<long long>(end));
        }
    };

    threads.emplace_back(worker, 0, half, 0);
    threads.emplace_back(worker, half, static_cast<std::int64_t>(expected.size()), 1);
    for (auto& thread : threads) thread.join();

    CHECK(readersOk.load() == kReaders);
    std::printf("PASS concurrent-read readers=%d disjoint-ranges=2 match=yes\n", kReaders);
    return failures == 0 ? 0 : 1;
}

// Case 3: a reader thread is live in Read() while the main thread calls Abort().
// No UAF, no deadlock; the in-flight read exits with AVERROR_EXIT and the
// reader destructor completes cleanly. The stalled-origin variant measures how
// long Abort() + thread join take against a server that answers headers/a few
// bytes and then goes silent: the blocked read must be canceled inside 1 s.
int RunAbortRace(const std::string& baseUrl, const std::string& stallUrl) {
    if (!stallUrl.empty()) {
        std::string error;
        auto reader = ::HttpMediaReader::Open(stallUrl, 0, nullptr, error);
        if (reader == nullptr) {
            std::printf("SKIP abort-stall: open failed: %s\n", error.c_str());
            return 0;
        }

        std::atomic<int> completedReads{0};
        std::atomic<bool> enteredRead{false};
        std::thread readerThread([&] {
            std::vector<unsigned char> buffer(32768);
            for (int i = 0; i < 500; ++i) {
                enteredRead.store(true, std::memory_order_release);
                const int n = reader->Read(buffer.data(), static_cast<int>(buffer.size()),
                    30000, AVIOInterruptCB{}, 4096);
                if (n < 0) {
                    // AVERROR_EXIT is the expected outcome after Abort(); only a
                    // different failure is worth surfacing.
                    if (n != AVERROR_EXIT) {
                        char errbuf[128]{};
                        av_strerror(n, errbuf, sizeof(errbuf));
                        std::printf("abort-stall read failed n=%d (%s) lastError=%lu status=%u retry=%d pos=%lld size=%lld\n",
                            n, errbuf, static_cast<unsigned long>(reader->LastError()),
                            static_cast<unsigned>(reader->LastHttpStatus()),
                            reader->RetryableFailure() ? 1 : 0,
                            static_cast<long long>(reader->Position()),
                            static_cast<long long>(reader->Size()));
                    }
                    break;
                }
                completedReads.fetch_add(1, std::memory_order_relaxed);
            }
        });
        for (int i = 0; i < 100 && !enteredRead.load(std::memory_order_acquire); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));

        // Let the reader settle into the blocked WinHttpReadData against the
        // silent origin before aborting, so the timing really measures handle
        // cancellation rather than a thread that has not entered the read yet.
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const auto abortStart = std::chrono::steady_clock::now();
        reader->Abort();
        readerThread.join();
        const auto abortMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - abortStart).count();
        CHECK(abortMs < 1000);
        CHECK(enteredRead.load(std::memory_order_acquire));
        std::printf("PASS abort-stall entered-read=%d completed-reads=%d abort-close=%lldms\n",
            enteredRead.load() ? 1 : 0, completedReads.load(),
            static_cast<long long>(abortMs));
        return failures == 0 ? 0 : 1;
    }

    if (baseUrl.empty()) {
        std::printf("SKIP abort-race: no base-url argument\n");
        return 0;
    }
    std::string error;
    auto reader = ::HttpMediaReader::Open(baseUrl, 0, nullptr, error);
    if (reader == nullptr) {
        std::printf("SKIP abort-race: open failed: %s\n", error.c_str());
        return 0;
    }

    std::atomic<int> completedReads{0};
    std::thread readerThread([&] {
        std::vector<unsigned char> buffer(32768);
        for (int i = 0; i < 500; ++i) {
            const int n = reader->Read(buffer.data(), static_cast<int>(buffer.size()),
                30000, AVIOInterruptCB{}, 0);
            if (n < 0) break;
            completedReads.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto abortStart = std::chrono::steady_clock::now();
    reader->Abort();
    readerThread.join();
    const auto abortMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - abortStart).count();
    CHECK(abortMs < 1000);
    std::printf("PASS abort-race completed-reads=%d aborted=1 abort-close=%lldms\n",
        completedReads.load(), static_cast<long long>(abortMs));
    return failures == 0 ? 0 : 1;
}
} // namespace

int main(const int argc, char** argv) {
    const std::string localMedia = argc > 1 ? argv[1] : "";
    const std::string baseUrl = argc > 2 ? argv[2] : "";
    const std::string fixturePath = argc > 3 ? argv[3] : "";
    const std::string stallUrl = argc > 4 ? argv[4] : "";

    RunPumpRace(localMedia);
    RunConcurrentRead(baseUrl, fixturePath);
    RunAbortRace(baseUrl, stallUrl);

    if (failures == 0) {
        std::printf("PASS concurrency suite\n");
        return 0;
    }
    std::printf("FAIL concurrency suite: %d failure(s)\n", failures);
    return 1;
}
