// Host-side ABI test for LicensedSpatialHost. The test module is built next to
// this executable and passed as argv[1]; no licensed decoder is involved.

#include "3FP/Audio/LicensedSpatialHost.h"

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
    std::fprintf(stderr, "[licensed-host-test] FAIL: %s\n", what);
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
    FFFPlayer::Spatial::LicensedSpatialHost rejected;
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
        std::fprintf(stderr, "[licensed-host-test] usage: %s <SpatialMockModule.dll>\n", argv[0]);
        return 2;
    }
    CheckRejectedApi(argv[1], "licensed-short", "short API table is rejected safely");
    CheckRejectedApi(argv[1], "licensed-version", "wrong API version is rejected safely");
    FFFPlayer::Spatial::LicensedSpatialHost host;
    std::string error;
    std::printf("[licensed-host-test] loading %s\n", argv[1]);
    std::fflush(stdout);
    Check(host.Open(argv[1], error), "module loads");
    std::printf("[licensed-host-test] loaded=%d name=%s\n", host.Loaded() ? 1 : 0, host.Name());
    std::fflush(stdout);
    if (failures != 0) {
        std::fprintf(stderr, "[licensed-host-test] open error: %s\n", error.c_str());
        return 1;
    }
    Check(host.Loaded(), "module reports loaded");
    Check(host.IsAuthorized(0x15003), "AC-3 is authorized by the test module");
    Check(host.IsAuthorized(0x15004), "DTS is authorized by the test module");
    Check(!host.IsAuthorized(0x15002), "AAC is not authorized by the test module");

    FFF3FP_LSStreamDesc desc{};
    desc.size = sizeof(desc);
    desc.version = FFF3FP_LS_API_VERSION;
    desc.codecId = 0x15003;
    desc.sampleRate = 48000;
    desc.sourceChannels = 6;
    desc.targetChannels = 2;
    desc.targetSampleRate = 48000;
    desc.route = FFF3FP_LS_ROUTE_PCM_BINAURAL;
    std::printf("[licensed-host-test] opening stream\n");
    std::fflush(stdout);
    Check(host.OpenStream(desc, error), "stream opens");
    Check(host.HasStream(), "stream is held");

    FFFPlayer::Spatial::LicensedPcm pcm;
    const std::uint8_t packet[4] = {0x0b, 0x77, 0, 0};
    std::printf("[licensed-host-test] decoding\n");
    std::fflush(stdout);
    Check(host.Decode(packet, sizeof(packet), 123456, pcm, error), "access unit decodes");
    Check(pcm.frames == 480, "module frame count");
    Check(pcm.channels == 2, "module channel count");
    Check(pcm.sampleRate == 48000, "module sample rate");
    Check(pcm.spatialProcessed == 1, "module marks spatial processing");
    Check(pcm.interleaved.size() == 960, "interleaved size");
    if (!pcm.interleaved.empty()) {
        Check(pcm.interleaved[0] == 0.25f, "left sample");
        Check(pcm.interleaved[1] == -0.25f, "right sample");
    }
    FFF3FP_LSSceneInfo scene{};
    Check(host.GetSceneInfo(scene), "module reports scene info");
    Check(scene.elementCount == 1, "scene element count");
    if (scene.elementCount == 1) {
        Check(scene.elements[0].id == 1, "scene element id");
        Check(scene.elements[0].type == 1, "scene element type");
        Check(scene.elements[0].channels == 2, "scene element channels");
    }
    Check(host.Flush(error), "flush");
    host.CloseStream();
    Check(!host.HasStream(), "stream closes");
    host.Close();
    Check(!host.Loaded(), "module unloads");

    if (failures == 0) {
        std::printf("[licensed-host-test] PASS: module ABI + PCM handoff\n");
        return 0;
    }
    return 1;
}
