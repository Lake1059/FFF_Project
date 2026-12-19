#include "3FP/Api/FFF.Player.Api.h"

#include <cstdio>
#include <cstdint>
#include <memory>

namespace {

FFF3FPHandle CreatePlayer() {
    FFF3FPConfiguration config{};
    config.size = sizeof(config);
    config.version = FFF3FP_GetApiVersion();
    config.decodeMode = FFF3FPDecodeMode::Cpu;
    config.colorMode = FFF3FPColorMode::MapToSdr;
    config.sdrPeakNits = 100.0f;
    config.hdrPeakNits = 1000.0f;
    config.sdrPaperWhiteNits = 100.0f;
    config.preferredAdapterIndex = -1;
    FFF3FPHandle player = nullptr;
    return FFF3FP_Create(&config, &player) == FFFResult::Success ? player : nullptr;
}

void SetIdentity(FFF3FPColorTransformPayload& payload) {
    for (std::uint32_t i = 0; i < 3; ++i)
        payload.outputMatrix[i * 3 + i] = 1.0f;
}

FFFResult Install(FFF3FPHandle player, FFF3FPColorTransformPayload& payload,
    const std::uint32_t kindVersion) {
    FFF3FPDynamicMetadataPacket packet{};
    packet.size = sizeof(packet);
    packet.version = 1;
    packet.kind = static_cast<std::uint32_t>(FFF3FPDynamicMetadataKind::ExternalColorTransform);
    packet.kindVersion = kindVersion;
    packet.payloadSize = sizeof(payload);
    packet.payload = &payload;
    return FFF3FP_SetDynamicMetadata(player, &packet, 1);
}

bool Expect(const char* label, const FFFResult actual, const FFFResult expected) {
    std::printf("%s: actual=%d expected=%d\n", label,
        static_cast<int>(actual), static_cast<int>(expected));
    return actual == expected;
}

} // namespace

int main() {
    FFF3FPHandle player = CreatePlayer();
    if (player == nullptr) {
        std::printf("FAIL: could not create a player\n");
        return 1;
    }

    auto payload = std::make_unique<FFF3FPColorTransformPayload>();
    payload->size = sizeof(*payload);
    payload->lutResolution = kColorTransformLutResolution;
    payload->version = 2;
    payload->lutDomain = 2;
    SetIdentity(*payload);

    int failures = 0;
    failures += !Expect("v2-domain2-identity",
        Install(player, *payload, 2), FFFResult::Success);
    failures += !Expect("payload-kind-version-mismatch",
        Install(player, *payload, 1), FFFResult::InvalidArgument);

    payload->version = 1;
    failures += !Expect("v1-domain2-rejected",
        Install(player, *payload, 1), FFFResult::InvalidArgument);

    payload->version = 2;
    payload->outputMatrix[1] = 0.125f;
    failures += !Expect("v2-domain2-non-identity-matrix-rejected",
        Install(player, *payload, 2), FFFResult::InvalidArgument);

    payload->outputMatrix[1] = 0.0f;
    payload->version = 1;
    payload->lutDomain = 1;
    failures += !Expect("v1-domain1-still-accepted",
        Install(player, *payload, 1), FFFResult::Success);

    FFF3FP_Destroy(player);
    if (failures != 0) {
        std::printf("FAIL: %d color-transform payload case(s)\n", failures);
        return 1;
    }
    std::printf("PASS: color-transform payload validation\n");
    return 0;
}
