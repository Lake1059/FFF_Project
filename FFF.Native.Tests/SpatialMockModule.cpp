// Test-only licensed spatial module. It is not a Dolby/DTS implementation; it
// exists to exercise the host ABI (authorization, open, decode, flush, close)
// without shipping any licensed decoder in the kernel tree.

#include "3FP/Api/FFF.Player.LicensedSpatial.h"
#include "3FP/Api/FFF.Player.SpatialInput.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

namespace {
struct ShortApiHeader {
    std::uint32_t size;
    std::uint32_t version;
};

void* gShortApiAllocation = nullptr;
std::uint32_t gWrongVersionDestroyCalls = 0;
int gWrongVersionContext = 0;

bool MockModeIs(const char* const expected) noexcept {
    char mode[64]{};
    const auto length = GetEnvironmentVariableA("FFF3FP_SPATIAL_MOCK_ABI_MODE",
        mode, static_cast<DWORD>(sizeof(mode)));
    return length > 0 && length < sizeof(mode) && std::strcmp(mode, expected) == 0;
}

const ShortApiHeader* ShortApi(const std::uint32_t version) noexcept {
    if (gShortApiAllocation == nullptr) {
        SYSTEM_INFO info{};
        GetSystemInfo(&info);
        const auto pageSize = static_cast<std::size_t>(info.dwPageSize);
        auto* allocation = static_cast<std::uint8_t*>(VirtualAlloc(nullptr,
            pageSize * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (allocation == nullptr) return nullptr;
        DWORD oldProtection = 0;
        if (!VirtualProtect(allocation + pageSize, pageSize, PAGE_NOACCESS,
                &oldProtection)) {
            VirtualFree(allocation, 0, MEM_RELEASE);
            return nullptr;
        }
        gShortApiAllocation = allocation;
    }

    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const auto pageSize = static_cast<std::size_t>(info.dwPageSize);
    auto* const header = reinterpret_cast<ShortApiHeader*>(
        static_cast<std::uint8_t*>(gShortApiAllocation) + pageSize - sizeof(ShortApiHeader));
    header->size = sizeof(ShortApiHeader);
    header->version = version;
    return header;
}

void WrongVersionDestroy(void*) noexcept {
    ++gWrongVersionDestroyCalls;
}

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

FFF3FP_LicensedSpatialApi kWrongVersionLicensedApi = [] {
    auto api = kApi;
    api.version = FFF3FP_LS_API_VERSION + 1;
    api.context = &gWrongVersionContext;
    api.destroy = WrongVersionDestroy;
    return api;
}();

// ---- v2 input-only mock ------------------------------------------------
struct MockInputStream {
    FFF3FP_SIOpenDesc desc{};
    float planes[6][64]{};
    const float* pointers[6]{};
    bool pending = false;
    std::int64_t pts = 0;
};

std::int32_t SI_IsAuthorized(void*, const std::int32_t codecId) noexcept {
    return codecId == 0x15003 || codecId == 0x15004;
}

std::int32_t SI_OpenStream(void*, const FFF3FP_SIOpenDesc* desc, void** stream) noexcept {
    if (desc == nullptr || stream == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    auto* opened = new (std::nothrow) MockInputStream();
    if (opened == nullptr) return FFF3FP_SI_DECODE_ERROR;
    opened->desc = *desc;
    for (int channel = 0; channel < 6; ++channel) {
        for (auto& sample : opened->planes[channel]) sample = 0.25f;
        opened->pointers[channel] = opened->planes[channel];
    }
    *stream = opened;
    return FFF3FP_SI_OK;
}

std::int32_t SI_PushPacket(void* stream, const std::uint8_t* data,
    const std::uint32_t size, const std::int64_t position100ns,
    const std::uint32_t flags) noexcept {
    auto* opened = static_cast<MockInputStream*>(stream);
    if (opened == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    if ((flags & FFF3FP_SI_PACKET_FLUSH) != 0 || data == nullptr || size == 0) {
        opened->pending = false;
        return FFF3FP_SI_OK;
    }
    opened->pending = true;
    opened->pts = position100ns;
    return FFF3FP_SI_OK;
}

std::int32_t SI_ReadFrame(void* stream, FFF3FP_SIFrame* frame) noexcept {
    auto* opened = static_cast<MockInputStream*>(stream);
    if (opened == nullptr || frame == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    *frame = {};
    frame->size = sizeof(*frame);
    frame->version = FFF3FP_SI_API_VERSION;
    if (!opened->pending) return FFF3FP_SI_NEED_MORE_INPUT;
    frame->sampleRate = opened->desc.outputSampleRate != 0
        ? opened->desc.outputSampleRate : 48000;
    frame->frames = 64;
    frame->elementCount = 1;
    frame->position100ns = opened->pts;
    auto& element = frame->elements[0];
    element.size = sizeof(element);
    element.version = FFF3FP_SI_API_VERSION;
    element.id = 1;
    element.type = FFF3FP_SI_ELEMENT_BED;
    element.channels = 6;
    element.layout = FFF3FP_SI_LAYOUT_5_1;
    element.bedPolicy = FFF3FP_SI_BED_AUTO;
    element.frames = 64;
    element.planar = opened->pointers;
    element.gainDb = 0.0f;
    opened->pending = false;
    return FFF3FP_SI_OK;
}

std::int32_t SI_Seek(void* stream, std::int64_t) noexcept {
    auto* opened = static_cast<MockInputStream*>(stream);
    if (opened == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    opened->pending = false;
    return FFF3FP_SI_OK;
}

std::int32_t SI_Flush(void* stream) noexcept {
    auto* opened = static_cast<MockInputStream*>(stream);
    if (opened == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    opened->pending = false;
    return FFF3FP_SI_OK;
}

std::int32_t SI_GetCapabilities(void*, std::uint32_t* flags) noexcept {
    if (flags == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    *flags = FFF3FP_SI_CAP_OBJECT_POSITION | FFF3FP_SI_CAP_OBJECT_WIDTH |
        FFF3FP_SI_CAP_OBJECT_DIVERGENCE | FFF3FP_SI_CAP_HOA |
        FFF3FP_SI_CAP_SCENE;
    return FFF3FP_SI_OK;
}

std::int32_t SI_GetLatency(void*, std::uint32_t* frames) noexcept {
    if (frames == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    *frames = 64;
    return FFF3FP_SI_OK;
}

std::int32_t SI_GetScene(void* stream, FFF3FP_SIScene* scene) noexcept {
    if (stream == nullptr || scene == nullptr) return FFF3FP_SI_INVALID_ARGUMENT;
    *scene = {};
    scene->size = sizeof(*scene);
    scene->version = FFF3FP_SI_API_VERSION;
    std::snprintf(scene->inputName, sizeof(scene->inputName), "%s", "SpatialInputMock");
    scene->capabilities = FFF3FP_SI_CAP_OBJECT_POSITION | FFF3FP_SI_CAP_OBJECT_WIDTH |
        FFF3FP_SI_CAP_OBJECT_DIVERGENCE | FFF3FP_SI_CAP_HOA | FFF3FP_SI_CAP_SCENE;
    scene->elementCount = 1;
    scene->elements[0].id = 1;
    scene->elements[0].type = FFF3FP_SI_ELEMENT_BED;
    scene->elements[0].channels = 6;
    scene->elements[0].layout = FFF3FP_SI_LAYOUT_5_1;
    return FFF3FP_SI_OK;
}

void SI_CloseStream(void* stream) noexcept { delete static_cast<MockInputStream*>(stream); }
void SI_Destroy(void*) noexcept {}

const FFF3FP_SpatialInputApi kInputApi{
    sizeof(FFF3FP_SpatialInputApi),
    FFF3FP_SI_API_VERSION,
    nullptr,
    "SpatialInputMock",
    SI_IsAuthorized,
    SI_OpenStream,
    SI_PushPacket,
    SI_ReadFrame,
    SI_Seek,
    SI_Flush,
    SI_GetCapabilities,
    SI_GetLatency,
    SI_GetScene,
    SI_CloseStream,
    SI_Destroy,
};

FFF3FP_SpatialInputApi kWrongVersionInputApi = [] {
    auto api = kInputApi;
    api.version = FFF3FP_SI_API_VERSION + 1;
    api.context = &gWrongVersionContext;
    api.destroy = WrongVersionDestroy;
    return api;
}();
} // namespace

extern "C" __declspec(dllexport) const FFF3FP_LicensedSpatialApi*
FFF3FP_GetLicensedSpatialApi(const std::uint32_t hostVersion) {
    if (hostVersion != FFF3FP_LS_API_VERSION) return nullptr;
    if (MockModeIs("licensed-short"))
        return reinterpret_cast<const FFF3FP_LicensedSpatialApi*>(ShortApi(FFF3FP_LS_API_VERSION));
    if (MockModeIs("licensed-version")) return &kWrongVersionLicensedApi;
    return &kApi;
}

extern "C" __declspec(dllexport) const FFF3FP_SpatialInputApi*
FFF3FP_GetSpatialInputApi(const std::uint32_t hostVersion) {
    if (hostVersion != FFF3FP_SI_API_VERSION) return nullptr;
    if (MockModeIs("spatial-input-short"))
        return reinterpret_cast<const FFF3FP_SpatialInputApi*>(ShortApi(FFF3FP_SI_API_VERSION));
    if (MockModeIs("spatial-input-version")) return &kWrongVersionInputApi;
    return &kInputApi;
}

extern "C" __declspec(dllexport) std::uint32_t
FFF3FP_MockWrongVersionDestroyCalls() {
    return gWrongVersionDestroyCalls;
}

BOOL WINAPI DllMain(HINSTANCE, const DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_DETACH && gShortApiAllocation != nullptr) {
        VirtualFree(gShortApiAllocation, 0, MEM_RELEASE);
        gShortApiAllocation = nullptr;
    }
    return TRUE;
}
