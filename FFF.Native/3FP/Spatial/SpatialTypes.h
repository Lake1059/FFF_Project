#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace FFFPlayer::Spatial {

// Listener space: x = right, y = up, z = forward. Positions are normalized to
// the unit sphere unless noted otherwise; rotations are defined explicitly below.
struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

enum class SpeakerId : std::uint32_t {
    Unknown = 0,
    FrontLeft,
    FrontRight,
    FrontCenter,
    LowFrequency,
    BackLeft,
    BackRight,
    FrontLeftOfCenter,
    FrontRightOfCenter,
    BackCenter,
    SideLeft,
    SideRight,
    TopFrontLeft,
    TopFrontCenter,
    TopFrontRight,
    TopBackLeft,
    TopBackCenter,
    TopBackRight,
    TopSideLeft,
    TopSideRight,
    WideLeft,
    WideRight,
    LowFrequency2,
};

enum class LayoutId : std::uint32_t {
    Unknown = 0,
    Mono,
    Stereo,
    Layout2_1,
    Layout3_0,
    Quad,
    Layout5_0,
    Layout5_1,
    Layout6_1,
    Layout7_1,
    Layout5_1_2,
    Layout5_1_4,
    Layout7_1_2,
    Layout7_1_4,
    Layout9_1_6,
    Auro9_1,
    Auro10_1,
    Custom,
};

enum class ElementType : std::uint32_t {
    Bed = 0,
    Object = 1,
    Hoa = 2,
    Binaural = 3,
};

enum class BedPolicy : std::uint32_t {
    Auto = 0,
    Direct,
    Downmix,
    Upmix,
    Binauralize,
    Off,
};

enum class PreSpatializedMode : std::uint32_t {
    None = 0,
    Bed,
    Binaural,
};

// HOA PCM uses ACN channel ordering (0..8 supported). In listener coordinates
// x=right/y=up/z=forward, first-order SN3D basis is [1, -x, y, z].
// N3D scales each degree l basis by sqrt(2*l+1). FuMa is a legacy marker only:
// producers must explicitly convert its ordering/normalization to ACN first;
// the renderer rejects FuMa rather than silently interpreting it as SN3D.
enum class HoaNormalization : std::uint32_t {
    SN3D = 0,
    N3D,
    FuMa,
};

enum class Route : std::uint32_t {
    Unknown = 0,
    Native,
    ModuleInput,
    ModulePreSpatialized,
    Passthrough,
    Locked,
};

struct ChannelMapEntry {
    std::uint32_t srcChannel = 0;
    SpeakerId speaker = SpeakerId::Unknown;
    float gain = 1.0f;
    std::uint32_t delaySamples = 0;
};

struct SpatialElement {
    std::uint32_t id = 0;
    ElementType type = ElementType::Bed;
    std::uint32_t channels = 0;
    std::uint32_t frames = 0;
    const float* const* planar = nullptr; // channels x frames, valid for this Process() call

    LayoutId layout = LayoutId::Unknown;
    BedPolicy bedPolicy = BedPolicy::Auto;
    std::vector<ChannelMapEntry> channelMap;

    Vec3 position{};
    float width = 0.0f;
    float divergence = 0.0f;
    float gainDb = 0.0f;
    bool screenLock = false;
    std::uint32_t priority = 0;

    std::uint32_t hoaOrder = 0;
    HoaNormalization hoaNormalization = HoaNormalization::SN3D;
    bool editablePosition = false;
    bool editableGain = false;
};

struct ListenerState {
    // Listener pose in degrees: +yaw turns the head right, +pitch looks up,
    // +roll tilts the right ear toward the right shoulder. World-to-listener
    // applies inverse yaw, then inverse pitch, then inverse roll. For example,
    // +90 yaw puts a world-front source on the listener's left. Manual pose is
    // a monitor operation; it never changes the authored Programme reference.
    float yawDegrees = 0.0f;
    float pitchDegrees = 0.0f;
    bool headTracking = false; // no sensor node is connected
    float rollDegrees = 0.0f;
};

// Internal C++ status only; no existing exported v2 ABI structure is extended.
// active describes the last adopted block, ready a prepared graph. A graph
// touched by a discarded IAMF trial cannot be resumed without a new Prepare.
struct SofaNodeStatus {
    bool requested = false;
    bool ready = false;
    bool active = false;
    bool reprepareRequired = false;
    std::uint32_t sampleRate = 0;
    std::string reason = "SOFA disabled; using parametric binaural renderer";
};

struct PresentationState {
    std::uint32_t presentationId = 0;
    std::uint32_t programId = 0;
    bool muted = false;
};

struct SpatialFrame {
    std::int64_t pts = 0;
    std::uint32_t sampleRate = 0;
    std::uint32_t frames = 0;
    PreSpatializedMode preSpatialized = PreSpatializedMode::None;
    std::vector<SpatialElement> elements;
    ListenerState listener;
    PresentationState presentation;
    // The producer applied complete per-sample element + submix authored gain
    // to PCM. Required by strict IAMF programme scans; legacy modules default
    // false and remain accepted by the ordinary live reference entry point.
    bool authoredGainComplete = false;
    // Decoder EOF output contains only postprocessor tail and no element taps.
    // Strict Programme consumers may explicitly ignore this empty source frame.
    bool decoderPostProcessTail = false;
    // Producer-owned scene route. Unknown keeps the legacy native/pre-spatialized
    // inference; a v2 licensed module sets ModuleInput so the host scene and
    // diagnostics expose the real element owner.
    Route route = Route::Unknown;
};

struct SpeakerInfo {
    SpeakerId id = SpeakerId::Unknown;
    Vec3 position{};
    bool active = true;
};

// Per-speaker monitor calibration. The id is the speaker, not the channel;
// disabled mutes the feed, delay is milliseconds at the render sample rate.
struct SpeakerCalibration {
    SpeakerId id = SpeakerId::Unknown;
    bool enabled = true;
    float trimDb = 0.0f;
    float delayMs = 0.0f;
    bool bassSend = true;
    float bassSendDb = 0.0f;
};

struct SpatialElementInfo {
    std::uint32_t id = 0;
    ElementType type = ElementType::Bed;
    std::uint32_t channels = 0;
    LayoutId layout = LayoutId::Unknown;
    float gainDb = 0.0f;
    Vec3 position{};
    float width = 0.0f;
    float divergence = 0.0f;
    bool editablePosition = false;
    bool editableGain = false;
};

// Per-element monitoring state and the last rendered frame's level. Peak/RMS
// are measured after the element trim and spatial placement, before the sum;
// a muted element still reports its activity so the operator can see it.
struct SpatialElementMeter {
    std::uint32_t id = 0;
    ElementType type = ElementType::Bed;
    std::uint32_t channels = 0;
    bool mute = false;
    bool solo = false;
    float gainDb = 0.0f;
    float peak = 0.0f;
    float rms = 0.0f;
};

// Per-element BS.1770 measurement (independent meter per element). The values
// describe the element's own rendered bus before the monitor mute/solo gate, so
// an operator can compare a muted object with the rest of the scene.
struct SpatialElementLoudness {
    std::uint32_t id = 0;
    std::uint32_t channels = 0;
    bool valid = false;
    float momentaryLufs = -120.0f;
    float integratedLufs = -120.0f;
    float truePeakDbtp = -120.0f;
    std::uint32_t blockCount = 0;
};

struct CapabilitySet {
    bool objectPosition = false;
    bool objectWidth = false;
    bool objectDivergence = false;
    bool channelLock = false;
    bool hoa = false;
    bool binaural = false;
    bool headTracking = false;
    bool hrtfPersonalization = false;
    bool bedUpmix = false;
    bool roomCorrection = false;
    bool bassManagement = false;
    bool loudness = false;
    bool limiter = false;
    bool objectExport = false;
    bool preSpatialized = false;
};

struct LatencyInfo {
    std::uint32_t engineFrames = 0;
    std::uint32_t outputFrames = 0;
};

struct SpatialScene {
    std::uint32_t version = 1;
    Route route = Route::Unknown;
    bool preSpatialized = false;
    std::string inputName;
    std::string engineName = "3FP Spatial Engine";
    LayoutId outputLayout = LayoutId::Unknown;
    std::uint32_t outputChannels = 0;
    LayoutId renderLayout = LayoutId::Unknown;
    std::uint32_t renderChannels = 0;
    bool binaural = false;
    std::uint32_t sampleRate = 0;
    std::vector<SpeakerInfo> speakers;
    std::vector<SpatialElementInfo> elements;
    LatencyInfo latency;
    CapabilitySet capabilities;
};

struct SpatialRenderConfig {
    std::uint32_t sampleRate = 0;
    LayoutId outputLayout = LayoutId::Unknown;
    std::uint32_t outputChannels = 0;
    bool headphone = false;
    float masterGainDb = 0.0f;
    // Physical speaker calibration, keyed by speaker. Applied after bass
    // routing, and bypassed for headphones or an already binaural input.
    std::vector<SpeakerCalibration> speakerCalibration;
    // Host routing / decode policy. Auto keeps the per-frame metadata choice.
    BedPolicy bedPolicy = BedPolicy::Auto;
    std::uint32_t hoaMaxOrder = 2;
    bool monoMonitor = false;
    float objectWidthScale = 1.0f;
    float objectDivergenceScale = 1.0f;
    // Built-in parametric HRTF fallback when the optional SOFA node is unavailable.
    float hrtfHeadWidthScale = 1.0f;
    float hrtfEarHeight = 0.0f;
    float hrtfItdScale = 1.0f;
    float hrtfBrightnessDb = 0.0f;
    float hrtfCrossfeed = 0.0f;
    bool bassManagement = false;
    float bassCrossoverHz = 80.0f;
    float bassGainDb = 0.0f;
    bool limiter = false;
    float limiterThresholdDb = -1.0f;
    float limiterReleaseMs = 120.0f;
};

// Last-frame metering snapshot. Linear peaks; limiterGainDb is the maximum
// reduction applied in the frame. clipCount is cumulative until ResetMeters().
struct SpatialMeter {
    float inputPeak = 0.0f;
    float outputPeak = 0.0f;
    float outputRms = 0.0f;
    float limiterGainDb = 0.0f;
    float lfePeak = 0.0f;
    std::array<float, 24> channelPeak{};
    std::uint32_t channelCount = 0;
    std::uint32_t clipCount = 0;
};

class SpatialRenderBuffer {
public:
    void Resize(std::uint32_t channels, std::uint32_t frames);
    void Clear() noexcept;

    std::uint32_t Channels() const noexcept { return channels_; }
    std::uint32_t Frames() const noexcept { return frames_; }
    bool Empty() const noexcept { return channels_ == 0 || frames_ == 0; }

    float* Plane(std::uint32_t channel) noexcept {
        return channel < planes_.size() ? planes_[channel].data() : nullptr;
    }
    const float* Plane(std::uint32_t channel) const noexcept {
        return channel < planes_.size() ? planes_[channel].data() : nullptr;
    }

private:
    std::uint32_t channels_ = 0;
    std::uint32_t frames_ = 0;
    std::vector<std::vector<float>> planes_;
};

struct LayoutDefinition {
    LayoutId id = LayoutId::Unknown;
    const char* name = "Unknown";
    std::uint32_t channels = 0;
    std::array<SpeakerId, 24> speakers{};
};

const LayoutDefinition& GetLayout(LayoutId id) noexcept;
LayoutId LayoutForChannels(std::uint32_t channels) noexcept;
const char* LayoutName(LayoutId id) noexcept;
const char* SpeakerName(SpeakerId id) noexcept;
bool IsTopSpeaker(SpeakerId id) noexcept;
// Unit-sphere position of one speaker in a given bed layout. The layout matters
// for back speakers: 5.x uses a 115-degree surround pair (Dolby/Windows 5.1),
// while 7.1 and immersive beds keep the discrete 135-degree back pair.
Vec3 SpeakerPosition(SpeakerId id, LayoutId layout = LayoutId::Unknown) noexcept;

} // namespace FFFPlayer::Spatial
