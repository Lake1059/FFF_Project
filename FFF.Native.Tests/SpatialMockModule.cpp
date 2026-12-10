// Test-only licensed spatial module. It is not a Dolby/DTS implementation; it
// exists to exercise the host ABI (authorization, open, decode, flush, close)
// without shipping any licensed decoder in the kernel tree.

#include "3FP/Api/FFF.Player.LicensedSpatial.h"

#include <cstdint>
#include <cstring>
#include <new>

namespace {
struct MockStream {
    FFF3FP_LSStreamDesc desc{};
    float left[480]{};
    float right[480]{};
    const float* planes[2]{};
};

int32_t IsAuthorized(void*, const int32_t codecId) noexcept {
    // Stand-in ids: AC-3 and DTS. The host test only needs a stable answer.
    return codecId == 0x15003 || codecId == 0x15004;
}

int32_t OpenStream(void*, const FFF3FP_LSStreamDesc* desc, void** stream) noexcept {
    if (desc == nullptr || stream == nullptr) return FFF3FP_LS_INVALID_ARGUMENT;
    auto* opened = new (std::nothrow) MockStream();
    if (opened == nullptr) return FFF3FP_LS_DECODE_ERROR;
    opened->desc = *desc;
    *stream = opened;
    return FFF3FP_LS_OK;
}

int32_t DecodeRender(void* stream, const std::uint8_t* data, const std::uint32_t size,
    const std::int64_t position100ns, FFF3FP_LSPcmBlock* block) noexcept {
    auto* opened = static_cast<MockStream*>(stream);
    if (opened == nullptr || block == nullptr) return FFF3FP_LS_INVALID_ARGUMENT;
    *block = {};
    block->size = sizeof(*block);
    block->version = FFF3FP_LS_API_VERSION;
    if (data == nullptr) {
        block->frames = 0;
        return FFF3FP_LS_OK;
    }
    (void)size;
    for (auto& sample : opened->left) sample = 0.25f;
    for (auto& sample : opened->right) sample = -0.25f;
    opened->planes[0] = opened->left;
    opened->planes[1] = opened->right;
    block->channels = opened->planes;
    block->channelCount = 2;
    block->frames = 480;
    block->sampleRate = 48000;
    block->route = FFF3FP_LS_ROUTE_PCM_BINAURAL;
    block->spatialProcessed = 1;
    block->loudnessApplied = 1;
    block->limiterApplied = 1;
    block->position100ns = position100ns;
    return FFF3FP_LS_OK;
}

int32_t SetParam(void*, const void*) noexcept { return FFF3FP_LS_NOT_SUPPORTED; }

int32_t GetSceneInfo(void* stream, FFF3FP_LSSceneInfo* info) noexcept {
    if (stream == nullptr || info == nullptr) return FFF3FP_LS_INVALID_ARGUMENT;
    *info = {};
    info->size = sizeof(*info);
    info->version = FFF3FP_LS_API_VERSION;
    info->elementCount = 1;
    info->elements[0].id = 1;
    info->elements[0].type = 1;
    info->elements[0].channels = 2;
    info->binaural = 1;
    return FFF3FP_LS_OK;
}

int32_t Flush(void*) noexcept { return FFF3FP_LS_OK; }
void CloseStream(void* stream) noexcept { delete static_cast<MockStream*>(stream); }
void Destroy(void*) noexcept {}

const FFF3FP_LicensedSpatialApi kApi{
    sizeof(FFF3FP_LicensedSpatialApi),
    FFF3FP_LS_API_VERSION,
    nullptr,
    "SpatialMockModule",
    IsAuthorized,
    OpenStream,
    DecodeRender,
    SetParam,
    GetSceneInfo,
    Flush,
    CloseStream,
    Destroy,
};
} // namespace

extern "C" __declspec(dllexport) const FFF3FP_LicensedSpatialApi*
FFF3FP_GetLicensedSpatialApi(const std::uint32_t hostVersion) {
    if (hostVersion != FFF3FP_LS_API_VERSION) return nullptr;
    return &kApi;
}
