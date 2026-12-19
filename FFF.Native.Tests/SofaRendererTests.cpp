// Link SofaRenderer.cpp, SpatialTypes.cpp, MonitorFir.cpp, mysofa.lib and libzs.lib.
// No device, playback session, file creation or network. To require a real
// positive result: SofaRendererTests.exe C:\absolute\profile.sofa 48000
#include "3FP/Spatial/SofaRenderer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <stdexcept>
#include <thread>

namespace {
using namespace FFFPlayer::Spatial;
constexpr auto layout = LayoutId::Layout7_1_4;
constexpr float sentinel = 0.125f;

void Expect(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}
void Mark(SpatialRenderBuffer& output) {
    for (std::uint32_t c = 0; c < output.Channels(); ++c)
        std::fill_n(output.Plane(c), output.Frames(), sentinel);
}
void ExpectUntouched(const SpatialRenderBuffer& output) {
    for (std::uint32_t c = 0; c < output.Channels(); ++c)
        for (std::uint32_t i = 0; i < output.Frames(); ++i)
            Expect(output.Plane(c)[i] == sentinel, "Failure overwrote fallback destination");
}
void TestUnavailable() {
    SofaRenderer node;
    SpatialRenderBuffer bus, output;
    bus.Resize(12, 256);
    bus.Clear();
    output.Resize(2, 256);
    Mark(output);
    std::string error;
    Expect(!node.Ready(), "Default node should be disabled");
    Expect(!node.Prepare(L"", 48000, error) && !error.empty(), "Empty asset accepted");
    Expect(!node.Prepare(L"relative.sofa", 48000, error) && !error.empty(), "Relative asset accepted");
    Expect(!node.Prepare(L"C:\\invalid.wav", 48000, error) && !error.empty(), "Wrong extension accepted");
    Expect(!node.Prepare(L"C:\\invalid.sofa", 0, error) && error.find("44100") != std::string::npos,
        "Invalid rate not rejected before opening asset");
    Expect(!node.Prepare(L"C:\\invalid.sofa", 192000, error), "Unverified rate accepted");
    const auto missing = std::filesystem::absolute(L"__3fp_no_asset__\\missing.sofa").wstring();
    Expect(!node.Prepare(missing, 48000, error) && error.find("missing") != std::string::npos,
        "Missing asset should produce a clear error");
    Expect(!node.Ready(), "Failed load enabled SOFA");
    Expect(!node.Process(bus, layout, 48000, output) && *node.LastError(), "Unconfigured renderer reported success");
    ExpectUntouched(output);
    node.Disable();
    node.CollectRetired();
    node.Disable();
}

void TestProfile(const std::wstring& path, std::uint32_t rate) {
    SofaRenderer node;
    std::string error;
    auto prepare = [&] {
        if (!node.Prepare(path, rate, error)) throw std::runtime_error(error);
        Expect(error.empty() && node.Ready(), "Prepared graph not active");
    };
    prepare();
    Expect(!node.Prepare(L"", rate, error) && node.Ready(), "Failed replacement discarded valid graph");
    SpatialRenderBuffer bus, output;
    std::array<std::array<double, 2>, 12> energy{};
    bus.Resize(12, 4096);
    output.Resize(2, 4096);
    for (std::uint32_t channel = 0; channel < 12; ++channel) {
        bus.Clear();
        bus.Plane(channel)[0] = 0.5f;
        if (!node.Process(bus, layout, rate, output)) throw std::runtime_error(node.LastError());
        Expect(!*node.LastError(), "Success retained stale error");
        for (std::uint32_t ear = 0; ear < 2; ++ear) {
            float peak = 0;
            for (std::uint32_t i = 0; i < output.Frames(); ++i) {
                const float sample = output.Plane(ear)[i];
                Expect(std::isfinite(sample), "Non-finite output");
                peak = (std::max)(peak, std::abs(sample));
                energy[channel][ear] += static_cast<double>(sample) * sample;
            }
            Expect(peak >= 1e-6f, "Silent impulse response");
            std::printf("%s ear=%u peak=%g energy=%g\n",
                SpeakerName(GetLayout(layout).speakers[channel]), ear, peak, energy[channel][ear]);
        }
        bus.Clear();
        Expect(node.Process(bus, layout, rate, output), "Tail block rejected");
        for (std::uint32_t ear = 0; ear < output.Channels(); ++ear) {
            for (std::uint32_t i = 0; i < output.Frames(); ++i) {
                Expect(std::abs(output.Plane(ear)[i]) < 1e-6f,
                    "SOFA response continued beyond the declared 4096-frame window");
            }
        }
    }
    std::printf("direction rate=%u FL(L/R)=%g/%g FR(L/R)=%g/%g\n", rate,
        energy[0][0], energy[0][1], energy[1][0], energy[1][1]);
    Expect(energy[0][0] > energy[0][1] * 1.2,
        "Front-left SOFA direction did not favour the left ear");
    Expect(energy[1][1] > energy[1][0] * 1.2,
        "Front-right SOFA direction did not favour the right ear");
    auto reject = [&](LayoutId id, std::uint32_t hz) {
        Mark(output);
        Expect(!node.Process(bus, id, hz, output) && *node.LastError(), "Invalid block accepted");
        ExpectUntouched(output);
        Expect(!node.Ready(), "Invalid graph left active");
        Expect(!node.Process(bus, layout, rate, output), "Stale graph resumed without Prepare");
        ExpectUntouched(output);
    };
    reject(LayoutId::Custom, rate);
    prepare();
    reject(layout, rate == 48000 ? 44100 : 48000);
    prepare();
    output.Resize(2, 256);
    reject(layout, rate);
    prepare();
    bus.Resize(12, SofaRenderer::MaxFrames + 1);
    output.Resize(2, bus.Frames());
    reject(layout, rate);
    prepare();
    bus.Resize(12, 256);
    output.Resize(2, 256);
    bus.Clear();
    bus.Plane(11)[255] = std::numeric_limits<float>::quiet_NaN();
    reject(layout, rate);
    prepare();
    node.Disable();
    node.CollectRetired();
    Expect(!node.Ready(), "Disable retained graph");
    bus.Clear();
    Mark(output);
    Expect(!node.Process(bus, layout, rate, output), "Disabled graph produced samples");
    ExpectUntouched(output);
}

void TestConcurrentPublication(const std::wstring& path, std::uint32_t rate) {
    SofaRenderer node;
    std::string error;
    Expect(node.Prepare(path, rate, error), "Concurrent test profile could not prepare");
    std::atomic<bool> observed{false};
    std::atomic<std::uint32_t> blocks{0};
    std::atomic<std::uint32_t> invalidBlocks{0};
    std::atomic<bool> outputValid{true};
    // The worker prepares/reclaims while exactly one reader queries Ready and
    // processes blocks; any rejected block must leave the fallback destination
    // untouched. TestProfile separately verifies invalidation and reprepare.
    std::jthread reader([&](std::stop_token stop) {
        SpatialRenderBuffer bus, output;
        bus.Resize(12, 64);
        output.Resize(2, 64);
        bus.Clear();
        while (!stop.stop_requested()) {
            const bool ready = node.Ready();
            observed.store(true);
            if (!ready) {
                std::this_thread::yield();
                continue;
            }
            Mark(output);
            if (node.Process(bus, layout, rate, output)) {
                blocks.fetch_add(1);
                for (std::uint32_t ear = 0; ear < 2; ++ear)
                    for (std::uint32_t i = 0; i < output.Frames(); ++i)
                        if (!std::isfinite(output.Plane(ear)[i])) outputValid.store(false);
            } else {
                invalidBlocks.fetch_add(1);
                for (std::uint32_t ear = 0; ear < 2; ++ear)
                    for (std::uint32_t i = 0; i < output.Frames(); ++i)
                        if (output.Plane(ear)[i] != sentinel) outputValid.store(false);
            }
        }
    });
    while (!observed.load()) std::this_thread::yield();
    while (!blocks.load()) std::this_thread::yield();
    for (int i = 0; i < 8; ++i) {
        node.Disable();
        node.CollectRetired();
        Expect(node.Prepare(path, rate, error), "Concurrent replacement failed");
    }
    reader.request_stop();
    reader.join();
    node.CollectRetired();
    Expect(outputValid.load(), "Concurrent render corrupted output or fallback destination");
    Expect(blocks.load() > 0,
        "Concurrent test did not complete any render blocks");
    Expect(node.Prepare(path, rate, error) && node.Ready(),
        "Old render invalidation disabled the replacement graph");
    node.Disable();
    Expect(!node.Ready(), "Concurrent test disable left readiness set");
    std::printf("PASS SOFA concurrent publication blocks=%u rejected=%u\n",
        blocks.load(), invalidBlocks.load());
}
} // namespace

int wmain(int argc, wchar_t** argv) try {
    TestUnavailable();
    std::puts("PASS SOFA missing asset / disabled fallback guards");
    if (argc == 1) {
        std::puts("SKIP real SOFA: supply absolute .sofa path and native rate; controls are NOT a render pass");
        return 0;
    }
    Expect(argc == 3, "Usage: SofaRendererTests.exe [absolute.sofa 44100|48000|96000]");
    wchar_t* end = nullptr;
    const auto rate = std::wcstoul(argv[2], &end, 10);
    Expect(end != argv[2] && !*end && (rate == 44100 || rate == 48000 || rate == 96000), "Invalid test rate");
    TestProfile(argv[1], static_cast<std::uint32_t>(rate));
    TestConcurrentPublication(argv[1], static_cast<std::uint32_t>(rate));
    std::puts("PASS real SOFA supplied profile/rate only");
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "FAIL SOFA: %s\n", ex.what());
    return 1;
}
