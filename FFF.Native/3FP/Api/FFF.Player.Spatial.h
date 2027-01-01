// Kernel-native spatial audio surface. This header describes the scene model
// the body renders itself: ordinary channel beds and open IAMF elements. It
// deliberately contains no Dolby/DTS type, decoder, or rendering recipe. Those
// formats cross the separate LicensedSpatial ABI and are decoded/rendered by a
// module, never by this kernel.
//
// Additive surface: no FFF3FPSnapshot field, no offset pin, and no bump of
// PlayerApiVersion. All structures are plain-old-data with a size/version pair
// so a host built against an older header can still call the new exports.

#pragma once

#include <cstdint>

#define FFF3FP_SPATIAL_API_VERSION 1u
#define FFF3FP_SPATIAL_MAX_SOURCES 64u
#define FFF3FP_SPATIAL_MAX_CHANNELS 24u

// What the source is, not which codec carried it. A licensed module can expose
// objects through the same scene model after it has decoded them; the kernel
// never infers this from a Dolby/DTS bitstream.
enum class FFF3FPSpatialSourceType : std::uint32_t {
    Bed = 0,
    Object = 1,
    Hoa = 2,
    Aux = 3,
};

// KernelNative: the body decoded and renders this scene.
// ModuleLicensed: a licensed module decoded/rendered it; the body only routes PCM.
// ModulePassthrough: the module handed the body an IEC 61937 bitstream.
// Locked: the content needs a module that is not present or not authorized.
enum class FFF3FPSpatialRoute : std::uint32_t {
    KernelNative = 0,
    ModuleLicensed = 1,
    ModulePassthrough = 2,
    Locked = 3,
};

enum class FFF3FPSpatialChannelLayout : std::uint32_t {
    Unknown = 0,
    Mono = 1,
    Stereo = 2,
    Surround51 = 3,
    Surround71 = 4,
    Immersive714 = 5,
    Binaural = 6,
};

// A source the kernel can place. `position` is a Cartesian unit-sphere point
// unless `polar` is non-zero, in which case azimuth/elevation are degrees.
// `gainDb` is the authoring/trim gain; `spread` is 0..1 and only meaningful for
// object sources.
struct FFF3FPSpatialSource {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t id;
    FFF3FPSpatialSourceType type;
    std::uint32_t channelCount;
    FFF3FPSpatialChannelLayout layout;
    float position[3];
    float azimuthDegrees;
    float elevationDegrees;
    float gainDb;
    float spread;
    std::uint32_t polar;
    std::uint32_t reserved;
};

// The scene is the single input to the kernel renderer. The body fills it from
// IAMF element metadata or from an ordinary channel layout; a module fills it
// only for diagnostics, never to make the body render licensed content.
struct FFF3FPSpatialScene {
    std::uint32_t size;
    std::uint32_t version;
    FFF3FPSpatialRoute route;
    std::uint32_t sourceCount;
    FFF3FPSpatialSource sources[FFF3FP_SPATIAL_MAX_SOURCES];
    float listenerAzimuthDegrees;
    float listenerElevationDegrees;
    float listenerDistanceMeters;
    std::uint32_t headTracking;
};

// One authoring/trim update. `targetId` 0 means the whole bed; a non-zero id
// addresses one IAMF audio element or one module-exported object.
struct FFF3FPSpatialCommand {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t targetId;
    std::uint32_t command;
    float value[4];
};

// command values for FFF3FPSpatialCommand::command.
enum class FFF3FPSpatialCommandKind : std::uint32_t {
    SetGainDb = 0,
    SetPosition = 1,
    SetSpread = 2,
    SetHeadRotation = 3,
    SetRoomAmount = 4,
    SetBassManagement = 5,
    Reset = 6,
};

// One adjustable element as reported by the kernel's IAMF path. This is a
// plain-data view; the kernel copies its internal element table into it.
struct FFF3FPSpatialElementInfo {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t id;
    std::uint32_t type;          // FFF3FPSpatialSourceType as uint32
    std::uint32_t channels;
    float minGainDb;
    float maxGainDb;
};

// IAMF presentation facts a host needs in order to label a professional
// monitor honestly: what the bitstream declares about loudness, and what trim
// the kernel would apply for the selected normalisation target.
//
// `declaredLoudness` is 0 when the stream's Mix Presentation carries no
// LoudnessInfo entry for the matched layout. In that case the numeric fields
// are zero and a UI must say "not declared" -- 0 LUFS would be a fabricated
// measurement, not metadata. Nothing here is an EBU R128 measurement.
struct FFF3FPSpatialIamfInfo {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t active;              // 1 while an IAMF track is open
    std::uint32_t mixPresentationId;
    std::uint32_t subMixIndex;
    std::uint32_t contentChannels;
    std::uint32_t declaredLoudness;     // 1 when LoudnessInfo exists
    std::uint32_t hasTruePeak;          // 1 when the entry carries true peak
    float integratedLkfs;
    float digitalPeakDbfs;
    float truePeakDbfs;
    std::uint32_t loudnessRange;        // LU, as declared
    float normalizationTargetLkfs;      // 0 = off
    float normalizationGainDb;          // trim the engine applies now
};

// The host marshals this scene by hand; keep its layout pinned so a field
// addition cannot silently desynchronize the managed copy.
static_assert(sizeof(FFF3FPSpatialSource) == 60, "spatial source ABI size changed");
static_assert(sizeof(FFF3FPSpatialScene) == 3872, "spatial scene ABI size changed");
static_assert(sizeof(FFF3FPSpatialIamfInfo) == 56, "spatial IAMF info ABI size changed");
