#pragma once

#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Api/FFF.Player.AudioRenderPlug.h"
#include "3FP/Api/FFF.Player.AudioPassthrough.h"
#include "3FP/Audio/WasapiRenderer.h"
#include "3FP/Audio/AsrAudioTap.h"
#include "3FP/Audio/AudioPassthrough.h"
#include "3FP/Core/AvifItemProbe.h"
#include "3FP/Core/AvifTileGridComposer.h"
#include "3FP/Core/GainMapProbe.h"
#include "3FP/Core/PlacementPolicy.h"
#include "3FP/Core/PlaybackPerformancePolicy.h"
// Contract v1 (header-only in this step): pulling it in here makes the layout and
// value static_asserts compile instead of sitting uninstantiated in a header.
#include "3FP/Core/MemoryBudgetArbiter.h"
#include "3FP/Core/RawStillSource.h"
#include "3FP/IO/IoOptions.h"
#include "3FP/IO/IoBudgetMath.h"
#include "3FP/IO/InputPacketPump.h"
#include "3FP/IO/PacketCache.h"
#include "3FP/IO/ProgressWatchdog.h"
#include "3FP/IO/RouteBudgetArbiter.h"
// IAMF needs the AOM reference decoder: FFmpeg splits an IAMF element into
// dependent substreams and never mixes them (see IamfAudioDecoder.h).
#include "3FP/Audio/IamfAudioDecoder.h"
#include "3FP/Audio/LicensedSpatialHost.h"
#include "3FP/Audio/SpatialInputHost.h"
#include "3FP/Audio/SpatialAudioBridge.h"
#include "3FP/Audio/MonitorProgrammeHistory.h"
#include "3FP/Audio/MonitorProgrammeAcceptance.h"
#include "3FP/Audio/MonitorProcessor.h"
#include "3FP/Audio/MonitorAcousticsControl.h"
#include "3FP/Render/VideoRenderer.h"
#include "Shared/Ffmpeg/SharedFileInput.h"
#include "3FP/Disc/DiscInput.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <utility>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

struct AVCodecContext;
struct AVBSFContext;
struct AVCodec;
struct AVFormatContext;
struct AVFrame;
struct AVPacket;
struct AVBufferRef;
struct AVFilterGraph;
struct AVFilterContext;
// ABI struct appended to 3FP/Api/FFF.Player.CpuPlacement.h (P3-12). Forward-declared so
// this header does not depend on the public diagnostic header; the .cpp includes it.
struct FFF3FPCpuPlacementSnapshot;
// Same arrangement for the appended decode-adapter read-back
// (3FP/Api/FFF.Player.DecodeAdapter.h): forward-declared here, included by the .cpp.
struct FFF3FPDecodeAdapterInfo;
class Fmp4FragmentScanner;

class PlayerSession final {
#ifdef FFF_SECURITY_REGRESSION_TESTS
    friend struct PlayerSecurityRegression;
#endif
public:
    explicit PlayerSession(const FFF3FPConfiguration& configuration);
    ~PlayerSession();

    FFFResult Open(const char* localPathUtf8) noexcept;
    // Explicit network-media entry. UNC paths are accepted only here; device,
    // pipe and extended paths stay rejected, and FFF3FP_Open keeps its original
    // local-only contract.
    FFFResult OpenNetwork(const char* networkPathUtf8) noexcept;
    // Additive I/O 2.0 entry. `allowNetwork` is separate from the timeout
    // options so an OpenEx caller cannot accidentally turn a local-only
    // contract into a network one by filling a struct.
    FFFResult OpenEx(const char* pathUtf8, const FFFPlayer::Io::IoOptions& options,
        bool allowNetwork) noexcept;
    FFFResult ConfigurePlaybackPerformance(std::int32_t decodeAdapterIndex,
        std::uint32_t videoBufferPolicy, std::uint32_t audioBufferPolicy) noexcept;
    FFFResult GetImageInfo(FFF3FPImageInfo& info) const noexcept;
    // RAW development options are applied on the next Open; GetRawInfo is valid
    // only while a RAW source is open. Both are additive exports, so no host
    // built against an older header changes behaviour.
    FFFResult SetRawProcessingOptions(const FFF3FPRawOptions& options) noexcept;
    FFFResult GetRawInfo(FFF3FPRawInfo& info) const noexcept;

    // Wide-gamut carrier: P3 sources are converted to BT.2020 once, because the
    // shader only knows Rec.709 and Rec.2020, and an SDR swap chain cannot hold
    // P3 at all. Still images only — video keeps its existing path.
    bool NeedsPrimariesCarrier(const AVFrame* frame) const noexcept;
    FFFResult ConvertPrimariesToBt2020(const AVFrame* input, AVFrame** output) noexcept;
    void ReleasePrimariesCarrierFilter() noexcept;
    FFFResult DiscNavigate(int command, int value, int y) noexcept;
    std::string DiscStatus() const;
    FFFResult CopySdrFrame(void* pixels, std::uint32_t capacity, std::uint32_t& width,
        std::uint32_t& height, bool discOnly) noexcept { return videoRenderer_.CopySdrFrame(pixels, capacity, width, height, discOnly); }
    /// Off-screen frame readback for screenshots (see FFF3FP_CopyFrame).
    FFFResult CopyFrame(void* pixels, std::uint32_t capacity, std::uint32_t& width,
        std::uint32_t& height, std::uint32_t layout, std::uint32_t format) noexcept
        { return videoRenderer_.CopyFrame(pixels, capacity, width, height, layout, format); }
    std::uint32_t LastCopyFrameBitDepth() const noexcept
        { return videoRenderer_.FinalReadbackBitDepth(); }
    FFFResult Play() noexcept;
    FFFResult Pause() noexcept;
    FFFResult DiscardAudioOutput() noexcept;
    FFFResult Stop() noexcept;
    FFFResult Close() noexcept;
    FFFResult Seek(std::int64_t position100ns) noexcept;
    FFFResult SeekKeyframe(std::int64_t position100ns) noexcept;
    FFFResult SeekFrame(std::int64_t frameIndex) noexcept;
    FFFResult StepFrame(std::int32_t direction) noexcept;
    FFFResult StepKeyframe(std::int32_t direction) noexcept;
    FFFResult SelectVideoStream(std::int32_t streamIndex) noexcept;
    FFFResult SelectAudioStream(std::int32_t streamIndex) noexcept;
    FFFResult LoadExternalAudio(const char* localPathUtf8, std::int32_t streamIndex,
        std::int64_t offset100ns) noexcept;
    FFFResult ClearExternalAudio() noexcept;
    FFFResult SetExternalAudioOffset(std::int64_t offset100ns) noexcept;
    // Audio output delay. Positive = audio plays later than the video. Applied to the
    // active track's presentation position in QueueAudioFrame; externalAudioOffset
    // remains the separate source-to-main-media mapping for an external track. A
    // positive value opens a gap the renderer's own silence-insertion path bridges.
    // Session-level preference: DoClose does not clear it, so it survives Close/Open.
    FFFResult SetAudioDelay(std::int64_t delay100ns) noexcept;
    /// Sets the licensed spatial module PE used for the next authorization-gated
    /// track. Empty clears it and falls back to the environment/default path.
    FFFResult SetLicensedSpatialModulePath(const char* pathUtf8) noexcept;
    FFFResult GetSpatialElementCount(std::uint32_t* count) noexcept;
    FFFResult GetSpatialElementInfo(std::uint32_t index,
        FFF3FPSpatialElementInfo* info) noexcept;
    FFFResult SetSpatialElementGain(std::uint32_t elementId, float gainDb) noexcept;
    /// Per-element monitor state and last-frame level. Index-based like the
    /// element info table so a host can poll without marshalling arrays.
    FFFResult GetSpatialElementMeterCount(std::uint32_t* count) noexcept;
    FFFResult GetSpatialElementMeter(std::uint32_t index,
        FFF3FPSpatialElementMeter* meter) noexcept;
    FFFResult SetSpatialElementMute(std::uint32_t elementId, bool mute) noexcept;
    FFFResult SetSpatialElementSolo(std::uint32_t elementId, bool solo) noexcept;
    FFFResult ClearSpatialElementSolo() noexcept;
    /// BS.1770 programme loudness + true peak from the final monitor output.
    FFFResult GetSpatialLoudnessMeter(FFF3FPSpatialLoudnessMeter* meter) noexcept;
    FFFResult ResetSpatialLoudnessMeter() noexcept;
    FFFResult GetSpatialElementLoudness(std::uint32_t elementId,
        FFF3FPSpatialElementLoudness* loudness) noexcept;
    FFFResult GetSpatialIamfPresentationCount(std::uint32_t* count) noexcept;
    FFFResult GetSpatialIamfPresentation(std::uint32_t index,
        FFF3FPSpatialIamfPresentation* presentation) noexcept;
    FFFResult SetSpatialIamfPresentation(std::uint32_t presentationId) noexcept;
    FFFResult GetSpatialSpeakerCalibrationCount(std::uint32_t* count) noexcept;
    FFFResult GetSpatialSpeakerCalibration(std::uint32_t index,
        FFF3FPSpatialSpeakerCalibration* calibration) noexcept;
    FFFResult SetSpatialSpeakerCalibration(
        const FFF3FPSpatialSpeakerCalibration* calibration) noexcept;
    FFFResult ResetSpatialSpeakerCalibration() noexcept;
    FFFResult SetSpatialTestSignal(std::uint32_t speaker, std::uint32_t mode,
        float levelDb, bool enabled) noexcept;
    /// Read-only scene feed for the host's spatial UI. It never places or
    /// renders anything: IAMF answers from the kernel element cache, a licensed
    /// track answers from the module's own get_scene_info snapshot.
    FFFResult GetSpatialScene(FFF3FPSpatialScene* scene) noexcept;
    /// IAMF presentation facts (declared loudness + normalisation trim).
    FFFResult GetSpatialIamfInfo(FFF3FPSpatialIamfInfo* info) noexcept;
    /// Metadata-based loudness normalisation target; 0 disables it. A
    /// session-level preference, remembered across tracks and Close/Open.
    FFFResult SetSpatialIamfNormalization(float targetLkfs) noexcept;
    /// Kernel-native render tuning (bass management / limiter / parametric
    /// HRTF). Session-level preference: it survives Close/Open and is applied
    /// to the next audio endpoint before the first spatial frame.
    FFFResult GetMonitorSnapshot(FFF3FPMonitorSnapshot* out) noexcept;
    int HrtfPreviewControl(std::uint32_t generation, std::uint32_t rate,
        const float* stereo, std::uint32_t frames, std::uint32_t command) noexcept;
    FFFResult GetMonitorSnapshotSince(std::uint64_t* cursor, std::uint32_t* segment,
        FFF3FPMonitorSnapshot* out, std::uint32_t* flags) noexcept;
    FFFResult GetMonitorProgrammeSnapshot(FFF3FPMonitorProgrammeSnapshot* out) noexcept;
    FFFResult ReadMonitorHistory(FFF3FPMonitorHistoryPage* page,
        FFF3FPMonitorHistoryEntry* entries) noexcept;
    FFFResult GetMonitorBypassState(FFF3FPMonitorBypassState* out) noexcept;
    FFFResult GetMonitorProcessingConfig(FFF3FPMonitorProcessingConfig* out) noexcept;
    FFFResult SetMonitorProcessingConfig(const FFF3FPMonitorProcessingConfig* config) noexcept;
    FFFResult GetMonitorProcessingSnapshot(FFF3FPMonitorProcessingSnapshot* out) noexcept;
    FFFResult ApplyMonitorProcessingCommand(const FFF3FPMonitorProcessingCommand* command) noexcept;
    FFFResult GetMonitorAcousticsConfig(FFF3FPMonitorAcousticsConfig* out) noexcept;
    FFFResult SetMonitorAcousticsConfig(const FFF3FPMonitorAcousticsConfig* config) noexcept;
    FFFResult GetMonitorAcousticsSnapshot(FFF3FPMonitorAcousticsSnapshot* out) noexcept;
    FFFResult ApplyMonitorCommand(const FFF3FPMonitorCommand* command) noexcept;
    FFFResult GetMonitorAnalysis(FFF3FPMonitorAnalysis* out) noexcept;
    FFFResult SetMonitorAnalysis(std::uint32_t enabled) noexcept;
    FFFResult GetSpatialRenderConfig(FFF3FPSpatialRenderConfig* config) noexcept;
    FFFResult SetSpatialRenderConfig(const FFF3FPSpatialRenderConfig* config) noexcept;
    FFFResult GetSpatialRenderCapabilities(
        FFF3FPSpatialRenderCapabilities* capabilities) noexcept;
    /// Last rendered frame's real meter snapshot. Safe from the UI thread: the
    /// worker publishes it after each Process(), so this never touches the
    /// bridge while it is being reconfigured.
    FFFResult GetSpatialRenderMeter(FFF3FPSpatialRenderMeter* meter) noexcept;
    FFFResult ResetSpatialRenderMeter() noexcept;
    FFFResult SetVideoRenderBackend(std::uint32_t backend) noexcept;
    std::uint32_t ActiveVideoRenderBackend() const noexcept { return videoRenderer_.ActiveRenderBackend(); }
    void GetVideoRenderDiagnostics(FFF3FPVideoRenderDiagnostics& status) noexcept {
        videoRenderer_.GetVideoRenderDiagnostics(status);
    }
    FFFResult SetAudioLoudness(bool enabled, int targetLufs, int rangeLu) noexcept;
    FFFResult SetColorMode(FFF3FPColorMode mode, float sdrPeakNits,
        float hdrPeakNits, float paperWhiteNits, bool forceHdrOutput) noexcept;
    FFFResult SetPresentConfig(bool enableTearing) noexcept;
    // Explicit VRR opt-in (PlayerApi exports FFF3FP_SetVrrConfig). Queue-safe in
    // any state; the renderer applies it on the next present.
    FFFResult SetVrrEnabled(bool enable) noexcept;
    // Cadence read-back (PlayerApi exports FFF3FP_GetPresentPacingStatus). Non-queueing:
    // the renderer publishes these from atomics. The flip-rate bound itself is automatic
    // (min of the declared panel rate and the per-media frame-rate ceiling the session
    // publishes at every open / media switch) and has no setter.
    FFFResult GetPresentPacingStatus(FFF3FPPresentPacingStatus& status) noexcept;
    FFFResult SetOutputWindow(void* outputWindow) noexcept;
    FFFResult SetInteractiveMove(bool enabled) noexcept;
    FFFResult SetViewTransform(float zoom, float panX, float panY) noexcept;
    FFFResult PanView(float deltaX, float deltaY) noexcept;
    FFFResult ImageZoom(float& zoom, float& minimum, float& maximum) const noexcept;
    // Cursor-anchored zoom step: see PlayerVideoRenderer::ZoomViewAt.
    FFFResult ZoomViewAt(float factor, float anchorX, float anchorY,
        float* resultingZoom = nullptr) noexcept;
    void ViewTransform(float& zoom, float& panX, float& panY) const noexcept;
    // View rotation in quarter turns clockwise (0..3). Independent of
    // SetViewTransform so existing callers keep working unchanged.
    FFFResult SetViewRotation(std::uint32_t quarterTurnsClockwise) noexcept;
    std::uint32_t ViewRotation() const noexcept;
    // Cap the fit box at the source's native size (see PlayerVideoRenderer).
    FFFResult SetFitLimitToNative(bool enable) noexcept;
    FFFResult Set360View(bool enabled, float yaw, float pitch, float fovY) noexcept;
    FFFResult SetAudioEndpoint(const char* endpointIdUtf8) noexcept;
    FFFResult SetAudioExclusiveMode(bool exclusive) noexcept;
    FFFResult SetPlaybackRate(double rate) noexcept;
    FFFResult SetMonoAudio(bool enabled) noexcept;
    // Binaural bed-render policy (FFF3FP_SetAudioBinauralPolicy): 0 = automatic,
    // decided by the endpoint's form factor; 1 = force binaural; 2 = force stereo.
    // The session holds it because the renderer is rebuilt on every device switch
    // and would otherwise forget the user's choice on a hot-plug.
    FFFResult SetAudioBinauralPolicy(std::uint32_t policy) noexcept;
    // Read-back for FFF3FP_GetAudioBinauralStatus. Everything comes from the shared
    // runtime state plus the session's own policy: the API thread must not
    // dereference the renderer, which a device switch can replace between calls.
    void GetAudioBinauralStatus(std::uint32_t& policy, std::uint32_t& formFactor,
        std::uint32_t& wanted, std::uint32_t& available) const noexcept;
    FFFResult SetVolume(float volume, bool muted) noexcept;
    // External bed render plug (3FP/Api/FFF.Player.AudioRenderPlug.h). Install,
    // replace or clear; the session owns the context from the call that installs it
    // and is the only code that calls plug->destroy. See PlayerApi.cpp for the
    // export's contract, and the audioPlug_ members for why the renderer only ever
    // borrows the pointer.
    FFFResult SetAudioRenderPlug(const FFF3FPAudioRenderPlug* plug) noexcept;
    // Read-back for FFF3FP_GetAudioRenderPlugState: whether a plug is installed, its
    // UTF-8 name, and the seam's rendered/declined frame counters. The counters come
    // from the shared runtime state, not from the renderer, because the renderer may
    // be replaced at any moment by a device switch.
    void GetAudioRenderPlugState(std::uint32_t& active, std::string& name,
        std::uint64_t& framesRendered, std::uint64_t& framesDeclined) const noexcept;
    // Audio bitstream passthrough (3FP/Audio/AudioPassthrough.h).
    // Install/clear the module's function table; set the host preference
    // (FFF3FP_PT_MODE_*); read back the seam state for
    // FFF3FP_GetAudioPassthroughState (mode = the host preference there, not the
    // snapshot's effective-route field).
    FFFResult SetAudioPassthroughApi(const FFF3FPAudioPassthroughApi* api) noexcept;
    FFFResult SetAudioPassthroughMode(std::uint32_t mode) noexcept;
    void GetAudioPassthroughState(std::uint32_t& active, std::uint32_t& mode,
        std::uint32_t& codecId, std::string& name, std::uint64_t& burstsRendered) const noexcept;
    // ASR audio tap (3FP/Api/FFF.Player.AudioTap.h): raw decoded frames out to
    // a speech-recognition worker. The session owns the tap; the renderer only
    // holds it while installed, so a device switch re-installs it into the
    // successor instead of inheriting an instance's ownership. Enable/Disable
    // are API-thread calls that post the renderer install to the worker; the
    // read-back never touches the renderer either.
    FFFResult EnableAudioTap(const FFF3FPAudioTapConfig* config) noexcept;
    void DisableAudioTap() noexcept;
    // Passthrough keeps the FFmpeg audio decoder open but never feeds it. When a
    // tap is installed, this pushes each parsed access unit through that same
    // decoder and hands the PCM to the tap only, so AI subtitles work on the
    // bitstream route. `tapPosition100ns` stays on source media time while
    // `position100ns` may include the renderer's audio delay. Worker thread only
    // (HandlePassthroughPacket).
    void FeedAsrShadow(const std::uint8_t* data, std::size_t size,
        std::int64_t position100ns, std::int64_t tapPosition100ns) noexcept;
    FFFResult ReadAudioTap(void* dst, std::uint32_t capacity,
        FFF3FPAudioTapBlock* block) const noexcept;
    bool IsAudioTapReadingAhead() const noexcept;
    FFFResult GetAudioTapStats(FFF3FPAudioTapStats* stats) const noexcept;
    FFFResult SetTimedTextLayer(const FFF3FPTimedTextLayer& layer) noexcept;
    // RTX Video Super Resolution opt-in switch (default Off).
    FFFResult SetVideoSuperResolution(FFF3FPVideoSuperResolution mode) noexcept;
    // Host-declared flag: this session is driving a frame-exact comparison
    // surface that compares several streams side by side. While set, enabling VSR is
    // refused, because the AI model makes presented pixels an unreproducible
    // function of the decoded frame. Clearing it never disables VSR by itself --
    // the host decides, this only gates the transition and reports state.
    FFFResult SetComparisonMode(bool active) noexcept;
    FFFResult GetVideoSuperResolutionStatus(
        FFF3FPVideoSuperResolutionStatus& status) const noexcept;
    // NVIDIA automatic HDR (RTX Video HDR / TrueHDR) opt-in, default Off.
    // Same ownership split as VSR: the session gates the comparison-mode
    // transition and the renderer owns the device-facing decision.
    FFFResult SetVideoAutoHdr(FFF3FPVideoAutoHdr mode) noexcept;
    FFF3FPVideoAutoHdr RequestedVideoAutoHdr() const noexcept;
    FFFResult GetVideoAutoHdrStatus(
        FFF3FPVideoAutoHdrStatus& status) const noexcept;
    // Still-image GainMap apply toggle (FFF3FP_SetGainMapEnabled). enabled=true
    // presents the applied HDR buffer the open-time probe produced; enabled=false
    // presents the linear SDR base buffer. The probe buffers stay in memory and
    // are never rebuilt: this repacks one of them and re-presents the retained
    // still frame once. Video / non-applicable images are rejected and the flag
    // stays untouched (a failure never half-applies).
    FFFResult SetGainMapEnabled(bool enabled) noexcept;
    FFFResult GetSnapshot(void* snapshot) const noexcept;
    // CPU placement diagnostics (appended export FFF3FP_GetCpuPlacementSnapshot, P3-12).
    // Advisory read-only snapshot: it deliberately takes no session lock and changes no
    // behaviour, so a field may be one state transition old while it is being filled.
    FFFResult GetCpuPlacementSnapshot(FFF3FPCpuPlacementSnapshot& snapshot) const noexcept;
    // Actual decode-adapter read-back (appended export FFF3FP_GetDecodeAdapterInfo).
    // Reports the adapter a hardware video decoder really opened on, which is not
    // necessarily the host's preferred index: the open path falls through the
    // candidate plan. Read-only and lock-free (worker-owned atomics).
    FFFResult GetDecodeAdapterInfo(FFF3FPDecodeAdapterInfo& info) const noexcept;
    // Live swap-chain flip count, read without copying the 616-byte snapshot.
    // Used by the still-image view timer to align submissions with flips.
    std::uint64_t PresentationCounter() const noexcept;
    // HDR presentation diagnostics (see FFF3FPHdrSignalDiagnostics in
    // FFF.Player.Api.h): which ST 2094 mechanism actually ran for the frames drawn
    // so far, and whether the per-frame display signaling reached DXGI.
    FFFResult GetHdrSignalDiagnostics(
        FFF3FPHdrSignalDiagnostics& diagnostics) const noexcept;
    FFFResult ReadVideoPixel(FFF3FPVideoPixelProbe& probe) noexcept;
    // Batch pixel readback
    FFFResult ReadVideoPixelRegion(std::uint32_t x, std::uint32_t y,
        std::uint32_t width, std::uint32_t height, float* dst,
        std::uint32_t dstFloatCount, std::uint32_t* outputBitDepth) noexcept;
    FFFResult GetAudioPeakLevels(FFF3FPAudioPeakLevels& levels) const noexcept;
    FFFResult GetTimedTextStatus(FFF3FPTimedTextStatus& status) noexcept;
    void GetSubtitlePresentation(std::uint64_t& sequence, std::int64_t& qpc) noexcept {
        videoRenderer_.GetSubtitlePresentation(sequence, qpc);
    }
    FFFResult GetDanmakuStatus(FFF3FPTimedTextStatus& status) noexcept;
    FFFResult GetLyricsStatus(FFF3FPTimedTextStatus& status) noexcept;
    // Render-target diagnostics
    FFFResult GetRenderTargetInfo(FFF3FPRenderTargetInfo& info) noexcept;
    // Re-present the last cached frame (host calls it after a child HWND resize).
    FFFResult Redraw() noexcept;
    // ST 2094-40 injection, new with this change.
    // See FFF3FP_SetHdrDynamicMetadata in FFF.Player.Api.h for the units and
    // matching rules.
    FFFResult SetInjectedHdrMetadata(const FFF3FPHdrDynamicMetadataEntry* entries,
        std::uint32_t count) noexcept;
    FFFResult ClearInjectedHdrMetadata() noexcept;
    std::uint32_t HdrMetadataSource() const noexcept;
    // See FFF3FP_SetDynamicMetadata in FFF.Player.Api.h: the generic carrier
    // over the same table, kind-tagged packets.
    FFFResult SetDynamicMetadata(const FFF3FPDynamicMetadataPacket* packets,
        std::uint32_t count) noexcept;
    FFFResult ClearDynamicMetadata(std::uint32_t kind) noexcept;
    // Neutral frame side-data ring (see FFF3FP_CopyFrameSideDataAfter in the
    // API header): hands back the untouched bytes a presented frame carried,
    // keyed by the presentation index the injection rule uses. The session
    // neither parses them nor knows what produced them.
    FFFResult CopyFrameSideDataAfter(std::uint32_t sideDataType,
        std::int64_t fromFrameIndex, void* buffer, std::uint32_t capacity,
        std::uint32_t& writtenSize, std::int64_t& foundFrameIndex) noexcept;
    // Neutral stream-level side data (see FFF3FP_CopyStreamSideData in the API
    // header): the first-seen blob of a type from the current video stream's
    // coded side data, bytes untouched. A separate entry point because the
    // stream-level type enumeration is a different one from the per-frame
    // enumeration above -- the two collide on raw numbers.
    FFFResult CopyStreamSideData(std::uint32_t sideDataType, void* buffer,
        std::uint32_t capacity, std::uint32_t& writtenSize) noexcept;
    // Neutral auxiliary video layer (see FFF3FP_SetAuxiliaryComposition in the
    // API header): records one per-frame composition request. Additive entry
    // point; a host that never calls it leaves every existing path untouched.
    FFFResult SetAuxiliaryComposition(const FFF3FPAuxiliaryComposition& composition) noexcept;
    // Neutral auxiliary-layer metadata request (see
    // FFF3FP_RequestAuxiliaryMetadata): arming this alone opens the second
    // stream and files its frames' side data into the frame ring under the
    // paired base-frame index. It does NOT request sample composition.
    FFFResult RequestAuxiliaryMetadata(std::uint32_t enabled) noexcept;
    std::string MediaInfo() const;
    std::string LastError() const;
    // Structural ICC profile report built at open from the decoded frame's side
    // data. Always returns a valid JSON document ({"status":"absent"} when the
    // media carries no usable side-data profile); mirrors MediaInfo()'s lock
    // discipline so the caller never touches worker-owned decoder frames.
    std::string IccProfileJson() const;

private:
    using Command = std::function<void()>;
    enum class StepOperation {
        Frame,
        Keyframe
    };
    bool Enqueue(Command command) noexcept;
    // Stamps the current timeline generation into the ASR tap and drops
    // everything it has buffered. Called on the worker thread from open and
    // seek; a no-op while no tap is installed.
    void NoteTapGeneration() noexcept;
    void UpdateAsrReadAhead() noexcept;
    void NotifyAudioRestart() noexcept;
    void NotifyVideoRecovery() noexcept;
    FFFResult ScheduleStep(StepOperation operation, std::int32_t direction) noexcept;
    void ProcessStep() noexcept;
    void DoStepFrame(std::int32_t direction);
    void DoStepKeyframe(std::int32_t direction);
    void Worker() noexcept;
    void PumpPlayback() noexcept;
    // P2 input/decode split: a dedicated reader thread owns av_read_frame for
    // this session. Start/Stop are worker-thread-only, and Stop is synchronous
    // so a following av_seek_frame/close cannot race the reader.
    bool ThreadedInputEnabled() const noexcept;
    bool StartInputPump() noexcept;
    void RefreshVbrBudget(bool force) noexcept;
    void StopInputPump() noexcept;
    // Moves one packet from the pump into `packet`. Returns false when the
    // caller must fall back to a direct bounded read (no pump configured).
    bool PopInputPumpPacket(AVPacket* packet, int& readResult) noexcept;
    bool VideoQueueSaturated() const noexcept;
    // Decoded pictures the decoder is holding right now, charged against the same
    // memory budget as the queue. Non-zero only for an animated image whose decoder
    // actually ended up running frame threads.
    std::size_t VideoQueuePipelineReservation() const noexcept;
    // True only when this session is the sole live ledger. The single-route profile
    // caps the software/hardware admission budgets and the empty-queue transient; it
    // deliberately does not change the nine-route equal-share policy.
    bool SingleRouteProfileActive() const noexcept;
    // VideoFrameQueueLimit for this session, i.e. the queue depth the 128 MB budget
    // allows once the pipeline reservation above is subtracted.
    std::size_t VideoQueueLimit() const noexcept;
    void TryCompletePlaybackPreroll() noexcept;
    void UpdateDrainedAudioClock() noexcept;
    void DrainInternalAudio() noexcept;
    void PumpExternalAudio() noexcept;
    bool ShouldDelayAudioUntilVideoFrame() const noexcept;
    void ArmAudioUntilVideoFrame() noexcept;
    void TryReleaseAudioAfterVideoPresentation() noexcept;
    void ReleaseAudioWithoutVideo() noexcept;
    void ApplyAudioPlaybackPause(bool playing) noexcept;
    void ResumeInputAfterDirectRead(bool directRead, int result) noexcept;
    bool PresentAudioBoundary() noexcept;
    void DoOpen(std::string pathUtf8, bool networkInput = false,
        std::uint64_t inputGeneration = 0) noexcept;
    void StartDevicePrewarm(const std::string& path) noexcept;
    bool AbortOpenIfInterrupted() noexcept;
    bool ReopenDiscDemux();
    void PublishDisc();
    bool HoldDisc();
    void DoClose(FFF3FPState finalState = FFF3FPState::Closed,
        bool preserveVideoOutput = false, bool keepStillImage = false) noexcept;
    FFFResult DoSeek(std::int64_t position100ns, std::int64_t targetFrame = -1,
        bool exact = true, bool restartNetworkInput = false,
        bool preferKeyframeByteSeek = false) noexcept;
    // Keyframe preview fast path: use the demuxer's keyframe entry byte offset
    // instead of asking av_seek_frame to find it again. This avoids re-reading
    // container cues/index on every preview. Returns false when the stream has
    // no usable keyframe byte index; the caller falls back to the normal seek.
    bool TryByteKeyframeSeek(std::int64_t position100ns) noexcept;
    // AV1 superframes with hidden KEY_FRAMEs often lose container K flags (and Cue/stss
    // sync entries) after parser/demux rewriting. Build a bitstream-verified RAP index
    // from a separate scan handle and return the preceding RAP timestamp so DoSeek can
    // land on a real random-access point instead of a mid-GOP sample or a show_existing_frame.
    bool TryAv1PrecedingRapSeekTimestamp(std::int64_t position100ns,
        bool forceBuild, std::int64_t& outSeekTimestamp) noexcept;
    // Sidecar-backed preview: read the keyframe packet by byte range and feed it
    // straight to the already-open decoder. This never asks the container to
    // rebuild its cluster/index state, so a preview costs one packet, not the
    // GOP scan from the start of the file.
    bool LoadKeyframeIndexSidecar() noexcept;
    void ResetKeyframeSidecar() noexcept;
    bool TryDirectKeyframePreview(std::int64_t position100ns) noexcept;
    // P2-2: a seek whose GOP is still in PacketCache is served by replaying
    // cached interleaved packets. The demuxer and input pump stay untouched, so
    // the live queue continues exactly after the cached tail. Returns false when
    // the cache lacks a keyframe or the target is outside the retained range.
    bool TryCacheBackedSeek(std::int64_t position100ns, std::int64_t targetFrame,
        bool exact) noexcept;
    // timeSliced=true（播放态批量臂）：循环每 250 ms 让出一次 worker，命令与快照
    // 得以在片间处理，seek 目标保持挂起由下一 tick 续推。默认 false：暂停态的
    // 一次性调用保持「一次解到位」语义。
    void DecodeUntilSeekTarget(bool timeSliced = false) noexcept;
    // —— fragmented MP4（fMP4）seek 支撑（C-SEEK-FRAGMENTED@1 / C-SEEK-ROLLBACK@1）——
    // DoOpen 挂载：fragmented 判定成立时构造扫描器并启动后台 moof 扫描线程。
    // openDeadlineTick 只约束扫描器旁路句柄的打开（0 表示本地/无期限）。
    void StartFragmentScanIfNeeded(const std::string& path,
        ULONGLONG openDeadlineTick = 0) noexcept;
    // F3 顺序预滚：从当前 demux 位置把参考流包顺序读完直到判停点。true=判停命中
    //（落入现有成功收尾）；false=走 B2 重开还原。
    bool SeekFragmentedPreroll(std::int64_t target100ns) noexcept;
    bool PrepareGrowingSeek(std::int64_t position100ns) noexcept;
    // B2 重开还原：CloseFormat→OpenFormat→flush→重定位→ReportError。返回 false 表示
    // 重开失败、已走 Fail 会话失败路径，调用方返回 FfmpegFailure 即可。
    bool ReopenFormatForSeek(std::int64_t recallPosition100ns) noexcept;
    // Network seek policy: stop every in-flight prefetch/seek immediately, throw the
    // old demuxer and AVIO away, and reopen the same path on a fresh reader. The
    // caller then seeks the fresh demuxer to the target. No epoch reset, no bounded
    // drain, no rollback on the old pipeline: a stuck SMB read is abandoned with the
    // old handle instead of being waited on. Returns false after Fail() on reopen
    // failure; the caller returns FfmpegFailure.
    bool ReopenNetworkInputForSeek() noexcept;
    void DoSelectStream(std::int32_t streamIndex, bool video) noexcept;
    void DoLoadExternalAudio(std::string pathUtf8, std::int32_t streamIndex,
        std::int64_t offset100ns) noexcept;
    FFFResult RecreateAudioRenderer(const std::wstring& endpointId, bool exclusive,
        bool paused, std::string& error) noexcept;
    // True when any current route can provide output even if it does not use an
    // FFmpeg AVCodecContext (IAMF and authorized module-owned streams included).
    bool HasAudioOutputSource() const noexcept;
    void SuspendAudioRenderer(bool releaseExclusive) noexcept;
    FFFResult ResumeAudioRenderer() noexcept;
    bool RecoverAudioDevice() noexcept;
    bool RecoverVideoDevice() noexcept;
    FFFResult OpenFormat(const std::string& pathUtf8, AVFormatContext** format,
        std::unique_ptr<SharedFileInput>& io, std::string& error,
        std::int32_t* mergedExtents = nullptr, AvifItemInfo* avifInfo = nullptr) noexcept;
    FFFResult OpenLocalDemuxer(const std::string& pathUtf8, AVFormatContext** format,
        std::unique_ptr<SharedFileInput>& io, std::string& error, bool trial,
        std::int32_t* mergedExtents = nullptr, AvifItemInfo* avifInfo = nullptr) noexcept;
    void CloseFormat(AVFormatContext** format,
        std::unique_ptr<SharedFileInput>& io) noexcept;
    FFFResult OpenDecoder(AVFormatContext* format, std::int32_t streamIndex, bool video,
        AVCodecContext** decoder, std::int32_t hardwareDeviceType = -1,
        std::int32_t* hardwarePixelFormat = nullptr, bool useConfiguredHardware = true,
        const AVCodec* codecOverride = nullptr, std::string* failureReason = nullptr,
        std::int32_t decodeAdapterIndex = -1) noexcept;
    // Frees a decoder and releases any per-context hardware-format selection
    // still referenced by FFmpeg's lazy get_format callback.
    void FreeDecoderContext(AVCodecContext** context) noexcept;
    void FlushDecoderContext(AVCodecContext* context) noexcept;
    FFFResult OpenHardwareVideoDecoder(AVFormatContext* format, std::int32_t streamIndex,
        AVCodecContext** decoder, std::string* failureReason = nullptr) noexcept;
    // The one hardware gate: feed the stream's first packets through a decoder that
    // has just been opened and see whether a frame comes out. Asking the GPU is the
    // only question that is exact for every backend and every device -- a format or
    // capability table has to be maintained per hwaccel and per GPU generation, and
    // being wrong in the "unsupported" direction silently disables a path that works.
    bool HardwareDecoderProducesFrame(AVFormatContext* format, std::int32_t streamIndex,
        AVCodecContext* decoder, std::string* failureReason = nullptr) noexcept;
    // Asking the GPU once per stream is cheap but not free: it costs a decoder open
    // plus a reopened demux for the trial packets. A stream the GPU has already
    // refused is refused again on every retry, every track switch and every device
    // rebuild, so the answer is remembered for the life of the session and the
    // hardware attempt is skipped the next time.
    //
    // Only a refusal that says something about the *stream* is remembered -- no
    // hardware pixel format for this codec, or the trial decode being rejected. A
    // failure that says something about the *machine* is not: a decoder that could
    // not be opened may simply have run out of concurrent decode sessions, which is
    // exactly what a multi-view player does, and remembering that would disable a
    // route that works as soon as another view closes.
    bool HardwareRouteKnownUnsupported(const AVStream* stream) const noexcept;
    void RememberUnsupportedHardwareRoute(const AVStream* stream) noexcept;
    // Pure hw_config-table answer for the *current* stream under the still-image
    // backend restriction; published in the media info as hardwareDecodable.
    bool HardwareDecodableForCurrentStream() const noexcept;
    FFFResult FallbackToSoftwareVideoDecoder(const char* reason) noexcept;
    // A hardware video decoder can reject one packet without the route being dead:
    // a seek can land on an open-GOP/non-IDR boundary, and a network reader can hand
    // back one discontinuous access unit. Treat that as a reference-chain recovery
    // (flush, wait for the next keyframe) instead of switching the session to CPU.
    // Repeated failures on keyframes earn one decoder rebuild; only then does the
    // caller fall back to software.
    FFFResult HandleVideoPacketError(AVCodecContext* decoder, AVPacket* packet,
        int error, const char* stage) noexcept;
    bool ReopenHardwareVideoDecoderForRecovery() noexcept;
    // Maximum workers the shared thread budget allows: the CPU count minus the player's
    // own threads (worker, audio renderer, present thread) minus one core of scheduler
    // headroom, so total player threads stay below the CPU count.
    std::uint32_t DecoderThreadBudget() const noexcept;
    // Chooses the software decoder's worker count. Fixed and budget-bounded by default;
    // with adaptiveDecoderThreads enabled it starts at the floor (4 by default) and
    // climbs a 4/8/16/24/32 ladder while measured load says the decoder is starving --
    // never past the budget, and never crossing the preferred domain boundary
    // (efficiency class / one L3 domain) in a single step.
    std::uint32_t SelectSoftwareDecoderThreads(std::uint32_t width,
        std::uint32_t height) const noexcept;
    // Evaluates measured decode load and, when the decoder is the constraint, reopens
    // it at the next rung. Never descends.
    void EvaluateDecoderLoad() noexcept;
    // Decode-skip ladder: 0 = AVDISCARD_DEFAULT, 1 = AVDISCARD_NONREF, 2 = AVDISCARD_NONKEY.
    // A second consumer of the same per-tick load evidence, with its own 2 s window:
    // when the decoder cannot keep the queue fed, or more than half of what it decodes
    // is discarded at presentation, one rung is spent instead of a worker reopen. Strictly
    // up-only: the rung survives rate changes, pauses and seeks; only a new media re-arms
    // it. Runs for every decode mode, including hardware, where it saves
    // presentation-pipeline work even if the GPU still decodes.
    void EvaluateVideoSkipRung() noexcept;
    // Writes videoSkipRung_ into the video decoder context. Worker-thread-only; takes
    // softwareVideoCodecMutex_ because the software-decode offload thread submits
    // packets to the same context under it.
    void ApplyVideoSkipRung() noexcept;
    // Restores skip_frame from appliedSkipRung_. Used by the seek decode pass so
    // every early return (superseded seek, read failure, close) leaves the
    // decoder at the playback ladder setting instead of the temporary NONREF.
    void RestoreSeekSkipRung() noexcept;
    FFFResult CompleteHardwareFallback(const char* failureMessage) noexcept;
    // Presents the first frame while the session stays stopped. Used for a still
    // picture and for an animated one, both of which must show a frame without
    // playback running; rewinds afterwards so play starts from the beginning.
    // detailOut (optional) receives a human-readable failure reason on a
    // non-success return; it is internal-only and does not touch the ABI.
    FFFResult DecodeInitialFrame(std::string* detailOut = nullptr) noexcept;
    // A tiled still image (grid AVIF/HEIC) has no pre-assembled picture anywhere in
    // the file: it is one stream per tile plus a grid group saying where the tiles
    // go. This decodes the tiles one by one and presents the canvas after each
    // placement, so the picture fills in progressively; it can run again after a
    // device change because the tile packets were read at open.
    FFFResult ComposeTileGridFrame() noexcept;
    // Reads each tile's packets once, in draw order's stream set, so the canvas can
    // be rebuilt without a demuxer rewind (a still image has no timeline to seek to).
    void ReadTileGridPackets() noexcept;
    void ResetTileGrid() noexcept;
    /// Applies a display matrix found on the newest decoded frame. Needed because
    /// still images expose EXIF orientation only as frame side data.
    void ApplyRotationFromDecodedFrame() noexcept;
    // Fills `info` from the session state. Only ever runs on the worker thread
    // (called at the end of DoOpen) because it reads decoder-owned frames; the
    // public GetImageInfo hands out the published copy instead. Non-const on
    // purpose: it also publishes the captured ICC profile bytes and their parsed
    // JSON into the members below, which the appended FFF3FP_GetIccProfileInfo
    // export reads back under snapshotMutex_.
    void BuildImageInfo(FFF3FPImageInfo& info) noexcept;
    FFFResult LoadCoverArt() noexcept;
    FFFResult DecodePacket(AVCodecContext* decoder, AVPacket* packet, bool video,
        AVFormatContext* owner, bool receiveOnly = false, bool* reachedEof = nullptr,
        bool* packetAccepted = nullptr) noexcept;
    FFFResult QueueSoftwareVideoDecode(AVPacket* packet) noexcept;
    void SoftwareVideoDecodeWorker(AVCodecContext* decoder) noexcept;
    bool SoftwareVideoDecodePending() noexcept;
    bool SoftwareVideoInputFull() noexcept;
    bool CollectSoftwareVideoFrame() noexcept;
    void StopSoftwareVideoDecode() noexcept;
    bool PumpVideoPresentation() noexcept;
    void QueueVideoFrame(AVFrame* frame) noexcept;
    void ClearVideoQueue() noexcept;
    // Pause keeps the last presented picture in the renderer, so the queued future
    // frames are pure residency. Keep one frame for a fast resume and release the rest.
    void TrimQueuedVideoForPause() noexcept;
    // Single-route pause reclaim: a software decoder's DPB is the dominant
    // 4K/8K residency and is not owned by the visible queue. Free the decoder
    // on pause and reopen/re-prime it on resume or seek. Skipped on very high
    // RTT links, where the re-prime seek would cost more than the pause saved.
    void ReleaseSoftwareVideoDecoderForPause() noexcept;
    bool RestoreSoftwareVideoDecoderAfterPause() noexcept;
    // Copies the side data of one about-to-be-presented frame into the ring.
    // seek 期间被跳过的帧不会走 PresentVideoFrame 的索引维护；不补的话索引会缺条目，
    // seek 之后的帧号整体偏小（实测全解 121、跳帧 67），而双流辅层合成按帧号对齐。
    void IndexVideoPacketTimestamp(std::int64_t pts) noexcept;
    void CacheFrameSideData(const AVFrame* frame, std::int64_t frameIndex) noexcept;
    void ClearSideDataRing() noexcept;
    // Captures / drops the stream-level coded side data of a bound video
    // stream (see CopyStreamSideData). Capture replaces the cache, so a newly
    // selected track can never be answered with the previous track's blobs.
    void CacheStreamSideDataFromStream(const struct AVStream* stream) noexcept;
    void ClearStreamSideData() noexcept;
    void ClearPendingPackets() noexcept;
    static void ClearPacketQueue(std::deque<AVPacket*>& queue, std::size_t& bytes) noexcept;
    void DecodePendingPacket(bool video) noexcept;
    bool AudioNeedsData() const noexcept;
    bool PumpPendingAudioOutput() noexcept;
    bool PumpLicensedSpatialOutput() noexcept;
    bool PumpTempoOutput() noexcept;
    void ResolveAudioPrerollPressure() noexcept;
    void NormalizeVideoFrameTimestamp(AVFrame* frame) noexcept;
    std::int64_t VideoFramePosition(const AVFrame* frame) const noexcept;
    void PresentVideoFrame(AVFrame* frame, AVFormatContext* owner,
        bool seekPreview = false) noexcept;
    // Builds a presentation-ready RGBAF32LE frame (BT.709 / LINEAR / RGB / JPEG
    // range, the gainmap contract's exact attributes) out of one of the open-time
    // probe buffers. Caller owns the returned frame; nullptr when the buffer is
    // unusable. Used both by the frame path and by SetGainMapEnabled's redraw, so
    // the two paths never drift apart in pixel layout.
    AVFrame* BuildGainMapPresentationFrame(const std::vector<float>* buffer,
        int width, int height, std::int64_t pts, std::int64_t bestEffortPts) noexcept;
    // Worker-thread half of SetGainMapEnabled: validates the session really is a
    // gainmap still that can switch, then flips gainMapEnabled_ and re-presents
    // the retained frame once. Never re-probes, re-decodes or touches the queue.
    FFFResult ApplyGainMapEnabledOnWorker(bool enabled) noexcept;
    // True at most once per seek: the first picture decoded on the way to the
    // target may go on screen so the key press has a visible answer, but it must
    // not retire the seek (see PresentVideoFrame's seekPreview parameter).
    bool ShouldPreviewSeekFrame(const AVFrame* frame, const AVFormatContext* owner) noexcept;
    // Distance from the seek target inside which no preview is shown: a preview
    // there would be immediately overwritten by the target picture, buying nothing
    // and paying one extra vblank.
    std::int64_t SeekPreviewMargin100ns() const noexcept;
    // --- optional auxiliary video layer -------------------------------------
    // One host request, keyed by the presentation index it belongs to.
    struct AuxCompositionRequest {
        std::int64_t frameIndex;
        std::uint32_t enabled;
        std::uint32_t residualCenter;
        std::int32_t residualShift;
        std::uint32_t maxValue;
    };
    // Opens the second video stream (software decode; the base layer keeps
    // whatever route it chose) when the host first asks for a composition.
    FFFResult OpenAuxiliaryDecoder() noexcept;
    // Flushes the decoder and drops every queued frame; the latest composition
    // request survives as a standing policy (rebased to index 0), because a
    // seek must not silently disable the auxiliary layer. Used by seek and EOF.
    void FlushAuxiliaryLayer() noexcept;
    // Flushes, frees the decoder and clears the parameter ring; used by close
    // and by a video-track switch.
    void CloseAuxiliaryLayer() noexcept;
    // Feeds one demuxed packet of auxStream_ through the auxiliary decoder and
    // queues every frame it produces. Never touches the base-layer pipeline.
    void DecodeAuxiliaryPacket(AVPacket* packet) noexcept;
    // Drains every frame the auxiliary decoder currently holds into the pairing
    // queue. Shared by the packet path (a full decoder only accepts a packet
    // after a pass like this) and by the end-of-stream drain.
    void ReceiveAuxiliaryFrames() noexcept;
    // End-of-stream flush, the counterpart of DecodePacket(decoder, nullptr) for
    // the base layer: the decoder's reorder depth must be emptied or the last
    // few base frames never find their enhancement counterpart.
    void DrainAuxiliaryDecoder() noexcept;
    // Returns the auxiliary frame whose PTS is closest to the base frame's,
    // within one base-frame period; nullptr when nothing is close enough. The
    // caller owns the returned frame and frees it after presentation.
    AVFrame* TakeAuxiliaryFrame(std::int64_t basePts, AVFormatContext* owner) noexcept;
    // Non-consuming form of the same PTS test. The presentation pump uses it to
    // hold a base frame until its auxiliary counterpart has been demuxed: on a
    // GOP-interleaved dual-layer file the EL batch arrives after the BL batch,
    // so presenting immediately would consume the base frame before the pair
    // exists. An empty queue counts as "not yet", not as "nothing to wait for";
    // only a missing stream or timestamp fails open.
    bool HasPairedAuxiliaryFrame(std::int64_t basePts) const noexcept;
    // Same selection rule the kind-3 table uses: the last request whose
    // frameIndex is <= the presented index, or the first entry when the index
    // precedes all of them. Returns false when no request has ever arrived.
    bool SelectAuxiliaryComposition(std::int64_t frameIndex,
        AuxCompositionRequest& out) const noexcept;
    void ResetCadenceSpread() noexcept;
    // Adaptive presentation pacing: engage or release the renderer's pace floor from
    // the late branch of PresentVideoFrame. Worker-thread-only; the floor itself is
    // an atomic in the renderer, which the presenter schedules against.
    void EngagePresentationPace(double floorHz, double contentHz,
        std::int64_t lag100ns, const char* via) noexcept;
    void ReleasePresentationPace(const char* reason) noexcept;
    // Settles the rolling engage window once it holds PaceWindowFrames arrivals.
    // Returns true when the pacer engaged on it, in which case the caller must
    // show the picture rather than discard it; the window restarts on every
    // outcome, exactly like the pool rung and upload ladders restart theirs.
    bool SettlePaceWindow(std::int64_t lag100ns, std::int64_t clock100ns,
        double contentHz) noexcept;
    // Drops a half-filled rolling window: its rate estimate is only meaningful
    // across a contiguous run of arrivals.
    void ResetPaceWindow() noexcept;
    // nullptr = 还没测够，调用方必须退回容器那两个字段而不是蒙一个"constant"。
    const char* MeasuredFrameRateMode() const noexcept;
    const char* FrameRateModeLabel(const struct AVStream* stream, AVRational guessed,
        AVRational nominal) const noexcept;
    void QueueAudioFrame(AVFrame* frame, AVFormatContext* owner, std::int32_t streamIndex) noexcept;
    void UpdateInputAudioPeakLevels(const AVFrame* frame) noexcept;
    bool HandleInternalAudioDecodeFailure(FFFResult result, std::string message,
        FFF3FPAudioModuleReason moduleReason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE) noexcept;
    void DisableFailedInternalAudio(FFFResult result, std::string message,
        FFF3FPAudioModuleReason moduleReason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE) noexcept;
    void UpdateAudioDiagnostics() noexcept;
    void TrackPacketBitRate(const AVPacket* packet, AVFormatContext* owner) noexcept;
    void UpdateBitRateForPosition(std::int64_t position100ns) noexcept;
    void UpdateNetworkReadHint() noexcept;
    void ResetBitRateTracking() noexcept;
    void FlushAtEnd() noexcept;
    void PublishSnapshot() noexcept;
    void SetState(FFF3FPState state, const char* operation = nullptr) noexcept;
    void ReportError(FFFResult result, std::string message, const char* operation = nullptr,
        bool terminal = false) noexcept;
    void Fail(FFFResult result, std::string message, const char* operation = nullptr) noexcept;
    void Emit(FFF3FPEvent eventType, const std::string& detailJson) const noexcept;
    void RebuildMediaInfo() noexcept;
    // Per-media frame-rate ceiling (Hz) for the renderer's flip-rate bound, computed
    // from the stream's container frame-rate fields at every open / media switch /
    // media-info rebuild. 0 = no usable bound; the renderer keeps the panel half only.
    double MediaFrameRateCeilingHz(const struct AVStream* stream) const noexcept;
    std::int64_t TimelineOrigin100ns(const AVFormatContext* owner) const noexcept;
    std::int64_t StreamTimestampPosition100ns(const AVFormatContext* owner,
        std::int32_t streamIndex, std::int64_t timestamp) const noexcept;
    bool ShouldGateAudioAtVideoStart() const noexcept;
    std::int64_t ClockPosition() const noexcept;
    void PublishPlaybackClock(std::int64_t position100ns,
        std::int64_t limit100ns) const noexcept;
    void ResetClock(std::int64_t position100ns) noexcept;
    void ResetTempo(std::int64_t position100ns) noexcept;
    FFFResult TempoAudio(AVFrame* frame, std::int64_t position100ns,
        std::int64_t timestampResolution100ns = 0) noexcept;
    FFFResult TempoAudio(AVFrame* frame, std::int64_t position100ns,
        std::int64_t timestampResolution100ns, std::int64_t tapPosition100ns) noexcept;
    bool EnsureSpatialAudioBridge(std::string& error) noexcept;
    void ReleaseSpatialAudioBridge() noexcept;
    void PublishSpatialMeter() noexcept;
    void ClearFallbackSpatialScene() noexcept;
    std::int64_t AudioMediaPosition(std::int64_t position100ns) const noexcept;
    static int ProbeInterrupt(void* opaque) noexcept;
    // HLS/DASH child opens are routed through the session's abortable HTTP
    // source instead of a protocol-owned socket that Pause/Seek/Close cannot
    // interrupt. See SharedFileInput::OpenNestedIo.
    static int NestedIoOpen(AVFormatContext* format, AVIOContext** context,
        const char* url, int flags, AVDictionary** options) noexcept;
    static int NestedIoClose(AVFormatContext* format, AVIOContext* context) noexcept;
    static bool NormalizeLocalPath(const char* pathUtf8, std::string& normalized,
        std::string& error) noexcept;
    static bool NormalizeNetworkPath(const char* pathUtf8, std::string& normalized,
        std::string& error) noexcept;
    FFFResult OpenWithPolicy(const char* pathUtf8, bool allowNetwork) noexcept;

    // The route the host asked for, normalized in the constructor: Unspecified
    // ("no preference") becomes Gpu, which is the GPU-first default -- the CPU is
    // what a hardware refusal falls back to, never what is asked for up front.
    FFF3FPDecodeMode decodeMode_;
    std::int32_t decodeAdapterIndex_ = -1;
    // Adapter the accepted hardware decoder actually opened on (worker-owned; -1 =
    // unknown / software route). Atomic because the API thread reads it while the
    // worker re-opens decoders; a stale value is harmless, a torn one is not.
    std::atomic<std::int32_t> decodeAdapterActive_{-1};
    PlaybackPerformancePolicy performance_;
    // Set from the host thread, but SetVideoSuperResolution/SetVideoAutoHdr can
    // be called concurrently from another host thread. Atomic so the early
    // reject is not a data race; the renderer repeats the check under its own
    // device lock, which is the ordering that actually decides submission.
    std::atomic<bool> comparisonModeActive_{false};
    FFF3FPEventCallback callback_;
    void* callbackContext_;
    // P6: one fixed route slot per open session. Nine slots share the process
    // pool; the lease is released on Close and on destruction.
    FFFPlayer::Io::RouteBudgetLease routeLease_;
    // P2 progress health. It observes successful demux reads and the worker
    // pump's clock; a stalled input never turns into a terminal failure here.
    FFFPlayer::Io::ProgressWatchdog progressWatchdog_;
    // P2: bounded forward packet queue fed by the input thread. The cache is the
    // GOP/history side that survives consumption; the pump is the live queue.
    std::unique_ptr<FFFPlayer::Io::InputPacketPump> inputPump_;
    FFFPlayer::Io::PacketCache packetCache_;
    // P2-2 cache seek replay, worker-thread affine. Shared references keep the
    // packets alive after the cache history is reset for the new generation.
    std::vector<FFFPlayer::Io::PacketPtr> cachedSeekPackets_;
    std::size_t cachedSeekPacketIndex_ = 0;
    // True while the current seek is being fed by a cache replay. PumpPlayback
    // must not tear down the live queue for this seek: the queue starts exactly
    // after the cached tail and has to take over when the replay drains.
    bool cacheSeekActive_ = false;
    // P0 VBR: the last admitted stream budget and the tick at which measured
    // bitrate/RTT are sampled again. The pump/cache/route lease all read this
    // one object so they cannot disagree about the current stream peak.
    FFFPlayer::Io::VbrBudget vbrBudget_{};
    std::uint64_t nextVbrUpdateTickMs_ = 0;
    bool networkSegmented_ = false;
    bool inputPumpFaultReported_ = false;
    // P2 cache-pause: an empty forward queue is not an EOF. After a short
    // hysteresis the audio renderer is paused and a buffering operation is
    // published; the first packet after refill resumes it. The threshold keeps
    // a one-packet jitter from toggling the device every tick.
    bool inputCachePaused_ = false;
    std::uint64_t inputStarvedSinceMs_ = 0;
    mutable std::mutex mutex_;
    mutable std::mutex snapshotMutex_;
    mutable std::mutex errorMutex_;
    mutable std::mutex timedTextContentMutex_;
    std::condition_variable commandCondition_;
    std::deque<Command> commands_;
    bool stepScheduled_;
    bool stepRepeatRequested_;
    StepOperation pendingStepOperation_;
    std::int32_t pendingStepDirection_;
    std::thread worker_;
    std::atomic<bool> terminate_;
    // Caller-thread close request. Unlike terminate_ this stops the seek pump
    // and paused decode before the queued DoClose runs, so Close cannot wait
    // behind a long seek to the end of a slow file.
    std::atomic<bool> closeRequested_{false};
    std::thread softwareVideoWorker_;
    std::mutex softwareVideoMutex_;
    std::mutex softwareVideoCodecMutex_;
    std::condition_variable softwareVideoCondition_;
    std::deque<AVPacket*> softwareVideoPackets_;
    std::deque<AVFrame*> softwareVideoOutputs_;
    unsigned softwareVideoOutputLimit_ = 1;
    bool softwareVideoBusy_ = false;
    bool softwareVideoStopping_ = false;
    int softwareVideoResult_ = 0;
    AVFormatContext* format_;
    // Non-null only while the current media is a LibRaw still. It owns the
    // synthetic AVFormatContext that format_ points at, and its lifetime is
    // exactly the open that created it (worker thread only).
    std::unique_ptr<RawStillSource> rawStill_;
    FFF3FPRawOptions rawOptions_{};
    std::unique_ptr<DiscInput> disc_;
    std::atomic<bool> discCancel_{false};
    // Caller-thread disc checks use this atomic mirror, never the worker-owned disc_.
    std::atomic<bool> discOpened_{false};
    std::string discStatus_ = "{}";
    std::uint64_t discGraphicsSequence_ = 0;
    std::int64_t discPositionOffset_ = 0;
    bool discDrained_ = false;
    unsigned discInvalidPackets_ = 0;
    std::unique_ptr<SharedFileInput> formatIo_;
    // True when the current byte source can satisfy an offset seek. A 200-only
    // HTTP source is forward-only; expose that before the async seek queue so
    // callers do not receive a false Success for a seek that cannot be honored.
    std::atomic<bool> seekSupported_{true};
    // These objects belong exclusively to the session worker.  FFmpeg permits
    // reuse after av_packet_unref/av_frame_unref, avoiding per-packet heap churn
    // on both the audio and video decode paths.
    AVPacket* playbackPacket_;
    // A still image's one packet, kept so a hardware decode that is rejected only at
    // decode time can be retried on the CPU decoder: image2/*_pipe demuxers have no
    // timeline to seek back to, so the packet would otherwise be gone.
    AVPacket* stillImagePacket_;
    AVPacket* externalAudioPacket_;
    AVFrame* videoDecodeFrame_;
    AVFrame* videoTransferFrame_;
    AVFrame* audioDecodeFrame_;
    AVFrame* externalAudioDecodeFrame_;
    AVCodecContext* videoDecoder_;
    AVCodecContext* audioDecoder_;
    // Single-route pause released the software decoder and left format_ alive;
    // Play/seek must reopen it before touching the decode path.
    bool videoDecoderReleasedForPause_ = false;
    // Set when the audio track is IAMF and the AOM reference decoder took over
    // from FFmpeg. Null for every other codec, which keeps the ordinary path
    // byte-for-byte unchanged.
    std::unique_ptr<IamfAudioDecoder> iamfDecoder_;
    // Licensed spatial module host. Non-null only while an authorization-gated
    // track is open through a module; the body never decodes that carrier.
    std::unique_ptr<FFFPlayer::Spatial::LicensedSpatialHost> licensedSpatial_;
    // v2 input-only module. When present, the module returns decoded elements and
    // 3FP does every render step; licensedSpatial_ stays null.
    std::unique_ptr<FFFPlayer::Spatial::SpatialInputHost> spatialInput_;
    // Unified 3FP spatial renderer. It is the only native spatial path; the
    // old "enumerate a few elements" scene feed is not the render owner.
    std::unique_ptr<FFFPlayer::Spatial::SpatialAudioBridge> spatialAudioBridge_;
    // A licensed track was selected before the WASAPI endpoint existed, so its
    // module stream is opened after RecreateAudioRenderer has the real target
    // channel count/rate. The kernel never decodes the carrier in between.
    bool licensedSpatialPending_ = false;
    // True while the selected licensed carrier is owned by the kernel's own
    // FFmpeg decoder instead of a module. The module is the authorized route;
    // this is the basic FF path used when that route is missing, refuses the
    // codec, or fails to open. Both failing stops the track and reports an error.
    std::atomic<bool> licensedNativeFallbackActive_{false};
    mutable std::mutex licensedSpatialPathMutex_;
    std::string licensedSpatialModulePath_;
    mutable std::mutex licensedSceneMutex_;
    FFF3FP_LSSceneInfo licensedSceneCache_{};
    bool licensedSceneValid_ = false;
    // Worker-owned gate state for the selected licensed track. `audioNeedsModule`
    // and `audioModuleReason` in the snapshot mirror these; the flag keeps the
    // live notification from firing on every failed packet.
    bool audioModuleNoticeEmitted_ = false;
    std::int32_t licensedModuleCodecId_ = 0;
    mutable std::mutex spatialElementMutex_;
    std::vector<IamfElementInfo> spatialElementsCache_;
    // Published by the worker after each spatial Process(); polled by the UI.
    mutable std::mutex spatialElementMeterMutex_;
    std::vector<FFFPlayer::Spatial::SpatialElementMeter> spatialElementMetersCache_;
    mutable std::mutex spatialLoudnessMutex_;
    FFFPlayer::Spatial::LoudnessSnapshot spatialLoudness_{};
    mutable std::mutex spatialElementLoudnessMutex_;
    std::vector<FFFPlayer::Spatial::SpatialElementLoudness> spatialElementLoudnessCache_;
    // IAMF presentation facts for the host. Guarded because the worker
    // recomputes it after configure/pump while the UI thread polls it.
    mutable std::mutex spatialIamfMutex_;
    FFF3FPSpatialIamfInfo spatialIamfInfo_{};
    float spatialIamfNormalizationTarget_ = 0.0f;
    mutable std::mutex spatialIamfPresentationMutex_;
    std::vector<FFF3FPSpatialIamfPresentation> spatialIamfPresentations_;
    std::uint32_t spatialIamfDesiredPresentation_ = 0;
    bool spatialIamfDesiredPresentationValid_ = false;
    // Rendered IAMF tap output can lead or lag libiamf's final PCM because the
    // tap is before the renderer/limiter delay. Keep only a bounded history of
    // committed rendered intervals so a later final frame is not double-rendered.
    struct IamfRenderedInterval {
        std::int64_t begin100ns = 0;
        std::int64_t end100ns = 0;
        std::uint64_t generation = 0;
    };
    std::deque<IamfRenderedInterval> iamfRenderedIntervals_;
    std::uint64_t iamfSpatialGeneration_ = 1;
    // Host-tunable post-stage parameters. This is the desired state, not a
    // mirror of the bridge: EnsureSpatialAudioBridge applies it before the first
    // rendered frame, and SetSpatialRenderConfig applies it live when a bridge
    // already exists. Guarded because the host reads it from the UI thread.
    mutable std::mutex spatialRenderMutex_;
    FFFPlayer::Spatial::SpatialRenderConfig spatialRenderTuning_{};
    mutable std::mutex spatialSpeakerCalibrationMutex_;
    std::vector<FFFPlayer::Spatial::SpeakerCalibration> spatialSpeakerCalibration_;
    mutable std::mutex programmeMutex_;
    MonitorProgrammeHistory programmeHistory_{1};
    std::uint32_t programmeGeneration_ = 1;
    std::uint64_t programmeSegment_ = 1;
    std::uint64_t programmeGroupFirstSegment_ = 1;
    std::uint64_t programmeBridgeRevision_ = 0;
    std::uint64_t programmeBridgeEpoch_ = 0;
    MonitorProgrammeAcceptance programmeAcceptance_;
    bool programmeSubscribed_ = false;
    bool programmePreserveScope_ = false;
    std::atomic<std::uint64_t> programmeResetRevision_{0};
    std::uint64_t programmeResetWorkerRevision_ = 0;
    std::uint32_t monitorSegment_ = 0;
    FFFPlayer::Spatial::ProgrammeFrameCallback programmeObserver_;
    std::int64_t ReadProgrammeClock() const noexcept;
    void SyncProgrammeSubscription() noexcept;
    void BeginProgrammeGroup(bool clearHistory = false) noexcept;
    void SplitProgrammeSegment() noexcept;
    void AppendProgrammeReference(std::int64_t pts100ns, std::uint32_t frames,
        std::uint32_t rate, std::uint32_t channels,
        const FFFPlayer::Spatial::LoudnessSnapshot& value) noexcept;
    void FinalizeProgramme(bool terminal = false) noexcept;
    void SyncMonitorControls() noexcept;
    void PublishMonitorControls() noexcept;
    void RevokeMonitorControls() noexcept;
    std::mutex monitorControlMutex_;
    FFF3FPMonitorProcessingConfig monitorProcessingConfig_ = MonitorProcessor::DefaultConfig(1);
    FFF3FPMonitorProcessingSnapshot monitorProcessingSnapshot_{};
    std::uint32_t monitorProcessingPreparing_{}, monitorProcessingFailed_{};
    std::uint32_t monitorProcessingRequested_{};
    bool monitorAcousticsRetryAttempted_{};
    bool monitorProcessingEnabled_{};
    bool monitorProcessingHeadphone_{};
    bool monitorProcessingDynamicLoudness_{};
    bool monitorProcessingBypassed_{}; // worker's last bypass handoff to the renderer
    std::uint32_t monitorProcessingWorkerGeneration_{}, monitorProcessingInstalledRequest_{};
    std::shared_ptr<MonitorProcessor> monitorProcessingPrepared_;
    FFFPlayer::Spatial::SpatialAudioBridge* monitorProcessingBridge_{};
    std::uint64_t monitorProcessingUpstreamSignature_{};
    bool monitorProcessingUpstreamValid_{};
    MonitorAcousticsControl monitorAcoustics_{1};
    FFF3FPMonitorAcousticsConfig monitorAcousticsAppliedConfig_ = MonitorAcousticsControl::DefaultConfig();
    FFF3FPMonitorAcousticsConfig monitorAcousticsRequestedConfig_{};
    std::uint32_t monitorAcousticsWorkerRequest_{};
    FFFPlayer::Spatial::SpatialAudioBridge* monitorAcousticsBridge_{};
    bool spatialRenderHeadphone_ = false;
    bool spatialRenderEndpointReady_ = false;
    std::uint32_t spatialRenderSampleRate_ = 0;
    std::uint32_t spatialRenderOutputChannels_ = 0;
    // Published by the worker after each render; never read from the bridge
    // directly on the UI thread.
    mutable std::mutex spatialMeterMutex_;
    FFFPlayer::Spatial::SpatialMeter spatialMeter_{};
    // Sound system requested for IAMF output (-1 = decoder default).
    int iamfSoundSystem_ = -1;
    // True once the reference decoder has produced at least one frame, so a
    // stream that ends silently can be distinguished from one that never worked.
    bool iamfProducedAnyAudio_ = false;
    bool iamfPcmFallback_ = false;
    // Path of the media currently open. Kept because the IAMF descriptor OBUs
    // must be re-read from the file after the demuxer has consumed them.
    std::string mediaPath_;
    // fMP4（mvex）判定结果（C-FMP4-DETECT@1）：DoOpen 挂载时检测，决定 DoSeek 的
    // F1/F2/F3 分派与 B1/B2 还原分叉。
    bool fragmentedMp4_ = false;
    // 后台 moof 扫描表（C-FMP4-SCANNER@1）；析构内 StopAndJoin 兜底（R5.2）。
    std::unique_ptr<class Fmp4FragmentScanner> fragmentScanner_;
    // 临时诊断开关（默认关）：排查 IAMF 泵是否在跑。
    /// Opens the AOM reference decoder when the track is IAMF. False means the
    /// caller must use the ordinary FFmpeg decoder.
    bool TryOpenIamfAudioDecoder() noexcept;
    /// Decodes one IAMF access unit through the reference decoder.
    FFFResult DecodeIamfPacket(AVPacket* packet) noexcept;
    /// Pulls decoded IAMF frames from the streaming decoder into the renderer.
    void PumpIamfAudio() noexcept;
    /// Refreshes the IAMF presentation facts and the normalisation trim from
    /// the decoder's declared loudness. Worker thread only.
    void UpdateSpatialIamfInfo() noexcept;
    /// Refreshes the presentation list and applies the user's pending choice.
    /// Worker thread only, after the decoder has configured.
    void RefreshSpatialIamfPresentations() noexcept;
    /// Clears the IAMF facts when the decoder goes away; keeps the user's
    /// normalisation target so it applies to the next IAMF track.
    void ClearSpatialIamfInfo() noexcept;
    /// Abandons the IAMF decoder and re-opens the track through FFmpeg.
    void FallBackFromIamf(const std::string& reason) noexcept;
    void ReleaseIamfDecoder() noexcept;
    /// Opens the authorized module route first, then the FFmpeg basic route.
    /// False means both failed and the module reason has been published for the
    /// host. True with `licensedNativeFallbackActive_` means the kernel decoder
    /// owns the carrier; otherwise the module owns it.
    /// `preferV1` is used by the mid-stream v2 failure path: the module already
    /// failed on its element contract, so route the same carrier to its finished
    /// PCM contract before using the native fallback.
    bool TryOpenLicensedSpatialAudioDecoder(bool preferV1 = false) noexcept;
    /// Opens FFmpeg's own decoder for the selected licensed carrier. This is the
    /// basic path, not an authorization route: the caller reaches it only after
    /// the module route is unavailable or failed, and the track stops when this
    /// returns false as well.
    bool TryOpenNativeLicensedDecode(std::string& error,
        FFF3FPAudioModuleReason moduleReason =
            FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE) noexcept;
    /// Probes and loads the module without opening a stream. Open-time module
    /// presence/authorization is independent of the endpoint, so a missing or
    /// unauthorized module can be reported before a renderer exists.
    bool EnsureLicensedSpatialModule(std::int32_t codecId, bool preferV1,
        std::string& error, FFF3FPAudioModuleReason& reason) noexcept;
    /// Records and reports the NeedsModule gate once per track; the snapshot
    /// fields are the host's authority, the event is the live notification.
    void MarkAudioNeedsModule(FFF3FPAudioModuleReason reason, std::string message) noexcept;
    void ClearAudioNeedsModule() noexcept;
    /// v2 element decode/render failed mid-track: try the v1 finished-PCM route,
    /// then the FFmpeg basic route; stop only when all three fail.
    bool FallBackFromSpatialInput(const std::string& reason) noexcept;
    /// Stops the selected licensed track and publishes NeedsModule after both
    /// the module route and the FFmpeg basic route failed. Playback of video
    /// (and any other open-coded track) continues.
    void BlockLicensedAudioTrack(FFF3FPAudioModuleReason reason, std::string message) noexcept;
    /// Feeds one access unit to the module and queues the returned PCM. True
    /// means the packet was consumed (even if the module only buffered it).
    bool HandleLicensedSpatialPacket(AVPacket* packet) noexcept;
    /// Re-delivers one retained access unit to the owner selected by a runtime
    /// fallback; the failed owner has already been closed before this is called.
    bool ReplayAudioAccessUnitAfterFallback(AVPacket* packet) noexcept;
    void ReleaseLicensedSpatialDecoder() noexcept;
    void RefreshLicensedSpatialSceneCache() noexcept;
    std::int32_t videoStream_;
    // ---- audio bitstream passthrough (3FP/Audio/AudioPassthrough.h) ---------
    // The neutral seam, IAMF-bypass-shaped (TryOpen -> intercept -> fallback).
    // Worker-thread-owned like the rest of the audio decode path; the lane
    // object itself is internally locked for the API-thread install/set calls.
    // Codec identity mapping for the seam: kernel AV_CODEC_ID_* -> the
    // contract's kernel-owned enum. 0 = not a passthrough candidate.
    static std::uint32_t PassthroughCodecIdFor(const AVStream* stream) noexcept;
    // Transport policy for the selected audio stream: passthrough is a valid
    // plan only on an exclusive endpoint, never as an auto-switch from shared.
    bool ShouldPreferPassthroughForCurrentTrack() noexcept;
    // Current track + current policy. Used by open, stream switch, and the
    // exclusive-mode/enable-passthrough transitions.
    void ArmPassthroughForCurrentTrack() noexcept;
    // True while the lane owns the track (armed for the first frame or engaged).
    bool PassthroughOwnsTrack() const noexcept { return ptLane_.Armed() || ptLane_.Engaged(); }
    // Controls that need decoded PCM are refused only while the bitstream route
    // is still the active preference. Once the host has set mode OFF, the queued
    // fallback runs first and a later control command is legal again.
    bool PassthroughBlocksPcmControls() const noexcept {
        return PassthroughOwnsTrack() && ptLane_.Mode() != FFF3FP_PT_MODE_OFF;
    }
    // Opens the licensed v2/v1 PCM route after the real endpoint exists. The
    // module stream is deliberately not opened before the renderer's negotiated
    // rate/channels are known.
    void OpenPendingLicensedSpatialAudioDecoder() noexcept;
    // Binds the just-selected track for passthrough (guards live inside the
    // lane: exclusive transport, table installed, mode != OFF, codec accepted).
    // Engagement itself happens on the first complete frame, when describe() can
    // see it.
    void ArmPassthroughForTrack(const AVStream* stream) noexcept;
    // Worker: true when the packet was consumed by the seam (armed or engaged).
    // Normalizes the packet into complete frames with av_parser_parse2, runs
    // describe()/pack(), and writes bursts straight into the renderer's
    // bitstream queue. Falls back on any module or endpoint failure.
    bool HandlePassthroughPacket(const AVPacket* packet) noexcept;
    bool DrainPassthroughParser() noexcept;
    bool PackPassthroughAccessUnit(const std::uint8_t* data, int size,
        std::int64_t pts, std::int64_t duration) noexcept;
    // describe() success path: recreate the renderer in exclusive non-PCM mode
    // with the module's format decision and flip the lane to engaged.
    bool EngagePassthrough(const std::uint8_t* firstFrame, std::uint32_t firstFrameSize) noexcept;
    // Release the engaged/armed lane and re-open the FFmpeg decoder for the
    // same track (FallBackFromIamf's shape), emitting the fallback event.
    void FallBackFromPassthrough(const char* reason) noexcept;
    // Parser teardown for the seam (per-track rebuild, seek flush is separate).
    void ReleasePassthroughParserState() noexcept;
    // (Re)creates the seam parser for an AVCodecID; false when FFmpeg has none
    // for this pairing (packets then flow to the module as-is).
    bool EnsurePassthroughParser(int avCodecId) noexcept;
    // Track teardown (close / stream switch): lane off, module reset, parser
    // freed, snapshot fields zeroed. No event -- the surrounding operation
    // already announces the change.
    void ReleasePassthroughTrack() noexcept;
    // Seek: module reset + parser flush; the renderer Reset clears its burst
    // queue (called just after the shared audioRenderer_->Reset).
    void NotePassthroughSeek() noexcept;
    // One-shot user hint that a control the bitstream route cannot honour was
    // refused (mono/rate/plug while engaged).
    void EmitPassthroughMutexHint(const char* control) noexcept;
    // RecreateAudioRenderer variant that arms the module's format decision
    // BEFORE the render thread opens the endpoint. Failure reporting mirrors
    // RecreateAudioRenderer; the HRESULT distinguishes endpoint-busy from
    // format-rejected for the fallback reason.
    FFFResult RecreateAudioRendererWithBitstream(
        const FFF3FPAudioPassthroughFormat& format, bool paused,
        std::string& error, std::int64_t& initHresult, bool& formatRejected) noexcept;
    // Scratch burst buffer, sized once from the contract's capacity minimum.
    std::vector<std::uint8_t> ptBurstBuffer_;
    AVCodecParserContext* ptParser_ = nullptr;
    AVCodecContext* ptParserCodecCtx_ = nullptr;   // parser-only scratch, never opened
    bool ptParserDrained_ = false;
    std::uint32_t ptParserCodecId_ = 0;            // FFF3FPAudioPassthroughCodec the parser is for
    int ptParserAvCodecId_ = -1;                   // AVCodecID the parser was built for (seek rebuild)
    // Armed without engagement yet: the first complete frame feeds describe().
    std::uint32_t ptArmedCodec_ = 0;
    // The one-shot mutual-exclusion hint (reset on every engage/fallback).
    bool ptMutexHintEmitted_ = false;
    AudioPassthroughLane ptLane_;
    // Software-decoder thread ladder. Driven by measured load, not by resolution: a
    // resolution says nothing about whether this machine can keep up with this codec.
    // It starts at the floor and only ever climbs -- one step per starving window,
    // within the shared thread budget and without jumping past the preferred domain
    // boundary (see SelectSoftwareDecoderThreads for why a ladder that also descends
    // was tried and removed).
    bool adaptiveThreadsEnabled_ = false;
    std::uint32_t threadLadderMin_ = 4;            // floor / first rung (soft-decode minimum)
    std::uint32_t threadLadderMax_ = 32;
    std::uint32_t decoderThreads_ = 0;             // current rung; 0 = not yet chosen
    // Σfloor precheck cap (docs/108 M-17): when ResolveFloors lands on step 2
    // (DecodeFourThreads) the arbiter granted a floor built on a 4-worker decode
    // pipeline, so the real worker count must never exceed 4 for this open. 0 = no
    // precheck cap (the ladder's own ceiling rules). It is folded onto the value
    // SelectSoftwareDecoderThreads picks AND onto the runtime ladder ceiling, so the
    // runtime ladder can never climb back above the budget the precheck assumed.
    std::uint32_t precheckDecoderThreadCap_ = 0;
    std::uint64_t ladderWindowDecoded_ = 0;        // counters when the window armed
    std::uint64_t ladderWindowPresented_ = 0;
    std::int64_t ladderWindowStart100ns_ = 0;
    // Pump-tick evidence for the window being measured: how many playback ticks ran,
    // how many found the decode queue saturated (either gate), and the split the pool
    // verdict needs -- ticks gated by the queue limit itself, and ticks with the queue
    // below its minimum. Diagnostics for the trace line and the pool climb gate.
    std::uint64_t pumpIterations_ = 0;
    std::uint64_t pumpSaturatedIterations_ = 0;
    std::uint64_t pumpQueueBoundIterations_ = 0;
    std::uint64_t pumpStarvedIterations_ = 0;
    // Counter baselines captured when the ladder window armed, so a window reads
    // deltas rather than session totals (the same discipline as decoded/presented).
    std::uint64_t ladderWindowUpload100ns_ = 0;
    std::uint64_t ladderWindowConvert100ns_ = 0;
    std::uint64_t ladderWindowDropped_ = 0;
    // Current rung of the software look-ahead pool ladder: indexes SoftwarePoolBudgets
    // (128 MB / 4 frames at the floor, 2048 MB / 24 at the top). It climbs one rung per
    // pool-starved window and descends one rung after a run of healthy windows; the
    // descent is admission-only and never reopens the decoder. It resets per media
    // (see DoClose).
    std::uint8_t softwarePoolRung_ = 0;
    // Consecutive healthy windows since the last pool-rung move. Three are required
    // before a descent, so one lucky two-second sample cannot undo a real climb.
    std::uint32_t softwarePoolHealthyWindows_ = 0;
    // Frames dropped by ClearVideoQueue (seek, rung reopen, fallback, close). They have
    // no drop counter of their own; the trace line reports them.
    std::uint64_t clearedVideoFrames_ = 0;
    // Adaptive CPU placement (P/E classes or per-CCD L3 domains). Escalation order is
    // spill -> more decoder threads -> priority, so the cheap action comes first.
    PlacementPolicy placement_;
    std::uint32_t workerThreadId_ = 0;
    std::uint32_t placementGoodWindows_ = 0;
    // Reopen back-off: a rung costs a seek, so require sustained starvation first and
    // then a settling period before judging the new rung. The deadline is wall-clock:
    // the pump loop calls the evaluator thousands of times per second, so an
    // iteration-count guard (the earlier design) expired in milliseconds.
    std::int64_t ladderSettlingUntil100ns_ = 0;
    // A software-pool rung move is being measured. While this deadline is in the
    // future, EvaluateVideoSkipRung keeps its current rung and restarts its window;
    // the pool is the first response to load and the skip ladder must not race it.
    std::int64_t poolSettlingUntil100ns_ = 0;
    std::int32_t audioStream_;
    std::int32_t coverArtStream_;
    AVFrame* coverArtFrame_;
    AVFrame* stillImageFrame_;
    // Clockwise quarter turns the source asks to be displayed with (0..3).
    // Filled at open time from the container's rotation metadata / display
    // matrix, for images and video alike. 0 means "no rotation requested".
    std::uint32_t sourceRotation_ = 0;
    // Primaries-carrier filter graph (P3 -> BT.2020), built on demand for a
    // single still image and kept until the next open.
    AVFilterGraph* gamutGraph_ = nullptr;
    AVFilterContext* gamutSource_ = nullptr;
    AVFilterContext* gamutSink_ = nullptr;
    int gamutSourceWidth_ = 0;
    int gamutSourceHeight_ = 0;
    int gamutSourceFormat_ = -1;
    AVFormatContext* externalFormat_;
    std::unique_ptr<SharedFileInput> externalFormatIo_;
    AVCodecContext* externalAudioDecoder_;
    std::int32_t externalAudioStream_;
    std::int64_t externalAudioOffset100ns_;
    // Kept next to the offset it mirrors rather than at the end of the block:
    // PlayerSession never crosses the DLL boundary (hosts hold an opaque handle), so
    // the append-at-the-tail rule that FFF3FPSnapshot follows does not apply here,
    // and the constructor's mem-init list has to stay in declaration order.
    std::int64_t audioDelay100ns_;
    std::string externalAudioPath_;
    PlayerAudioRuntimeState audioRuntimeState_;
    std::unique_ptr<PlayerWasapiRenderer> audioRenderer_;
    bool loudnessEnabled_ = false;
    int loudnessTargetLufs_ = -18;
    int loudnessRangeLu_ = 7;
    bool monoAudio_ = false; // Worker-owned; survives seeks, media and endpoint changes.
    // Binaural bed-render policy. Atomic rather than worker-owned because the reader
    // is the API thread (GetAudioBinauralStatus) and the writer is a queued command;
    // it also has to survive every renderer rebuild, so it cannot live on the
    // renderer.
    std::atomic<std::uint32_t> binauralPolicy_{0};
    // The bed render plug the host installed. Copied, because the caller may free
    // its own struct the moment the call returns; `context` is the kernel's from
    // then on and only this class releases it (see SetAudioRenderPlug / ~PlayerSession).
    // A renderer therefore only borrows the pointer, which is what makes a device
    // restart safe: RecreateAudioRenderer installs the same context into the
    // successor instead of inheriting a renderer instance's ownership of it.
    mutable std::mutex audioPlugMutex_;    FFF3FPAudioRenderPlug audioPlug_{};
    bool audioPlugInstalled_ = false;
    std::string audioPlugName_;
    // Contexts handed over by a replaced or cleared plug, waiting for a worker pass
    // to release them (a release must not race a render() call in flight). Draining a
    // list instead of holding one "previous" pointer matters: the destructor drops
    // queued commands, and whatever is still parked here at that point is released
    // there rather than leaked.
    std::vector<FFF3FPAudioRenderPlug> audioPlugRetired_;
    // ASR audio tap (FFF.Player.AudioTap.h). A shared_ptr rather than the plug's
    // copied struct: the host's pump thread can be inside FFF3FP_ReadAudioTap --
    // holding its own reference -- at the moment a DisableAudioTap drops the
    // session's, and the object must outlive that call. The worker owns its
    // producer reference independently of replaceable output renderers, so a
    // device switch needs no retire list. asrTapMutex_ guards only the pointer
    // swaps (API thread) and the copy-outs (worker / API thread); the audio path
    // never takes it.
    mutable std::mutex asrTapMutex_;
    std::shared_ptr<AsrAudioTap> asrTap_;
    std::shared_ptr<class AsrAudioReadAhead> asrAhead_;
    std::shared_ptr<class AsrAudioReadAhead> asrAheadWorker_;
    // Worker-owned reference for source PCM and shadow decode. Only the worker
    // changes it, so Produce takes no mutex and API replacement cannot release it.
    std::shared_ptr<AsrAudioTap> asrTapWorker_;
    // Shadow-decode failure policy: TrueHD/DTS-HD opened mid-stream error on
    // every AU until the next major sync, so the threshold is deliberately wide.
    // Any decoded frame resets the count; only a persistent failure disables the
    // shadow for this tap generation (playback is never affected).
    std::uint32_t asrShadowErrors_ = 0;
    bool asrShadowDisabled_ = false;
    AVFilterGraph* tempoGraph_ = nullptr;
    AVFilterContext* tempoInput_ = nullptr;
    AVFilterContext* tempoOutput_ = nullptr;
    std::atomic<std::int64_t> tempoOrigin_{0};
    std::int64_t tempoSamples_ = 0;
    std::atomic<double> playbackRate_{1.0};
    std::atomic<std::uint64_t> audioFailures_{0};
    mutable std::atomic<double> playbackClockRate_{1.0};
    mutable std::atomic<std::int64_t> playbackClockIdentityUntil_{0};
    PlayerVideoRenderer videoRenderer_;
    // Destroyed before videoRenderer_ (members die in reverse declaration order),
    // so a still-running prewarm cannot outlive the renderer it touches.
    std::future<void> devicePrewarm_;
    std::wstring audioEndpointId_;
    bool audioExclusive_;
    float volume_;
    bool muted_;
    FFF3FPSnapshot snapshot_;
    FFF3FPSnapshot publishedSnapshot_;
    // F-A duration refill (C-DURATION-REFILL@1): upper bound of the playback-timeline
    // range the demuxer has actually seen (100 ns, same axis as snapshot_.position100ns).
    // Monotonic max accumulator that grows snapshot_.duration100ns for media whose
    // container carries no duration. Worker thread only: DoOpen, PumpPlayback and
    // DoClose all run serially on the command-queue worker, so no extra lock guards it.
    std::int64_t demuxedExtent100ns_ = 0;
    std::vector<std::int64_t> lastPacketDts_;
    bool growingInput_ = false;
    bool inputReadBlocked_ = false;
    std::int64_t inputRetryTick_ = 0;
    std::atomic<ULONGLONG> inputDeadlineTick_{0};
    FFFPlayer::Io::IoOptions ioOptions_{};
    bool ioOptionsConfigured_ = false;
    // Close/Stop cancel immediately on the API thread, ahead of worker commands.
    std::atomic<std::uint64_t> inputCancelGeneration_{1};
    std::atomic<std::uint64_t> activeInputGeneration_{1};
    // Set by OpenNetwork for the whole life of this file. It only selects the
    // bounded network I/O/seek policy; path validation still happens in OpenApi.
    bool networkInput_ = false;
    bool realtimeInput_ = false;
    bool realtimeUdp_ = false;
    std::int64_t inputResumePosition100ns_ = 0;
    std::int32_t decodedSurfaceFormat_ = -1;
    AVCodecContext* decodedSurfaceDecoder_ = nullptr;
    bool surfaceFormatRefreshPending_ = false;
    // Image details for GetImageInfo, built once on the worker thread at the end
    // of DoOpen and handed out under snapshotMutex_ - the decoder-owned frames
    // the build reads must not be touched from the caller's thread.
    bool hasPublishedImageInfo_ = false;
    FFF3FPImageInfo publishedImageInfo_{};
    // ICC profile captured from the decoded frame's side data at open. This is
    // deliberately NOT part of the 16 KiB side-data ring (which skips ICC as too
    // large and useless to the colour analyser): the raw bytes are kept whole so
    // an exporter can hand them back, alongside the structural parse result
    // projected to JSON at build time. BuildImageInfo writes these on the worker
    // thread; the publish flag flips under snapshotMutex_ together with
    // hasPublishedImageInfo_. lastIccStatus_ mirrors the parser StatusName for
    // diagnostics ("absent" when no side data was seen at all).
    bool hasPublishedIcc_ = false;
    std::vector<std::uint8_t> publishedIccProfile_;
    std::string publishedIccJson_;
    std::string lastIccStatus_;
    // RAW metadata is published alongside the image info; false means the
    // current media is not a RAW (or Open has not reached the publish point).
    bool hasPublishedRawInfo_ = false;
    FFF3FPRawInfo publishedRawInfo_{};
    std::string mediaInfoJson_;
    std::string lastError_;
    std::atomic<std::int64_t> clockOriginPosition100ns_;
    std::atomic<std::int64_t> clockOriginQpc_;
    mutable std::atomic<std::int64_t> playbackPosition100ns_;
    mutable std::atomic<std::int64_t> playbackClockSampleQpc_;
    mutable std::atomic<std::int64_t> playbackClockLimit100ns_;
    mutable std::atomic<std::uint64_t> playbackClockSequence_;
    std::atomic<FFF3FPState> state_;
    std::int64_t qpcFrequency_;
    std::int64_t seekTarget100ns_;
    std::int64_t seekTargetFrame_;
    bool keyframeSeekPending_;
    // Coalesced seek pump: for repeated fast-forward/rewind, only the newest
    // absolute target is worth executing. Older queued targets and the
    // decode-to-target pass for them are abandoned instead of being replayed.
    // seekRequestMutex_ protects the pending triplet; the active fields are
    // atomics because Seek() and the worker/decode loop are on different threads.
    void RunSeekPump() noexcept;
    bool CoalescedSeekSuperseded() const noexcept;
    mutable std::mutex seekRequestMutex_;
    std::int64_t pendingSeekTarget100ns_ = -1;
    std::uint64_t pendingSeekGeneration_ = 0;
    bool seekRequestPending_ = false;
    bool seekPumpQueued_ = false;
    std::atomic<std::uint64_t> seekRequestGeneration_{0};
    std::atomic<std::int64_t> activeSeekTarget100ns_{-1};
    std::atomic<bool> coalescedSeekActive_{false};
    // --- seek preview (progressive presentation) ---
    // A seek is exact: the target picture waits for its whole reference chain.
    // That wait is unavoidable, but leaving the previous picture frozen on screen
    // through it is not -- it is what a seek feels like a stall. One picture from
    // the head of the chain is put on screen instead, without moving the timeline.
    // Worker-thread-only state, like the three fields above.
    bool seekPreviewAllowed_ = true;
    // Wall clock of the previous DoSeek, used to tell a single press from a held key.
    std::int64_t lastSeekStartedMs_ = 0;
    // Diagnostic-only anchor for FFF_SEEK_PROFILE; zero when no seek is in flight.
    std::uint64_t seekProfileStartTick_ = 0;
    // Wall-clock start of the current direct seek read. A time-sliced seek must
    // not reset its EAGAIN budget on every 250 ms pass; this survives the slices.
    std::uint64_t seekReadRetryStartMs_ = 0;
    // The demuxer hit EOF before the requested frame/keyframe was produced.
    // The seek must report an incomplete result, not a successful landing.
    bool seekTargetUnresolved_ = false;
    // A sidecar preview consumes one packet from an AVIO read offset that is not
    // the demuxer's playback position. Play cannot simply restart the input pump
    // from the stale demuxer: it must re-run a real seek first. This flag is
    // consumed and cleared by the next successful DoSeek().
    bool demuxerNeedsResync_ = false;
    // Optional sidecar keyframe map. It is deliberately an external file: a
    // remote container cannot be indexed without reading its cues, and a
    // sidecar lets a preview jump straight to a packet byte range. The map is
    // keyed to the selected video stream and is never used for exact seeks.
    struct KeyframeSidecarEntry {
        std::int64_t position = 0;
        std::int64_t timestamp = 0;
        std::int32_t size = 0;
        std::uint32_t flags = 0;
    };
    std::vector<KeyframeSidecarEntry> keyframeSidecar_;
    std::int32_t keyframeSidecarStream_ = -1;
    std::int32_t keyframeSidecarPayloadOffset_ = 0;
    bool keyframeSidecarLoaded_ = false;
    // Bitstream-verified AV1 random-access points for files whose Cue/stss index is
    // missing or marks every sample keyframe. seekPos is the Matroska Cluster start
    // (for matroska demuxer) or the sample byte position (for mov/mp4).
    struct Av1RapIndexEntry {
        std::int64_t seekPos = 0;
        std::int64_t pts = 0;
        std::int32_t size = 0;
    };
    std::vector<Av1RapIndexEntry> av1RapIndex_;
    std::int32_t av1RapIndexStream_ = -1;
    bool av1RapIndexBuilt_ = false;
    bool av1RapIndexComplete_ = false;
    std::int64_t av1RapIndexScannedUntilPts_ = AV_NOPTS_VALUE;
    bool seekPreviewPresented_ = false;
    std::int64_t seekPreviewMargin100ns_ = 0;
    // Pictures decoded and offered to the presenter while a seek is outstanding.
    // They never reach QueueVideoFrame, so decodedVideoFrames cannot see them --
    // deliberately: that counter feeds the decode-skip ladder, which measures
    // steady-state decoding and would misread a seek burst as a regression.
    std::uint64_t seekDecodedFrames_ = 0;
    std::int64_t lastVideoFrameDuration100ns_;
    // 帧率模式的实测依据：呈现出来的逐帧间距散布。容器那两个字段单独不够定"恒定/可变"——
    // 实测真 VFR 的 .ts 在会话里 av_guess_frame_rate() 与 r_frame_rate 同为 20/1，比较它们
    // 永远说"恒定"。只有"逐帧测出来/逐帧声明"那两档算证据（队列里下一帧的 PTS 差、
    // frame->duration）；退回整片容器率的那些帧不喂这里，那是猜测不是观测。
    std::int64_t cadenceSpreadMin100ns_ = 0;
    std::int64_t cadenceSpreadMax100ns_ = 0;
    std::int32_t cadenceSpreadSamples_ = 0;
    // 本媒体已经观测到的最快速率（Hz），与散布同生命周期（ResetCadenceSpread 清）。
    // 上限 = max(容器字段的初值, 这个数)：容器的 r_frame_rate 在 MPEG-TS 上会偏低。
    double mediaObservedPeakHz_ = 0.0;
    bool cadenceModeRefreshPending_ = false;
    // 已经发布进 media info JSON 的那一版判词（指向上面两个字符串常量之一，或 nullptr＝还没发布）。
    // 判词是"到目前为止测到的散布"：一个前 2 秒恒速、后面才变速的文件，在第 12 帧时读
    // constant 是对的，但它必须在散布真的变宽时重新发布——一次性的话就永远停在早期的
    // constant 上（实测过这个形状：12b 的 40fps 段要到第 ~40 帧才进散布）。
    const char* publishedFrameRateMode_ = nullptr;
    static constexpr std::int32_t MinimumCadenceModeSamples = 12;
    // --- Video decode-skip ladder (see EvaluateVideoSkipRung) ---
    // Worker-thread-only. The rung is the policy; appliedSkip* record what was actually
    // written to which context so a ladder reopen or a software fallback (both install a
    // fresh AVCodecContext) re-applies it on the next playback tick.
    std::uint32_t videoSkipRung_ = 0;
    std::uint32_t appliedSkipRung_ = 0;
    // Why the current rung was entered: bit 0 = confirmed decode bottleneck,
    // bit 1 = confirmed presentation bottleneck. Worker-thread-only; mirrored into
    // the snapshot so the information layer can name the active skip.
    std::uint32_t videoSkipReason_ = 0;
    AVCodecContext* appliedSkipDecoder_ = nullptr;
    std::uint32_t skipWindowIterations_ = 0;
    std::uint32_t skipWindowStarvedIterations_ = 0;
    std::uint64_t skipWindowDecoded_ = 0;
    std::uint64_t skipWindowPresented_ = 0;
    std::uint64_t skipWindowDropped_ = 0;
    std::uint64_t skipWindowPipelineLate_ = 0;
    std::uint64_t skipWindowDecode100ns_ = 0;
    std::int64_t skipWindowStart100ns_ = 0;
    std::int64_t skipWindowMaxEmpty100ns_ = 0;
    std::int64_t skipEmptySince100ns_ = 0;
    std::uint32_t skipDeficitWindows_ = 0;
    std::uint32_t skipHealthyWindows_ = 0;
    // --- Adaptive presentation pacing (see the late branch of PresentVideoFrame) ---
    // Worker-thread-only. When the pipeline falls behind the media clock the classic
    // answer is to discard late pictures; the pacer instead holds every picture at a
    // slower cadence (the renderer's pace floor), which a variable-refresh panel
    // follows as a lower refresh rate. The trade is bounded by the drift cap: past it
    // the discard path resumes so A/V lag cannot grow without limit. Only the
    // "pipeline fell behind" bucket engages -- a frame the panel itself cannot scan
    // out is not something a slower cadence can fix.
    bool paceEngaged_ = false;
    double paceHz_ = 0.0;                      // floor currently in force (0 = off)
    std::uint32_t paceLateStreak_ = 0;         // consecutive pipeline-late pictures
    std::uint32_t paceOverDeliverStreak_ = 0;  // consecutive late pops that found a newer picture queued
    std::uint64_t pacePacedFrames_ = 0;        // pictures shown by the pacer since engage (trace)
    std::int64_t paceStreakClock100ns_ = 0;    // streak anchors for the rate estimate
    std::int64_t paceStreakLag100ns_ = 0;
    // Rolling engage window. The streak above needs 12 consecutive pipeline-late
    // pictures, but a pool gate that pins the queue at a couple of frames makes
    // late pictures alternate with on-time ones (measured on the 8K stream: the
    // longest late run was 4 of 1194 arrivals), so that deficit never builds a
    // streak at all. The window counts every arrival -- late or on-time -- and
    // settles every PaceWindowFrames of them, which is the only evidence an
    // oscillating deficit ever produces. The sustainable rate it paces at is the
    // arrival rate itself (while the pacer is off, every decoded picture becomes
    // exactly one arrival), which is phase-independent where the streak's
    // lag-growth estimate is not.
    std::uint32_t paceWindowFrames_ = 0;        // arrivals counted in the window
    std::uint32_t paceWindowLate_ = 0;          // late arrivals inside it
    std::int64_t paceWindowStart100ns_ = 0;     // clock at the window's first arrival
    std::int64_t paceWindowLateLagSum100ns_ = 0; // sum of late lags; the mean is the drift-cap test
    // Frames discarded because the source delivers faster than the panel can scan out, kept
    // apart from snapshot_.droppedVideoFrames (which means "the pipeline fell behind the
    // media clock"). Read from the API thread, written on the worker thread.
    std::atomic<std::uint64_t> displayRateDiscardedFrames_{ 0 };
    // Late pictures discarded by the classic pipeline path, excluding both the
    // panel-limited bucket and the pacer's own over-delivery/drift-cap handbacks.
    // Only this bucket is evidence that playback, not cadence policy, missed the
    // media clock. Read from the worker/API-adjacent paths, written on the worker.
    std::atomic<std::uint64_t> pipelineLateDiscardedFrames_{ 0 };
    // Cumulative stage timings in the same 100 ns base as the snapshot fields of
    // the same name. Written from the decode/demux worker threads with relaxed
    // fetch_add (same pattern as VideoRenderer's timing atomics), read by
    // GetSnapshot on the API thread.
    std::atomic<std::uint64_t> videoDecode100ns_{ 0 };
    std::atomic<std::uint64_t> demuxRead100ns_{ 0 };
    std::int64_t nextUntimedVideoPosition100ns_;
    std::deque<std::int64_t> framePtsIndex_;
    std::int64_t framePtsIndexBase_;
    // First video keyframe PTS of the active seek. Kept across the time-sliced
    // DecodeUntilSeekTarget batches so a batch that starts mid-GOP still anchors
    // the packet-side index instead of dropping every later packet timestamp.
    std::int64_t seekIndexKeyframePts_;
    bool rebuildingFrameIndex_;
    // True while an out-of-window SeekFrame rebuild indexes video packets as it
    // decodes them. Packet ordinals then carry the absolute frame number even
    // when AVDISCARD_NONREF drops pictures that never reach PresentVideoFrame.
    bool rebuildPacketIndex_;
    bool audioBlockedUntilVideoFrame_;
    bool playbackPreroll_;
    std::uint64_t audioUnblockVideoGeneration_;
    bool audioResumePendingAfterVideoFrame_;
    std::deque<AVFrame*> videoFrameQueue_;
    std::vector<AVFrame*> videoFramePool_;
    // --- Optional auxiliary video layer (see FFF3FP_SetAuxiliaryComposition) ---
    // A second video stream decoded alongside the base layer and paired by PTS.
    // Every member below is inert until the host asks for a composition with
    // enabled != 0: a host that never calls the entry point pays nothing and the
    // single-stream path is byte-for-byte what it was. The worker thread owns the
    // decoder and both frame queues; auxMutex_ is the only hand-off for the
    // parameter ring, which the API thread writes.
    std::int32_t auxStream_ = -1;
    AVCodecContext* auxDecoder_ = nullptr;
    // True when auxDecoder_ was opened on the GPU. The layer exists to supply side
    // data, which a hardware surface carries just as well as a software frame; only
    // a composition request needs the samples, and that path transfers the surface
    // back once (PresentVideoFrame). Recorded so the queue depth and the transfer
    // decision do not have to re-inspect every frame.
    bool auxDecoderIsHardware_ = false;
    AVFrame* auxDecodeFrame_ = nullptr;
    std::deque<std::pair<std::int64_t, AVFrame*>> auxFrameQueue_;  // aux-stream PTS -> owned frame
    std::deque<AuxCompositionRequest> auxCompositionRing_;
    mutable std::mutex auxMutex_;
    std::atomic<bool> auxLayerRequested_{ false };
    // Independent from the composition flag: a reader may need the auxiliary
    // layer's side data before it can produce the composition request that
    // would otherwise be the only reason to open this stream. Deliberately not
    // reset by CloseAuxiliaryLayer -- it is a session-level request, while
    // auxOpenAttempted_ is what makes a reopened file open the stream again.
    std::atomic<bool> auxMetadataRequested_{ false };
    bool auxOpenAttempted_ = false;
    // After a seek the auxiliary decoder was re-fed alongside the base decoder
    // through the target, so it is already aligned. The four-packets-per-tick
    // catch-up would then run it hundreds of frames ahead of the base timeline;
    // suspend that catch-up until the next open/track switch.
    bool auxCatchUpSuspended_ = false;
    // Presentation hold while waiting for the paired EL frame. Bounded so a
    // damaged auxiliary track cannot freeze the base layer indefinitely.
    std::uint64_t auxPairWaitStartMs_ = 0;
    // Consecutive pair-wait timeouts. A track that stops delivering auxiliary
    // pictures (damaged EL, EL shorter than BL) would otherwise pay one timeout
    // per presented frame; after a few in a row the hold is dropped for the rest
    // of the session so playback returns to the plain base-layer path.
    std::int32_t auxPairTimeouts_ = 0;
    bool auxPairWaitAbandoned_ = false;
    // Frames this auxiliary track has produced since the stream was opened. The
    // presentation hold only engages after the first one: before that the queue
    // is empty because decoding has not started, not because a pair is late, and
    // waiting there would stall the base layer for a full timeout per frame.
    std::uint64_t auxFramesDecoded_ = 0;
    // Diagnostics only (FFF3FP_AUX_TRACE): how many presentations found their
    // paired auxiliary frame, and how many did not. A stall shows up as a frozen
    // decode counter with rising misses; a wrong timeline shows up as both
    // counters climbing; a healthy layer shows roughly one hit per presentation.
    std::uint64_t auxPairHits_ = 0;
    std::uint64_t auxPairMisses_ = 0;
    // Temporary cost split (FFF3FP_AUX_COST): the auxiliary layer is decoded,
    // read back, repacked and uploaded on every composed frame, and the four
    // stages are indistinguishable in the process-wide CPU number. These
    // accumulate 100 ns ticks per stage so the split is measured, not guessed.
    std::uint64_t auxCostDecode100ns_ = 0;
    std::uint64_t auxCostTransfer100ns_ = 0;
    std::uint64_t auxCostRepack100ns_ = 0;
    // --- Frame side-data ring (see CopyFrameSideDataAfter) ---
    // Written on the worker thread as frames are presented, read on the API
    // thread; sideDataMutex_ is the only synchronisation between them. Entries
    // are dropped at every queue flush (seek, decoder reopen, device recovery,
    // close), because the presentation index restarts there -- an old entry
    // would then be keyed to a frame that no longer means what it said.
    struct SideDataBlob {
        // Side-data type value, opaque here. The namespace depends on which
        // list holds the blob: the ring carries AVFrameSideDataType values,
        // streamSideData_ carries AVPacketSideDataType values. Different
        // enums that collide on raw numbers -- which is why
        // CopyFrameSideDataAfter and CopyStreamSideData are separate entry
        // points.
        std::uint32_t type;
        std::vector<std::uint8_t> bytes;
    };
    struct CachedSideDataFrame {
        std::int64_t frameIndex;
        std::vector<SideDataBlob> blobs;
    };
    std::deque<CachedSideDataFrame> sideDataRing_;
    std::size_t sideDataRingBytes_ = 0;   // blob payload only
    // --- Stream-level side data (see CopyStreamSideData) ---
    // The coded side data the container declared for the current video stream,
    // captured at stream binding on the command thread and read on the API
    // thread; sideDataMutex_ guards both. Unlike the ring above it survives
    // seeks -- the declaration happens once and a seek does not re-emit it --
    // and is cleared only when the stream is destroyed or rebound.
    std::vector<SideDataBlob> streamSideData_;
    mutable std::mutex sideDataMutex_;
    std::deque<AVPacket*> pendingVideoPackets_;
    std::size_t pendingVideoPacketBytes_;
    std::deque<AVPacket*> pendingAudioPackets_;
    std::size_t pendingAudioPacketBytes_;
    // Audio buffer target, in 100 ns units. Per file round: latched to at least
    // the duration WASAPI actually granted at renderer creation, then raised one
    // step per observed underrun batch. Rise-only within the round -- nothing
    // steps it down -- and reset to the default by DoOpen and by an audio-track
    // change. Everything that touches it runs on the session worker thread.
    static constexpr std::int64_t kAudioTargetBufferStep100ns = 300'000;
    std::int64_t audioTargetBuffer100ns_ = performance_.AudioInitial100ns();

    // ── Unified memory budget ledger (docs/108, contract v1) ──────────────────
    // Every value below is bytes unless the name says 100ns. All of it is inert
    // when FFF3FP_MEMARB=0: the ledger is never attached and every consumer keeps
    // reading its own static table.
    void AttachMemoryBudgetLedger() noexcept;
    void DetachMemoryBudgetLedger() noexcept;
    void RefreshMemoryBudgetLedger() noexcept;
    void ApplyMemoryBudgetMask(std::uint32_t changedMask) noexcept;
    void EnsureVideoBudgetClaim(std::uint64_t grantedBytes) const noexcept;
    void ApplyAudioMemoryCap() noexcept;
    // docs/108 §4.3: refuse to open a stream whose Σfloor cannot fit the pool. Runs
    // before any decoder/surface exists, so a refusal leaves nothing half-built.
    FFFResult PrecheckMemoryBudget() noexcept;
    // docs/111 D-04: a seek or a track switch needs room for the pre-seek tail to
    // drain while the new position refills. Borrowing is capped (one device buffer)
    // and time-boxed (5 s); Reconcile returns it on expiry or once the queue is
    // back under the target.
    void TryAudioHeadroomBorrow() noexcept;
    void ReconcileAudioHeadroomBorrow() noexcept;
    // docs/109 A-03/A-04: the water level may come back down, but only when the
    // stream is demonstrably calm, and a rollback after a short wrong step locks
    // the automatic adjustment for a minute.
    void MaybeLowerAudioWatermark() noexcept;
    std::int64_t audioLastDecrease100ns_ = 0;        // 100ns
    std::int64_t audioDecreaseLockUntil100ns_ = 0;   // 100ns
    std::uint32_t audioQuietBufferedTicks_ = 0;
    std::uint32_t audioRollbackCount_ = 0;
    std::uint64_t audioWatermarkUnderrunBaseline_ = 0;
    std::size_t VideoLookAheadFrames() const noexcept;
    std::uint64_t AudioBytesPerSecond() const noexcept;
    bool memoryBudgetAttached_ = false;
    // Token returned by the process-wide ledger's AttachSession. Non-owner sessions
    // get 0 and fall back to their own software-pool table instead of clearing the
    // owner's claims.
    std::uint64_t memoryBudgetToken_ = 0;
    // Verdict of the open-time Σfloor precheck (docs/108 §4.3), as DegradeStep.
    // 0 = no degradation, 1 = video floor 2 frames, 2 = decode 4 threads, 3 = refused.
    // The video claim below reads it so the degraded floor is the one actually claimed.
    std::uint8_t precheckFloorStep_ = 0;
    std::int64_t nextMemoryBudgetSample100ns_ = 0;   // 100ns, 250 ms throttle
    std::uint32_t lastMemoryBudgetMask_ = 0;
    std::uint32_t memoryBudgetInvariantSeen_ = 0;
    mutable std::uint64_t videoBudgetFloorBytes_ = 0;
    // Target the current frame size + source frame rate actually need. Claim replaces
    // the old fixed 256 MiB target; the field also lets EnsureVideoBudgetClaim skip
    // the expensive Claim call when nothing changed.
    mutable std::uint64_t videoBudgetTargetBytes_ = 0;
    // Borrowed audio headroom (docs/111 D-04) and the deadline that caps it.
    std::uint64_t audioBorrowedBytes_ = 0;
    std::int64_t audioBorrowDeadline100ns_ = 0;      // 100ns
    std::uint32_t audioBorrowHits_ = 0;
    std::uint32_t audioBorrowMisses_ = 0;
    mutable std::uint64_t videoBudgetCeilingBytes_ = 0;
    mutable std::uint64_t hardwareQueueClaimBytes_ = 0;
    mutable std::size_t hardwareQueueClaimedCap_ = 0;
    mutable std::uint64_t arbiterVideoGrantSeenBytes_ = 0;
    mutable std::size_t arbiterVideoLimitFrames_ = 0;
    mutable std::int64_t arbiterVideoLimitStamp100ns_ = 0;   // 100ns
    mutable std::uint32_t arbiterVideoRecomputeCount_ = 0;
    mutable std::uint32_t arbiterVideoSuppressCount_ = 0;
    // Admission context the cached limit was derived under. The cached value is only
    // valid while this context holds: an empty queue admits the single-route opening
    // frame count, and the single-route profile attaching/detaching changes the cap.
    // A discrete context change invalidates the cache immediately; the 2 s interval
    // and grant dead-zone gate still govern ordinary steady-state replans.
    mutable bool arbiterVideoCacheEmptySource_ = true;
    mutable bool arbiterVideoCacheSingleRoute_ = false;
    std::atomic<bool> interactiveMove_{false};
    // Last-seen values of the renderer's warning counters. Any growth since the
    // previous pump buys one step of target headroom -- underruns are the hard
    // signal, timestamp jitter / discontinuities / inserted silence / dropped
    // overlap are the timeline-unsteady signals the pool must also open for.
    std::uint64_t seenAudioUnderruns_ = 0;
    std::uint64_t seenAudioJitterFrames_ = 0;
    std::uint64_t seenAudioDiscontinuities_ = 0;
    std::uint64_t seenAudioInsertedSilence_ = 0;
    std::uint64_t seenAudioDroppedOverlap_ = 0;
    struct BitRateBucket {
        std::int64_t secondIndex;
        std::uint64_t bytes;
    };
    std::deque<BitRateBucket> videoBitRateBuckets_;
    std::deque<BitRateBucket> audioBitRateBuckets_;
    std::int64_t publishedBitRateSecond_;
    bool draining_;
    bool demuxEnded_;
    bool audioDecoderDrained_;
    // Decoder/source EOF and the final programme/tempo/resampler tail are
    // separate phases. audioDecoderDrained_ remains the completed-output flag
    // consumed by the playback clock and Ended transition.
    bool audioSourceDrained_ = false;
    bool audioDecoderFlushSent_ = false;
    bool audioOutputFinalizationStarted_ = false;
    bool moduleAudioOutputPending_ = false;
    bool moduleAudioDrainSent_ = false;
    // FFmpeg retains the remainder of an accepted packet while PCM is full.
    bool audioDecoderOutputPending_ = false;
    bool externalAudioDecoderOutputPending_ = false;
    bool externalAudioDrained_;
    bool externalAudioInputEnded_ = false;
    bool externalAudioSourceDrained_ = false;
    bool externalAudioDecoderFlushSent_ = false;
    bool audioClockFinished_;
    bool tempoOutputPending_ = false;
    bool tempoEofSent_ = false;
    bool tempoDrained_ = false;
    bool staticImage_;
    // A tiled still image: several tile streams that only become the picture once
    // they are placed on the grid's canvas. Set at open from the tile grid group.
    bool tileGrid_;
    std::int32_t tileGridWidth_;
    std::int32_t tileGridHeight_;
    std::uint8_t tileGridBackground_[4];
    std::vector<AvifTileGridComposer::Tile> tileGridTiles_;
    std::vector<AvifTileGridComposer::TileSource> tileGridSources_;
    // Private gainmap detection result for the current still image. Reset on
    // open; verdict drives whether the host knows this is an HDR gainmap still.
    GainMapProbeResult gainmapInfo_;
    // User-facing toggle for the GainMap application. Defaults to true on every
    // open (each picture starts on its applied HDR buffer) and flips only through
    // SetGainMapEnabled. Worker-thread state: read in the frame path, written by
    // the queued setter command.
    bool gainMapEnabled_ = true;
    // SetGainMapEnabled's 5 s wait is not a guarantee that the command ran.
    // On timeout the caller bumps this generation; a queued toggle that has not
    // started yet sees the mismatch and returns without touching the session.
    std::atomic<std::uint64_t> gainMapToggleGeneration_{0};
    bool gainMapBaseFallbackNoted_ = false;
    // A layered ("progressive") AV1 still image: the primary item was stored as
    // several contiguous extents, which is the shape AvifIlocShim repairs. Set at
    // open only for a static, non-grid AV1 file; the decode side uses it to ask
    // libdav1d for every spatial layer and to present the coarse base layer before
    // the finished one.
    bool layeredStillImage_;
    // Standard layered-image signals from the primary item's property associations.
    // The extent count alone is only a libavif storage convention; a1lx and lsel are
    // what a conformant file declares. layerCount 0 means "not declared".
    std::int32_t layeredLayerCount_ = 0;
    bool layeredLsel_ = false;
    // -1 = no selector, 0xFFFF = all layers, 0..3 = one selected layer.
    std::int32_t layeredLayerId_ = -1;
    std::int32_t layeredOpIndex_ = -1;
    // Runtime ordinal of the AV1 frame being presented while a still image is
    // draining. Used only when lsel selects one layer.
    std::int32_t layeredPresentOrdinal_ = 0;
    bool layeredPresentDone_ = false;
    // Emits FirstFramePresented once per Open(), after the first successful
    // renderer submission. Reset on the API thread before DoOpen is enqueued, so
    // a reopen cannot inherit the previous media's event state.
    std::atomic<bool> firstFramePresentedEmitted_{false};
    // The size the still image is meant to occupy on screen. A 400x300 base layer
    // of an 800x600 image keeps its 800x600 presentation box while the coarse
    // texture is shown; 0 means "same as the frame".
    std::int32_t stillDisplayWidth_ = 0;
    std::int32_t stillDisplayHeight_ = 0;
    // A picture that moves: either a loop-aware image demuxer (GIF/APNG/WebP) or
    // an image sequence carried by the mov demuxer (AVIF/HEIC). Such a file is
    // not a still image, but it is still a picture: it must show its first frame
    // while stopped and it must report the animated flag.
    bool animatedImage_;
    // Device-recovery storm guard: RecoverVideoDevice counts back-to-back
    // recoveries inside a time window and stops playback once the driver keeps
    // losing the device faster than it can be rebuilt.
    std::atomic<std::uint32_t> videoRecoveryStreakCount_{0};
    std::atomic<std::uint64_t> videoRecoveryLastSteadyMs_{0};
    // Last [queue] trace values, so an animation logs its depth accounting once per
    // distinct combination instead of once per pump. Worker thread only.
    // APNG and AVIF/HEIC rewind per pass; reset this policy when reusing a session.
    bool sessionWrapLoop_;
    // Consecutive failed wrap-around seeks. A seek that is refused while the
    // demuxer is still mid read-ahead must not turn a looping picture into a
    // failed one; the next pump retries, so only a persistent failure escapes.
    std::uint32_t sessionWrapFailures_;
    bool hardwareFallbackPending_;
    std::string pendingHardwareFallbackReason_;
    // Hardware reference-chain recovery. After a seek, or after a GPU packet
    // rejection, non-key video packets are dropped until the next keyframe instead
    // of being handed to a decoder whose reference chain is no longer continuous.
    // The packet counter is a safety valve for containers that fail to set
    // AV_PKT_FLAG_KEY; it must never turn a malformed index into an endless seek.
    bool hardwareKeyframeGate_ = false;
    std::uint32_t hardwareKeyframeGatePackets_ = 0;
    // AV1-only keyframe gate active on BOTH CPU and GPU after a seek or an AV1 packet
    // error. Unlike hardwareKeyframeGate_ it opens only on a bitstream-verified KEY_FRAME
    // (never on a 3-byte show_existing_frame sample that a broken index tagged as KEY).
    bool av1SeekKeyframeGate_ = false;
    std::uint32_t av1SeekKeyframeGatePackets_ = 0;
    std::uint32_t hardwarePacketErrorStreak_ = 0;
    std::uint32_t hardwareDecoderRecoveryAttempts_ = 0;
    std::uint64_t hardwarePacketErrorWindowStartMs_ = 0;
    // Set while DecodeUntilSeekTarget owns the demuxer read. A CPU fallback in
    // that pass must not recursively enter DoSeek: the outer seek still owns the
    // read position and the target flags.
    bool inSeekDecode_ = false;
    // Streams whose hardware route has already been refused this session, keyed by
    // codec + profile + pixel format + frame size. A handful of entries at most, so a
    // linear scan beats a hash table here.
    std::vector<std::uint64_t> unsupportedHardwareRoutes_;
    bool internalAudioFailurePending_;
    FFFResult internalAudioFailureResult_;
    std::uint32_t internalAudioDecodeErrorCount_;
    // Stable danmaku content is interned by contentId+UTF-8 hash. Position-only
    // layers then share immutable strings instead of allocating 100 wstrings at
    // every 60 Hz submission.
    std::unordered_map<std::uint64_t, std::shared_ptr<const TimedTextRenderCommand::TextContent>> timedTextContentCache_;
};
