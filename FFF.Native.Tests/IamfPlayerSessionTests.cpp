// End-to-end check that PlayerSession's IAMF path publishes the element scene
// and render meter produced by the unified spatial engine.

#include <windows.h>

#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Api/FFF.Player.Monitor.h"
#include "3FP/Api/FFF.Player.Spatial.h"
#include "IamfScanFixture.h"

#include <cstdio>
#include <exception>
#include <optional>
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
        snapshot.version = 25;
        if (FFF3FP_GetSnapshot(player, &snapshot) == FFFResult::Success &&
            snapshot.state == wanted) return true;
        Sleep(10);
    }
    return false;
}
} // namespace

int RunIamfPlayerSession(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    if (argc > 2) {
        std::fprintf(stderr, "usage: IamfPlayerSessionTests.exe [multichannel-file.iamf]\n");
        return 2;
    }
    // The synthetic fixture is only needed when the caller supplies no file;
    // a caller-supplied fixture must not depend on a writable TEMP directory.
    std::optional<IamfScanFixture::ScopedFixture> fixture;
    if (argc < 2) fixture.emplace(IamfScanFixture::MakeIamfSessionFixture());
    const char* path = argc == 2 ? argv[1] : fixture->Path().c_str();
    std::printf("[iamf-session] material=%s\n", argc == 2 ? "caller supplied multichannel" : "synthetic dual-element LPCM (4 content channels)");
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

    result = FFF3FP_Open(player, path);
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
    // Detailed element loudness is opt-in, like the monitor UI subscription.
    // Querying it without subscribing correctly returns NotFound.
    FFF3FPMonitorSnapshot monitor{};
    monitor.size = sizeof(monitor);
    monitor.version = FFF3FP_MONITOR_VERSION;
    const auto monitorResult = FFF3FP_GetMonitorSnapshot(player, &monitor);
    FFF3FPMonitorCommand subscribe{};
    subscribe.size = sizeof(subscribe);
    subscribe.version = FFF3FP_MONITOR_VERSION;
    subscribe.generation = monitor.generation;
    subscribe.requestId = 1;
    subscribe.action = 3; // subscribe
    subscribe.value = 1;
    const auto subscribeResult = FFF3FP_ApplyMonitorCommand(player, &subscribe);
    FFF3FPMonitorSnapshot subscribed{};
    subscribed.size = sizeof(subscribed);
    subscribed.version = FFF3FP_MONITOR_VERSION;
    const auto subscribedResult = FFF3FP_GetMonitorSnapshot(player, &subscribed);
    std::printf("early-subscribe snapshot=%d apply=%d read=%d subscribed=%u (before Play)\n",
        static_cast<int>(monitorResult), static_cast<int>(subscribeResult),
        static_cast<int>(subscribedResult), subscribed.subscribed);
    if (monitorResult != FFFResult::Success || subscribeResult != FFFResult::Success ||
        subscribedResult != FFFResult::Success || subscribed.subscribed != 1) {
        std::fprintf(stderr, "[iamf-session] FAIL: monitor subscription snapshot=%d apply=%d\n",
            static_cast<int>(monitorResult), static_cast<int>(subscribeResult));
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

    FFF3FPSpatialIamfInfo iamfInfo{};
    iamfInfo.size = sizeof(iamfInfo);
    result = FFF3FP_GetSpatialIamfInfo(player, &iamfInfo);
    std::printf(
        "iamf-info=%d active=%u presentation=%u channels=%u declared=%u "
        "lkfs=%.1f digitalPeak=%.1f truePeak=%.1f range=%u target=%.0f gain=%.2f\n",
        static_cast<int>(result), iamfInfo.active, iamfInfo.mixPresentationId,
        iamfInfo.contentChannels, iamfInfo.declaredLoudness,
        static_cast<double>(iamfInfo.integratedLkfs),
        static_cast<double>(iamfInfo.digitalPeakDbfs),
        static_cast<double>(iamfInfo.truePeakDbfs),
        iamfInfo.loudnessRange,
        static_cast<double>(iamfInfo.normalizationTargetLkfs),
        static_cast<double>(iamfInfo.normalizationGainDb));
    bool loudnessOk = result == FFFResult::Success && iamfInfo.active != 0;
    if (iamfInfo.declaredLoudness != 0) {
        // Exercise the live path: target -23 must produce a finite trim derived
        // from the declared loudness, and reading back must show the target.
        const auto setResult = FFF3FP_SetSpatialIamfNormalization(player, -23.0f);
        Sleep(150);
        FFF3FPSpatialIamfInfo applied{};
        applied.size = sizeof(applied);
        const auto readResult = FFF3FP_GetSpatialIamfInfo(player, &applied);
        std::printf("iamf-normalize set=%d read=%d target=%.0f gain=%.2f\n",
            static_cast<int>(setResult), static_cast<int>(readResult),
            static_cast<double>(applied.normalizationTargetLkfs),
            static_cast<double>(applied.normalizationGainDb));
        loudnessOk = loudnessOk && setResult == FFFResult::Success &&
            readResult == FFFResult::Success &&
            applied.normalizationTargetLkfs < -22.5f &&
            applied.normalizationTargetLkfs > -23.5f &&
            applied.normalizationGainDb > -60.0f && applied.normalizationGainDb < 24.0f;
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
    snapshot.version = 25;
    result = FFF3FP_GetSnapshot(player, &snapshot);
    std::printf("snapshot=%d iamfActive=%u iamfChannels=%u content=%u\n",
        static_cast<int>(result), snapshot.iamfActive, snapshot.iamfChannels,
        snapshot.iamfContentChannels);

    std::uint32_t elementMeterCount = 0;
    const auto elementCountResult = FFF3FP_GetSpatialElementMeterCount(player, &elementMeterCount);
    FFF3FPSpatialElementMeter elementMeter{};
    elementMeter.size = sizeof(elementMeter);
    const auto elementResult = elementMeterCount > 0
        ? FFF3FP_GetSpatialElementMeter(player, 0, &elementMeter) : FFFResult::NotFound;
    std::printf("element-meter count=%u countResult=%d info=%d id=%u channels=%u peak=%.6f rms=%.6f mute=%u solo=%u\n",
        elementMeterCount, static_cast<int>(elementCountResult), static_cast<int>(elementResult),
        elementMeter.id, elementMeter.channels,
        static_cast<double>(elementMeter.peak), static_cast<double>(elementMeter.rms),
        elementMeter.mute, elementMeter.solo);

    std::uint32_t presentationCount = 0;
    const auto presentationCountResult =
        FFF3FP_GetSpatialIamfPresentationCount(player, &presentationCount);
    FFF3FPSpatialIamfPresentation presentation{};
    presentation.size = sizeof(presentation);
    const auto presentationResult = presentationCount > 0
        ? FFF3FP_GetSpatialIamfPresentation(player, 0, &presentation) : FFFResult::NotFound;
    std::printf("presentation count=%u countResult=%d info=%d id=%u elements=%u active=%u\n",
        presentationCount, static_cast<int>(presentationCountResult),
        static_cast<int>(presentationResult), presentation.id, presentation.elementCount,
        presentation.active);
    FFFResult selectResult = FFFResult::InvalidState;
    auto targetPresentation = presentation.id;
    if (argc == 1) targetPresentation = IamfScanFixture::SessionPresentation1;
    if (presentationResult == FFFResult::Success) {
        selectResult = FFF3FP_SetSpatialIamfPresentation(player, targetPresentation);
        Sleep(150);
    }
    FFF3FPSpatialIamfPresentation selected{};
    selected.size = sizeof(selected);
    const auto selectedResult = FFF3FP_GetSpatialIamfPresentation(player, argc == 1 ? 1 : 0, &selected);
    std::printf("presentation-select id=%u result=%d read=%d active=%u\n", targetPresentation,
        static_cast<int>(selectResult), static_cast<int>(selectedResult), selected.active);

    FFF3FPSpatialElementLoudness elementLoudness{};
    elementLoudness.size = sizeof(elementLoudness);
    const auto elementLoudnessResult = elementMeterCount > 0
        ? FFF3FP_GetSpatialElementLoudness(player, elementMeter.id, &elementLoudness)
        : FFFResult::NotFound;
    std::printf("element-loudness result=%d id=%u valid=%u blocks=%u momentary=%.1f integrated=%.1f tp=%.1f\n",
        static_cast<int>(elementLoudnessResult), elementLoudness.id, elementLoudness.valid,
        elementLoudness.blockCount, static_cast<double>(elementLoudness.momentaryLufs),
        static_cast<double>(elementLoudness.integratedLufs),
        static_cast<double>(elementLoudness.truePeakDbtp));

    FFF3FPSpatialLoudnessMeter loudnessMeter{};
    loudnessMeter.size = sizeof(loudnessMeter);
    const auto loudnessResult = FFF3FP_GetSpatialLoudnessMeter(player, &loudnessMeter);
    std::printf("loudness-meter result=%d valid=%u channels=%u blocks=%u momentary=%.1f short=%.1f integrated=%.1f lra=%.1f tp=%.1f maxTp=%.1f\n",
        static_cast<int>(loudnessResult), loudnessMeter.valid, loudnessMeter.channelCount,
        loudnessMeter.blockCount, static_cast<double>(loudnessMeter.momentaryLufs),
        static_cast<double>(loudnessMeter.shortTermLufs),
        static_cast<double>(loudnessMeter.integratedLufs),
        static_cast<double>(loudnessMeter.loudnessRangeLu),
        static_cast<double>(loudnessMeter.truePeakDbtp),
        static_cast<double>(loudnessMeter.maxTruePeakDbtp));
    const auto resetLoudness = FFF3FP_ResetSpatialLoudnessMeter(player);
    FFF3FPSpatialLoudnessMeter resetReadback{};
    resetReadback.size = sizeof(resetReadback);
    const auto resetRead = FFF3FP_GetSpatialLoudnessMeter(player, &resetReadback);
    std::printf("loudness-reset=%d read=%d valid=%u integrated=%.1f\n",
        static_cast<int>(resetLoudness), static_cast<int>(resetRead),
        resetReadback.valid, static_cast<double>(resetReadback.integratedLufs));

    const bool elementMeterOk = elementCountResult == FFFResult::Success &&
        elementMeterCount > 0 && elementResult == FFFResult::Success &&
        elementMeter.channels > 0 && elementMeter.peak > 0.0f &&
        (argc == 2 || elementMeterCount == IamfScanFixture::SessionElementCount);
    const bool loudnessMeterOk = loudnessResult == FFFResult::Success &&
        loudnessMeter.channelCount > 0 && resetLoudness == FFFResult::Success &&
        resetRead == FFFResult::Success && resetReadback.valid == 0 &&
        resetReadback.integratedLufs <= -119.0f;
    const bool presentationOk = presentationCountResult == FFFResult::Success &&
        presentationCount > 0 && presentationResult == FFFResult::Success &&
        presentation.id > 0 && selectResult == FFFResult::Success &&
        selectedResult == FFFResult::Success && selected.active && selected.id == targetPresentation &&
        (argc == 2 || presentationCount == 2);
    const bool elementLoudnessOk = elementLoudnessResult == FFFResult::Success &&
        elementLoudness.id == elementMeter.id && elementLoudness.channels > 0 &&
        elementLoudness.valid != 0 && elementLoudness.blockCount > 0;

    FFF3FP_Stop(player);
    FFF3FP_Close(player);
    FFF3FP_Destroy(player);
    CoUninitialize();

    const bool sceneOk = scene.sourceCount > 0 &&
        (argc == 2 || scene.sourceCount == IamfScanFixture::SessionElementCount);
    const bool meterOk = meter.channelCount > 0 && meter.outputPeak > 0.0f;
    const bool iamfOk = snapshot.iamfActive != 0 && snapshot.iamfContentChannels > 2 &&
        (argc == 2 || snapshot.iamfContentChannels == IamfScanFixture::SessionContentChannels);
    if (!sceneOk || !meterOk || !iamfOk || !loudnessOk || !elementMeterOk ||
        !loudnessMeterOk || !presentationOk || !elementLoudnessOk) {
        std::fprintf(stderr,
            "[iamf-session] FAIL: scene=%d meter=%d iamf=%d loudness=%d elementMeter=%d loudnessMeter=%d presentation=%d elementLoudness=%d (content=%u, firstCh=%u, peak=%.6f)\n",
            sceneOk ? 1 : 0, meterOk ? 1 : 0, iamfOk ? 1 : 0,
            loudnessOk ? 1 : 0, elementMeterOk ? 1 : 0, loudnessMeterOk ? 1 : 0,
            presentationOk ? 1 : 0, elementLoudnessOk ? 1 : 0,
            snapshot.iamfContentChannels,
            scene.sourceCount > 0 ? scene.sources[0].channelCount : 0u,
            static_cast<double>(meter.outputPeak));
        return 1;
    }
    std::printf("[iamf-session] PASS\n");
    return 0;
}

int main(int argc, char** argv) {
    try {
        return RunIamfPlayerSession(argc, argv);
    } catch (const std::exception& error) {
        // Fixture creation can fail when TEMP is unavailable; report it instead
        // of terminating with an unhandled-exception status (0xC0000409).
        std::fprintf(stderr, "[iamf-session] ERROR: %s\n", error.what());
        return 1;
    }
}
