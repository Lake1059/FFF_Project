// End-to-end check that PlayerSession's IAMF path publishes the element scene
// and render meter produced by the unified spatial engine.

#include <windows.h>

#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Api/FFF.Player.Spatial.h"

#include <cstdio>
#include <string>

namespace {
void __cdecl OnEvent(void*, const FFF3FPEvent event, const char* detail) {
    std::printf("event=%d %s\n", static_cast<int>(event), detail != nullptr ? detail : "");
}

bool WaitForState(FFF3FPHandle player, FFF3FPState wanted, int timeoutMs) {
    const auto deadline = GetTickCount64() + static_cast<ULONGLONG>(timeoutMs);
    while (GetTickCount64() < deadline) {
        FFF3FPSnapshot snapshot{};
        snapshot.size = sizeof(snapshot);
        snapshot.version = 23;
        if (FFF3FP_GetSnapshot(player, &snapshot) == FFFResult::Success &&
            snapshot.state == wanted) return true;
        Sleep(10);
    }
    return false;
}
} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    if (argc < 2) {
        std::fprintf(stderr, "usage: IamfPlayerSessionTests.exe <file.iamf>\n");
        return 2;
    }
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(com)) {
        std::fprintf(stderr, "CoInitializeEx failed: 0x%08lX\n",
            static_cast<unsigned long>(com));
        return 1;
    }

    FFF3FPConfiguration configuration{};
    configuration.size = sizeof(configuration);
    configuration.version = 20;
    configuration.decodeMode = FFF3FPDecodeMode::Cpu;
    configuration.colorMode = FFF3FPColorMode::MapToSdr;
    configuration.sdrPeakNits = 100.0f;
    configuration.hdrPeakNits = 1000.0f;
    configuration.sdrPaperWhiteNits = 100.0f;
    configuration.preferredAdapterIndex = -1;
    configuration.eventCallback = &OnEvent;

    FFF3FPHandle player = nullptr;
    auto result = FFF3FP_Create(&configuration, &player);
    if (result != FFFResult::Success || player == nullptr) {
        std::fprintf(stderr, "create failed: %d\n", static_cast<int>(result));
        CoUninitialize();
        return 1;
    }

    result = FFF3FP_Open(player, argv[1]);
    std::printf("open=%d\n", static_cast<int>(result));
    if (result != FFFResult::Success) {
        FFF3FP_Destroy(player);
        CoUninitialize();
        return 1;
    }
    if (!WaitForState(player, FFF3FPState::Ready, 3000)) {
        std::fprintf(stderr, "[iamf-session] FAIL: did not reach Ready\n");
        FFF3FP_Destroy(player);
        CoUninitialize();
        return 1;
    }
    const auto playResult = FFF3FP_Play(player);
    std::printf("play=%d\n", static_cast<int>(playResult));
    Sleep(2000);

    FFF3FPSpatialScene scene{};
    scene.size = sizeof(scene);
    result = FFF3FP_GetSpatialScene(player, &scene);
    std::printf("scene=%d route=%u sources=%u\n", static_cast<int>(result),
        static_cast<unsigned>(scene.route), scene.sourceCount);
    for (std::uint32_t index = 0; index < scene.sourceCount && index < 8; ++index) {
        const auto& source = scene.sources[index];
        std::printf("  source id=%u type=%u channels=%u azimuth=%.1f elevation=%.1f\n",
            source.id, static_cast<unsigned>(source.type), source.channelCount,
            static_cast<double>(source.azimuthDegrees),
            static_cast<double>(source.elevationDegrees));
    }

    FFF3FPSpatialRenderMeter meter{};
    meter.size = sizeof(meter);
    result = FFF3FP_GetSpatialRenderMeter(player, &meter);
    std::printf("meter=%d channels=%u peak=%.6f rms=%.6f limiter=%.2f\n",
        static_cast<int>(result), meter.channelCount,
        static_cast<double>(meter.outputPeak), static_cast<double>(meter.outputRms),
        static_cast<double>(meter.limiterGainDb));

    FFF3FPSnapshot snapshot{};
    snapshot.size = sizeof(snapshot);
    snapshot.version = 23;
    result = FFF3FP_GetSnapshot(player, &snapshot);
    std::printf("snapshot=%d iamfActive=%u iamfChannels=%u content=%u\n",
        static_cast<int>(result), snapshot.iamfActive, snapshot.iamfChannels,
        snapshot.iamfContentChannels);

    FFF3FP_Stop(player);
    FFF3FP_Close(player);
    FFF3FP_Destroy(player);
    CoUninitialize();

    const bool sceneOk = scene.sourceCount > 0;
    const bool meterOk = meter.channelCount > 0 && meter.outputPeak > 0.0f;
    const bool iamfOk = snapshot.iamfActive != 0 && snapshot.iamfContentChannels > 2;
    if (!sceneOk || !meterOk || !iamfOk) {
        std::fprintf(stderr,
            "[iamf-session] FAIL: scene=%d meter=%d iamf=%d (content=%u, firstCh=%u, peak=%.6f)\n",
            sceneOk ? 1 : 0, meterOk ? 1 : 0, iamfOk ? 1 : 0,
            snapshot.iamfContentChannels,
            scene.sourceCount > 0 ? scene.sources[0].channelCount : 0u,
            static_cast<double>(meter.outputPeak));
        return 1;
    }
    std::printf("[iamf-session] PASS\n");
    return 0;
}
