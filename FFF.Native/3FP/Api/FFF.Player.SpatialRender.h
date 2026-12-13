// Kernel-native spatial *render* tuning surface. Additive to
// FFF.Player.Spatial.h, which describes the scene the body renders.
//
// The unified engine owns the only render graph. This header is the narrow
// window the host may use to read and write the parameters that are
// legitimately its business:
//   - monitor output (master trim, mono check)
//   - bed routing policy (auto / direct / downmix / binauralize / off)
//   - HOA decode ceiling and object width/divergence scaling
//   - bass management (enable / crossover / LFE send)
//   - programme limiter (enable / threshold / release)
//   - built-in parametric HRTF (head width / ear height / ITD / brightness /
//     crossfeed)
// and to read a real metering snapshot from the same render graph.
//
// Endpoint geometry (sample rate, channel count, headphone) is derived from the
// active WASAPI endpoint and stays with PlayerSession; capabilities expose the
// resolved values read-only. Dolby/DTS stay out as well; a licensed module never
// renders through this surface.
//
// Every structure is plain-old-data with a size/version pair. Version 2 extends
// the version-1 surface. This build requires the caller to pass the full current
// structure: an older, smaller buffer is rejected explicitly rather than read
// past its end. A host that wants to stay compatible with both versions should
// query Get() first and branch on the returned version/size.

#pragma once

#include <cstdint>

#define FFF3FP_SPATIAL_RENDER_API_VERSION 2u
#define FFF3FP_SPATIAL_RENDER_MAX_CHANNELS 24u
#define FFF3FP_SPATIAL_MAX_ELEMENT_METERS 64u
#define FFF3FP_SPATIAL_MAX_IAMF_PRESENTATIONS 32u
#define FFF3FP_SPATIAL_MAX_SPEAKERS 24u

// Speaker identity for monitor calibration. Values are ABI constants; they
// mirror the engine's SpeakerId order and must not be renumbered.
enum FFF3FPSpatialSpeakerId : std::uint32_t {
    FFF3FP_SPEAKER_UNKNOWN = 0,
    FFF3FP_SPEAKER_FRONT_LEFT = 1,
    FFF3FP_SPEAKER_FRONT_RIGHT = 2,
    FFF3FP_SPEAKER_FRONT_CENTER = 3,
    FFF3FP_SPEAKER_LFE = 4,
    FFF3FP_SPEAKER_BACK_LEFT = 5,
    FFF3FP_SPEAKER_BACK_RIGHT = 6,
    FFF3FP_SPEAKER_FRONT_LEFT_OF_CENTER = 7,
    FFF3FP_SPEAKER_FRONT_RIGHT_OF_CENTER = 8,
    FFF3FP_SPEAKER_BACK_CENTER = 9,
    FFF3FP_SPEAKER_SIDE_LEFT = 10,
    FFF3FP_SPEAKER_SIDE_RIGHT = 11,
    FFF3FP_SPEAKER_TOP_FRONT_LEFT = 12,
    FFF3FP_SPEAKER_TOP_FRONT_CENTER = 13,
    FFF3FP_SPEAKER_TOP_FRONT_RIGHT = 14,
    FFF3FP_SPEAKER_TOP_BACK_LEFT = 15,
    FFF3FP_SPEAKER_TOP_BACK_CENTER = 16,
    FFF3FP_SPEAKER_TOP_BACK_RIGHT = 17,
    FFF3FP_SPEAKER_TOP_SIDE_LEFT = 18,
    FFF3FP_SPEAKER_TOP_SIDE_RIGHT = 19,
    FFF3FP_SPEAKER_WIDE_LEFT = 20,
    FFF3FP_SPEAKER_WIDE_RIGHT = 21,
    FFF3FP_SPEAKER_LFE2 = 22,
};

// One speaker in a layout, in render order. `position` is the same unit-sphere
// point the engine pans against; `azimuthDegrees`/`elevationDegrees` are the
// derived angles so a host never has to re-invent the geometry table.
struct FFF3FPSpatialSpeakerLayoutEntry {
    std::uint32_t speaker;       // FFF3FPSpatialSpeakerId
    std::uint32_t top;           // 1 for a height speaker
    float position[3];           // x right, y up, z forward
    float azimuthDegrees;        // 0 = front, +90 = right
    float elevationDegrees;      // 0 = ear plane, +90 = above
    char name[8];                // short ASCII name, e.g. "TFL"
    std::uint32_t reserved;
};

// A read-only snapshot of one channel-count layout. Ask for the programme bed
// layout or the endpoint layout; the table is static and session-independent.
#define FFF3FP_SPATIAL_SPEAKER_LAYOUT_VERSION 1u
struct FFF3FPSpatialSpeakerLayout {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t channels;
    std::uint32_t reserved;
    FFF3FPSpatialSpeakerLayoutEntry speakers[FFF3FP_SPATIAL_MAX_SPEAKERS];
};

struct FFF3FPSpatialRenderConfig {
    std::uint32_t size;
    std::uint32_t version;
    float masterGainDb;           // -96..+24
    float hrtfHeadWidthScale;     // 0.5..2.0 (1 = average adult head)
    float hrtfEarHeight;          // -1..+1 (negative = ears below the canal axis)
    float hrtfItdScale;           // 0.5..2.0 (1 = 0.65 ms at hard left/right)
    float hrtfBrightnessDb;       // -24..+24 (pinna shelf above the shadow LP)
    float hrtfCrossfeed;          // 0..0.5 (0 = discrete, 0.5 = nearly mono)
    std::uint32_t bassManagement; // 0/1
    float bassCrossoverHz;        // 20..400
    float bassGainDb;             // -24..+24 on the LFE send
    std::uint32_t limiter;        // 0/1
    float limiterThresholdDb;     // -60..0
    float limiterReleaseMs;       // 1..1000
    // --- version 2 ---
    std::uint32_t bedPolicy;      // 0 auto, 1 direct, 2 downmix, 3 upmix
                                  // (fills missing speakers with silence; not a
                                  // synthetic decorrelator), 4 binauralize, 5 off
    std::uint32_t hoaMaxOrder;    // 0..2 decode ceiling for HOA elements
    std::uint32_t monoMonitor;    // 0/1 fold the monitor output to mono
    float objectWidthScale;       // 0..2 multiplier on object width
    float objectDivergenceScale;  // 0..2 multiplier on object divergence
    std::uint32_t reserved;
};

// What the engine can actually do on the current endpoint. The false entries
// exist so the host does not draw dead controls for room correction, loudness
// and head tracking before those nodes exist.
struct FFF3FPSpatialRenderCapabilities {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t headphone;            // 1 when the active endpoint is a stereo pair
    std::uint32_t bassManagement;
    std::uint32_t limiter;
    std::uint32_t hrtf;
    std::uint32_t hrtfPersonalization;  // binaural path is active on this endpoint
    std::uint32_t headTracking;         // reserved: no sensor node yet
    std::uint32_t roomCorrection;       // reserved: needs measured IR
    std::uint32_t loudness;             // reserved: EBU R128 measurement node not wired
                                        // (IAMF declared-loudness normalisation is
                                        // reported by FFF3FP_GetSpatialIamfInfo)
    // --- version 2 ---
    std::uint32_t bedPolicy;
    std::uint32_t hoa;
    std::uint32_t objectWidth;
    std::uint32_t objectDivergence;
    std::uint32_t meter;
    std::uint32_t monoMonitor;
    std::uint32_t outputChannels;
    std::uint32_t renderChannels;
    std::uint32_t sampleRate;
    std::uint32_t reserved;
};

// A real snapshot of the last rendered frame, not an animation. Peaks are
// linear full-scale values; limiterGainDb is the maximum reduction applied in
// that frame (0 = untouched). clipCount is cumulative until reset.
struct FFF3FPSpatialRenderMeter {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t channelCount;
    std::uint32_t clipCount;
    float inputPeak;
    float outputPeak;
    float outputRms;
    float limiterGainDb;
    float lfePeak;
    float channelPeak[FFF3FP_SPATIAL_RENDER_MAX_CHANNELS];
};

// One speaker's monitor calibration. `speaker` is a FFF3FPSpatialSpeakerId.
// Disabled mutes the feed; delay is milliseconds; bassSend controls whether
// that speaker contributes low frequencies to the LFE bus.
struct FFF3FPSpatialSpeakerCalibration {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t speaker;
    std::uint32_t enabled;
    float trimDb;
    float delayMs;
    std::uint32_t bassSend;
    float bassSendDb;
    std::uint32_t reserved;
};

static_assert(sizeof(FFF3FPSpatialSpeakerCalibration) == 36,
    "spatial speaker calibration ABI size changed");
static_assert(sizeof(FFF3FPSpatialSpeakerLayoutEntry) == 40,
    "spatial speaker layout entry ABI size changed");
static_assert(sizeof(FFF3FPSpatialSpeakerLayout) == 976,
    "spatial speaker layout ABI size changed");

static_assert(sizeof(FFF3FPSpatialRenderConfig) == 80,
    "spatial render config ABI size changed");static_assert(sizeof(FFF3FPSpatialRenderCapabilities) == 80,
    "spatial render capabilities ABI size changed");
static_assert(sizeof(FFF3FPSpatialRenderMeter) == 132,
    "spatial render meter ABI size changed");

// One element's monitor state and its last rendered level. Peak/RMS are
// measured after the element trim and spatial placement, before the sum; a
// muted element still reports its activity so the operator can see it move.
struct FFF3FPSpatialElementMeter {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t id;
    std::uint32_t type;          // FFF3FPSpatialSourceType as uint32
    std::uint32_t channels;
    std::uint32_t mute;
    std::uint32_t solo;
    float gainDb;
    float peak;
    float rms;
    std::uint32_t reserved;
};

// BS.1770 programme loudness and true peak measured after the limiter on the
// real monitor output. `valid` becomes 1 after the first 400 ms block.
struct FFF3FPSpatialLoudnessMeter {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t valid;
    std::uint32_t channelCount;
    std::uint32_t blockCount;    // 400 ms blocks in the integrated gate
    float momentaryLufs;         // 400 ms
    float shortTermLufs;         // 3 s
    float integratedLufs;
    float loudnessRangeLu;
    float truePeakDbtp;          // last frame
    float maxTruePeakDbtp;
    float samplePeakDbfs;        // max since reset
    std::uint32_t reserved;
};

static_assert(sizeof(FFF3FPSpatialElementMeter) == 44,
    "spatial element meter ABI size changed");
static_assert(sizeof(FFF3FPSpatialLoudnessMeter) == 52,
    "spatial loudness meter ABI size changed");

// Per-element BS.1770 measurement. Each element has its own K-weighting and
// gating state; `valid` becomes 1 after that element has produced four 100 ms
// blocks. A muted element still measures, exactly like its peak/RMS meter.
struct FFF3FPSpatialElementLoudness {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t id;
    std::uint32_t channels;
    std::uint32_t valid;
    float momentaryLufs;
    float integratedLufs;
    float truePeakDbtp;
    std::uint32_t blockCount;
    std::uint32_t reserved;
};

// One mix presentation advertised by an IAMF stream. Selection is by id;
// `active` marks the one currently decoded.
struct FFF3FPSpatialIamfPresentation {
    std::uint32_t size;
    std::uint32_t version;
    std::uint32_t id;
    std::uint32_t elementCount;
    std::uint32_t active;
    std::uint32_t reserved[3];
};

static_assert(sizeof(FFF3FPSpatialElementLoudness) == 40,
    "spatial element loudness ABI size changed");
static_assert(sizeof(FFF3FPSpatialIamfPresentation) == 32,
    "spatial IAMF presentation ABI size changed");
