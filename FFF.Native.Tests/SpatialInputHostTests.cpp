// Host-side ABI test for SpatialInputHost v2. The mock module is the same
// test-only DLL used by the v1 host test; it contains no licensed decoder.

#include "3FP/Audio/SpatialInputHost.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <string>

namespace {
int failures = 0;
void Check(const bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "[spatial-input-host-test] FAIL: %s\n", what);
    ++failures;
}

using WrongVersionDestroyCountFn = std::uint32_t(*)();

void CheckRejectedApi(const char* const modulePath, const char* const mode,
    const char* const label) {
    const auto probe = LoadLibraryA(modulePath);
    Check(probe != nullptr, "mock remains loaded while checking rejected ABI cleanup");
    if (probe == nullptr) return;

    const auto getDestroyCount = reinterpret_cast<WrongVersionDestroyCountFn>(
        GetProcAddress(probe, "FFF3FP_MockWrongVersionDestroyCalls"));
    Check(getDestroyCount != nullptr, "mock exports rejected-ABI destroy counter");
    if (getDestroyCount == nullptr) {
        FreeLibrary(probe);
        return;
    }

    SetEnvironmentVariableA("FFF3FP_SPATIAL_MOCK_ABI_MODE", mode);
    FFFPlayer::Spatial::SpatialInputHost rejected;
    std::string error;
    Check(!rejected.Open(modulePath, error), label);
    Check(!rejected.Loaded(), "rejected ABI is not published by the host");
    Check(getDestroyCount() == 0,
        "destroy callback is not read or called for an unvalidated ABI");
    SetEnvironmentVariableA("FFF3FP_SPATIAL_MOCK_ABI_MODE", nullptr);
    FreeLibrary(probe);
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "[spatial-input-host-test] usage: %s <SpatialMockModule.dll>\n", argv[0]);
        return 2;
    }
    using namespace FFFPlayer::Spatial;
    CheckRejectedApi(argv[1], "spatial-input-short", "short API table is rejected safely");
    CheckRejectedApi(argv[1], "spatial-input-version", "wrong API version is rejected safely");

    SpatialInputHost host;
    std::string error;
    Check(host.Open(argv[1], error), "input module loads");
    if (failures != 0) {
        std::fprintf(stderr, "[spatial-input-host-test] open error: %s\n", error.c_str());
        return 1;
    }
    Check(host.IsAuthorized(0x15003), "AC-3 is authorized");
    Check(host.IsAuthorized(0x15004), "DTS is authorized");
    Check(!host.IsAuthorized(0x15002), "AAC is refused");

    FFF3FP_SIOpenDesc desc{};
    desc.size = sizeof(desc);
    desc.version = FFF3FP_SI_API_VERSION;
    desc.codecId = 0x15003;
    desc.sourceSampleRate = 48000;
    desc.sourceChannels = 6;
    desc.sourceLayout = FFF3FP_SI_LAYOUT_5_1;
    desc.outputSampleRate = 48000;
    desc.outputChannels = 2;
    desc.outputLayout = FFF3FP_SI_LAYOUT_STEREO;
    desc.headphone = 1;
    Check(host.OpenStream(desc, error), "input stream opens");
    Check(host.HasStream(), "input stream is held");

    std::uint32_t capabilities = 0;
    Check(host.GetCapabilities(capabilities), "capabilities are reported");
    Check((capabilities & FFF3FP_SI_CAP_OBJECT_POSITION) != 0, "object positions are advertised");
    Check((capabilities & FFF3FP_SI_CAP_HOA) != 0, "HOA is advertised");

    const std::uint8_t packet[4] = {0x0b, 0x77, 0, 0};
    Check(host.PushPacket(packet, sizeof(packet), 123456, 0, error), "access unit is accepted");
    SpatialFrame frame;
    bool needMore = false;
    bool endOfStream = false;
    Check(host.ReadFrame(frame, needMore, endOfStream, error), "decoded frame is returned");
    Check(!needMore && !endOfStream, "frame is not a drain marker");
    Check(frame.sampleRate == 48000, "frame sample rate");
    Check(frame.frames == 64, "frame length");
    Check(frame.elements.size() == 1, "one element");
    if (frame.elements.size() == 1) {
        const auto& element = frame.elements[0];
        Check(element.type == ElementType::Bed, "element is a bed");
        Check(element.channels == 6, "bed has six channels");
        Check(element.layout == LayoutId::Layout5_1, "bed layout is 5.1");
        Check(element.planar != nullptr && element.planar[0] != nullptr, "bed PCM is present");
        if (element.planar != nullptr && element.planar[0] != nullptr)
            Check(element.planar[0][0] == 0.25f, "bed sample is preserved");
    }

    FFF3FP_SIScene scene{};
    Check(host.GetScene(scene), "scene snapshot is returned");
    Check(scene.elementCount == 1, "scene has one element");
    std::uint32_t latency = 0;
    Check(host.GetLatency(latency), "latency is reported");
    Check(latency == 64, "latency value");

    Check(host.Seek(0, error), "seek");
    Check(host.Flush(error), "flush");
    host.CloseStream();
    Check(!host.HasStream(), "stream closes");
    host.Close();
    Check(!host.Loaded(), "module unloads");

    if (failures == 0) {
        std::printf("[spatial-input-host-test] PASS: v2 element input + scene + capabilities\n");
        return 0;
    }
    return 1;
}
