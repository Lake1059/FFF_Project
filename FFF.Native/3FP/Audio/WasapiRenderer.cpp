#include "pch.h"
#include "3FP/Audio/WasapiRenderer.h"
#include "3FP/Audio/AudioPipeline.h"
#include "3FP/Core/ThreadNaming.h"
#include "3FP/Audio/MonitorPlaybackSubmission.h"

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

#include <avrt.h>
#include <array>
#include <cmath>
#include <cstring>
#include <type_traits>

using Microsoft::WRL::ComPtr;

namespace {
constexpr std::size_t MaximumReusableAudioBuffers = 8;
constexpr std::size_t MaximumReusableAudioBufferBytes = 1024 * 1024;
constexpr std::uint32_t StartupFadeInMilliseconds = 5;

// Downmix quality layer for the WASAPI output resampler. Every multichannel
// stream (IAMF renders 12ch) reaches the device through this rematrix, so the
// options belong to the common path, not to IAMF alone.
//
// Names, defaults and semantics were verified against the linked
// libswresample 7.2.100 (swresample-7.dll): av_opt_get_double on a freshly
// allocated SwrContext reports exactly the numbers below, and each key is a
// registered AVOption ("set rematrix maxval" & co. in the option table).
//
//   rematrix_maxval = 0.95 -- the fix. Default is 0.0, which leaves the
//     rematrix coefficients unbounded: measured 7.1.4 -> stereo with every
//     channel at -1 dBFS, the fold-down peaked at 2.11 (hard clipping).
//     0.95 normalizes the mixing matrix to a 0.95 ceiling, keeping 5% of
//     head-room for the intersample peaks that survive any later stage.
//     (1.0 normalizes to exactly full scale; 0.95 trades one loudness
//     percent for the only insurance this stage has against clipping.)
//   center_mix_level / surround_mix_level = 0.707 (-3 dB) -- pinned to the
//     verified defaults rather than left implicit, so a future libswresample
//     default change cannot silently retune the fold-down.
//   lfe_mix_level = 0.0 -- the verified default, written explicitly to pin
//     it: the LFE does not belong in the stereo main mix and would only
//     make the fold-down sound muddy/bassy (and on a stereo device it is
//     energy the limiter later has to throw away anyway).
//   rematrix_volume deliberately untouched (stays 1.0): the renderer's own
//     volume/gain stage owns absolute level, and scaling here would fight
//     the user's volume control. Head-room is maxval's job.
constexpr double RematrixMaxval = 0.95;
constexpr double CenterMixLevel = 0.707107;    // == M_SQRT1_2, the verified default
constexpr double SurroundMixLevel = 0.707107;  // == M_SQRT1_2, the verified default
constexpr double LfeMixLevel = 0.0;            // == the verified default, now pinned

// ---- the external bed render plug seam -------------------------------------
//
// What engages here and what does not (user decision, 2026-10-18):
//   * a plug is installed, AND
//   * the endpoint is a stereo (2-channel) endpoint, AND
//   * the frame carries a bed the ABI can describe: nb_channels == 1 or
//     3 <= nb_channels <= FFF3FP_AUDIO_PLUG_MAX_CHANNELS.
// A 2.0 frame is never handed over: the device target is exactly two channels, so
// the route would have to reproduce swr's passthrough byte-for-byte and prove it --
// all cost, no information. Mono IS in scope (the contract header's comment still
// says ">2ch"; that text is pending the main loop's sync). A single channel is not
// a stereo bed, it is a point source at one real azimuth -- the fold-down the body
// runs is av_get_default_channel_layout(1) -> {FC} -> front-left with unity, i.e.
// the same signal twice with no spatial cue. The plug places it once and rotates
// both ears around it, which is information the fold-down cannot produce.
//
// Decline accounting (2026-10-18, second round): `framesDeclined` counts exactly one
// thing -- the plug's answer of "no" to a bed, i.e. the bed-level decline from
// supports() (or from a bed wider than the ABI can describe, which the plug is never
// asked about). A per-frame render() bail counts nowhere, not even here: the
// contract only says "fall back for this frame", so 500 frames with a 3-frame bail
// and 503 clean frames are indistinguishable in the kernel's own numbers, and there
// is no field anywhere to hold the difference. The visible form of that distinction
// is the gap between framesRendered and the decoded frame count.
//
// audioBinaural reads 1 for a mono bed the plug rendered, exactly as for a 5.1 one.
//
// The seam never blocks and never takes a lock around plug->render(): it runs on
// the session worker next to the endpoint's event thread, and the queue mutex is
// what that thread needs every device period.

// Owns one channel layout so every early return still releases it.
struct ScopedChannelLayout final {
    AVChannelLayout layout{};
    ScopedChannelLayout() = default;
    ScopedChannelLayout(const ScopedChannelLayout&) = delete;
    ScopedChannelLayout& operator=(const ScopedChannelLayout&) = delete;
    ~ScopedChannelLayout() { av_channel_layout_uninit(&layout); }
    bool Copy(const AVChannelLayout* source) noexcept {
        return av_channel_layout_copy(&layout, source) >= 0;
    }
    void Default(const int channels) noexcept { av_channel_layout_default(&layout, channels); }
};

// Folds the bed's resolved position map into one comparable value. Built from
// av_channel_layout_channel_from_index, which answers for NATIVE, CUSTOM and
// AMBISONIC orders alike (AV_CHAN_NONE for UNSPEC, which is what a bare channel
// count decodes to) -- reading layout.u.mask directly would be wrong for CUSTOM,
// where the union holds the map instead.
std::uint64_t BedPositionsFingerprint(const AVChannelLayout& layout) noexcept {
    std::uint64_t value = 1469598103934665603ULL;  // FNV-1a offset basis
    const auto count = std::max(0, layout.nb_channels);
    value = (value ^ static_cast<std::uint64_t>(layout.order)) * 1099511628211ULL;
    for (int index = 0; index < count; ++index) {
        const auto channel = av_channel_layout_channel_from_index(&layout,
            static_cast<unsigned int>(index));
        value = (value ^ static_cast<std::uint64_t>(static_cast<std::int64_t>(channel))) *
            1099511628211ULL;
    }
    return value;
}

class ComInitialization final {
public:
    ComInitialization() noexcept : result_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComInitialization() { if (SUCCEEDED(result_)) CoUninitialize(); }

    HRESULT Result() const noexcept { return result_; }

private:
    HRESULT result_;
};

struct CoTaskMemDeleter final {
    void operator()(void* value) const noexcept { CoTaskMemFree(value); }
};

// PKEY_AudioEndpoint_FormFactor ({1da5d803-d492-4edd-8c23-e0c0ffee7f0e}, 0).
// functiondiscoverykeys_devpkey.h only declares these keys: DEFINE_PROPERTYKEY
// emits a definition solely when INITGUID precedes the include, which a
// precompiled-header build cannot arrange, and the pch already pulled the header
// in. Spelling the key out here keeps the module free of a second GUID mechanism
// and of a link dependency on a symbol nothing defines. Same 8/4/4/4/4 shape the
// macro would produce.
const PROPERTYKEY kAudioEndpointFormFactorKey = {
    { 0x1da5d803, 0xd492, 0x4edd, { 0x8c, 0x23, 0xe0, 0xc0, 0xff, 0xee, 0x7f, 0x0e } }, 0 };

bool IsAudioDeviceLost(const HRESULT result) noexcept {
    return result == AUDCLNT_E_DEVICE_INVALIDATED ||
        result == AUDCLNT_E_RESOURCES_INVALIDATED ||
        result == AUDCLNT_E_SERVICE_NOT_RUNNING ||
        result == AUDCLNT_E_ENDPOINT_CREATE_FAILED;
}

bool IsFloatWaveFormat(const WAVEFORMATEX* format) noexcept {
    if (format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (format->wFormatTag != WAVE_FORMAT_EXTENSIBLE || format->cbSize < 22) return false;
    return IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format)->SubFormat,
        KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
}

std::uint32_t ChannelMask(const WAVEFORMATEX* format) noexcept {
    if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE && format->cbSize >= 22)
        return reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format)->dwChannelMask;
    return 0;
}

// KSAUDIO_SPEAKER_* has no public 5.1.4 / 7.1.4 constants in the SDK, but the
// SPEAKER_* bit positions are the same as FFmpeg's AV_CH_* bits for the classic
// bed/height speakers used by the kernel. Keep the two floors explicit.
constexpr DWORD kSpeaker51Point4 = 0x0001B03Fu;  // FL FR FC LFE BL BR TFL TFR TBL TBR
constexpr DWORD kSpeaker71Point4 = 0x0001B63Fu;  // above + SL SR

std::int64_t QpcNow100ns() noexcept {
    static const std::int64_t frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    LARGE_INTEGER value{};
    QueryPerformanceCounter(&value);
    if (frequency <= 0) return 0;
    const auto seconds = value.QuadPart / frequency;
    const auto remainder = value.QuadPart % frequency;
    return seconds * 10'000'000 + remainder * 10'000'000 / frequency;
}

// Builds a GUID from the contract's little-endian field order (Data1, Data2,
// Data3, Data4[8]; see FFF3FPAudioPassthroughFormat::subFormat). The two u32
// words holding Data4 are memcpy'd as-is, which on this little-endian target
// reproduces the byte sequence the module stored.
GUID BitstreamSubFormat(const FFF3FPAudioPassthroughFormat& format) noexcept {
    GUID sub{};
    sub.Data1 = format.subFormat[0];
    sub.Data2 = static_cast<WORD>(format.subFormat[1] & 0xFFFFu);
    sub.Data3 = static_cast<WORD>(format.subFormat[1] >> 16);
    std::memcpy(&sub.Data4[0], &format.subFormat[2], 4);
    std::memcpy(&sub.Data4[4], &format.subFormat[3], 4);
    return sub;
}
}

PlayerWasapiRenderer::PlayerWasapiRenderer(std::wstring endpointId, const bool exclusive,
    PlayerAudioRuntimeState* const runtimeState, std::function<void()> restartCallback)
    : endpointId_(std::move(endpointId)), exclusive_(exclusive), runtimeState_(runtimeState),
      restartCallback_(std::move(restartCallback)),
      stopEvent_(nullptr), sampleEvent_(nullptr), controlEvent_(nullptr),
      initializationFinished_(false), initializationResult_(FFFResult::InvalidState), queuedBytes_(0),
      residentBytes_(0),
      reusableBufferTargetCount_(MaximumReusableAudioBuffers),
      reusableBufferTargetBytes_(MaximumReusableAudioBufferBytes),
      reusableBufferCapacityLimit_(MaximumReusableAudioBuffers * MaximumReusableAudioBufferBytes),
      resampler_(nullptr),
      inputChannelLayout_{}, inputSampleRate_(0), inputSampleFormat_(-1),
      outputSampleRate_(0), outputChannels_(0), outputBlockAlign_(0), outputBitsPerSample_(0),
      outputValidBitsPerSample_(0),
      outputFloat_(false), volume_(1.0f), muted_(false), running_(false), clockRunning_(false),
      paused_(true), resetRequested_(false), restartRequested_(false), resetPosition100ns_(0), clockPosition100ns_(0),
      clockSampleQpc100ns_(0), clockLimitPosition100ns_(0), clockEpoch_(0),
      pendingMediaFrames_(0), playedMediaFrames_(0), underrunCount_(0),
      hasSubmittedAudio_(false), endOfStream_(false), timelineAnchored_(false), producedTimelineFrames_(0),
      fadeInFramesRemaining_(0),
      timestampJitterCount_(0), discontinuityCount_(0), insertedSilenceFrames_(0),
      droppedOverlapFrames_(0) {}

bool PlayerWasapiRenderer::SetBitstreamFormat(const FFF3FPAudioPassthroughFormat& format,
    std::function<bool(FFF3FPAudioPassthroughFormat&)> degrade) noexcept {
    if (format.size != sizeof(FFF3FPAudioPassthroughFormat) ||
        format.version != FFF3FP_AUDIO_PASSTHROUGH_VERSION ||
        format.linkSampleRate == 0 || format.linkChannels == 0 || format.burstBytes == 0)
        return false;
    bitstreamFormat_ = format;
    bitstreamDegrade_ = std::move(degrade);
    bitstreamActive_ = true;
    return true;
}

FFFResult PlayerWasapiRenderer::EnqueueBitstream(const std::uint8_t* const burst,
    const std::uint32_t burstSize, const std::int64_t pts100ns,
    const std::int64_t duration100ns) noexcept {
    if (burst == nullptr || burstSize == 0) return FFFResult::InvalidArgument;
    if (!bitstreamActive_) return FFFResult::InvalidState;
    endOfStream_ = false;
    try {
        std::lock_guard lock(mutex_);
        BitstreamBurst entry;
        entry.bytes.assign(burst, burst + burstSize);
        entry.pts100ns = pts100ns;
        entry.duration100ns = duration100ns;
        bitstreamQueuedBytes_ += entry.bytes.size();
        // The clock anchors on the first burst after a reset: its PTS names the
        // media position the link clock starts consuming from (formula in
        // updateMediaClock). Bursts arrive in order, so the first one wins.
        if (!bitstreamPtsAnchored_ && pts100ns != AV_NOPTS_VALUE) {
            bitstreamPtsAnchored_ = true;
            bitstreamPtsAnchor100ns_ = pts100ns;
        }
        bitstreamQueue_.push_back(std::move(entry));
    } catch (...) {
        SetError("Could not queue a bitstream burst.");
        return FFFResult::NativeFailure;
    }
    PublishRuntimeDiagnostics();
    if (controlEvent_ != nullptr) SetEvent(controlEvent_);
    return FFFResult::Success;
}

PlayerWasapiRenderer::~PlayerWasapiRenderer() { Stop(); }

FFFResult PlayerWasapiRenderer::Start() noexcept {
    if (running_.exchange(true)) return FFFResult::Success;
    // Bitstream passthrough is an exclusive, non-PCM route by construction: the
    // module's bursts would land on the shared engine's mixer as s16 garbage.
    // Report it here so the session's fallback chain (recreate shared decode)
    // starts immediately instead of after a thread spin-up.
    if (!exclusive_ && bitstreamActive_) {
        running_ = false;
        SetError("Bitstream passthrough requires WASAPI exclusive mode.");
        return FFFResult::NotSupported;
    }
    bitstreamFormatRejected_ = false;
    lastInitHresult_ = 0;
    restartRequested_ = false;
    {
        std::lock_guard lock(mutex_);
        initializationFinished_ = false;
        initializationResult_ = FFFResult::InvalidState;
    }
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    sampleEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    controlEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (stopEvent_ == nullptr || sampleEvent_ == nullptr || controlEvent_ == nullptr) {
        running_ = false;
        CloseEvents();
        SetError("Could not create WASAPI playback events.");
        return FFFResult::DeviceFailure;
    }
    try { thread_ = std::thread(&PlayerWasapiRenderer::RenderThread, this); }
    catch (...) {
        running_ = false;
        CloseEvents();
        SetError("Could not start the WASAPI playback thread.");
        return FFFResult::NativeFailure;
    }
    std::unique_lock lock(mutex_);
    initializedCondition_.wait(lock, [this] { return initializationFinished_; });
    const auto result = initializationResult_;
    lock.unlock();
    if (result != FFFResult::Success) Stop();
    return result;
}

void PlayerWasapiRenderer::Stop() noexcept {
    const auto hadResources = thread_.joinable() || stopEvent_ != nullptr ||
        sampleEvent_ != nullptr || controlEvent_ != nullptr || resampler_ != nullptr;
    if (stopEvent_ != nullptr) SetEvent(stopEvent_);
    if (thread_.joinable()) thread_.join();
    running_ = false;
    clockRunning_ = false;
    CloseEvents();
    {
        std::lock_guard lock(mutex_);
        bitstreamQueue_.clear();
        bitstreamQueuedBytes_ = 0;
    }
    if (resampler_ != nullptr) { swr_free(&resampler_); }
    av_channel_layout_uninit(&inputChannelLayout_);
    inputSampleRate_ = 0; inputSampleFormat_ = -1;
    FreePlugResamplers();
    bedRenderedByPlug_ = false;
    outputSampleRate_ = 0; outputChannels_ = 0; outputBlockAlign_ = 0;
    outputChannelMask_ = 0;
    outputBitsPerSample_ = outputValidBitsPerSample_ = 0;
    if (hadResources && runtimeState_ != nullptr) {
        runtimeState_->monitor.Detach();
        runtimeState_->ClearAll();
        // A renderer instance's seam numbers end with it; the replacement starts at
        // zero on its first frame rather than inheriting a dead instance's totals.
        runtimeState_->plugBedActive.store(0, std::memory_order_relaxed);
        runtimeState_->plugFramesRendered.store(0, std::memory_order_relaxed);
        runtimeState_->plugFramesDeclined.store(0, std::memory_order_relaxed);
    }
    std::lock_guard lock(mutex_);
    // A-07: swap an empty deque to release its peak block capacity, not just
    // destroy the elements (clear() leaves the deque's buffers resident).
    std::deque<AudioChunk>{}.swap(queue_);
    lastQueuedProcessing_.reset();
    processing_.Stop(); // Device was joined; last-owner destruction stays on worker.
    processingQueuedChunks_ = 0;
    ClearMonitorProcessingRuntime();
    if (runtimeState_) runtimeState_->monitorProcessingDrained.store(true, std::memory_order_release);
    reusableBuffers_.clear(); queuedBytes_ = 0; residentBytes_ = 0; pendingMediaFrames_ = 0;
    UpdatePcmPressureLocked();
}

void PlayerWasapiRenderer::CloseEvents() noexcept {
    if (controlEvent_ != nullptr) { CloseHandle(controlEvent_); controlEvent_ = nullptr; }
    if (sampleEvent_ != nullptr) { CloseHandle(sampleEvent_); sampleEvent_ = nullptr; }
    if (stopEvent_ != nullptr) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
}

FFFResult PlayerWasapiRenderer::EnsureResampler(const AVFrame* frame, const BedRoute route) noexcept {
    // In the plug route swr's input is the plug's own stereo pair, so the cache key
    // below describes what is actually handed to swr_convert. Native and Declined
    // key it on the decoded frame exactly as before this seam existed, which is what
    // keeps those paths byte-for-byte unchanged.
    const bool plugFed = route == BedRoute::Plug;
    const auto inputFormat = plugFed ? static_cast<std::int32_t>(AV_SAMPLE_FMT_FLTP)
        : static_cast<std::int32_t>(frame->format);
    ScopedChannelLayout effective;
    if (plugFed) effective.Default(2);
    else if (!effective.Copy(&frame->ch_layout)) return FFFResult::FfmpegFailure;
    if (resampler_ != nullptr && inputSampleRate_ == frame->sample_rate &&
        inputSampleFormat_ == inputFormat &&
        av_channel_layout_compare(&inputChannelLayout_, &effective.layout) == 0)
        return FFFResult::Success;
    if (outputSampleRate_ == 0 || outputChannels_ == 0) return FFFResult::InvalidState;
    // Track the complete FFmpeg layout contract, not merely channel count. A
    // stream can switch between layouts with the same number of channels.
    if (resampler_ != nullptr) swr_free(&resampler_);
    av_channel_layout_uninit(&inputChannelLayout_);
    if (av_channel_layout_copy(&inputChannelLayout_, &effective.layout) < 0)
        return FFFResult::FfmpegFailure;
    inputSampleRate_ = frame->sample_rate;
    inputSampleFormat_ = inputFormat;
    AVChannelLayout outputLayout{};
    // Prefer the endpoint's own channel mask. FFmpeg's count-based defaults
    // are 5.1.6 for 12ch and 5.1.4-with-side for 10ch, which do not describe
    // the kernel's 7.1.4 / 5.1.4 bed order. A mask that agrees on channel
    // count preserves the hardware slot order through swresample.
    const auto channelMask = outputChannelMask_;
    std::uint32_t maskChannels = 0;
    for (std::uint32_t bits = channelMask; bits != 0; bits &= bits - 1) ++maskChannels;
    if (channelMask != 0 && maskChannels == outputChannels_) {
        if (av_channel_layout_from_mask(&outputLayout, channelMask) < 0)
            av_channel_layout_default(&outputLayout, outputChannels_);
    } else {
        av_channel_layout_default(&outputLayout, outputChannels_);
    }
    const auto outputFormat = outputFloat_ ? AV_SAMPLE_FMT_FLT :
        (outputBitsPerSample_ == 16 ? AV_SAMPLE_FMT_S16 : AV_SAMPLE_FMT_S32);
    const auto result = swr_alloc_set_opts2(&resampler_, &outputLayout, outputFormat,
        outputSampleRate_, &effective.layout,
        static_cast<AVSampleFormat>(inputFormat), frame->sample_rate, 0, nullptr);
    av_channel_layout_uninit(&outputLayout);
    if (result < 0 || resampler_ == nullptr) {
        if (resampler_ != nullptr) swr_free(&resampler_);
        av_channel_layout_uninit(&inputChannelLayout_);
        inputSampleRate_ = 0; inputSampleFormat_ = -1;
        SetError("FFmpeg could not initialize the WASAPI resampler.");
        return FFFResult::FfmpegFailure;
    }
    // Rematrix options take effect only before swr_init. They are best-effort:
    // a rejected key (older libswresample without the option, a future rename)
    // must not take playback down with the resampler, so the failure is
    // recorded once and the default matrix -- the behaviour before this layer
    // existed -- keeps working. Fault tolerance beats strictly-correct here.
    unsigned int rejectedOptions = 0;
    const auto setRematrixOption = [&](const char* name, const double value) {
        if (av_opt_set_double(resampler_, name, value, 0) < 0) ++rejectedOptions;
    };
    setRematrixOption("rematrix_maxval", RematrixMaxval);
    setRematrixOption("center_mix_level", CenterMixLevel);
    setRematrixOption("surround_mix_level", SurroundMixLevel);
    setRematrixOption("lfe_mix_level", LfeMixLevel);
    if (rejectedOptions != 0)
        SetError("WASAPI downmix options were partially rejected; using FFmpeg defaults.");
    if (monoAudio_) {
        // Explicitly include ALL source channels, even LFE and height channels.
        // Averaging bounds coherent full-scale inputs; identical rows replicate
        // the mono mix to every physical output, without a spatial downmix first.
        const auto channels = effective.layout.nb_channels;
        if (channels <= 0) {
            swr_free(&resampler_);
            return FFFResult::InvalidArgument;
        }
        try {
            const std::vector<double> matrix(static_cast<std::size_t>(channels) * outputChannels_,
                1.0 / channels);
            if (swr_set_matrix(resampler_, matrix.data(), channels) < 0) {
                swr_free(&resampler_);
                SetError("FFmpeg could not configure the mono audio matrix.");
                return FFFResult::FfmpegFailure;
            }
        } catch (...) {
            swr_free(&resampler_);
            return FFFResult::NativeFailure;
        }
    }
    if (swr_init(resampler_) < 0) {
        if (resampler_ != nullptr) swr_free(&resampler_);
        av_channel_layout_uninit(&inputChannelLayout_);
        inputSampleRate_ = 0; inputSampleFormat_ = -1;
        SetError("FFmpeg could not initialize the WASAPI resampler.");
        return FFFResult::FfmpegFailure;
    }
    return FFFResult::Success;
}

void PlayerWasapiRenderer::SetMonoAudio(const bool enabled) noexcept {
    if (monoAudio_ == enabled) return;
    monoAudio_ = enabled;
    NotifyMonitorExternalGainChange();
    if (resampler_ != nullptr) swr_free(&resampler_);
    bedRenderedByPlug_ = false;
    PublishRuntimeDiagnostics();
}

void PlayerWasapiRenderer::SetBinauralPolicy(const std::uint32_t policy) noexcept {
    if (binauralPolicy_.exchange(policy, std::memory_order_relaxed) == policy) return;
    NotifyMonitorExternalGainChange();
    // Runs on the session worker, like SetMonoAudio. Nothing else has to move: the
    // route is re-decided per bed frame and EnsureResampler keys its cache on the
    // route, so a flip rebuilds the resampler through the same check a plug that
    // bails mid-stream already goes through. Publish so the read-back cannot lag.
    PublishRuntimeDiagnostics();
}

std::uint32_t PlayerWasapiRenderer::EndpointFormFactor() const noexcept {
    return endpointFormFactor_.load(std::memory_order_relaxed);
}

bool PlayerWasapiRenderer::BinauralWanted() const noexcept {
    return BinauralWantedFor(binauralPolicy_.load(std::memory_order_relaxed),
        outputChannels_);
}

void PlayerWasapiRenderer::SetAudioRenderPlug(const FFF3FPAudioRenderPlug* const plug) noexcept {
    // Runs on the session worker -- the same thread that calls Enqueue and Reset --
    // so this swap cannot interrupt a render() call. Frames already inside the PCM
    // queue keep whatever produced them; the route changes at the next frame
    // boundary, which is the switch the contract asks for.
    NotifyMonitorExternalGainChange();
    plug_ = {};
    plugInstalled_.store(plug != nullptr, std::memory_order_release);
    if (plug != nullptr) {
        plug_ = *plug;
        // A fresh owner of the bed deserves a fresh pipeline: reset() is the
        // contract's "drop any internal phase/pipeline state" entry, so calling it
        // on install is allowed and is also what a replacement's successor needs.
        if (plug_.reset != nullptr && plug_.context != nullptr) plug_.reset(plug_.context);
    }
    plugBedIdentity_ = {};
    plugBedAccepted_ = false;
    plugFramesRendered_ = 0;
    plugFramesDeclined_ = 0;
    bedRenderedByPlug_ = false;
    // The plug-fed and fold slots exist only for a seam that can engage. resampler_
    // keeps its cached descriptor on purpose: EnsureResampler sees the mismatch on
    // the next frame and rebuilds it from the decoded bed, the same rebuild a media
    // switch already performs. No endpoint rebuild, no discontinuity count -- a bed
    // owner swap at a frame boundary is a route change, not a timeline break.
    FreePlugResamplers();
    ReleaseBedSeamBuffers();
    PublishRuntimeDiagnostics();
}

PlayerWasapiRenderer::BedRoute PlayerWasapiRenderer::SelectBedRoute(const AVFrame* const frame) noexcept {
    if (frame == nullptr) return BedRoute::Native;
    const auto channels = frame->ch_layout.nb_channels;
    const auto disposition = FFFPlayer::AudioPipeline::PlanBed({frame->nb_samples,
        channels, av_dict_get(frame->metadata, "FFF3FP_SPATIAL_PROCESSED", nullptr, 0) != nullptr},
        {monoAudio_, plugInstalled_.load(std::memory_order_acquire), outputChannels_,
            BinauralWanted(), static_cast<int>(FFF3FP_AUDIO_PLUG_MAX_CHANNELS)});
    if (disposition == FFFPlayer::AudioPipeline::BedDisposition::Native) return BedRoute::Native;
    if (disposition == FFFPlayer::AudioPipeline::BedDisposition::Declined) return BedRoute::Declined;
    const BedIdentity identity{frame->sample_rate, channels,
        static_cast<std::int32_t>(frame->format), BedPositionsFingerprint(frame->ch_layout)};
    if (!(identity == plugBedIdentity_)) {
        plugBedIdentity_ = identity;
        plugBedAccepted_ = false;
        if (plug_.supports != nullptr && plug_.context != nullptr) {
            FFF3FPAudioBedDescription bed{};
            bed.size = sizeof(bed);
            bed.version = FFF3FP_AUDIO_PLUG_VERSION;
            bed.sampleRate = static_cast<std::uint32_t>(std::max<std::int32_t>(0, frame->sample_rate));
            bed.channelCount = static_cast<std::uint32_t>(channels);
            bed.lfeIndex = 0xFFFFFFFFu;
            // A bare channel count (AV_CHANNEL_ORDER_UNSPEC) carries no positions:
            // every slot would read back as AV_CHAN_UNKNOWN and the plug could only
            // decline, so a 5.1 or mono stream whose decoder left the layout bare
            // would never be placed. Normalize exactly the way EnsureBedConverter
            // does -- same call, same order -- so the description matches the plane
            // order the plug is actually handed.
            ScopedChannelLayout normalized;
            const AVChannelLayout* positionsFrom = &frame->ch_layout;
            if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
                normalized.Default(channels);
                if (normalized.layout.nb_channels == channels) positionsFrom = &normalized.layout;
            }
            for (int index = 0; index < channels; ++index) {
                const auto channel = av_channel_layout_channel_from_index(positionsFrom,
                    static_cast<unsigned int>(index));
                // AVChannel values as plain ints; AV_CHAN_NONE (-1) means "no such
                // slot" and the module maps them into its own layout tables.
                bed.positions[index] = static_cast<std::int32_t>(channel);
                if (channel == AV_CHAN_LOW_FREQUENCY) bed.lfeIndex = static_cast<std::uint32_t>(index);
            }
            // "no" is a normal answer: it costs nothing but the decline counter.
            plugBedAccepted_ = plug_.supports(plug_.context, &bed) != 0;
            if (plug_.reset != nullptr && plug_.context != nullptr) plug_.reset(plug_.context);
        }
    }
    return plugBedAccepted_ ? BedRoute::Plug : BedRoute::Declined;
}

FFFResult PlayerWasapiRenderer::EnsureBedConverter(const AVFrame* const frame) noexcept {
    const auto inputFormat = static_cast<std::int32_t>(frame->format);
    if (inputFormat == static_cast<std::int32_t>(AV_SAMPLE_FMT_FLTP)) {
        // Already the plug's input contract: release the slot so the caller reads
        // the decoded planes directly and nothing is copied twice.
        if (bedConverter_ != nullptr) {
            swr_free(&bedConverter_);
            av_channel_layout_uninit(&bedConverterLayout_);
            bedConverterRate_ = 0; bedConverterFormat_ = -1;
        }
        return FFFResult::Success;
    }
    if (bedConverter_ != nullptr && bedConverterRate_ == frame->sample_rate &&
        bedConverterFormat_ == inputFormat &&
        av_channel_layout_compare(&bedConverterLayout_, &frame->ch_layout) == 0)
        return FFFResult::Success;
    if (bedConverter_ != nullptr) swr_free(&bedConverter_);
    av_channel_layout_uninit(&bedConverterLayout_);
    // Layout and rate are passed through untouched -- this slot only changes the
    // sample format, which is the kernel's half of the "planar float32" contract.
    // A bare channel count (AV_CHANNEL_ORDER_UNSPEC) is normalized to FFmpeg's
    // speaker order for that count: swr would refuse the conversion otherwise, and
    // the plug needs positions it can place in azimuth. This normalization exists
    // only here; the fold-down and primary slots keep the frame's own layout, so
    // the paths outside the seam are untouched.
    ScopedChannelLayout normalized;
    if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
        normalized.Default(frame->ch_layout.nb_channels);
    else if (!normalized.Copy(&frame->ch_layout)) return FFFResult::FfmpegFailure;
    if (av_channel_layout_copy(&bedConverterLayout_, &normalized.layout) < 0)
        return FFFResult::FfmpegFailure;
    bedConverterRate_ = frame->sample_rate;
    bedConverterFormat_ = inputFormat;
    if (swr_alloc_set_opts2(&bedConverter_, &bedConverterLayout_, AV_SAMPLE_FMT_FLTP,
        frame->sample_rate, &normalized.layout, static_cast<AVSampleFormat>(inputFormat),
        frame->sample_rate, 0, nullptr) < 0 || bedConverter_ == nullptr) {
        if (bedConverter_ != nullptr) swr_free(&bedConverter_);
        av_channel_layout_uninit(&bedConverterLayout_);
        bedConverterRate_ = 0; bedConverterFormat_ = -1;
        SetError("FFmpeg could not initialize the bed planar-float converter.");
        return FFFResult::FfmpegFailure;
    }
    if (swr_init(bedConverter_) < 0) {
        swr_free(&bedConverter_);
        av_channel_layout_uninit(&bedConverterLayout_);
        bedConverterRate_ = 0; bedConverterFormat_ = -1;
        SetError("FFmpeg could not initialize the bed planar-float converter.");
        return FFFResult::FfmpegFailure;
    }
    return FFFResult::Success;
}

FFFResult PlayerWasapiRenderer::EnsureFoldResampler(const AVFrame* const frame) noexcept {
    // This slot only makes the fallback's stereo planes at the source rate. The
    // final resampler_ remains shared with plug output, preserving one output-rate
    // phase/history when render() alternates between success and decline.
    const auto inputFormat = static_cast<std::int32_t>(frame->format);
    if (foldResampler_ != nullptr && foldSampleRate_ == frame->sample_rate &&
        foldSampleFormat_ == inputFormat &&
        av_channel_layout_compare(&foldInputLayout_, &frame->ch_layout) == 0)
        return FFFResult::Success;
    if (outputSampleRate_ == 0 || outputChannels_ == 0) return FFFResult::InvalidState;
    if (foldResampler_ != nullptr) swr_free(&foldResampler_);
    av_channel_layout_uninit(&foldInputLayout_);
    if (av_channel_layout_copy(&foldInputLayout_, &frame->ch_layout) < 0)
        return FFFResult::FfmpegFailure;
    foldSampleRate_ = frame->sample_rate;
    foldSampleFormat_ = inputFormat;
    AVChannelLayout outputLayout{};
    av_channel_layout_default(&outputLayout, 2);
    const auto result = swr_alloc_set_opts2(&foldResampler_, &outputLayout, AV_SAMPLE_FMT_FLTP,
        frame->sample_rate, &frame->ch_layout, static_cast<AVSampleFormat>(frame->format),
        frame->sample_rate, 0, nullptr);
    av_channel_layout_uninit(&outputLayout);
    if (result < 0 || foldResampler_ == nullptr) {
        if (foldResampler_ != nullptr) swr_free(&foldResampler_);
        av_channel_layout_uninit(&foldInputLayout_);
        foldSampleRate_ = 0; foldSampleFormat_ = -1;
        SetError("FFmpeg could not initialize the WASAPI downmix resampler.");
        return FFFResult::FfmpegFailure;
    }
    unsigned int rejectedOptions = 0;
    const auto setRematrixOption = [&](const char* name, const double value) {
        if (av_opt_set_double(foldResampler_, name, value, 0) < 0) ++rejectedOptions;
    };
    setRematrixOption("rematrix_maxval", RematrixMaxval);
    setRematrixOption("center_mix_level", CenterMixLevel);
    setRematrixOption("surround_mix_level", SurroundMixLevel);
    setRematrixOption("lfe_mix_level", LfeMixLevel);
    if (rejectedOptions != 0)
        SetError("WASAPI downmix options were partially rejected; using FFmpeg defaults.");
    if (swr_init(foldResampler_) < 0) {
        swr_free(&foldResampler_);
        av_channel_layout_uninit(&foldInputLayout_);
        foldSampleRate_ = 0; foldSampleFormat_ = -1;
        SetError("FFmpeg could not initialize the WASAPI downmix resampler.");
        return FFFResult::FfmpegFailure;
    }
    return FFFResult::Success;
}

std::int32_t PlayerWasapiRenderer::RenderBedWithPlug(const AVFrame* const frame,
    const std::int64_t position100ns) noexcept {
    const auto channels = frame->ch_layout.nb_channels;
    const auto samples = frame->nb_samples;
    if (plug_.render == nullptr || plug_.context == nullptr || channels <= 0 || samples <= 0)
        return -1;
    if (EnsureBedConverter(frame) != FFFResult::Success) return -1;
    // Head-room for a converter that reports a few frames more than the decoded
    // frame; the plug's own capacity is the same stride, so it can never overrun.
    const std::size_t stride = static_cast<std::size_t>(samples) + 64;
    if (bedPlaneScratch_.size() < static_cast<std::size_t>(channels) * stride)
        bedPlaneScratch_.resize(static_cast<std::size_t>(channels) * stride);
    bedPlaneStrideFrames_ = stride;
    if (plugLeftScratch_.size() < stride) plugLeftScratch_.resize(stride);
    if (plugRightScratch_.size() < stride) plugRightScratch_.resize(stride);
    std::array<const float*, FFF3FP_AUDIO_PLUG_MAX_CHANNELS> planes{};
    std::int32_t bedFrames = samples;
    if (bedConverter_ != nullptr) {
        std::array<std::uint8_t*, FFF3FP_AUDIO_PLUG_MAX_CHANNELS> destination{};
        for (int index = 0; index < channels; ++index)
            destination[index] = reinterpret_cast<std::uint8_t*>(bedPlaneScratch_.data()) +
                static_cast<std::size_t>(index) * stride * sizeof(float);
        const auto inputFormat = static_cast<AVSampleFormat>(frame->format);
        const auto bytesPerSample = av_get_bytes_per_sample(inputFormat);
        if (bytesPerSample <= 0) return -1;
        const auto planar = av_sample_fmt_is_planar(inputFormat) != 0;
        const auto inputPlanes = planar ? channels : 1;
        if (inputPlanes <= 0 || inputPlanes > 64) return -1;
        std::array<const std::uint8_t*, 64> source{};
        for (int plane = 0; plane < inputPlanes; ++plane)
            source[plane] = frame->extended_data[plane];
        const auto converted = swr_convert(bedConverter_, destination.data(),
            static_cast<int>(stride), source.data(), samples);
        if (converted <= 0) return -1;
        bedFrames = std::min<std::int32_t>(converted, static_cast<std::int32_t>(stride));
        for (int index = 0; index < channels; ++index)
            planes[index] = bedPlaneScratch_.data() + static_cast<std::size_t>(index) * stride;
    } else {
        for (int index = 0; index < channels; ++index)
            planes[index] = reinterpret_cast<const float*>(frame->extended_data[index]);
    }
    FFF3FPAudioBedFrame bedFrame{};
    bedFrame.size = sizeof(bedFrame);
    bedFrame.version = FFF3FP_AUDIO_PLUG_VERSION;
    bedFrame.channels = planes.data();
    bedFrame.channelCount = static_cast<std::uint32_t>(channels);
    bedFrame.frameCount = static_cast<std::uint32_t>(bedFrames);
    bedFrame.position100ns = position100ns;
    const auto produced = plug_.render(plug_.context, &bedFrame, plugLeftScratch_.data(),
        plugRightScratch_.data(), static_cast<std::uint32_t>(stride));
    // <= 0 is "decline exactly this frame": the caller runs the fold-down for it.
    if (produced <= 0) return -1;
    return std::min<std::int32_t>(produced, static_cast<std::int32_t>(stride));
}

void PlayerWasapiRenderer::FreePlugResamplers() noexcept {
    if (bedConverter_ != nullptr) swr_free(&bedConverter_);
    av_channel_layout_uninit(&bedConverterLayout_);
    bedConverterRate_ = 0; bedConverterFormat_ = -1;
    if (foldResampler_ != nullptr) swr_free(&foldResampler_);
    av_channel_layout_uninit(&foldInputLayout_);
    foldSampleRate_ = 0; foldSampleFormat_ = -1;
}

void PlayerWasapiRenderer::ReleaseBedSeamBuffers() noexcept {
    std::vector<float>{}.swap(bedPlaneScratch_);
    std::vector<float>{}.swap(plugLeftScratch_);
    std::vector<float>{}.swap(plugRightScratch_);
    bedPlaneStrideFrames_ = 0;
}

FFFResult PlayerWasapiRenderer::Enqueue(const AVFrame* frame, const std::int64_t position100ns,
    const std::int64_t timestampResolution100ns) noexcept {
    if (frame == nullptr || frame->nb_samples <= 0) return FFFResult::InvalidArgument;
    // The bitstream route owns the endpoint exclusively; a decoded PCM frame
    // arriving here means the session's release of the lane lagged its engage.
    // Refuse loudly instead of interleaving bursts and PCM on one device.
    if (bitstreamActive_) return FFFResult::InvalidState;
    endOfStream_ = false;
    // Source tapping occurs at the TempoAudio ingress. This sink also receives
    // resumed tempo output, so tapping here would expose post-tempo PCM instead
    // of the selected route's input.
    // Enqueue, reset and volume changes are serialized by PlayerSession's worker.
    // Do not take the PCM queue mutex while resampling or applying gain: the
    // WASAPI event thread must be able to take that mutex every device period.
    // The bed route is decided before the resampler because a plug-fed frame feeds
    // swr the plug's stereo pair instead of the decoded bed.
    const auto route = SelectBedRoute(frame);
    const auto ensured = EnsureResampler(frame, route);
    if (ensured != FFFResult::Success) return ensured;
    const auto resetPosition = resetPosition100ns_.load();
    const auto signedStartFrame = position100ns == AV_NOPTS_VALUE
        ? static_cast<std::int64_t>(producedTimelineFrames_)
        : av_rescale_rnd(position100ns - resetPosition, outputSampleRate_, 10'000'000, AV_ROUND_NEAR_INF);
    std::uint64_t preRollFrames = 0;
    std::uint64_t gapFrames = 0;
    std::uint64_t overlapFrames = 0;
    if (!timelineAnchored_) {
        if (fadeInFramesRemaining_ == 0 && outputSampleRate_ > 0)
            fadeInFramesRemaining_ = std::max<std::uint32_t>(1,
                outputSampleRate_ * StartupFadeInMilliseconds / 1000);
        // 定位后的解码器会从目标时间之前的关键帧开始输出；这些帧既不属于播放
        // 时间线，也不能参与抖动统计。逐帧裁去目标点之前的样本，直到真正抵达目标。
        preRollFrames = static_cast<std::uint64_t>(std::max<std::int64_t>(0, -signedStartFrame));
        gapFrames = static_cast<std::uint64_t>(std::max<std::int64_t>(0, signedStartFrame));
    } else if (position100ns != AV_NOPTS_VALUE) {
        // 已送入重采样器但尚未输出的样本也属于连续时间线。
        const auto pendingResampleFrames = swr_get_delay(resampler_, outputSampleRate_);
        const auto delta = signedStartFrame - static_cast<std::int64_t>(producedTimelineFrames_) -
            pendingResampleFrames;
        // 100 ms separates packet timestamp rounding and resampler phase from a
        // genuine edit/discontinuity. Small deltas are diagnostic only: decoded
        // samples stay bit-contiguous. A large jump is repaired once at the edit.
        const auto discontinuityThreshold = std::max<std::int64_t>(1, outputSampleRate_ / 10);
        // 容器时间戳和时间线锚点各有量化误差，AAC 包的时长又不一定整除时间基。
        // 允许最多 5 ms 的短时偏差，避免把单个量化边界抖动当成持续漂移。
        const auto quantizationFrames = av_rescale_rnd(
            std::clamp<std::int64_t>(timestampResolution100ns, 0, 25'000) * 2,
            outputSampleRate_, 10'000'000, AV_ROUND_UP);
        const auto jitterFloorFrames = std::max<std::int64_t>({1, outputSampleRate_ / 1000,
            outputSampleRate_ / 200, quantizationFrames});
        if (std::abs(delta) < discontinuityThreshold) {
            if (std::abs(delta) > jitterFloorFrames) ++timestampJitterCount_;
        } else {
            ++discontinuityCount_;
            if (delta > 0) {
                gapFrames = static_cast<std::uint64_t>(delta);
                insertedSilenceFrames_ += gapFrames;
            } else {
                overlapFrames = static_cast<std::uint64_t>(-delta);
                droppedOverlapFrames_ += overlapFrames;
            }
        }
    }
    const auto skipSamples = static_cast<int>(std::min<std::int64_t>(frame->nb_samples,
        av_rescale_rnd(preRollFrames + overlapFrames, frame->sample_rate,
            outputSampleRate_, AV_ROUND_UP)));
    if (skipSamples >= frame->nb_samples) {
        PublishRuntimeDiagnostics();
        return FFFResult::Success;
    }
    timelineAnchored_ = true;
    const auto inputSamples = frame->nb_samples - skipSamples;
    // --- seam: one bed frame, one owner ---
    // The plug is handed the whole frame, including the leading samples about to be
    // trimmed -- that trim is preroll, and preroll is what warms its pipeline. The
    // trim is then applied to its stereo pair, one output frame per input frame at
    // the bed's own rate, so the timeline math below is the same math as always.
    std::int32_t plugProduced = 0;
    if (route == BedRoute::Plug) {
        plugProduced = RenderBedWithPlug(frame, position100ns);
        if (plugProduced > 0) {
            ++plugFramesRendered_;
            bedRenderedByPlug_ = true;
        } else {
            // The plug bailed on exactly this frame; the fold-down below covers it.
            // Deliberately no counter moves: a per-frame bail is not a bed decline,
            // and its only visible trace is this frame missing from
            // framesRendered relative to the decoded frame count.
            bedRenderedByPlug_ = false;
        }
    } else {
        bedRenderedByPlug_ = false;
        // Reaching this route for a bed in scope is the plug's answer of "no" to
        // that bed -- supports() returning zero, or a bed wider than the ABI can
        // describe. Bed-level, so it counts, and it counts for a mono bed too: the
        // plug was shown one channel and said it would not place it.
        if (route == BedRoute::Declined) ++plugFramesDeclined_;
    }
    // Which input planes this frame converts. Native and Declined retain the
    // decoded-bed path; a rendered frame hands over the plug's stereo pair. A
    // per-frame decline first folds to source-rate stereo, then shares resampler_'s
    // final output-rate history with plug output.
    SwrContext* convert = resampler_;
    std::array<const std::uint8_t*, 64> input{};
    int convertSamples = inputSamples;
    bool foldPlugFrame = false;
    if (route == BedRoute::Plug && plugProduced > 0) {
        const auto trim = static_cast<int>(std::min<std::int64_t>(skipSamples, plugProduced));
        convertSamples = plugProduced - trim;
        input[0] = reinterpret_cast<const std::uint8_t*>(plugLeftScratch_.data()) +
            static_cast<std::size_t>(trim) * sizeof(float);
        input[1] = reinterpret_cast<const std::uint8_t*>(plugRightScratch_.data()) +
            static_cast<std::size_t>(trim) * sizeof(float);
    } else {
        if (route == BedRoute::Plug) {
            const auto folded = EnsureFoldResampler(frame);
            if (folded != FFFResult::Success) return folded;
            foldPlugFrame = true;
        }
        const auto inputFormat = static_cast<AVSampleFormat>(frame->format);
        const auto bytesPerSample = av_get_bytes_per_sample(inputFormat);
        if (bytesPerSample <= 0) return FFFResult::FfmpegFailure;
        const auto planar = av_sample_fmt_is_planar(inputFormat) != 0;
        const auto inputPlanes = planar ? frame->ch_layout.nb_channels : 1;
        // FFmpeg audio layouts have a bounded channel count.  Stack storage avoids a
        // heap allocation for every decoded audio frame.
        if (inputPlanes <= 0 || inputPlanes > 64) return FFFResult::NotSupported;
        const auto byteOffset = static_cast<std::size_t>(skipSamples) * bytesPerSample *
            (planar ? 1 : frame->ch_layout.nb_channels);
        for (int plane = 0; plane < inputPlanes; ++plane) {
            input[plane] = frame->extended_data[plane] + byteOffset;
        }
    }
    if (foldPlugFrame) {
        const auto foldCapacity = swr_get_out_samples(foldResampler_, convertSamples);
        if (foldCapacity <= 0) return FFFResult::FfmpegFailure;
        bedPlaneStrideFrames_ = static_cast<std::size_t>(foldCapacity);
        bedPlaneScratch_.resize(2 * bedPlaneStrideFrames_);
        std::array<std::uint8_t*, 2> foldedOutput{
            reinterpret_cast<std::uint8_t*>(bedPlaneScratch_.data()),
            reinterpret_cast<std::uint8_t*>(bedPlaneScratch_.data() + bedPlaneStrideFrames_)};
        const auto foldedFrames = swr_convert(foldResampler_, foldedOutput.data(), foldCapacity,
            input.data(), convertSamples);
        if (foldedFrames < 0) {
            SetError("FFmpeg failed to fold a declined bed to stereo.");
            return FFFResult::FfmpegFailure;
        }
        convertSamples = foldedFrames;
        input[0] = foldedOutput[0];
        input[1] = foldedOutput[1];
    }
    if (convertSamples <= 0) {
        // Only reachable when the plug produced no more frames than the trim asked
        // for: nothing to submit for this frame, exactly the early return above.
        PublishRuntimeDiagnostics();
        return FFFResult::Success;
    }
    const auto capacity = swr_get_out_samples(convert, convertSamples);
    if (capacity <= 0) return FFFResult::FfmpegFailure;
    std::vector<std::uint8_t> converted;
    {
        std::lock_guard lock(mutex_);
        if (!reusableBuffers_.empty()) {
            converted = std::move(reusableBuffers_.back());
            reusableBuffers_.pop_back();
        }
    }
    converted.resize(static_cast<std::size_t>(capacity) * outputBlockAlign_);
    std::uint8_t* output[] = { converted.data() };
    const auto frames = swr_convert(convert, output, capacity, input.data(), convertSamples);
    if (frames < 0) { SetError("FFmpeg failed to resample decoded audio."); return FFFResult::FfmpegFailure; }
    converted.resize(static_cast<std::size_t>(frames) * outputBlockAlign_);
    ApplyLoudness(converted);
    const auto outputStage = CaptureOutputStage(static_cast<std::size_t>(frames));
    const auto gapBytes = static_cast<std::size_t>(gapFrames) * outputBlockAlign_;
    const auto enqueueBytes = gapBytes + converted.size();
    {
        std::lock_guard lock(mutex_);
        // Accept this whole batch without altering queued PCM. Pressure is a
        // signal to the session before its next producer batch, so a single batch
        // may exceed the soft budget. Genuine timestamp gaps allocate no PCM.
        AudioChunk chunk;
        chunk.silenceBytes = gapBytes;
        chunk.bytes = std::move(converted);
        chunk.processing = processing_.Capture();
        chunk.output = outputStage;
        if (gapFrames != 0) ++processingSegment_;
        chunk.processingSegment = processingSegment_;
        if (frames > 0) {
            lastQueuedProcessing_ = chunk.processing;
            lastQueuedOutput_ = chunk.output;
            lastQueuedSegment_ = chunk.processingSegment;
            chunk.processingCounted = chunk.processing && chunk.processing->enabled;
            if (chunk.processingCounted) ++processingQueuedChunks_;
            // The device cancels its own EOS state when it consumes this PCM.
            if (runtimeState_) runtimeState_->monitorProcessingDrained.store(false, std::memory_order_release);
        }
        queuedBytes_ += enqueueBytes;
        residentBytes_ += chunk.bytes.size();
        queue_.push_back(std::move(chunk));
        producedTimelineFrames_ += gapFrames + static_cast<std::uint64_t>(frames);
        if (frames > 0) hasSubmittedAudio_ = true;
        UpdatePcmPressureLocked();
    }
    PublishRuntimeDiagnostics();
    if (controlEvent_ != nullptr) SetEvent(controlEvent_);
    return FFFResult::Success;
}

void PlayerWasapiRenderer::ApplyLoudness(std::vector<std::uint8_t>& converted) noexcept {
    const auto channels = static_cast<std::size_t>(std::max<std::uint16_t>(1, outputChannels_));
    const auto bytesPerFrame = static_cast<std::size_t>(outputBlockAlign_);
    const auto totalFrames = bytesPerFrame == 0 ? 0 : converted.size() / bytesPerFrame;
    if (loudness_.Enabled() && totalFrames > 0 && outputSampleRate_ > 0 && channels <= RealtimeLoudness::MaxChannels) {
        if (!loudness_.HasFormat(outputSampleRate_, outputChannels_)) {
            RealtimeLoudness::Weights weights{};
            AVChannelLayout layout{};
            av_channel_layout_default(&layout, outputChannels_);
            for (std::size_t channel = 0; channel < channels; ++channel) {
                switch (av_channel_layout_channel_from_index(&layout, static_cast<unsigned>(channel))) {
                case AV_CHAN_LOW_FREQUENCY: case AV_CHAN_LOW_FREQUENCY_2: weights[channel] = 0.0; break;
                case AV_CHAN_SIDE_LEFT: case AV_CHAN_SIDE_RIGHT:
                case AV_CHAN_BACK_LEFT: case AV_CHAN_BACK_RIGHT: weights[channel] = 1.41; break;
                default: weights[channel] = 1.0; break;
                }
            }
            av_channel_layout_uninit(&layout);
            loudness_.SetFormat(outputSampleRate_, outputChannels_, weights);
        }
        if (outputFloat_) loudness_.Process(reinterpret_cast<float*>(converted.data()), totalFrames);
        else if (outputBitsPerSample_ == 16) loudness_.Process(reinterpret_cast<std::int16_t*>(converted.data()), totalFrames);
        else loudness_.Process(reinterpret_cast<std::int32_t*>(converted.data()), totalFrames);
    }
}

MonitorOutputStage::Metadata PlayerWasapiRenderer::CaptureOutputStage(const std::size_t frames) noexcept {
    MonitorOutputStage::Metadata stage;
    stage.masterGain = muted_.load() ? 0.0f : volume_.load();
    stage.fadeTotal = outputSampleRate_ == 0 ? 1u :
        std::max<std::uint32_t>(1, outputSampleRate_ * StartupFadeInMilliseconds / 1000);
    stage.fadeStart = stage.fadeTotal - fadeInFramesRemaining_;
    stage.fadeFrames = static_cast<std::uint32_t>(std::min<std::size_t>(fadeInFramesRemaining_, frames));
    stage.gainEpoch = processingGainEpoch_;
    // Capture the samples' upstream treatment, not a later UI setting. This is
    // the same admission rule used by ApplyLoudness immediately before capture.
    stage.dynamicGain = loudness_.Enabled() && frames != 0 && outputSampleRate_ != 0 &&
        outputChannels_ != 0 && outputChannels_ <= RealtimeLoudness::MaxChannels;
    fadeInFramesRemaining_ -= stage.fadeFrames;
    return stage;
}

bool PlayerWasapiRenderer::SetMonitorProcessing(std::shared_ptr<MonitorProcessor> processor) noexcept {
    if (bitstreamActive_ && processor) return false;
    std::uint32_t rate = 0, channels = 0, mask = 0;
    {
        std::lock_guard lock(mutex_);
        rate = outputSampleRate_; channels = outputChannels_; mask = outputChannelMask_;
    }
    // Pre-arm before publishing preparedEnabled_ outside the queue lock. A device
    // packet that sampled the old state may be processing outside mutex_ now;
    // processingInstallPending_ keeps its Prepare from reopening audition when it
    // later takes mutex_ back. The actual graph construction/destruction stays off
    // the real-time lock.
    {
        std::lock_guard lock(mutex_);
        processingInstallPending_ = processor != nullptr;
        if (processingInstallPending_ && runtimeState_)
            runtimeState_->monitor.SetProcessingActive(true);
    }
    const bool installed = processing_.Install(std::move(processor), rate, channels, mask);
    {
        std::lock_guard lock(mutex_);
        processingInstallPending_ = false;
        if (runtimeState_) runtimeState_->monitor.SetProcessingActive(
            MonitorDevicePipeline::ShouldGateMonitorAudition(false,
                processing_.PreparedEnabled(), processing_.ActiveEnabled(), processingQueuedChunks_, false));
    }
    return installed;
}

void PlayerWasapiRenderer::SetMonitorProcessingBypass(const bool bypassed) noexcept {
    {
        std::lock_guard lock(mutex_);
        processingBypassRequested_ = bypassed;
    }
    if (controlEvent_ != nullptr) SetEvent(controlEvent_);
}

bool PlayerWasapiRenderer::ApplyMonitorProcessingCommand(const FFF3FPMonitorProcessingCommand& command) noexcept {
    return !bitstreamActive_ && processing_.Apply(command); // Session worker owns prepared_.
}

void PlayerWasapiRenderer::CollectMonitorProcessing() noexcept {
    processing_.Collect(); // Retired graphs are destroyed on the worker, outside mutex_.
}

void PlayerWasapiRenderer::NotifyMonitorExternalGainChange() noexcept {
    ++processingGainEpoch_; // Session worker, captured by the next queued PCM.
}

void PlayerWasapiRenderer::ClearMonitorProcessingRuntime() noexcept {
    if (!runtimeState_) return;
    runtimeState_->PublishMonitorProcessingSnapshot(nullptr, 0, 0, 0, 0);
}

void PlayerWasapiRenderer::PublishMonitorProcessing() noexcept {
    if (!runtimeState_) return;
    const auto common = processing_.ActiveLatencyFrames();
    FFF3FPMonitorProcessingSnapshot snapshot{};
    const auto actual = processing_.ReadActiveSnapshot(snapshot);
    runtimeState_->PublishMonitorProcessingSnapshot(actual ? &snapshot : nullptr,
        processing_.ActiveId(), common, outputSampleRate_ == 0 ? 0 :
            static_cast<std::int64_t>(common) * 10'000'000 / outputSampleRate_,
        processing_.ActiveGainEpoch());
    runtimeState_->monitor.SetProcessingActive(MonitorDevicePipeline::ShouldGateMonitorAudition(
        processingInstallPending_, processing_.PreparedEnabled(), processing_.ActiveEnabled(),
        processingQueuedChunks_, false));
}

std::uint32_t PlayerWasapiRenderer::QueuedProcessingTailFrames() const noexcept {
    if (processingBypassRequested_) return 0;
    for (auto chunk = queue_.rbegin(); chunk != queue_.rend(); ++chunk) {
        if (chunk->offset < chunk->bytes.size()) return MonitorDevicePipeline::TailFrames(chunk->processing);
        if (chunk->silenceBytes != 0) return 0; // A terminal logical gap discards prior DSP history.
    }
    return processing_.TailStarted() ? processing_.TailRemaining() : processing_.ActiveTailFrames();
}

void PlayerWasapiRenderer::UpdateProcessingDrained(const bool endpointEmpty) noexcept {
    if (!runtimeState_) return;
    const bool drained = endOfStream_.load() && endpointEmpty &&
        (bitstreamActive_ ? bitstreamQueuedBytes_ == 0 :
            queuedBytes_ == 0 && processing_.TailStarted() && processing_.TailRemaining() == 0);
    runtimeState_->monitorProcessingDrained.store(drained, std::memory_order_release);
}

FFFResult PlayerWasapiRenderer::Finish() noexcept {
    if (endOfStream_.load()) return FFFResult::Success;
    try {
        while (resampler_ != nullptr) {
            const auto capacity = swr_get_out_samples(resampler_, 0);
            if (capacity < 0) return FFFResult::FfmpegFailure;
            if (capacity == 0) break;
            AudioChunk chunk;
            chunk.bytes.resize(static_cast<std::size_t>(capacity) * outputBlockAlign_);
            std::uint8_t* output[] = {chunk.bytes.data()};
            const auto frames = swr_convert(resampler_, output, capacity, nullptr, 0);
            if (frames < 0) return FFFResult::FfmpegFailure;
            if (frames == 0) break;
            chunk.bytes.resize(static_cast<std::size_t>(frames) * outputBlockAlign_);
            ApplyLoudness(chunk.bytes);
            chunk.output = CaptureOutputStage(static_cast<std::size_t>(frames));
            // Resampler latency belongs to the last genuine input, even if the
            // worker has already prepared a replacement graph without new PCM.
            chunk.output.masterGain = lastQueuedOutput_.masterGain;
            chunk.output.gainEpoch = lastQueuedOutput_.gainEpoch;
            chunk.processing = lastQueuedProcessing_;
            chunk.processingSegment = lastQueuedSegment_;
            std::lock_guard lock(mutex_);
            queuedBytes_ += chunk.bytes.size();
            residentBytes_ += chunk.bytes.size();
            chunk.processingCounted = chunk.processing && chunk.processing->enabled;
            if (chunk.processingCounted) ++processingQueuedChunks_;
            queue_.push_back(std::move(chunk));
            // The device cancels its own EOS state when it consumes this PCM.
            if (runtimeState_) runtimeState_->monitorProcessingDrained.store(false, std::memory_order_release);
            producedTimelineFrames_ += static_cast<std::uint64_t>(frames);
            UpdatePcmPressureLocked();
        }
    } catch (...) {
        SetError("Could not drain the audio resampler.");
        return FFFResult::NativeFailure;
    }
    {
        std::lock_guard lock(mutex_);
        endOfStream_ = true;
        UpdatePcmPressureLocked();
    }
    PublishRuntimeDiagnostics();
    if (controlEvent_ != nullptr) SetEvent(controlEvent_);
    return FFFResult::Success;
}

void PlayerWasapiRenderer::SetPaused(const bool paused) noexcept {
    const auto now = QpcNow100ns();
    {
        std::lock_guard lock(clockMutex_);
        if (!paused_.load() && clockRunning_.load() &&
            clockSampleQpc100ns_ > 0 && now > clockSampleQpc100ns_) {
            const auto elapsed = now - clockSampleQpc100ns_;
            clockPosition100ns_ += std::min(elapsed,
                std::max<std::int64_t>(0, clockLimitPosition100ns_ - clockPosition100ns_));
            const auto elapsedFrames = static_cast<std::uint64_t>(
                static_cast<long double>(elapsed) * clockOutputRate_ / 10'000'000);
            clockSampleFrames_ += (std::min)(elapsedFrames,
                clockSubmittedFrames_ - (std::min)(clockSampleFrames_, clockSubmittedFrames_));
        }
        // On resume the old QPC sample includes the entire paused duration.
        // Re-anchor it without advancing media; on pause this freezes the most
        // recent interpolated device position until the event thread confirms it.
        clockSampleQpc100ns_ = now;
    }
    paused_ = paused;
    if (runtimeState_) runtimeState_->monitor.Pause(paused);
    if (paused && runtimeState_ != nullptr) runtimeState_->ClearValues();
    if (controlEvent_ != nullptr) SetEvent(controlEvent_);
}
void PlayerWasapiRenderer::Reset(const std::int64_t position100ns, const bool preserveProgramme) noexcept {
    loudness_.Reset();
    {
        std::lock_guard lock(mutex_);
        if (runtimeState_) runtimeState_->monitor.Discontinuity();
        // A-07: release the deque's peak block capacity on seek as well.
        std::deque<AudioChunk>{}.swap(queue_);
        queuedBytes_ = 0; residentBytes_ = 0; timelineAnchored_ = false; producedTimelineFrames_ = 0;
        UpdatePcmPressureLocked();
        lastQueuedProcessing_.reset();
        ++processingSegment_; // The device handles ResetDevice on its reset wakeup.
        processingQueuedChunks_ = 0;
        ClearMonitorProcessingRuntime();
        if (runtimeState_) {
            runtimeState_->monitorProcessingDrained.store(true, std::memory_order_release);
            processingInstallPending_ = false;
            runtimeState_->monitor.SetProcessingActive(MonitorDevicePipeline::ShouldGateMonitorAudition(
                processingInstallPending_, processing_.PreparedEnabled(), processing_.ActiveEnabled(),
                processingQueuedChunks_, false));
        }
        // A seek drops the queued bursts as well: the module's own reset (called
        // by the session on the same worker pass) re-packs from the seek target,
        // so bytes queued from before the seek belong to abandoned timeline
        // positions. The clock anchor re-forms on the first new burst.
        bitstreamQueue_.clear();
        bitstreamQueuedBytes_ = 0;
        bitstreamPtsAnchored_ = false;
        bitstreamPtsAnchor100ns_ = 0;
        fadeInFramesRemaining_ = outputSampleRate_ == 0 ? 0 :
            std::max<std::uint32_t>(1, outputSampleRate_ * StartupFadeInMilliseconds / 1000);
        // Queue -> clock is the sole nested lock order. Holding the queue mutex
        // through this epoch change keeps a pre-seek packet from committing a
        // stale snapshot or clock boundary after Reset returns.
        pendingMediaFrames_ = 0; resetPosition100ns_ = position100ns;
        playedMediaFrames_ = 0;
        {
            std::lock_guard clockLock(clockMutex_);
            ++clockEpoch_;
            clockPosition100ns_ = position100ns;
            clockSampleQpc100ns_ = 0;
            clockLimitPosition100ns_ = position100ns;
            processingClock_.Reset();
            clockSampleFrames_ = clockSubmittedFrames_ = clockProgrammeEndFrames_ = 0;
            clockLastRealCommonFrames_ = 0;
            clockAnchor100ns_ = position100ns;
            clockProgrammeEnded_ = false;
        }
        resetRequested_ = true;
        underrunCount_ = 0; hasSubmittedAudio_ = false; endOfStream_ = false;
    }
    // A seek can also follow an audio-stream switch.  Recreating on the next
    // input frame keeps the resampler's source layout/rate contract correct.
    if (resampler_ != nullptr) swr_free(&resampler_);
    av_channel_layout_uninit(&inputChannelLayout_);
    inputSampleRate_ = 0; inputSampleFormat_ = -1;
    // A seek or a device restart also drops the plug's phase, and clears the verdict
    // for the bed it was asked about: a stream switch can bring a different bed
    // through the same sample rate, and the position map is what the plug placed.
    // The frame counters deliberately survive this -- ResetDiagnostics() below does
    // not touch them either, so a seek cannot erase which renderer owned the bed.
    FreePlugResamplers();
    ReleaseBedSeamBuffers();
    plugBedIdentity_ = {};
    plugBedAccepted_ = false;
    bedRenderedByPlug_ = false;
    if (!preserveProgramme && plugInstalled_.load(std::memory_order_acquire) &&
        plug_.reset != nullptr && plug_.context != nullptr) plug_.reset(plug_.context);
    timestampJitterCount_ = 0; discontinuityCount_ = 0;
    insertedSilenceFrames_ = 0; droppedOverlapFrames_ = 0;
    if (runtimeState_ != nullptr) runtimeState_->ResetDiagnostics();
    if (controlEvent_ != nullptr) SetEvent(controlEvent_);
}
void PlayerWasapiRenderer::SetVolume(const float volume, const bool muted) noexcept {
    const auto gain = std::clamp(volume, 0.0f, 1.0f);
    const bool changed = volume_.exchange(gain) != gain || muted_.load() != muted;
    muted_.store(muted);
    if (changed) NotifyMonitorExternalGainChange();
}
void PlayerWasapiRenderer::SetLoudness(const bool enabled, const int targetLufs, const int rangeLu) noexcept {
    if (loudnessEnabled_ != enabled || loudnessTargetLufs_ != targetLufs || loudnessRangeLu_ != rangeLu) {
        loudnessEnabled_ = enabled;
        loudnessTargetLufs_ = targetLufs;
        loudnessRangeLu_ = rangeLu;
        NotifyMonitorExternalGainChange();
    }
    loudness_.SetTarget(enabled, targetLufs, rangeLu);
}
void PlayerWasapiRenderer::ReadPlaybackClock(std::int64_t& position100ns,
    std::int64_t& commonLatency100ns, std::int64_t& linearLimit100ns,
    std::int64_t& linearLimitLatency100ns, std::int64_t* const epochOrigin100ns) const noexcept {
    std::lock_guard lock(clockMutex_);
    if (epochOrigin100ns) *epochOrigin100ns = clockAnchor100ns_;
    position100ns = linearLimit100ns = clockAnchor100ns_;
    commonLatency100ns = linearLimitLatency100ns = 0;
    if (clockOutputRate_ == 0) return;
    auto frame = (std::min)(clockSampleFrames_, clockSubmittedFrames_);
    const bool advancing = clockRunning_.load() && !paused_.load();
    if (advancing && clockSampleQpc100ns_ > 0) {
        const auto now = QpcNow100ns();
        if (now > clockSampleQpc100ns_) {
            const auto elapsedFrames = static_cast<std::uint64_t>(
                static_cast<long double>(now - clockSampleQpc100ns_) * clockOutputRate_ / 10'000'000);
            frame += (std::min)(elapsedFrames, clockSubmittedFrames_ - frame);
        }
    }
    const auto sample = processingClock_.Read(frame, clockSubmittedFrames_,
        clockProgrammeEnded_, clockProgrammeEndFrames_, clockLastRealCommonFrames_);
    const auto toTicks = [&](const std::uint64_t frames) noexcept {
        return static_cast<std::int64_t>(frames / clockOutputRate_ * 10'000'000 +
            frames % clockOutputRate_ * 10'000'000 / clockOutputRate_);
    };
    position100ns = clockAnchor100ns_ + toTicks(sample.frame);
    commonLatency100ns = toTicks(sample.commonFrames);
    linearLimit100ns = advancing
        ? clockAnchor100ns_ + toTicks(sample.linearLimitFrame) : position100ns;
    // This is the LEFT-hand latency at a seam. Session must resample there,
    // rather than make another graph lookup after quantizing through 100 ns.
    linearLimitLatency100ns = commonLatency100ns;
}
std::int64_t PlayerWasapiRenderer::Position100ns() const noexcept {
    std::int64_t common = 0;
    return Position100ns(common);
}
std::int64_t PlayerWasapiRenderer::Position100ns(std::int64_t& commonLatency100ns) const noexcept {
    std::int64_t position = 0, limit = 0, limitCommon = 0;
    ReadPlaybackClock(position, commonLatency100ns, limit, limitCommon);
    return position;
}
std::int64_t PlayerWasapiRenderer::TimelineLimit100ns() const noexcept {
    std::int64_t common = 0;
    return TimelineLimit100ns(common);
}
std::int64_t PlayerWasapiRenderer::TimelineLimit100ns(std::int64_t& commonLatency100ns) const noexcept {
    std::int64_t position = 0, common = 0, limit = 0;
    ReadPlaybackClock(position, common, limit, commonLatency100ns);
    return limit;
}
std::int64_t PlayerWasapiRenderer::Buffered100ns() const noexcept {
    std::lock_guard lock(mutex_);
    if (outputSampleRate_ == 0 || outputBlockAlign_ == 0) return 0;
    // Bitstream route: the queued bytes are packed bursts consumed by the
    // endpoint at the LINK rate (s16 words, so nBlockAlign = 2 bytes per
    // channel: 4 for the 2ch carrier, 16 for the 8ch HBR carrier). Same
    // lead/buffer metric as PCM, only the byte rate differs; no swr delay
    // exists on this route.
    if (bitstreamActive_) {
        const auto queuedFrames = bitstreamQueuedBytes_ / outputBlockAlign_ +
            pendingMediaFrames_.load();
        return static_cast<std::int64_t>(queuedFrames) * 10'000'000 / outputSampleRate_;
    }
    // This is the amount of decoded PCM still ahead of the endpoint playback
    // cursor: application PCM waiting to be submitted plus samples already
    // owned by WASAPI. It is a queue lead/buffer duration, not hardware's
    // fixed output latency.
    const auto tailFrames = endOfStream_.load() ? QueuedProcessingTailFrames() : 0;
    const auto frames = queuedBytes_ / outputBlockAlign_ + pendingMediaFrames_.load() + tailFrames;
    return static_cast<std::int64_t>(frames) * 10'000'000 / outputSampleRate_;
}
std::uint64_t PlayerWasapiRenderer::UnderrunCount() const noexcept { return underrunCount_.load(); }
std::int64_t PlayerWasapiRenderer::DeviceBufferDuration100ns() const noexcept {
    std::lock_guard lock(mutex_);
    return deviceBufferDuration100ns_;
}
std::uint64_t PlayerWasapiRenderer::TimestampJitterCount() const noexcept { return timestampJitterCount_.load(); }
std::uint64_t PlayerWasapiRenderer::DiscontinuityCount() const noexcept { return discontinuityCount_.load(); }
std::uint64_t PlayerWasapiRenderer::InsertedSilenceFrames() const noexcept { return insertedSilenceFrames_.load(); }
std::uint64_t PlayerWasapiRenderer::DroppedOverlapFrames() const noexcept { return droppedOverlapFrames_.load(); }

void PlayerWasapiRenderer::UpdatePcmPressureLocked() noexcept {
    const auto high = pcmPoolLimitBytes_.load(std::memory_order_relaxed);
    if (high == 0) {
        pcmFeedBlocked_ = false;
        return;
    }
    // Compute floor(high * 3 / 4) without overflowing even at UINT64_MAX.
    const auto fallbackLow = (high / 4) * 3 + (high % 4) * 3 / 4;
    const auto low = pcmTargetBytes_ == 0 ? fallbackLow
        : (std::min)(pcmTargetBytes_, fallbackLow);
    if (residentBytes_ >= high) pcmFeedBlocked_ = true;
    else if (residentBytes_ <= low) pcmFeedBlocked_ = false;
}

void PlayerWasapiRenderer::TrimReusableBuffersLocked() noexcept {
    auto available = reusableBufferCapacityLimit_;
    std::size_t retained = 0;
    for (auto buffer = reusableBuffers_.begin(); buffer != reusableBuffers_.end();) {
        const auto capacity = buffer->capacity();
        if (capacity == 0 || capacity > reusableBufferTargetBytes_ ||
            retained >= reusableBufferTargetCount_ || capacity > available) {
            buffer = reusableBuffers_.erase(buffer);
        } else {
            available -= capacity;
            ++retained;
            ++buffer;
        }
    }
}

void PlayerWasapiRenderer::CacheReusableBufferLocked(std::vector<std::uint8_t>& bytes) noexcept {
    const auto capacity = bytes.capacity();
    if (capacity == 0 || capacity > reusableBufferTargetBytes_ ||
        reusableBuffers_.size() >= reusableBufferTargetCount_) return;
    auto available = reusableBufferCapacityLimit_;
    for (const auto& buffer : reusableBuffers_) {
        if (buffer.capacity() > available) return;
        available -= buffer.capacity();
    }
    if (capacity > available) return;
    bytes.clear();
    // Recycling is optional. An idle-cache allocation failure must not terminate
    // the noexcept device thread or interrupt consumption of already queued PCM.
    try { reusableBuffers_.push_back(std::move(bytes)); } catch (...) {}
}

void PlayerWasapiRenderer::SetPcmBudgetBytes(const std::uint64_t poolLimitBytes,
    const std::uint64_t targetBytes) noexcept {
    std::lock_guard lock(mutex_);
    // Preserve enough admission room for the requested target/preroll. Changing
    // this soft budget never edits queued PCM, even when it is already over high.
    pcmTargetBytes_ = targetBytes;
    const auto effectiveLimit = poolLimitBytes == 0 ? 0
        : (std::max)(poolLimitBytes, targetBytes);
    pcmPoolLimitBytes_.store(effectiveLimit, std::memory_order_relaxed);
    if (effectiveLimit == 0) {
        // Unbounded: restore the historical 8 x 1 MiB reuse pool.
        reusableBufferTargetCount_ = MaximumReusableAudioBuffers;
        reusableBufferTargetBytes_ = MaximumReusableAudioBufferBytes;
        reusableBufferCapacityLimit_ = MaximumReusableAudioBuffers * MaximumReusableAudioBufferBytes;
    } else {
        const auto align = outputBlockAlign_ == 0
            ? std::size_t{1} : static_cast<std::size_t>(outputBlockAlign_);
        // Retain the adaptive cache shape, but clamp its block size and depth to
        // the budget as well as checking actual total vector capacity on return.
        const auto perBlock = (std::min<std::uint64_t>)(effectiveLimit,
            std::max<std::size_t>(MaximumReusableAudioBufferBytes, align * 4096u));
        const auto depth = effectiveLimit / (perBlock * 4u);
        reusableBufferTargetBytes_ = static_cast<std::size_t>(perBlock);
        reusableBufferTargetCount_ = static_cast<std::size_t>((std::min)(
            std::clamp<std::uint64_t>(depth, 2, 16), effectiveLimit / perBlock));
        reusableBufferCapacityLimit_ = effectiveLimit;
    }
    TrimReusableBuffersLocked();
    UpdatePcmPressureLocked();
}

bool PlayerWasapiRenderer::PcmFeedBlocked() const noexcept {
    std::lock_guard lock(mutex_);
    return pcmFeedBlocked_;
}

bool PlayerWasapiRenderer::PcmQueueEmpty() const noexcept {
    std::lock_guard lock(mutex_);
    return !bitstreamActive_ && queuedBytes_ == 0;
}

std::uint64_t PlayerWasapiRenderer::PcmHardCapBytes() const noexcept {
    return pcmPoolLimitBytes_.load(std::memory_order_relaxed);
}

std::uint64_t PlayerWasapiRenderer::PcmCapRejectedFrames() const noexcept {
    // Compatibility only: pressure does not reject the current producer batch.
    return 0;
}

std::uint64_t PlayerWasapiRenderer::PcmPoolCompactedFrames() const noexcept {
    // Compatibility only: real PCM is never converted to logical silence.
    return 0;
}

std::size_t PlayerWasapiRenderer::ResidentPcmBytes() const noexcept {
    std::lock_guard lock(mutex_);
    return residentBytes_;
}

std::size_t PlayerWasapiRenderer::QueuedPcmBytes() const noexcept {
    return queuedBytes_;
}
std::uint32_t PlayerWasapiRenderer::OutputSampleRate() const noexcept { std::lock_guard lock(mutex_); return outputSampleRate_; }
std::uint16_t PlayerWasapiRenderer::OutputChannels() const noexcept { std::lock_guard lock(mutex_); return outputChannels_; }
std::uint32_t PlayerWasapiRenderer::OutputChannelMask() const noexcept { std::lock_guard lock(mutex_); return outputChannelMask_; }
std::uint16_t PlayerWasapiRenderer::OutputBitsPerSample() const noexcept { std::lock_guard lock(mutex_); return outputBitsPerSample_; }
std::uint16_t PlayerWasapiRenderer::OutputValidBitsPerSample() const noexcept { std::lock_guard lock(mutex_); return outputValidBitsPerSample_; }
bool PlayerWasapiRenderer::OutputIsFloat() const noexcept { std::lock_guard lock(mutex_); return outputFloat_; }
bool PlayerWasapiRenderer::RestartRequested() const noexcept { return restartRequested_.load(); }
std::string PlayerWasapiRenderer::LastError() const { std::lock_guard lock(errorMutex_); return lastError_; }
void PlayerWasapiRenderer::RequestRestart(std::string message) noexcept {
    SetError(std::move(message));
    if (!restartRequested_.exchange(true) && restartCallback_) {
        try { restartCallback_(); } catch (...) {}
    }
}
void PlayerWasapiRenderer::SetError(std::string message) noexcept { try { std::lock_guard lock(errorMutex_); lastError_ = std::move(message); } catch (...) {} }

void PlayerWasapiRenderer::UpdatePeakLevels(const std::uint8_t* const samples,
    const std::uint32_t frames) noexcept {
    if (runtimeState_ == nullptr || samples == nullptr || frames == 0 || outputChannels_ == 0) return;
    const auto channels = std::min<std::uint32_t>(outputChannels_, PlayerAudioRuntimeState::MaximumChannels);
    std::array<float, PlayerAudioRuntimeState::MaximumChannels> peaks{};
    const auto sampleCount = static_cast<std::size_t>(frames) * outputChannels_;
    const auto accumulate = [&](const auto* values, const float scale) {
        for (std::size_t index = 0; index < sampleCount; ++index) {
            float magnitude;
            if constexpr (std::is_floating_point_v<std::remove_cvref_t<decltype(values[index])>>)
                magnitude = std::isfinite(values[index]) ? std::abs(values[index]) : 0.0f;
            else
                magnitude = static_cast<float>(std::abs(static_cast<std::int64_t>(values[index]))) / scale;
            const auto channel = static_cast<std::uint32_t>(index % outputChannels_);
            if (channel < channels) peaks[channel] = std::max(peaks[channel], magnitude);
        }
    };
    if (outputFloat_) accumulate(reinterpret_cast<const float*>(samples), 1.0f);
    else if (outputBitsPerSample_ == 16) accumulate(reinterpret_cast<const std::int16_t*>(samples), 32768.0f);
    else accumulate(reinterpret_cast<const std::int32_t*>(samples), 2147483648.0f);
    for (std::uint32_t channel = 0; channel < channels; ++channel)
        runtimeState_->values[channel].store(std::clamp(peaks[channel], 0.0f, 1.0f), std::memory_order_relaxed);
}

void PlayerWasapiRenderer::PublishRuntimeDiagnostics() noexcept {
    if (runtimeState_ == nullptr) return;
    runtimeState_->buffered100ns.store(Buffered100ns(), std::memory_order_relaxed);
    runtimeState_->underruns.store(underrunCount_.load(), std::memory_order_relaxed);
    runtimeState_->timestampJitterFrames.store(timestampJitterCount_.load(), std::memory_order_relaxed);
    runtimeState_->discontinuities.store(discontinuityCount_.load(), std::memory_order_relaxed);
    runtimeState_->insertedSilenceFrames.store(insertedSilenceFrames_.load(), std::memory_order_relaxed);
    runtimeState_->droppedOverlapFrames.store(droppedOverlapFrames_.load(), std::memory_order_relaxed);
    // Seam readout. The API thread answers FFF3FP_GetAudioRenderPlugState from these
    // published values because it must not dereference the renderer: PlayerSession
    // may replace the renderer between one call and the next.
    runtimeState_->plugBedActive.store(bedRenderedByPlug_.load() ? 1u : 0u,
        std::memory_order_relaxed);
    runtimeState_->plugFramesRendered.store(plugFramesRendered_.load(), std::memory_order_relaxed);
    runtimeState_->plugFramesDeclined.store(plugFramesDeclined_.load(), std::memory_order_relaxed);
    // Passthrough readout, same lifetime rules as the plug counters above.
    runtimeState_->ptBurstsRendered.store(ptBurstsRendered_.load(), std::memory_order_relaxed);
}

void PlayerWasapiRenderer::RenderThread() noexcept {
    FFFThreadNaming::SetCurrentThreadName("FFF.Player.WasapiRender");
    // D-03: register this thread with MMCSS ("Audio") so Windows raises its
    // scheduling class before the device loop starts. FFF_NOMMCSS=1 opts out;
    // the switch is read once (function-local static) rather than per call. A
    // failed call is non-fatal -- fall through at normal priority, never throw
    // or retry. The RAII guard reverts the characteristics on every exit path.
    HANDLE mmcssHandle = nullptr;
    DWORD mmcssTaskIndex = 0;
    {
        static const bool mmcssDisabled = [] {
            char flag[8] = {0};
            const DWORD written = GetEnvironmentVariableA("FFF_NOMMCSS", flag, _countof(flag));
            return written == 1 && flag[0] == '1';
        }();
        if (!mmcssDisabled)
            mmcssHandle = AvSetMmThreadCharacteristicsW(L"Audio", &mmcssTaskIndex);
    }
    struct MmcssRevert final {
        HANDLE& handle;
        ~MmcssRevert() { if (handle) AvRevertMmThreadCharacteristics(handle); }
    } mmcssRevert{mmcssHandle};
    const ComInitialization com;
    const auto comResult = com.Result();
    ComPtr<IMMDeviceEnumerator> enumerator;
    ComPtr<IMMDevice> device;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> renderer;
    ComPtr<IAudioClock> clock;
    WAVEFORMATEX* rawFormat = nullptr;
    std::unique_ptr<WAVEFORMATEX, CoTaskMemDeleter> format;
    UINT32 bufferFrames = 0;
    auto fail = [&](std::string message) {
        SetError(std::move(message));
        { std::lock_guard lock(mutex_); initializationResult_ = FFFResult::DeviceFailure; initializationFinished_ = true; }
        initializedCondition_.notify_all();
    };
    if (FAILED(comResult) && comResult != RPC_E_CHANGED_MODE) { fail("Could not initialize COM for WASAPI playback."); return; }
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
        (endpointId_.empty() ? FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device)) :
            FAILED(enumerator->GetDevice(endpointId_.c_str(), &device))) ||
        FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client)) ||
        FAILED(client->GetMixFormat(&rawFormat))) {
        fail("Could not open the selected WASAPI playback endpoint.");
        return;
    }
    format.reset(rawFormat);
    // Endpoint shape, read once per renderer instance. PKEY_AudioEndpoint_FormFactor
    // is what Windows itself uses in the Sound control panel to tell 耳机 from
    // 扬声器, and it is the only signal the automatic binaural policy trusts.
    // Hot-plug needs no separate notification path: the loop below already polls the
    // default endpoint every 500 ms and calls RequestRestart when it moves, which
    // rebuilds this whole object and re-reads the property here.
    {
        PROPVARIANT formFactorValue;
        PropVariantInit(&formFactorValue);
        ComPtr<IPropertyStore> store;
        if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &store)) &&
            SUCCEEDED(store->GetValue(kAudioEndpointFormFactorKey, &formFactorValue)) &&
            formFactorValue.vt == VT_UI4) {
            endpointFormFactor_.store(formFactorValue.ulVal, std::memory_order_relaxed);
            if (runtimeState_ != nullptr)
                runtimeState_->endpointFormFactor.store(formFactorValue.ulVal,
                    std::memory_order_relaxed);
        }
        PropVariantClear(&formFactorValue);
        // Published before the loop starts so a paused or audio-only session can
        // answer the status read-back without waiting for the first bed frame.
        // `plugInstalled` is deliberately NOT written here: the session owns that
        // flag (it installs the plug after Start returns), so writing it from this
        // thread could land a stale 0 on top of a freshly installed plug.
        if (runtimeState_ != nullptr)
            runtimeState_->endpointChannels.store(
                static_cast<std::uint32_t>(rawFormat->nChannels), std::memory_order_relaxed);
    }
    // Shared mode lets the engine perform conversion and resampling.  Exclusive
    // mode deliberately bypasses that mixer: the device must accept the exact
    // endpoint format and the client owns the complete hardware period.
    WAVEFORMATEX* activeFormat = format.get();
    WAVEFORMATEXTENSIBLE exclusiveCandidate{};
    // Legacy shared-mode IAudioClient still lets us request a buffer duration.
    // Three engine periods absorb normal scheduling jitter without making the
    // device queue dominate the end-to-end playback latency.
    REFERENCE_TIME bufferDuration = 500'000;
    REFERENCE_TIME periodicity = 0;
    DWORD streamFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    AUDCLNT_SHAREMODE shareMode = AUDCLNT_SHAREMODE_SHARED;
    REFERENCE_TIME sharedDefaultPeriod = 0;
    REFERENCE_TIME sharedMinimumPeriod = 0;
    if (SUCCEEDED(client->GetDevicePeriod(&sharedDefaultPeriod, &sharedMinimumPeriod)) &&
        sharedDefaultPeriod > 0) {
        bufferDuration = std::clamp(sharedDefaultPeriod * 3,
            static_cast<REFERENCE_TIME>(300'000), static_cast<REFERENCE_TIME>(500'000));
    }
    if (exclusive_ && bitstreamActive_) {
        // Non-PCM exclusive open: the module's decision
        // names the exact SubFormat, link rate and channel count, so there is no
        // PCM ladder to walk. Mask strategy: the 2ch IEC
        // carrier presents itself as 5.1, an 8ch carrier as 7.1 surround; some
        // drivers only accept the carrier with DIRECTOUT, so that is the first
        // retry. If every mask fails, the session's one-step GUID degrade
        // (variant -> generic carrier of the same family) runs once and the mask
        // pair is retried; a second miss leaves bitstreamFormatRejected_ set and
        // the session falls back to the decode path (recovery from here is the
        // caller's job -- this thread just reports why).
        const auto maskFor = [](const WORD channels) noexcept -> DWORD {
            if (channels >= 8) return KSAUDIO_SPEAKER_7POINT1_SURROUND;
            return KSAUDIO_SPEAKER_5POINT1;
        };
        auto decided = bitstreamFormat_;
        auto probeFormat = [&](const DWORD mask) noexcept {
            exclusiveCandidate = {};
            exclusiveCandidate.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
            exclusiveCandidate.Format.nChannels = static_cast<WORD>(decided.linkChannels);
            exclusiveCandidate.Format.nSamplesPerSec = decided.linkSampleRate;
            exclusiveCandidate.Format.wBitsPerSample = 16;
            // IEC 61937 carrier: 16-bit words on the wire, so a link frame is
            // 2 bytes per channel -- 4 bytes for the 2ch carrier, 16 for the
            // 8ch HBR carrier. Describing 32-bit samples here (4*nChannels)
            // made every burst meter at twice its real byte cost: the queue
            // drained at 2x and the endpoint either rejected the format or
            // underran immediately.
            exclusiveCandidate.Format.nBlockAlign =
                static_cast<WORD>(2 * exclusiveCandidate.Format.nChannels);
            exclusiveCandidate.Format.nAvgBytesPerSec =
                decided.linkSampleRate * exclusiveCandidate.Format.nBlockAlign;
            exclusiveCandidate.Format.cbSize = 22;  // drivers dislike the 34-byte IEC61937 struct
            exclusiveCandidate.Samples.wValidBitsPerSample = 16;
            exclusiveCandidate.dwChannelMask = mask;
            exclusiveCandidate.SubFormat = BitstreamSubFormat(decided);
            return SUCCEEDED(client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                &exclusiveCandidate.Format, nullptr));
        };
        bool supported = false;
        for (int attempt = 0; attempt < 2 && !supported; ++attempt) {
            for (const DWORD mask : {maskFor(static_cast<WORD>(decided.linkChannels)),
                                     static_cast<DWORD>(KSAUDIO_SPEAKER_DIRECTOUT)}) {
                if (probeFormat(mask)) { supported = true; break; }
            }
            if (!supported) {
                if (attempt == 0 && bitstreamDegrade_ && bitstreamDegrade_(decided)) continue;
                break;
            }
        }
        if (!supported) {
            bitstreamFormatRejected_ = true;
            fail("The selected endpoint rejected the module's IEC 61937 bitstream format in exclusive mode.");
            return;
        }
        activeFormat = &exclusiveCandidate.Format;
    } else if (exclusive_) {
        const bool nativeFormatSupported = SUCCEEDED(client->IsFormatSupported(
            AUDCLNT_SHAREMODE_EXCLUSIVE, activeFormat, nullptr)) &&
            (activeFormat->wBitsPerSample == 16 || activeFormat->wBitsPerSample == 32);
        if (!nativeFormatSupported) {
            const auto tryFormat = [&](const std::uint32_t sampleRate, const std::uint16_t containerBits,
                const std::uint16_t validBits, const bool floatingPoint) noexcept {
                exclusiveCandidate = {};
                exclusiveCandidate.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
                exclusiveCandidate.Format.nChannels = format->nChannels;
                exclusiveCandidate.Format.nSamplesPerSec = sampleRate;
                exclusiveCandidate.Format.wBitsPerSample = containerBits;
                exclusiveCandidate.Format.nBlockAlign = static_cast<WORD>(exclusiveCandidate.Format.nChannels * containerBits / 8);
                exclusiveCandidate.Format.nAvgBytesPerSec = sampleRate * exclusiveCandidate.Format.nBlockAlign;
                exclusiveCandidate.Format.cbSize = 22;
                exclusiveCandidate.Samples.wValidBitsPerSample = validBits;
                exclusiveCandidate.dwChannelMask = ChannelMask(format.get());
                if (exclusiveCandidate.dwChannelMask == 0) {
                    if (format->nChannels == 1) exclusiveCandidate.dwChannelMask = KSAUDIO_SPEAKER_MONO;
                    else if (format->nChannels == 2) exclusiveCandidate.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
                    else if (format->nChannels == 6) exclusiveCandidate.dwChannelMask = KSAUDIO_SPEAKER_5POINT1;
                    else if (format->nChannels == 8) exclusiveCandidate.dwChannelMask = KSAUDIO_SPEAKER_7POINT1;
                    else if (format->nChannels == 10) exclusiveCandidate.dwChannelMask = kSpeaker51Point4;
                    else if (format->nChannels == 12) exclusiveCandidate.dwChannelMask = kSpeaker71Point4;
                }
                exclusiveCandidate.SubFormat = floatingPoint ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
                return SUCCEEDED(client->IsFormatSupported(AUDCLNT_SHAREMODE_EXCLUSIVE,
                    &exclusiveCandidate.Format, nullptr));
            };
            const std::uint32_t sampleRates[] = {format->nSamplesPerSec, 192'000, 176'400,
                96'000, 88'200, 48'000, 44'100};
            bool supported = false;
            for (const auto sampleRate : sampleRates) {
                if (sampleRate == 0) continue;
                if (tryFormat(sampleRate, 32, 32, true) || tryFormat(sampleRate, 32, 32, false) ||
                    tryFormat(sampleRate, 32, 24, false) || tryFormat(sampleRate, 16, 16, false)) {
                    activeFormat = &exclusiveCandidate.Format;
                    supported = true;
                    break;
                }
            }
            if (!supported) {
                fail("The selected endpoint does not accept an exclusive-mode PCM format.");
                return;
            }
        }
    }
    if (exclusive_) {
        REFERENCE_TIME defaultPeriod = 0;
        REFERENCE_TIME minimumPeriod = 0;
        if (FAILED(client->GetDevicePeriod(&defaultPeriod, &minimumPeriod))) {
            fail("Could not query the selected endpoint's exclusive-mode period.");
            return;
        }
        bufferDuration = defaultPeriod > 0 ? defaultPeriod : minimumPeriod;
        periodicity = bufferDuration;
        streamFlags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        shareMode = AUDCLNT_SHAREMODE_EXCLUSIVE;
    }
    HRESULT initializeResult = client->Initialize(shareMode, streamFlags, bufferDuration, periodicity, activeFormat, nullptr);
    // Exclusive event-driven clients must use a whole number of device frames.
    // Many endpoints report a period that rounds differently at 44.1/96 kHz and
    // return AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED on the first Initialize call.
    // (Format-agnostic: the retry recomputes the duration from GetBufferSize and
    // re-Initializes with the SAME format, so a non-PCM bitstream format walks it
    // exactly like a PCM one -- confirmed by reading, the mechanism touches only
    // buffer arithmetic.)
    if (exclusive_ && initializeResult == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
        UINT32 alignedFrames = 0;
        const auto sampleRate = activeFormat->nSamplesPerSec;
        if (sampleRate > 0 && SUCCEEDED(client->GetBufferSize(&alignedFrames)) && alignedFrames > 0) {
            const auto alignedDuration = static_cast<REFERENCE_TIME>(
                (10'000'000.0L * alignedFrames / sampleRate) + 0.5L);
            client.Reset();
            if (SUCCEEDED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client)))
                initializeResult = client->Initialize(shareMode, streamFlags, alignedDuration,
                    alignedDuration, activeFormat, nullptr);
        }
    }
    lastInitHresult_ = initializeResult;
    auto wasapiResult = initializeResult;
    if (SUCCEEDED(wasapiResult)) wasapiResult = client->SetEventHandle(sampleEvent_);
    if (SUCCEEDED(wasapiResult)) wasapiResult = client->GetBufferSize(&bufferFrames);
    if (SUCCEEDED(wasapiResult)) wasapiResult = client->GetService(IID_PPV_ARGS(&renderer));
    if (SUCCEEDED(wasapiResult)) wasapiResult = client->GetService(IID_PPV_ARGS(&clock));
    if (FAILED(wasapiResult)) {
        std::ostringstream message;
        if (exclusive_ && wasapiResult == AUDCLNT_E_DEVICE_IN_USE)
            message << "Another application already has exclusive control of the selected audio endpoint";
        else
            message << (exclusive_ ? "Could not initialize exclusive WASAPI playback for the selected endpoint"
                : "Could not initialize event-driven WASAPI playback");
        message
            << " (HRESULT 0x" << std::hex << static_cast<std::uint32_t>(wasapiResult) << ").";
        fail(message.str());
        return;
    }
    UINT64 clockFrequency = 0;
    if (FAILED(clock->GetFrequency(&clockFrequency)) || clockFrequency == 0) {
        fail("Could not query the WASAPI device clock frequency.");
        return;
    }
    MonitorPlaybackSubmission processingSubmission;
    MonitorDevicePipeline::Packet processingPacket;
    if (!processingSubmission.Prepare(bufferFrames) || !processingPacket.Prepare(bufferFrames)) {
        fail("Could not allocate the WASAPI processing packet boundaries.");
        return;
    }
    {
        std::lock_guard lock(clockMutex_);
        if (!processingClock_.Prepare(bufferFrames)) {
            fail("Could not allocate the WASAPI processing clock boundaries.");
            return;
        }
        clockOutputRate_ = activeFormat->nSamplesPerSec;
        clockAnchor100ns_ = resetPosition100ns_.load();
        clockSampleFrames_ = clockSubmittedFrames_ = clockProgrammeEndFrames_ = 0;
        clockLastRealCommonFrames_ = 0;
        clockProgrammeEnded_ = false;
    }
    {
        std::lock_guard lock(mutex_);
        outputSampleRate_ = activeFormat->nSamplesPerSec; outputChannels_ = activeFormat->nChannels;
        outputChannelMask_ = ChannelMask(activeFormat);
        outputBlockAlign_ = activeFormat->nBlockAlign; outputBitsPerSample_ = activeFormat->wBitsPerSample;
        outputValidBitsPerSample_ = activeFormat->wBitsPerSample;
        if (activeFormat->wFormatTag == WAVE_FORMAT_EXTENSIBLE && activeFormat->cbSize >= 22)
            outputValidBitsPerSample_ = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(activeFormat)->Samples.wValidBitsPerSample;
        outputFloat_ = IsFloatWaveFormat(activeFormat);
        deviceBufferDuration100ns_ = outputSampleRate_ > 0
            ? static_cast<std::int64_t>(bufferFrames) * 10'000'000 / outputSampleRate_ : 0;
        initializationResult_ = FFFResult::Success; initializationFinished_ = true;
    }
    std::unique_ptr<wchar_t, CoTaskMemDeleter> openedEndpointId;
    if (endpointId_.empty()) {
        wchar_t* value = nullptr;
        if (SUCCEEDED(device->GetId(&value))) openedEndpointId.reset(value);
    }
    if (runtimeState_) {
        runtimeState_->SetChannels(outputChannels_);
        const wchar_t* id = endpointId_.empty() ? openedEndpointId.get() : endpointId_.c_str();
        std::uint64_t key = id ? 14695981039346656037ULL : 0;
        if (id) for (; *id; ++id) key = (key ^ *id) * 1099511628211ULL;
        const bool supported = (outputBitsPerSample_ == 32 || (!outputFloat_ && outputBitsPerSample_ == 16)) &&
            outputBlockAlign_ == outputChannels_ * (outputBitsPerSample_ / 8);
        runtimeState_->monitor.Attach(outputChannels_, outputSampleRate_, ChannelMask(activeFormat),
            bitstreamActive_, supported, key);
    }
    initializedCondition_.notify_all();
    format.reset();
    bool clientStarted = false;
    UINT64 clientStartDevicePosition = 0;
    bool exclusiveBufferPrimed = false;
    bool starved = false;
    bool clockAnchorValid = false;
    UINT64 clockAnchorDevicePosition = 0;
    std::uint64_t deviceSubmittedFrames = 0;
    std::uint64_t activeClockEpoch = 0;
    {
        std::lock_guard lock(clockMutex_);
        activeClockEpoch = clockEpoch_;
    }
    auto updateMediaClock = [&]() noexcept {
        if (!clientStarted || !clockAnchorValid || outputSampleRate_ == 0) return;
        UINT64 devicePosition = 0;
        UINT64 qpcPosition100ns = 0;
        const auto positionResult = clock->GetPosition(&devicePosition, &qpcPosition100ns);
        if (FAILED(positionResult)) {
            if (IsAudioDeviceLost(positionResult))
                RequestRestart("The WASAPI output device was disconnected or reconfigured.");
            return;
        }
        const auto elapsedUnits = devicePosition > clockAnchorDevicePosition
            ? devicePosition - clockAnchorDevicePosition : 0;
        const auto elapsedFrames = static_cast<std::uint64_t>(
            static_cast<long double>(elapsedUnits) * outputSampleRate_ / clockFrequency);
        const auto playedFrames = std::min(deviceSubmittedFrames, elapsedFrames);
        // Bitstream route: the content timeline hangs off the FIRST burst's media
        // PTS rather than the seek target. Conversion formula (design note):
        //     position100ns = anchor.pts + playedLinkFrames * 10'000'000 / linkRate
        // The endpoint was opened AT the link format, so outputSampleRate_ == the
        // decision's linkSampleRate and every consumed s16 word advances the link
        // clock at that rate; each burst covers exactly the media time its byte
        // count needs, so media time advances 1:1 with wall time from the anchor.
        // Until the first burst anchors (queue empty after a seek), the fallback
        // anchor is the reset position -- identical to the PCM formula.
        std::int64_t anchorMedia100ns = resetPosition100ns_.load();
        {
            std::lock_guard queueLock(mutex_);
            if (bitstreamActive_ && bitstreamPtsAnchored_)
                anchorMedia100ns = bitstreamPtsAnchor100ns_;
        }
        std::lock_guard lock(clockMutex_);
        if (activeClockEpoch != clockEpoch_) return;
        const auto advancing = devicePosition > clientStartDevicePosition;
        clockRunning_ = advancing;
        playedMediaFrames_ = playedFrames;
        pendingMediaFrames_ = deviceSubmittedFrames - playedFrames;
        clockSampleFrames_ = playedFrames;
        clockSubmittedFrames_ = deviceSubmittedFrames;
        clockAnchor100ns_ = anchorMedia100ns;
        processingClock_.ConfirmPlayed(playedFrames);
        clockPosition100ns_ = anchorMedia100ns +
            static_cast<std::int64_t>(playedFrames * 10'000'000 / outputSampleRate_);
        clockLimitPosition100ns_ = anchorMedia100ns +
            static_cast<std::int64_t>(deviceSubmittedFrames * 10'000'000 / outputSampleRate_);
        clockSampleQpc100ns_ = advancing && qpcPosition100ns != 0
            ? static_cast<std::int64_t>(qpcPosition100ns) : QpcNow100ns();
    };
    const auto startClient = [&]() noexcept {
        clock->GetPosition(&clientStartDevicePosition, nullptr);
        const auto result = client->Start();
        if (SUCCEEDED(result)) {
            std::lock_guard lock(clockMutex_);
            clockSampleQpc100ns_ = QpcNow100ns();
            clockRunning_ = false;
            clientStarted = true;
        }
        return result;
    };
    HANDLE events[] = { stopEvent_, sampleEvent_, controlEvent_ };
    auto nextDefaultEndpointCheck100ns = QpcNow100ns();
    for (;;) {
        const auto waitResult = WaitForMultipleObjects(3, events, FALSE, 100);
        if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_FAILED) break;
        if (endpointId_.empty() && openedEndpointId != nullptr &&
            QpcNow100ns() >= nextDefaultEndpointCheck100ns) {
            nextDefaultEndpointCheck100ns = QpcNow100ns() + 5'000'000;
            ComPtr<IMMDevice> currentDefault;
            if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia,
                    &currentDefault))) {
                wchar_t* rawCurrentId = nullptr;
                if (SUCCEEDED(currentDefault->GetId(&rawCurrentId))) {
                    std::unique_ptr<wchar_t, CoTaskMemDeleter> currentId(rawCurrentId);
                    if (CompareStringOrdinal(openedEndpointId.get(), -1,
                            currentId.get(), -1, TRUE) != CSTR_EQUAL) {
                        RequestRestart("The default Windows audio output device changed.");
                        break;
                    }
                }
            }
        }
        const auto deviceEvent = waitResult == WAIT_OBJECT_0 + 1;
        // In exclusive event mode the callback means that the complete endpoint
        // buffer has become writable. Producer/control wakeups must never be
        // mistaken for that notification.
        if (exclusive_ && deviceEvent) exclusiveBufferPrimed = false;
        if (resetRequested_.exchange(false)) {
            clockRunning_ = false;
            if (clientStarted) client->Stop();
            const auto resetResult = client->Reset();
            if (IsAudioDeviceLost(resetResult)) {
                RequestRestart("The WASAPI output device was invalidated while resetting playback.");
                break;
            }
            clientStarted = false;
            exclusiveBufferPrimed = false;
            clockAnchorValid = false; clockAnchorDevicePosition = 0; deviceSubmittedFrames = 0;
            pendingMediaFrames_ = 0; playedMediaFrames_ = 0;
            processingPacket.Reset();
            processing_.ResetDevice(); // Producer history never runs under the queue lock.
            {
                std::lock_guard queueLock(mutex_);
                ClearMonitorProcessingRuntime();
                std::lock_guard clockLock(clockMutex_);
                activeClockEpoch = clockEpoch_;
                processingClock_.Reset();
                clockSampleFrames_ = clockSubmittedFrames_ = clockProgrammeEndFrames_ = 0;
                clockLastRealCommonFrames_ = 0;
                clockAnchor100ns_ = resetPosition100ns_.load();
                clockProgrammeEnded_ = false;
            }
            starved = false;
        }
        const auto shouldPause = paused_.load();
        if (shouldPause && clientStarted) {
            client->Stop();
            clockRunning_ = false;
            clientStarted = false;
        }
        updateMediaClock();
        if (restartRequested_.load()) break;
        PublishRuntimeDiagnostics();
        if (exclusive_) {
            if (shouldPause) continue;
            if (!clientStarted && exclusiveBufferPrimed) {
                const auto startResult = startClient();
                if (SUCCEEDED(startResult)) clientStarted = true;
                else if (IsAudioDeviceLost(startResult)) {
                    RequestRestart("The exclusive WASAPI output device could not resume.");
                    break;
                }
                continue;
            }
            // Before Start, a control wakeup may prefill the empty endpoint.
            // Once running, only a real WASAPI callback grants another buffer.
            if (clientStarted && !deviceEvent) continue;
        }
        UINT32 padding = 0;
        // An exclusive event means one complete endpoint buffer is available.
        // GetCurrentPadding describes the buffer still owned by the endpoint and
        // must not be used as the shared-mode writable-frame gate here.
        if (!exclusive_) {
            const auto paddingResult = client->GetCurrentPadding(&padding);
            if (FAILED(paddingResult)) {
                if (IsAudioDeviceLost(paddingResult)) {
                    RequestRestart("The WASAPI output device stopped accepting audio.");
                    break;
                }
                continue;
            }
        }
        if (!exclusive_ && padding >= bufferFrames) {
            if (!shouldPause && !clientStarted) {
                const auto startResult = startClient();
                if (SUCCEEDED(startResult)) clientStarted = true;
                else if (IsAudioDeviceLost(startResult)) {
                    RequestRestart("The WASAPI output device could not start.");
                    break;
                }
            }
            continue;
        }
        if (!exclusive_ && clientStarted && !shouldPause && padding == 0 && endOfStream_.load()) {
            std::lock_guard queueLock(mutex_);
            const bool queueEmpty = bitstreamActive_ ? bitstreamQueuedBytes_ == 0 : queuedBytes_ == 0;
            if (queueEmpty) {
                std::lock_guard clockLock(clockMutex_);
                if (activeClockEpoch == clockEpoch_) {
                    playedMediaFrames_ = deviceSubmittedFrames;
                    pendingMediaFrames_ = 0;
                    clockSampleFrames_ = clockSubmittedFrames_ = deviceSubmittedFrames;
                    processingClock_.ConfirmPlayed(deviceSubmittedFrames);
                    clockPosition100ns_ = clockAnchor100ns_ +
                        static_cast<std::int64_t>(deviceSubmittedFrames * 10'000'000 / outputSampleRate_);
                    clockLimitPosition100ns_ = clockPosition100ns_;
                    clockSampleQpc100ns_ = QpcNow100ns();
                }
            }
        }
        const auto wantedFrames = exclusive_ ? bufferFrames : bufferFrames - padding;
        // Only PCM copies, graph pins and queue accounting need queue ownership.
        // DSP and analysis use this preallocated packet after releasing the lock.
        processingPacket.Reset();
        processingSubmission.Reset();
        std::unique_lock queueLock(mutex_);
        if (resetRequested_.load()) continue;
        const bool packetBypassed = !bitstreamActive_ && processingBypassRequested_;
        const auto copied = std::min<std::size_t>(static_cast<std::size_t>(wantedFrames) * outputBlockAlign_,
            bitstreamActive_ ? bitstreamQueuedBytes_ : queuedBytes_);
        const auto queuedFrames = static_cast<UINT32>(copied / outputBlockAlign_);
        std::size_t tailFrames = 0;
        if (!bitstreamActive_ && endOfStream_.load() && copied == queuedBytes_) {
            // The active graph is selected by real PCM below. Do not start its
            // tail early while a different graph still waits in the queue.
            const auto remainingFrames = wantedFrames - queuedFrames;
            tailFrames = std::min<std::size_t>(remainingFrames, QueuedProcessingTailFrames());
        }
        const auto mediaFrames = queuedFrames + static_cast<UINT32>(tailFrames);
        UINT32 renderedFrames = mediaFrames;
        if (renderedFrames == 0 && (!exclusive_ || !clientStarted || !deviceEvent)) {
            if (!shouldPause && clientStarted && hasSubmittedAudio_.load() && !endOfStream_.load() && padding == 0 && !starved) {
                ++underrunCount_;
                starved = true;
            }
            if (padding == 0 && runtimeState_ != nullptr) runtimeState_->ClearValues();
            if (runtimeState_ != nullptr)
                runtimeState_->underruns.store(underrunCount_.load(), std::memory_order_relaxed);
            UpdateProcessingDrained(padding == 0 && pendingMediaFrames_.load() == 0);
            if (endOfStream_.load()) {
                std::lock_guard clockLock(clockMutex_);
                if (activeClockEpoch == clockEpoch_) clockProgrammeEnded_ = true;
            }
            continue;
        }
        if (renderedFrames == 0) {
            if (hasSubmittedAudio_.load() && !endOfStream_.load() && !starved) ++underrunCount_;
            starved = true;
        } else {
            starved = false;
        }
        // Exclusive callbacks always accept a complete endpoint buffer. Only
        // genuine programme/DSP tail frames advance the media submission clock.
        if (exclusive_) renderedFrames = wantedFrames;
        BYTE* destination = nullptr;
        const auto bufferResult = renderer->GetBuffer(renderedFrames, &destination);
        if (FAILED(bufferResult)) {
            if (IsAudioDeviceLost(bufferResult))
                RequestRestart("The WASAPI output buffer was invalidated.");
            continue;
        }
        auto remaining = copied;
        auto* write = destination;
        bool boundariesValid = true;
        if (bitstreamActive_) {
            // Passthrough bytes remain opaque; no PCM DSP, master gain, audition,
            // analysis or peak stage may rewrite an IEC 61937 burst.
            while (remaining > 0 && !bitstreamQueue_.empty()) {
                auto& burst = bitstreamQueue_.front();
                if (burst.offset < burst.bytes.size()) {
                    const auto bytes = std::min(remaining, burst.bytes.size() - burst.offset);
                    std::memcpy(write, burst.bytes.data() + burst.offset, bytes);
                    burst.offset += bytes; write += bytes; remaining -= bytes;
                }
                if (burst.offset >= burst.bytes.size()) {
                    bitstreamQueue_.pop_front();
                    ++ptBurstsRendered_;
                }
            }
            bitstreamQueuedBytes_ -= copied;
            boundariesValid = processingSubmission.Append(queuedFrames, 0, true);
        } else {
            std::size_t pcmCopied = 0;
            while (remaining > 0 && !queue_.empty()) {
                auto& chunk = queue_.front();
                const auto silence = std::min(remaining, chunk.silenceBytes);
                if (silence > 0) {
                    std::memset(write, 0, silence);
                    boundariesValid = processingPacket.Append({}, 0, {},
                        static_cast<std::size_t>(write - destination) / outputBlockAlign_,
                        silence / outputBlockAlign_, 0, true) && boundariesValid;
                    chunk.silenceBytes -= silence; write += silence; remaining -= silence;
                }
                if (remaining > 0 && chunk.offset < chunk.bytes.size()) {
                    const auto bytes = std::min(remaining, chunk.bytes.size() - chunk.offset);
                    const auto frames = bytes / outputBlockAlign_;
                    std::memcpy(write, chunk.bytes.data() + chunk.offset, bytes);
                    boundariesValid = processingPacket.Append(chunk.processing,
                        chunk.processingSegment, chunk.output,
                        static_cast<std::size_t>(write - destination) / outputBlockAlign_, frames,
                        chunk.offset / outputBlockAlign_) && boundariesValid;
                    chunk.offset += bytes; write += bytes; remaining -= bytes;
                    pcmCopied += bytes;
                }
                if (chunk.silenceBytes == 0 && chunk.offset == chunk.bytes.size()) {
                    if (chunk.processingCounted) --processingQueuedChunks_;
                    CacheReusableBufferLocked(chunk.bytes);
                    queue_.pop_front();
                }
            }
            queuedBytes_ -= copied;
            residentBytes_ = pcmCopied >= residentBytes_ ? 0 : residentBytes_ - pcmCopied;
            UpdatePcmPressureLocked();
        }
        const bool packetEndsProgramme = endOfStream_.load() &&
            (bitstreamActive_ ? bitstreamQueuedBytes_ == 0 : queuedBytes_ == 0);
        // Only an enabled processing graph makes the packet a processing packet.
        // Ordinary PCM captures an empty graph, so raw range count must not be
        // used here: SetProcessingActive(true) clears MonitorSession audition
        // (HRTF preview) before the same packet's Prepare can consume it.
        queueLock.unlock();
        if (!bitstreamActive_) {
            processing_.SetBypassed(packetBypassed);
            boundariesValid = processing_.ProcessPacket(processingPacket, processingSubmission,
                destination, outputChannels_, outputBitsPerSample_, outputFloat_) && boundariesValid;
            if (tailFrames != 0) {
                const auto processedTail = processing_.ProcessTail(write, tailFrames,
                    outputChannels_, outputBitsPerSample_, outputFloat_);
                boundariesValid = processedTail == tailFrames &&
                    processingSubmission.Append(processedTail, processing_.ActiveLatencyFrames(), false) && boundariesValid;
                write += processedTail * outputBlockAlign_;
            }
            if (packetEndsProgramme) processing_.BeginTail();
        }
        const auto writtenBytes = static_cast<std::size_t>(write - destination);
        const auto submittedBytes = static_cast<std::size_t>(renderedFrames) * outputBlockAlign_;
        if (submittedBytes > writtenBytes)
            std::memset(destination + writtenBytes, 0, submittedBytes - writtenBytes);
        // Reset is allowed to abandon the copied packet while DSP is in flight.
        // Reacquire queue ownership only for bounded audition/analysis and the
        // successful device receipt. Reset uses the same queue -> clock order.
        queueLock.lock();
        bool packetCurrent = !resetRequested_.load();
        {
            std::lock_guard clockLock(clockMutex_);
            packetCurrent = packetCurrent && activeClockEpoch == clockEpoch_;
        }
        if (!packetCurrent) {
            renderer->ReleaseBuffer(renderedFrames, AUDCLNT_BUFFERFLAGS_SILENT);
            continue; // No graph, monitor, analyzer or clock receipt for old PCM.
        }
        if (!bitstreamActive_) {
            if (runtimeState_) {
                auto& monitor = runtimeState_->monitor;
                // Worker installation is pre-armed under mutex_. Recompute after
                // DSP while holding the lock; never publish the stale pre-DSP
                // snapshot if an install began in the unlocked interval.
                monitor.SetProcessingActive(MonitorDevicePipeline::ShouldGateMonitorAudition(
                    processingInstallPending_, processing_.PreparedEnabled(), processing_.ActiveEnabled(),
                    processingQueuedChunks_, processingPacket.HasEnabledGraph()));
                monitor.Prepare(destination, renderedFrames, outputBitsPerSample_, outputFloat_,
                    muted_.load() ? 0.f : volume_.load(), packetBypassed);
                runtimeState_->analyzer.Prepare(destination, renderedFrames, outputChannels_,
                    outputSampleRate_, outputBitsPerSample_, outputFloat_, monitor.Segment());
            }
            UpdatePeakLevels(destination, renderedFrames);
        }
        UINT64 anchorCandidate = 0;
        bool hasAnchorCandidate = false;
        if (!clockAnchorValid) {
            UINT64 devicePosition = 0;
            if (SUCCEEDED(clock->GetPosition(&devicePosition, nullptr))) {
                anchorCandidate = devicePosition + static_cast<UINT64>(
                    static_cast<long double>(padding) * clockFrequency / outputSampleRate_);
                hasAnchorCandidate = true;
            }
        }
        const auto releaseResult = renderer->ReleaseBuffer(renderedFrames, 0);
        const bool released = SUCCEEDED(releaseResult);
        if (runtimeState_ && !bitstreamActive_) {
            runtimeState_->monitor.Commit(released);
            runtimeState_->analyzer.Commit(released);
        }
        if (released) {
            if (exclusive_) exclusiveBufferPrimed = true;
            const auto anchorForLimit = (bitstreamActive_ && bitstreamPtsAnchored_)
                ? bitstreamPtsAnchor100ns_ : resetPosition100ns_.load();
            {
                std::lock_guard clockLock(clockMutex_);
                if (activeClockEpoch == clockEpoch_) {
                    boundariesValid = boundariesValid && processingSubmission.Commit(true, processingClock_,
                        deviceSubmittedFrames, clockProgrammeEndFrames_, clockLastRealCommonFrames_);
                    if (!clockAnchorValid && hasAnchorCandidate) {
                        clockAnchorDevicePosition = anchorCandidate;
                        clockAnchorValid = true;
                    }
                    deviceSubmittedFrames += mediaFrames;
                    clockSubmittedFrames_ = deviceSubmittedFrames;
                    clockAnchor100ns_ = anchorForLimit;
                    clockProgrammeEnded_ = endOfStream_.load() &&
                        (bitstreamActive_ ? bitstreamQueuedBytes_ == 0 : queuedBytes_ == 0);
                    pendingMediaFrames_ = deviceSubmittedFrames - (std::min)(deviceSubmittedFrames, playedMediaFrames_.load());
                    clockLimitPosition100ns_ = anchorForLimit +
                        static_cast<std::int64_t>(deviceSubmittedFrames * 10'000'000 / outputSampleRate_);
                }
            }
            if (!bitstreamActive_) PublishMonitorProcessing();
            UpdateProcessingDrained(mediaFrames == 0 && padding == 0 && pendingMediaFrames_.load() == 0);
            if (!boundariesValid)
                RequestRestart("The WASAPI processing clock exhausted its prepared boundary capacity.");
        } else {
            // DSP has advanced, but none of its unaccepted state is an actual
            // receipt. Restart abandons it; the previous runtime snapshot stays.
            RequestRestart("The WASAPI output device rejected a rendered audio buffer.");
        }
        queueLock.unlock();
        if (released && !shouldPause && !clientStarted && !restartRequested_.load()) {
            const auto startResult = startClient();
            if (SUCCEEDED(startResult)) clientStarted = true;
            else if (IsAudioDeviceLost(startResult))
                RequestRestart("The WASAPI output device could not start after buffering audio.");
        }
        if (restartRequested_.load()) break;
        PublishRuntimeDiagnostics();
    }
    if (clientStarted) client->Stop();
    client->Reset();
    renderer.Reset(); clock.Reset(); client.Reset(); device.Reset(); enumerator.Reset();
    running_ = false;
}
