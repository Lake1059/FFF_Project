#include "3FP/IO/HttpMediaSource.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace FFFPlayer::Io;

int main(int argc, char** argv) {
    const char* fixturePath = argc == 2 ? argv[1] : "..\\assets\\test.mp4";
    std::ifstream fixture(fixturePath, std::ios::binary);
    const std::vector<std::uint8_t> fixtureBytes((std::istreambuf_iterator<char>(fixture)),
        std::istreambuf_iterator<char>());
    if (fixtureBytes.size() < 1000 + 4096) {
        std::fprintf(stderr, "missing or too-small local fixture: %s\n", fixturePath);
        return 2;
    }
    const auto fixtureSize = static_cast<std::int64_t>(fixtureBytes.size());
    const std::string url = "http://127.0.0.1:18865/test.mp4";
    IoOptions options;
    options.openDeadlineMs = 15000;
    options.readIdleTimeoutMs = 30000;
    options.seekDeadlineMs = 30000;
    Result result;
    std::string error;
    auto source = HttpMediaSource::Create(url, options, result, error);
    if (!source || result.status != Status::Ok) {
        std::fprintf(stderr, "HTTP source create failed: %s\n", error.c_str());
        return 1;
    }
    if (source->Size() != fixtureSize) {
        std::fprintf(stderr, "size=%lld expected=%lld\n",
            static_cast<long long>(source->Size()), static_cast<long long>(fixtureSize));
        return 1;
    }
    if (!HasFeature(source->Capabilities().features, SourceFeature::RangeRequests) ||
        !source->Capabilities().ByteExact()) return 1;
    std::uint8_t buffer[4096]{};
    std::uint32_t read = 0;
    const auto first = source->Read(buffer, sizeof(buffer), read, options);
    if (first.status != Status::Ok || read != 4096 ||
        std::memcmp(buffer, fixtureBytes.data(), sizeof(buffer)) != 0) {
        std::fprintf(stderr, "first read status=%u error=%u read=%u\n",
            static_cast<unsigned>(first.status), static_cast<unsigned>(first.error), read);
        return 1;
    }
    const auto seek = source->Seek(1000, options);
    if (seek.status != Status::Ok) {
        std::fprintf(stderr, "seek status=%u error=%u\n",
            static_cast<unsigned>(seek.status), static_cast<unsigned>(seek.error));
        return 1;
    }
    const auto second = source->Read(buffer, sizeof(buffer), read, options);
    if (second.status != Status::Ok || read != 4096 ||
        std::memcmp(buffer, fixtureBytes.data() + 1000, sizeof(buffer)) != 0) {
        std::fprintf(stderr, "second read status=%u error=%u read=%u\n",
            static_cast<unsigned>(second.status), static_cast<unsigned>(second.error), read);
        return 1;
    }
    if (source->Seek(fixtureSize, options).status != Status::Ok) {
        std::fprintf(stderr, "end seek failed\n");
        return 1;
    }
    const auto eof = source->Read(buffer, sizeof(buffer), read, options);
    if (eof.status != Status::Eof || read != 0) {
        std::fprintf(stderr, "eof status=%u error=%u read=%u\n",
            static_cast<unsigned>(eof.status), static_cast<unsigned>(eof.error), read);
        return 1;
    }
    source->Close();

    // Open-failure classification: a 401 must surface AuthRequired (fatal), a
    // persistent 429 must surface retryable Http429; neither collapses to NotFound.
    // allowReconnect=false makes the reader return the first transient condition
    // instead of burning the open deadline on internal retries.
    const auto classify = [](const std::string& url, std::uint32_t openMs) {
        IoOptions probeOptions;
        probeOptions.openDeadlineMs = openMs;
        probeOptions.readIdleTimeoutMs = 30000;
        probeOptions.seekDeadlineMs = 30000;
        probeOptions.allowReconnect = false;
        Result probeResult;
        std::string probeError;
        auto probeSource = HttpMediaSource::Create(url, probeOptions, probeResult, probeError);
        return probeResult;
    };
    const auto auth = classify("http://127.0.0.1:18865/__auth/test.mp4", 5000);
    if (auth.status != Status::Fatal || auth.error != Error::AuthRequired) {
        std::fprintf(stderr, "auth classify status=%u error=%u\n",
            static_cast<unsigned>(auth.status), static_cast<unsigned>(auth.error));
        return 1;
    }
    const auto limited = classify("http://127.0.0.1:18865/__rate429/test.mp4", 2000);
    if (limited.status != Status::Retryable || limited.error != Error::Http429) {
        std::fprintf(stderr, "429 classify status=%u error=%u\n",
            static_cast<unsigned>(limited.status), static_cast<unsigned>(limited.error));
        return 1;
    }

    std::printf("PASS HttpMediaSource adapter\n");
    return 0;
}
