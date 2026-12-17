#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "3FP/Api/FFF.Player.Api.h"
#include "3FP/Spatial/SpatialTypes.h"

#if FFF_WITH_LIBIAMF
#include "IAMF_decoder.h"
#endif

struct AVFrame;
struct AVFormatContext;

// Per-audio-element view of an open IAMF stream. The kernel uses this for the
// authoring surface (element list + gain trim); it is plain data so the header
// stays usable in builds without libiamf.
struct IamfElementInfo {
    std::uint32_t id = 0;
    std::uint32_t type = 0;
    std::uint32_t channels = 0;
    float minGainDb = 0.0f;
    float maxGainDb = 0.0f;
    float gainDb = 0.0f;
};

// One mix presentation advertised by the IAMF stream. `elementCount` is the
// number of audio-element entries in that presentation; selection is by a
// 64-bit identifier in the bitstream but the decoder tooling and the fixtures
// in this repo keep it in the low 32 bits.
struct IamfPresentationInfo {
    std::uint32_t id = 0;
    std::uint32_t elementCount = 0;
    bool active = false;
};

// Loudness the IAMF bitstream declares for a sub-mix of the active mix
// presentation. These are metadata figures (LoudnessInfo), not measurements:
// `declared` is false when the stream carries no entry, and callers must show
// that as "not declared" rather than as a real 0 LUFS.
struct IamfLoudness {
    bool declared = false;
    bool hasTruePeak = false;
    std::uint32_t mixPresentationId = 0;
    std::uint32_t subMixIndex = 0;
    float integratedLkfs = 0.0f;
    float digitalPeakDbfs = 0.0f;
    float truePeakDbfs = 0.0f;
    std::uint32_t loudnessRange = 0;
};

// IAMF (Immersive Audio Model and Formats) decoding, via the Alliance for Open
// Media reference library `libiamf`.
//
// Why not FFmpeg: libavformat splits one IAMF audio element into several
// *dependent* elementary streams and libavcodec has no iamf decoder, so the step
// that turns those substreams into a target layout lives inside the ffmpeg CLI's
// filter graph and is not reachable through the libraries. Tellingly, the CLI
// reaches "7.1.4" by running an ordinary channel remap: measured on
// live_7_1_4.iamf, `ffmpeg -ac 12` yields 12 channels of which only **2 carry
// signal** -- the other ten are silent. libiamf renders the same file with 11 of
// 12 channels carrying signal. Only libiamf actually decodes IAMF.
//
// The wrapper is deliberately small: open, configure from the container's
// descriptor bytes, then push access units and receive interleaved PCM, which is
// wrapped into an AVFrame so the existing renderer path (peak metering, seek
// anchoring, WASAPI downmix) keeps working unchanged.
class IamfAudioDecoder {
public:
    IamfAudioDecoder();
    ~IamfAudioDecoder();
    IamfAudioDecoder(const IamfAudioDecoder&) = delete;
    IamfAudioDecoder& operator=(const IamfAudioDecoder&) = delete;

    /// True when the build linked libiamf. When false, callers must keep using
    /// the FFmpeg path; every other method then fails cleanly.
    static bool Available() noexcept;

    /// Channels the content declares, from libiamf's per-element detail (0 = unknown).
    /// Distinct from Channels(), which is the render target we asked for. Must be read on
    /// every configure path -- it was once only read in Open(), so file playback through
    /// RestartFile() reported 0.
    /// Takes the element array rather than IAMF_StreamInfo so this header stays free of
    /// libiamf types (it must compile in builds without libiamf).
    static int ContentChannelsFromElements(
        const void* elements, std::uint32_t count) noexcept;

    /// Opens a decoder and configures it from the whole IAMF bitstream prefix.
    /// `soundSystem` is the caller's rendering target (0..14, -1 = leave default).
    /// Returns false and fills `error` when libiamf cannot handle this file, which
    /// happens for real content (unimplemented FLAC carriage, some HOA layouts);
    /// the caller is expected to fall back to FFmpeg rather than fail the track.
    bool Open(const std::uint8_t* data, std::size_t size, int soundSystem,
        std::string& error);

    /// Pushes one access unit (a packet's payload) and, for every frame libiamf
    /// produces, hands a packed AVFrame to `sink`. Returns false on a hard error.
    /// `position100ns` is attached to each produced frame.
    bool Decode(const std::uint8_t* data, std::size_t size, std::int64_t position100ns,
        const std::function<void(AVFrame*)>& sink, std::string& error);

    /// Drives the decoder from the raw OBU stream of a file, producing roughly
    /// `framesWanted` frames per call and remembering where it stopped.
    ///
    /// This exists because FFmpeg's IAMF demuxer hands out **one packet per
    /// substream**, while libiamf expects a whole access unit -- every substream's
    /// OBUs together. Feeding it per-substream packets makes it reject the frames
    /// ("Substream ID N already has an audio frame OBU"). Streaming the raw OBUs is
    /// what its own reference tool does and the only arrangement in which the
    /// substreams reassemble.
    ///
    /// Deliberately incremental: the corpus contains a 328 MB fixture, so decoding
    /// a whole file up front is not an option.
    bool OpenFile(const std::string& pathUtf8, std::string& error);
    /// Reads stream descriptors and lists/selects presentations before any PCM.
    /// Uses the file cancellation probe and preserves buffered access units. Returns
    /// true only once configured; an oversized descriptor prefix fails with an
    /// explicit bounded-work error and leaves the decoder open for a later retry.
    bool ConfigureFile(std::string& error);
    /// Optional cancellation probe, called on the thread driving PumpFile. Install
    /// or clear it on that same thread; the probe may read an atomic cancellation
    /// flag owned by another thread. It survives file restarts; pass {} to release
    /// captured state when the scan ends. It must not throw or re-enter the decoder.
    void SetFileCancellationProbe(std::function<bool()> probe) {
        fileCancellationProbe_ = std::move(probe);
    }
    /// Produces up to `maxFrames` frames, appending (frame, position100ns) pairs to
    /// `out`. `atEnd` is set once the file and the decoder's delay line are drained.
    /// Cancellation returns false with `atEnd` false; any frames already in `out`
    /// remain owned by the caller, as on other decoding errors. A call also yields
    /// successfully with `atEnd` false after a bounded amount of decoder work; all
    /// file cursors and decoder delay state remain in place for the next call.
    bool PumpFile(std::size_t maxFrames,
        std::vector<std::pair<AVFrame*, std::int64_t>>& out, bool& atEnd,
        std::string& error);
    /// Restarts the stream from the beginning (seeking is done by re-decoding,
    /// because the decoder has no random-access entry point).
    bool RestartFile(std::string& error);

    /// Restarts the stream and labels the frames it produces as starting at
    /// `position100ns` in the file. The decoder replays from byte 0, so it decodes and
    /// discards the real source samples before this position. The first frame returned
    /// therefore contains the target samples; a seek never relabels file byte 0 as the
    /// target. Pass 0 to anchor at the start.
    bool RestartFileAt(std::int64_t position100ns, std::string& error);

    /// Flushes any delayed output (libiamf synthesises tail frames).
    bool Flush(const std::function<void(AVFrame*)>& sink, std::string& error);

    int Channels() const noexcept { return channels_; }
    /// Channels the *content* declares, which can be fewer than Channels().
    /// The render target is fixed at 7.1.4; when the content is smaller, libiamf fills the
    /// speakers it does not have with digital silence (verified against iamfdec: 7.1 leaves
    /// 4 silent, 7.1.2 leaves 2, 7.1.4 leaves none). So the two numbers answer different
    /// questions -- "what are we rendering into" versus "what is actually in the file" --
    /// and the UI should show the content, not the target. 0 when libiamf did not report
    /// per-element information.
    int ContentChannels() const noexcept { return contentChannels_; }
    int SampleRate() const noexcept { return sampleRate_; }
    int BitDepth() const noexcept { return bitDepth_; }
    /// True when libiamf has produced source PCM, including samples discarded while
    /// replaying the prefix for a seek. This distinguishes an EOF seek from a stream
    /// that configured successfully but never decoded any audio.
    bool ProducedAnyAudio() const noexcept { return producedAnyAudio_; }
    /// The sound system actually in effect, for diagnostics.
    int SoundSystem() const noexcept { return soundSystem_; }

    /// Audio elements reported by libiamf after configuration. This is the
    /// authoring surface: one row per IAMF audio element, with the gain range the
    /// mix presentation allows. Empty when the stream reported no elements.
    std::uint32_t ElementCount() const noexcept {
        return static_cast<std::uint32_t>(elements_.size());
    }
    bool GetElementInfo(std::uint32_t index, IamfElementInfo& out) const noexcept;
    /// Applies a per-element gain offset in dB. Returns false when the element is
    /// unknown, the value is outside its declared range, or libiamf rejects it.
    bool SetElementGain(std::uint32_t elementId, float gainDb) noexcept;
    bool GetElementGain(std::uint32_t elementId, float& gainDb) const noexcept;

    /// Loudness metadata declared for sub-mix 0 of the active presentation.
    /// Captured once at configure time, so it is valid for the whole track.
    const IamfLoudness& Loudness() const noexcept { return loudness_; }

    /// Mix presentations advertised by the stream. Empty until the decoder has
    /// consumed the descriptor OBUs.
    std::uint32_t PresentationCount() const noexcept {
        return static_cast<std::uint32_t>(presentations_.size());
    }
    bool GetPresentationInfo(std::uint32_t index, IamfPresentationInfo& out) const noexcept;
    std::uint32_t ActivePresentationId() const noexcept { return activePresentationId_; }
    /// Selects a mix presentation. If the decoder is not configured yet the id is
    /// remembered and applied as soon as the descriptor arrives. Returns false
    /// when the id is not advertised by the stream or libiamf rejects it.
    bool SetPresentation(std::uint32_t id) noexcept;

    /// Optional per-element spatial sink. Each source access unit produces a
    /// SpatialFrame independently of delayed post-process AVFrame output. It carries
    /// the reconstructed IAMF audio elements
    /// (bed / HOA / object) before libiamf's renderer and mixer. The PCM
    /// pointers are valid only for the duration of the callback; copy anything
    /// that must outlive it. The normal AVFrame output still runs, so callers
    /// must choose one path rather than mixing both.
    using SpatialFrameSink =
        std::function<void(const FFFPlayer::Spatial::SpatialFrame&)>;
    void SetSpatialFrameSink(SpatialFrameSink sink) { spatialSink_ = std::move(sink); }
    bool HasSpatialFrameSink() const noexcept { return static_cast<bool>(spatialSink_); }

private:
#if defined(FFF_SECURITY_REGRESSION_TESTS)
    friend struct PlayerSecurityRegression;
#endif

    // Bounds one PumpFile invocation without changing persistent decoder state.
    // Input is counted as bytes offered to libiamf (including configure retries).
    struct FilePumpBudget final {
        static constexpr std::size_t MaxDecoderCalls = 64;
        static constexpr std::size_t MaxInputBytes = 256u * 1024u;

        std::size_t decoderCalls = 0;
        std::size_t inputBytes = 0;

        constexpr std::size_t RemainingInputBytes() const noexcept {
            return inputBytes < MaxInputBytes ? MaxInputBytes - inputBytes : 0;
        }
        constexpr std::size_t LimitInput(const std::size_t requested) const noexcept {
            const auto remaining = RemainingInputBytes();
            return requested < remaining ? requested : remaining;
        }
        constexpr bool Exhausted() const noexcept {
            return decoderCalls >= MaxDecoderCalls || inputBytes >= MaxInputBytes;
        }
        constexpr bool TryBeginCall(const std::size_t bytes) noexcept {
            if (decoderCalls >= MaxDecoderCalls || bytes > RemainingInputBytes())
                return false;
            ++decoderCalls;
            inputBytes += bytes;
            return true;
        }
    };

    /// Wraps `producedSamples` of interleaved S16 PCM from pcm_ into an AVFrame
    /// and hands it to `sink`. Shared by Decode and the flush path.
    bool Deliver(int producedSamples, std::int64_t pts100ns,
        const std::function<void(AVFrame*)>& sink, std::string& error);
    bool Receive(bool draining, const std::function<void(AVFrame*)>& sink,
        std::string& error);
    /// Allocates a frame, copies the freshly decoded PCM into it and appends it.
    bool AppendFrame(int samples, std::int64_t position100ns, std::uint32_t skipSamples,
        std::vector<std::pair<AVFrame*, std::int64_t>>& out, std::string& error);
    void TrimTapPrefix(std::uint32_t samples) noexcept;
    /// Advances the sliding buffer past `bytes` already consumed by libiamf.
    void Consume(std::uint32_t bytes);
    /// Copies element ids/types/channels and the gain range from libiamf's
    /// IAMF_StreamInfo. Kept as a void* so this header needs no libiamf types.
    void CaptureElementInfo(const void* streamInfo) noexcept;
    /// Copies the presentation list and the stream's current selection. Pending
    /// selections are applied separately so failures reach the caller.
    void CapturePresentations(const void* streamInfo) noexcept;
    /// Applies pendingPresentationId_ once the decoder is configured and
    /// refreshes the element gain ranges / loudness for that presentation.
    bool ApplyPendingPresentation(std::string& error) noexcept;
    bool ApplyPresentation(std::uint32_t id) noexcept;
    /// Copies the declared loudness metadata of sub-mix 0 from the active
    /// presentation. Must run after libiamf has configured the presentation.
    void CaptureLoudness() noexcept;
    void Close() noexcept;

#if FFF_WITH_LIBIAMF
    static void ElementTapThunk(void* user, const iamf_element_tap_info_t* info) noexcept;
    void OnElementTap(const iamf_element_tap_info_t& info);
#endif
    void BeginTapFrame() noexcept;
    void EmitSpatialFrame(std::int64_t pts100ns, std::uint32_t frameCount = 0,
        bool decoderDrain = false);
    void EmitFileSpatialFrame(std::uint32_t frameCount, bool decoderDrain = false);

    struct TapElementData {
        std::uint32_t id = 0;
        std::uint32_t type = 0;
        std::uint32_t channels = 0;
        std::uint32_t frames = 0;
        std::uint32_t layout = 0;
        std::uint32_t numObjects = 0;
        float position[3]{};
        float gainDb = 0.0f;
        bool authoredGainComplete = false;
        std::vector<float> pcm;
        std::vector<const float*> planes;
    };
    std::vector<TapElementData> tapElements_;
    std::uint32_t tapFrames_ = 0;
    std::uint32_t tapSampleRate_ = 0;
    std::uint32_t tapChannels_ = 0;
    SpatialFrameSink spatialSink_;

    void* handle_ = nullptr;
    // Interleaved output buffer, sized from libiamf's own max_frame_size.
    std::vector<std::uint8_t> pcm_;
    int channels_ = 0;
    // Channels the content declares; may be fewer than channels_ (see ContentChannels).
    int contentChannels_ = 0;
    int sampleRate_ = 0;
    int bitDepth_ = 0;
    int soundSystem_ = -1;
    bool configured_ = false;
    std::vector<IamfElementInfo> elements_;
    std::vector<IamfPresentationInfo> presentations_;
    std::uint32_t activePresentationId_ = 0;
    std::uint32_t pendingPresentationId_ = 0;
    bool pendingPresentationValid_ = false; // presentation id 0 is valid
    IamfLoudness loudness_;
    AVFrame* frame_ = nullptr;

    // ── Streaming file state (OpenFile / PumpFile / RestartFile) ──
    std::function<bool()> fileCancellationProbe_;
    std::string filePath_;
    void* file_ = nullptr;             // HANDLE; void* keeps windows.h out of the header
    std::vector<std::uint8_t> block_;  // sliding OBU buffer
    std::size_t used_ = 0;             // read cursor into block_
    std::size_t filled_ = 0;           // bytes of block_ holding valid data
    bool fileEnd_ = false;             // the file has been read to the end
    bool endOfStream_ = false;         // the delay line has been drained too
    std::int64_t nextPosition100ns_ = 0;
    // The source tap precedes renderer/limiter delay. Count its trimmed samples
    // separately and rescale the total, so rounding never accumulates per AU.
    std::int64_t sourceTimelineBase100ns_ = 0;
    std::int64_t sourceTimelineFrames_ = 0;
    std::uint32_t sourceTimelineRate_ = 0;
    // File position that a restarted stream's zero corresponds to; see RestartFileAt.
    std::int64_t seekBase100ns_ = 0;
    // A restart used for a seek replays the source from zero and trims this real
    // timeline prefix before exposing either tap or final PCM output.
    std::int64_t seekTrimTarget100ns_ = 0;
    bool hasSeekTrimTarget_ = false;
    bool producedAnyAudio_ = false;
    // Consecutive decode calls that neither produced nor consumed anything.
    int stalledRounds_ = 0;
};
