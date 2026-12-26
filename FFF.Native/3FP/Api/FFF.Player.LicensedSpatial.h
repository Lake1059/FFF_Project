// Cross-PE licensed spatial audio module ABI.
//
// This is the only path by which Dolby/DTS (or any other authorization-gated
// immersive format) enters 3FP. The kernel does not decode, parse objects from,
// render, HRTF, room-correct, bass-manage or limit these formats. A module does
// all of that and hands back either finished PCM (bed or binaural) or an IEC
// 61937 bitstream. The kernel only routes what it receives.
//
// The module is a separate PE. It may link whatever it is licensed to link; the
// kernel links no such decoder in its default build and rejects the codec ids in
// CodecRouter when no authorized module is present.
//
// Everything here is plain-old-data: no AVFrame, no AVChannelLayout, no FFmpeg
// type or symbol. `codecId` is the FFmpeg AVCodecID as an int32 so a module can
// identify the carrier without sharing a header layout.

#pragma once

#include <cstdint>

#define FFF3FP_LS_API_VERSION 1u
#define FFF3FP_LS_MAX_CHANNELS 24u
#define FFF3FP_LS_MAX_ELEMENTS 64u
#define FFF3FP_LS_MODULE_ENTRY "FFF3FP_GetLicensedSpatialApi"

enum FFF3FP_LSResult : std::int32_t {
    FFF3FP_LS_OK = 0,
    FFF3FP_LS_INVALID_ARGUMENT = 1,
    FFF3FP_LS_NOT_SUPPORTED = 2,
    FFF3FP_LS_NOT_AUTHORIZED = 3,
    FFF3FP_LS_INVALID_STATE = 4,
    FFF3FP_LS_DECODE_ERROR = 5,
    FFF3FP_LS_BUFFER_TOO_SMALL = 6,
};

enum FFF3FP_LSRoute : std::uint32_t {
    FFF3FP_LS_ROUTE_PCM_BED = 0,
    FFF3FP_LS_ROUTE_PCM_BINAURAL = 1,
    FFF3FP_LS_ROUTE_PASSTHROUGH = 2,
};

// What the module is being asked to decode. `codecId` is AVCodecID; extradata is
// the codec's own configuration record, borrowed for the duration of open_stream.
struct FFF3FP_LSStreamDesc {
    std::uint32_t size;
    std::uint32_t version;
    std::int32_t codecId;
    std::uint32_t sampleRate;
    std::uint32_t sourceChannels;
    std::uint32_t targetChannels;
    std::uint32_t targetSampleRate;
    std::uint32_t route;            // FFF3FP_LSRoute
    std::uint32_t headTracking;
    const std::uint8_t* extradata;
    std::uint32_t extradataSize;
    std::uint32_t reserved;
};

// One decoded block. `data` is planar float32: `channels` pointers, each
// `frames` samples. The buffer belongs to the module and remains valid until the
// next decode_render/open/close call on the same stream. The kernel copies it.
struct FFF3FP_LSPcmBlock {
    std::uint32_t size;
    std::uint32_t version;
    const float* const* channels;
    std::uint32_t channelCount;
    std::uint32_t frames;
    std::uint32_t sampleRate;
    std::uint32_t route;            // FFF3FP_LSRoute
    std::uint32_t spatialProcessed; // 1 => kernel must not spatialize again
    std::uint32_t loudnessApplied;
    std::uint32_t limiterApplied;
    std::int64_t position100ns;
};

// Diagnostics only. The kernel never uses this to render; it lets the host show
// what the module found and lets a test assert that objects survived decoding.
struct FFF3FP_LSElementInfo {
    std::uint32_t id;
    std::uint32_t type;             // FFF3FPSpatialSourceType as uint32
    std::uint32_t channels;
    float minGainDb;
    float maxGainDb;
    float defaultGainDb;
};

struct FFF3FP_LSSceneInfo {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t elementCount;
    FFF3FP_LSElementInfo elements[FFF3FP_LS_MAX_ELEMENTS];
    std::uint32_t binaural;
    std::uint32_t headTracking;
    float latencyMilliseconds;
};

// The module's entry table. All pointers are required except where noted.
struct FFF3FP_LicensedSpatialApi {
    std::uint32_t size;
    std::uint32_t version;
    void* context;
    const char* name;

    // Non-zero when this module is authorized for `codecId`.
    std::int32_t(*is_authorized)(void* context, std::int32_t codecId) noexcept;

    // Opens one stream. `stream` is module-owned; the kernel passes it back.
    std::int32_t(*open_stream)(void* context, const FFF3FP_LSStreamDesc* desc,
        void** stream) noexcept;

    // Decodes one access unit and returns at most one PCM block. A module that
    // needs to buffer returns FFF3FP_LS_OK with block->frames == 0; the kernel
    // will call again with the next access unit. `data == nullptr` drains.
    std::int32_t(*decode_render)(void* stream, const std::uint8_t* data,
        std::uint32_t size, std::int64_t position100ns,
        FFF3FP_LSPcmBlock* block) noexcept;

    // Authoring/trim updates. Unknown ids return FFF3FP_LS_NOT_SUPPORTED.
    std::int32_t(*set_param)(void* stream, const void* command) noexcept;

    std::int32_t(*get_scene_info)(void* stream, FFF3FP_LSSceneInfo* info) noexcept;

    // Drops decoder/renderer state after seek/device restart.
    std::int32_t(*flush)(void* stream) noexcept;

    void(*close_stream)(void* stream) noexcept;

    // Called once when the kernel unloads the module. May be null.
    void(*destroy)(void* context) noexcept;
};

// The module exports exactly this symbol. `hostVersion` is
// FFF3FP_LS_API_VERSION; a module returning a different major version is
// rejected by the kernel.
typedef const FFF3FP_LicensedSpatialApi* (*FFF3FP_LSGetApiFn)(std::uint32_t hostVersion);

#ifdef FFFNATIVE_EXPORTS
#define FFF3FP_LS_EXPORT extern "C" __declspec(dllexport)
#else
#define FFF3FP_LS_EXPORT extern "C" __declspec(dllimport)
#endif
