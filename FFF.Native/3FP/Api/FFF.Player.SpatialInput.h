// Cross-PE spatial *input* module ABI (v2).
//
// A licensed module only unlocks the bitstream. It decodes Dolby/DTS/AC-4 (or
// another authorized format) into PCM plus the element metadata that the format
// carries, and hands that frame to 3FP. 3FP owns the scene graph, panning,
// HOA decode, binaural/HRTF, bass management, loudness and output routing. A
// module must not write to an output device and must not return a finished
// binaural mix through this ABI.
//
// This is deliberately plain C: no AVFrame, no AVChannelLayout, no std::vector
// and no FFmpeg symbol crosses the PE boundary. `codecId` is the FFmpeg
// AVCodecID as int32 only so the module can identify its carrier.

#pragma once

#include <cstddef>
#include <cstdint>

#define FFF3FP_SI_API_VERSION 2u
#define FFF3FP_SI_MAX_CHANNELS 32u
#define FFF3FP_SI_MAX_ELEMENTS 64u
#define FFF3FP_SI_MODULE_ENTRY "FFF3FP_GetSpatialInputApi"

enum FFF3FP_SIResult : std::int32_t {
    FFF3FP_SI_OK = 0,
    FFF3FP_SI_INVALID_ARGUMENT = 1,
    FFF3FP_SI_NOT_SUPPORTED = 2,
    FFF3FP_SI_NOT_AUTHORIZED = 3,
    FFF3FP_SI_INVALID_STATE = 4,
    FFF3FP_SI_DECODE_ERROR = 5,
    FFF3FP_SI_BUFFER_TOO_SMALL = 6,
    FFF3FP_SI_END_OF_STREAM = 7,
    FFF3FP_SI_NEED_MORE_INPUT = 8,
};

// Mirrors FFFPlayer::Spatial::LayoutId. Kept numeric so the module does not
// include a C++ header; the host validates the range.
enum FFF3FP_SILayout : std::uint32_t {
    FFF3FP_SI_LAYOUT_UNKNOWN = 0,
    FFF3FP_SI_LAYOUT_MONO = 1,
    FFF3FP_SI_LAYOUT_STEREO = 2,
    FFF3FP_SI_LAYOUT_2_1 = 3,
    FFF3FP_SI_LAYOUT_3_0 = 4,
    FFF3FP_SI_LAYOUT_QUAD = 5,
    FFF3FP_SI_LAYOUT_5_0 = 6,
    FFF3FP_SI_LAYOUT_5_1 = 7,
    FFF3FP_SI_LAYOUT_6_1 = 8,
    FFF3FP_SI_LAYOUT_7_1 = 9,
    FFF3FP_SI_LAYOUT_5_1_2 = 10,
    FFF3FP_SI_LAYOUT_5_1_4 = 11,
    FFF3FP_SI_LAYOUT_7_1_2 = 12,
    FFF3FP_SI_LAYOUT_7_1_4 = 13,
    FFF3FP_SI_LAYOUT_9_1_6 = 14,
    FFF3FP_SI_LAYOUT_AURO_9_1 = 15,
    FFF3FP_SI_LAYOUT_AURO_10_1 = 16,
    FFF3FP_SI_LAYOUT_CUSTOM = 17,
};

enum FFF3FP_SIElementType : std::uint32_t {
    FFF3FP_SI_ELEMENT_BED = 0,
    FFF3FP_SI_ELEMENT_OBJECT = 1,
    FFF3FP_SI_ELEMENT_HOA = 2,
    FFF3FP_SI_ELEMENT_BINAURAL = 3,
};

enum FFF3FP_SIBedPolicy : std::uint32_t {
    FFF3FP_SI_BED_AUTO = 0,
    FFF3FP_SI_BED_DIRECT = 1,
    FFF3FP_SI_BED_DOWNMIX = 2,
    FFF3FP_SI_BED_UPMIX = 3,
    FFF3FP_SI_BED_BINAURALIZE = 4,
    FFF3FP_SI_BED_OFF = 5,
};

enum FFF3FP_SIHoaNormalization : std::uint32_t {
    FFF3FP_SI_HOA_SN3D = 0,
    FFF3FP_SI_HOA_N3D = 1,
    FFF3FP_SI_HOA_FUMA = 2,
};

enum FFF3FP_SIPreSpatialized : std::uint32_t {
    FFF3FP_SI_PRE_NONE = 0,
    FFF3FP_SI_PRE_BED = 1,
    FFF3FP_SI_PRE_BINAURAL = 2,
};

// Element flags.
enum FFF3FP_SIElementFlag : std::uint32_t {
    FFF3FP_SI_EFLAG_EDITABLE_POSITION = 1u << 0,
    FFF3FP_SI_EFLAG_EDITABLE_GAIN = 1u << 1,
    FFF3FP_SI_EFLAG_SCREEN_LOCK = 1u << 2,
    FFF3FP_SI_EFLAG_CHANNEL_LOCK = 1u << 3,
};

// Capability flags reported by get_capabilities().
enum FFF3FP_SICapability : std::uint32_t {
    FFF3FP_SI_CAP_OBJECT_POSITION = 1u << 0,
    FFF3FP_SI_CAP_OBJECT_WIDTH = 1u << 1,
    FFF3FP_SI_CAP_OBJECT_DIVERGENCE = 1u << 2,
    FFF3FP_SI_CAP_CHANNEL_LOCK = 1u << 3,
    FFF3FP_SI_CAP_HOA = 1u << 4,
    FFF3FP_SI_CAP_BINAURAL = 1u << 5,
    FFF3FP_SI_CAP_HEAD_TRACKING = 1u << 6,
    FFF3FP_SI_CAP_SCENE = 1u << 7,
    FFF3FP_SI_CAP_PRE_SPATIALIZED = 1u << 8,
};

// Optional per-channel speaker map appended to FFF3FP_SIElement. Values mirror
// FFFPlayer::Spatial::SpeakerId but remain a plain ABI contract.
enum FFF3FP_SISpeakerId : std::uint32_t {
    FFF3FP_SI_SPEAKER_UNKNOWN = 0,
    FFF3FP_SI_SPEAKER_FRONT_LEFT,
    FFF3FP_SI_SPEAKER_FRONT_RIGHT,
    FFF3FP_SI_SPEAKER_FRONT_CENTER,
    FFF3FP_SI_SPEAKER_LOW_FREQUENCY,
    FFF3FP_SI_SPEAKER_BACK_LEFT,
    FFF3FP_SI_SPEAKER_BACK_RIGHT,
    FFF3FP_SI_SPEAKER_FRONT_LEFT_OF_CENTER,
    FFF3FP_SI_SPEAKER_FRONT_RIGHT_OF_CENTER,
    FFF3FP_SI_SPEAKER_BACK_CENTER,
    FFF3FP_SI_SPEAKER_SIDE_LEFT,
    FFF3FP_SI_SPEAKER_SIDE_RIGHT,
    FFF3FP_SI_SPEAKER_TOP_FRONT_LEFT,
    FFF3FP_SI_SPEAKER_TOP_FRONT_CENTER,
    FFF3FP_SI_SPEAKER_TOP_FRONT_RIGHT,
    FFF3FP_SI_SPEAKER_TOP_BACK_LEFT,
    FFF3FP_SI_SPEAKER_TOP_BACK_CENTER,
    FFF3FP_SI_SPEAKER_TOP_BACK_RIGHT,
    FFF3FP_SI_SPEAKER_TOP_SIDE_LEFT,
    FFF3FP_SI_SPEAKER_TOP_SIDE_RIGHT,
    FFF3FP_SI_SPEAKER_WIDE_LEFT,
    FFF3FP_SI_SPEAKER_WIDE_RIGHT,
    FFF3FP_SI_SPEAKER_LOW_FREQUENCY_2,
};

// One decoded element. `planar` is owned by the module and is valid until the
// next read_frame/push_packet/seek/flush/close_stream call on the same stream.
// The host copies rendered output, never the source planes.
struct FFF3FP_SIElement {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t id;
    std::uint32_t type;              // FFF3FP_SIElementType
    std::uint32_t channels;
    std::uint32_t layout;            // FFF3FP_SILayout
    std::uint32_t bedPolicy;         // FFF3FP_SIBedPolicy
    std::uint32_t hoaOrder;
    std::uint32_t hoaNormalization;  // FFF3FP_SIHoaNormalization
    std::uint32_t flags;             // FFF3FP_SIElementFlag
    std::uint32_t frames;
    std::uint32_t reserved;
    const float* const* planar;      // channels x frames, planar float32
    float position[3];               // x, y, z; +z is front
    float width;
    float divergence;
    float gainDb;
    // Size-gated extension. A custom layout without this map must be rejected
    // by the host instead of being guessed as the first speaker.
    std::uint32_t channelMapCount;
    std::uint32_t channelMap[FFF3FP_SI_MAX_CHANNELS];
};

struct FFF3FP_SIFrame {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t sampleRate;
    std::uint32_t frames;
    std::uint32_t preSpatialized;    // FFF3FP_SIPreSpatialized
    std::uint32_t elementCount;
    std::int64_t position100ns;
    FFF3FP_SIElement elements[FFF3FP_SI_MAX_ELEMENTS];
};

struct FFF3FP_SIOpenDesc {
    std::uint32_t size;
    std::uint32_t version;
    std::int32_t codecId;            // FFmpeg AVCodecID
    std::uint32_t sourceSampleRate;
    std::uint32_t sourceChannels;
    std::uint32_t sourceLayout;      // FFF3FP_SILayout
    std::uint32_t outputSampleRate;
    std::uint32_t outputChannels;
    std::uint32_t outputLayout;      // FFF3FP_SILayout
    std::uint32_t headphone;
    std::uint32_t headTracking;
    std::uint32_t flags;             // reserved, must be 0
    const std::uint8_t* extradata;
    std::uint32_t extradataSize;
    std::uint32_t reserved;
};

struct FFF3FP_SIElementInfo {
    std::uint32_t id;
    std::uint32_t type;              // FFF3FP_SIElementType
    std::uint32_t channels;
    std::uint32_t layout;            // FFF3FP_SILayout
    std::uint32_t hoaOrder;
    std::uint32_t flags;
    float position[3];
    float width;
    float divergence;
    float gainDb;
};

struct FFF3FP_SIScene {
    std::uint32_t size;
    std::uint32_t version;
    char inputName[64];
    std::uint32_t capabilities;      // FFF3FP_SICapability
    std::uint32_t elementCount;
    FFF3FP_SIElementInfo elements[FFF3FP_SI_MAX_ELEMENTS];
};

// Push-packet flags.
enum FFF3FP_SIPacketFlag : std::uint32_t {
    FFF3FP_SI_PACKET_DISCONTINUITY = 1u << 0,
    FFF3FP_SI_PACKET_FLUSH = 1u << 1,
};

struct FFF3FP_SpatialInputApi {
    std::uint32_t size;
    std::uint32_t version;
    void* context;
    const char* name;

    // Non-zero when this module is authorized for `codecId`.
    std::int32_t(*is_authorized)(void* context, std::int32_t codecId) noexcept;

    // Starts one decode stream. `stream` is module-owned and is passed back.
    std::int32_t(*open_stream)(void* context, const FFF3FP_SIOpenDesc* desc,
        void** stream) noexcept;

    // Pushes one access unit. `data == nullptr && size == 0` drains the decoder.
    std::int32_t(*push_packet)(void* stream, const std::uint8_t* data,
        std::uint32_t size, std::int64_t position100ns,
        std::uint32_t flags) noexcept;

    // Returns one decoded frame. `frame->frames == 0` with FFF3FP_SI_OK means
    // "no frame yet"; FFF3FP_SI_NEED_MORE_INPUT is equivalent. The host loops
    // until it gets a frame or an end/error result.
    std::int32_t(*read_frame)(void* stream, FFF3FP_SIFrame* frame) noexcept;

    std::int32_t(*seek)(void* stream, std::int64_t position100ns) noexcept;
    std::int32_t(*flush)(void* stream) noexcept;
    std::int32_t(*get_capabilities)(void* stream, std::uint32_t* flags) noexcept;
    std::int32_t(*get_latency)(void* stream, std::uint32_t* frames) noexcept;
    std::int32_t(*get_scene)(void* stream, FFF3FP_SIScene* scene) noexcept;
    void(*close_stream)(void* stream) noexcept;
    void(*destroy)(void* context) noexcept;
};

typedef const FFF3FP_SpatialInputApi* (*FFF3FP_SIGetApiFn)(std::uint32_t hostVersion);

#ifdef FFFNATIVE_EXPORTS
#define FFF3FP_SI_EXPORT extern "C" __declspec(dllexport)
#else
#define FFF3FP_SI_EXPORT extern "C" __declspec(dllimport)
#endif
