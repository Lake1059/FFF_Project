// Link SofaRenderer.cpp, SpatialTypes.cpp, avfilter-12.lib and avutil-61.lib.
// No device, playback session, file creation or network. To require a real
// positive result: SofaRendererTests.exe C:\absolute\profile.sofa 48000
#include "3FP/Spatial/SofaRenderer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <stdexcept>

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
            }
            Expect(peak >= 1e-6f, "Silent impulse response");
            std::printf("%s ear=%u peak=%g\n", SpeakerName(GetLayout(layout).speakers[channel]), ear, peak);
        }
        bus.Clear();
        Expect(node.Process(bus, layout, rate, output), "Tail block rejected");
    }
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
    std::puts("PASS real SOFA supplied profile/rate only");
    return 0;
} catch (const std::exception& ex) {
    std::fprintf(stderr, "FAIL SOFA: %s\n", ex.what());
    return 1;
}
