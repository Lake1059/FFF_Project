#include "pch.h"
#include "3FP/Audio/IamfAudioDecoder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libavutil/channel_layout.h>
}

#if FFF_WITH_LIBIAMF
#include "IAMF_decoder.h"
#endif

using namespace FFFPlayer;

namespace {
// libiamf consumes the bitstream in fixed-size blocks and expects the caller to
// slide unconsumed bytes forward; this matches its own reference tool
// (libiamf/code/test/tools/iamfdec/src/test_iamfdec.c). The exact size is not
// semantically important, only that it is large enough for one access unit.
constexpr std::size_t PreferredBlockSize = 960 * 6 * 2 * 16;
constexpr std::int64_t TicksPerSecond = 10'000'000;

// Map our sound-system index onto the library enum. Kept explicit rather than a
// static_cast: the two orders are only coincidentally equal today.
#if FFF_WITH_LIBIAMF
IAMF_SoundSystem ToSoundSystem(const int index) {
    switch (index) {
        case 0: return SOUND_SYSTEM_A;
        case 1: return SOUND_SYSTEM_B;
        case 2: return SOUND_SYSTEM_C;
        case 3: return SOUND_SYSTEM_D;
        case 4: return SOUND_SYSTEM_E;
        case 5: return SOUND_SYSTEM_F;
        case 6: return SOUND_SYSTEM_G;
        case 7: return SOUND_SYSTEM_H;
        case 8: return SOUND_SYSTEM_I;
        case 9: return SOUND_SYSTEM_J;
        case 10: return SOUND_SYSTEM_EXT_712;
        case 11: return SOUND_SYSTEM_EXT_312;
        case 12: return SOUND_SYSTEM_MONO;
        case 13: return SOUND_SYSTEM_EXT_916;
        case 14: return SOUND_SYSTEM_EXT_7154;
        default: return SOUND_SYSTEM_INVALID;
    }
}
#endif

// Channel count per sound system. IAMF_StreamInfo does NOT report the output
// channel count -- only max_frame_size -- so this is the authoritative table.
// The values were measured by decoding live_7_1_4.iamf with libiamf's own
// iamfdec.exe for every `-s` value and reading the WAV header; they are not
// derived from the "Upper+Middle+Bottom" notation, which would predict 22 for
// system H where the library actually emits 24.
int ChannelsForSoundSystem(const int index) {
    switch (index) {
        case 0: return 2;
        case 1: return 6;
        case 2: return 8;
        case 3: return 10;
        case 4: return 11;
        case 5: return 12;
        case 6: return 14;
        case 7: return 24;
        case 8: return 8;
        case 9: return 12;
        case 10: return 10;
        case 11: return 6;
        case 12: return 1;
        case 13: return 16;
        case 14: return 16;
        default: return 0;
    }
}

// Sound system whose channel count best matches a wanted number of channels.
// Used to translate a channel target into the enumeration libiamf wants. Ties
// keep the smaller system so a 12-channel request does not silently become 24.
int SoundSystemForChannels(const int wanted) {
    int best = 0;
    int bestChannels = ChannelsForSoundSystem(0);
    for (int index = 1; index <= 14; ++index) {
        const auto channels = ChannelsForSoundSystem(index);
        if (channels == 0) continue;
        if (std::abs(channels - wanted) < std::abs(bestChannels - wanted)) {
            best = index;
            bestChannels = channels;
        }
    }
    return best;
}

// libiamf's channel order is NOT the order FFmpeg and Windows use for the same
// layout, so the interleaved PCM has to be permuted before it is handed on.
//
// Ground truth is the bed-order probe in
// an out-of-tree fixture set rendered from bed material, which muxed fixtures
// whose tracks are pairwise decorrelated (max |corr| 0.0141) and compared each
// rendered channel against the source identity. It resolves to the same swap for
// every layout that has both side and back speakers:
//
//   7.1.4 (12ch)  out[k] <- src[0,1,2,3,6,7,4,5,8,9,10,11]
//   7.1.2 (10ch)  out[k] <- src[0,1,2,3,6,7,4,5,8,9]
//   7.1   ( 8ch)  out[k] <- src[0,1,2,3,6,7,4,5]
//
// i.e. slots 4..7 hold (back L, back R, side L, side R) in libiamf's output and
// (side L, side R, back L, back R) in the consumer's, so 4<->6 and 5<->7 have to
// be exchanged. Getting this wrong silences nothing -- it puts side content on
// the back speakers and back content on the side speakers, which is invisible on
// a stereo device and obvious on a real 7.1.4 setup.
//
// Only layouts that actually carry both pairs are affected. Mono, stereo, 5.1,
// 5.1.4, HOA and the extended systems keep their order, which is what the
// untouched slots in the mappings above already show.
//
// Note the distinction that makes this easy to get wrong: the container's declared
// layer order and libiamf's decoder output are NOT the same thing. `ffprobe` on
// p_A.mp4 reports the layer as FL+FR+SL+SR+BL+BR+TFL+TFR+TBL+TBR+FC+LFE, which would
// suggest a much larger permutation, but that describes how the IAMF layer is written,
// not what the decoder hands back -- and FFmpeg itself renders that file as plain
// stereo, so its metadata is no guide to the decoded order. The mapping here is anchored
// to the decoder output (-s9 SOURCE) that this wrapper actually receives.
constexpr bool NeedsSideBackSwap(const int channels) noexcept {
    return channels == 8 || channels == 10 || channels == 12;
}

// Rearranges interleaved PCM from libiamf order into the order the declared
// layout implies. No-op for layouts without a side/back pair.
void ReorderFromIamfToChannelLayout(std::uint8_t* const interleaved,
    const std::size_t sampleCount, const int channels, const std::size_t bytesPerSample) noexcept {
    if (!NeedsSideBackSwap(channels)) return;
    const auto frameBytes = static_cast<std::size_t>(channels) * bytesPerSample;
    std::array<std::uint8_t, 64> scratch{};
    for (std::size_t sample = 0; sample < sampleCount; ++sample) {
        auto* const base = interleaved + sample * frameBytes;
        for (int pair = 0; pair < 2; ++pair) {
            auto* const a = base + static_cast<std::size_t>(4 + pair) * bytesPerSample;
            auto* const b = base + static_cast<std::size_t>(6 + pair) * bytesPerSample;
            std::memcpy(scratch.data(), a, bytesPerSample);
            std::memcpy(a, b, bytesPerSample);
            std::memcpy(b, scratch.data(), bytesPerSample);
        }
    }
}

// Layout to render when the caller expresses no preference.
//
// IAMF mix presentations are authored against a target speaker layout, and the
// fixtures here overwhelmingly target 7.1.4. Rendering that and letting the
// WASAPI resampler fold down to whatever the device has keeps full quality on a
// multichannel system and loses nothing on stereo, whereas asking libiamf for
// stereo up front would throw the spatial content away irrecoverably.
constexpr int DefaultSoundSystemIndex = 5;   // F (3+7+0) = 12 channels = 7.1.4

#if FFF_WITH_LIBIAMF
Spatial::ElementType ToSpatialElementType(const std::uint32_t type) noexcept {
    switch (type) {
        case AUDIO_ELEMENT_SCENE_BASED: return Spatial::ElementType::Hoa;
        case AUDIO_ELEMENT_OBJECT_BASED: return Spatial::ElementType::Object;
        case AUDIO_ELEMENT_CHANNEL_BASED:
        default: return Spatial::ElementType::Bed;
    }
}

Spatial::LayoutId LayoutIdFromChannels(const std::uint32_t channels) noexcept {
    switch (channels) {
        case 1: return Spatial::LayoutId::Mono;
        case 2: return Spatial::LayoutId::Stereo;
        case 6: return Spatial::LayoutId::Layout5_1;
        case 8: return Spatial::LayoutId::Layout7_1;
        case 10: return Spatial::LayoutId::Layout5_1_4;
        case 12: return Spatial::LayoutId::Layout7_1_4;
        default: return Spatial::LayoutId::Custom;
    }
}

Spatial::LayoutId ToSpatialLayout(const std::uint32_t layout,
    const std::uint32_t channels) noexcept {
    switch (layout) {
        case IA_CHANNEL_LAYOUT_MONO: return Spatial::LayoutId::Mono;
        case IA_CHANNEL_LAYOUT_STEREO: return Spatial::LayoutId::Stereo;
        case IA_CHANNEL_LAYOUT_510: return Spatial::LayoutId::Layout5_1;
        case IA_CHANNEL_LAYOUT_512: return Spatial::LayoutId::Layout5_1_2;
        case IA_CHANNEL_LAYOUT_514: return Spatial::LayoutId::Layout5_1_4;
        case IA_CHANNEL_LAYOUT_710: return Spatial::LayoutId::Layout7_1;
        case IA_CHANNEL_LAYOUT_712: return Spatial::LayoutId::Layout7_1_2;
        case IA_CHANNEL_LAYOUT_714: return Spatial::LayoutId::Layout7_1_4;
        case IA_CHANNEL_LAYOUT_312: return Spatial::LayoutId::Custom;
        case IA_CHANNEL_LAYOUT_BINAURAL: return Spatial::LayoutId::Custom;
        default: return LayoutIdFromChannels(channels);
    }
}

std::uint32_t HoaOrderFromChannels(const std::uint32_t channels) noexcept {
    std::uint32_t order = 0;
    while ((order + 1) * (order + 1) < channels) ++order;
    return order;
}
#endif

} // namespace

#if FFF_WITH_LIBIAMF
// Override the default logger from the static IAMF libraries.
extern "C" void log_impl(const char*, int, const char*, const char*, int, const char*, ...) noexcept {}
#endif

IamfAudioDecoder::IamfAudioDecoder() = default;

IamfAudioDecoder::~IamfAudioDecoder() {
    Close();
}

bool IamfAudioDecoder::Available() noexcept {
#if FFF_WITH_LIBIAMF
    return true;
#else
    return false;
#endif
}

// Channels the content declares, from libiamf's per-element detail. The bed element is the
// one whose channel count describes the sound field; a scene/HOA element reports the
// channels its objects render into, so the largest is taken and a bed+scene mix reports the
// bed. Returns 0 when libiamf offers no element detail, which callers treat as "unknown"
// rather than "silent".
//
// ⚠ Read this on **every** configure path. It was originally read only in Open(), the
// in-memory entry point, while real files go through RestartFile() -- so the value stayed 0
// for every file and the UI had nothing to show.
int IamfAudioDecoder::ContentChannelsFromElements(
    const void* elements, const std::uint32_t count) noexcept {
#if FFF_WITH_LIBIAMF
    if (elements == nullptr || count == 0) return 0;
    const auto* list = static_cast<const iamf_audio_element_info_t*>(elements);
    // Every element in a presentation contributes its own channels to the
    // reconstructed content. Taking the maximum here under-reported a two-bed
    // presentation (2.0 + mono) as two channels and made the scene snapshot
    // claim the file had no multichannel content.
    int channels = 0;
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto elementChannels = static_cast<int>(list[index].num_channels);
        if (elementChannels <= 0) continue;
        if (channels > 64 - elementChannels) return 64;
        channels += elementChannels;
    }
    return channels;
#else
    (void)elements;
    (void)count;
    return 0;
#endif
}

void IamfAudioDecoder::CaptureElementInfo(const void* streamInfo) noexcept {
    elements_.clear();
#if FFF_WITH_LIBIAMF
    if (streamInfo == nullptr) return;
    const auto* info = static_cast<const IAMF_StreamInfo*>(streamInfo);
    const auto& stream = info->iamf_stream_info;
    if (stream.audio_elements == nullptr || stream.audio_element_count == 0) return;
    const iamf_mix_presentation_info_t* activeMix = nullptr;
    if (stream.mix_presentations != nullptr && stream.mix_presentation_count > 0) {
        activeMix = &stream.mix_presentations[0];
        for (std::uint32_t index = 0; index < stream.mix_presentation_count; ++index) {
            if (stream.mix_presentations[index].id == activePresentationId_) {
                activeMix = &stream.mix_presentations[index];
                break;
            }
        }
    }
    for (std::uint32_t index = 0; index < stream.audio_element_count; ++index) {
        const auto& source = stream.audio_elements[index];
        IamfElementInfo element{};
        element.id = source.element_id;
        element.type = static_cast<std::uint32_t>(source.element_type);
        element.channels = source.num_channels;
        // The gain range lives on the selected mix presentation's element entry,
        // not on the element descriptor. A stream with several presentations can
        // therefore expose a different range after a selection.
        if (activeMix != nullptr && activeMix->elements != nullptr) {
            for (std::uint32_t presentation = 0; presentation < activeMix->num_audio_elements; ++presentation) {
                const auto& item = activeMix->elements[presentation];
                if (item.eid != element.id || item.gain_offset_range == nullptr) continue;
                element.minGainDb = item.gain_offset_range->min;
                element.maxGainDb = item.gain_offset_range->max;
                break;
            }
        }
        elements_.push_back(element);
    }
#else
    (void)streamInfo;
#endif
}

void IamfAudioDecoder::CapturePresentations(const void* streamInfo) noexcept {
    presentations_.clear();
#if FFF_WITH_LIBIAMF
    if (streamInfo == nullptr) return;
    const auto* info = static_cast<const IAMF_StreamInfo*>(streamInfo);
    const auto& stream = info->iamf_stream_info;
    if (stream.mix_presentations == nullptr || stream.mix_presentation_count == 0) return;
    for (std::uint32_t index = 0; index < stream.mix_presentation_count; ++index) {
        IamfPresentationInfo presentation;
        presentation.id = stream.mix_presentations[index].id;
        presentation.elementCount = stream.mix_presentations[index].num_audio_elements;
        presentations_.push_back(presentation);
    }
    // Capture the decoder's actual selection first. ApplyPendingPresentation
    // then applies an explicit request (including id 0) and reports any failure.
    const auto current = IAMF_decoder_get_mix_presentation_id(
        static_cast<IAMF_DecoderHandle>(handle_));
    activePresentationId_ = current >= 0
        ? static_cast<std::uint32_t>(current) : presentations_.front().id;
    for (auto& presentation : presentations_)
        presentation.active = presentation.id == activePresentationId_;
#else
    (void)streamInfo;
#endif
}

bool IamfAudioDecoder::ApplyPresentation(const std::uint32_t id) noexcept {
#if FFF_WITH_LIBIAMF
    if (handle_ == nullptr || !configured_) {
        pendingPresentationId_ = id;
        pendingPresentationValid_ = true;
        return true;
    }
    const auto found = std::find_if(presentations_.begin(), presentations_.end(),
        [id](const IamfPresentationInfo& item) { return item.id == id; });
    if (found == presentations_.end()) return false;
    if (IAMF_decoder_set_mix_presentation_id(
            static_cast<IAMF_DecoderHandle>(handle_), id) != IAMF_OK) return false;
    activePresentationId_ = id;
    for (auto& presentation : presentations_) presentation.active = presentation.id == id;
    if (auto* info = IAMF_decoder_get_stream_info(
            static_cast<IAMF_DecoderHandle>(handle_)); info != nullptr) {
        CaptureElementInfo(info);
        IAMF_decoder_free_stream_info(info);
    }
    CaptureLoudness();
    return true;
#else
    (void)id;
    return false;
#endif
}

bool IamfAudioDecoder::ApplyPendingPresentation(std::string& error) noexcept {
    if (!pendingPresentationValid_) return true;
    if (!ApplyPresentation(pendingPresentationId_)) {
        error = "libiamf rejected the requested mix presentation " +
            std::to_string(pendingPresentationId_) + " (" +
            std::to_string(presentations_.size()) + " advertised).";
        return false;
    }
    pendingPresentationValid_ = false;
    return true;
}

bool IamfAudioDecoder::GetPresentationInfo(const std::uint32_t index,
    IamfPresentationInfo& out) const noexcept {
    if (index >= presentations_.size()) return false;
    out = presentations_[index];
    return true;
}

bool IamfAudioDecoder::SetPresentation(const std::uint32_t id) noexcept {
    if (!ApplyPresentation(id)) return false;
    if (configured_) pendingPresentationValid_ = false;
    return true;
}

void IamfAudioDecoder::CaptureLoudness() noexcept {
    loudness_ = {};
#if FFF_WITH_LIBIAMF
    if (handle_ == nullptr) return;
    iamf_mix_loudness_info_t info{};
    info.size = sizeof(info);
    if (IAMF_decoder_get_mix_loudness(static_cast<IAMF_DecoderHandle>(handle_), 0,
            &info) != IAMF_OK) return;
    loudness_.declared = info.has_loudness != 0;
    loudness_.hasTruePeak = info.has_true_peak != 0;
    loudness_.mixPresentationId = info.mix_presentation_id;
    loudness_.subMixIndex = info.sub_mix_index;
    loudness_.integratedLkfs = info.integrated_loudness_lkfs;
    loudness_.digitalPeakDbfs = info.digital_peak_dbfs;
    loudness_.truePeakDbfs = info.true_peak_dbfs;
    loudness_.loudnessRange = info.loudness_range;
#endif
}

bool IamfAudioDecoder::GetElementInfo(const std::uint32_t index, IamfElementInfo& out) const noexcept {
    if (index >= elements_.size()) return false;
    out = elements_[index];
    return true;
}

#if FFF_WITH_LIBIAMF
void IamfAudioDecoder::ElementTapThunk(void* user, const iamf_element_tap_info_t* info) noexcept {
    if (user == nullptr || info == nullptr) return;
    static_cast<IamfAudioDecoder*>(user)->OnElementTap(*info);
}
#endif

void IamfAudioDecoder::BeginTapFrame() noexcept {
    tapElements_.clear();
    tapFrames_ = 0;
    tapSampleRate_ = 0;
    tapChannels_ = 0;
}

#if FFF_WITH_LIBIAMF
void IamfAudioDecoder::OnElementTap(const iamf_element_tap_info_t& info) {
    if (info.planar == nullptr || info.num_channels == 0 ||
        info.num_samples_per_channel == 0) {
        return;
    }
    const auto skip = (std::min)(info.second_skip, info.num_samples_per_channel);
    const auto remaining = info.num_samples_per_channel - skip;
    const auto padding = (std::min)(info.second_padding, remaining);
    const auto frames = remaining - padding;
    if (frames == 0) return;
    // Version 2 provides the complete authored element + sub-mix envelope.
    // Its indices match the original PCM, including the discarded prefix.
    const bool authoredGainComplete = info.version >= 2 &&
        info.size >= sizeof(iamf_element_tap_info_t) &&
        info.authored_gain_complete != 0 &&
        info.authored_gain_linear != nullptr &&
        info.authored_gain_num_samples >= info.num_samples_per_channel &&
        std::all_of(info.authored_gain_linear + skip,
            info.authored_gain_linear + skip + frames,
            [](float gain) { return std::isfinite(gain) && gain >= 0.0f; });
    // Stream info reports num_channels=0 for some IPCM configurations even
    // though the reconstructed element has real PCM. The tap is the reliable
    // source for the content channel count in that case.
    if (tapChannels_ <= 64 - info.num_channels) tapChannels_ += info.num_channels;
    else tapChannels_ = 64;

    // An IAMF object element carries one channel per object. 3FP's object
    // renderer consumes a mono element with its own position, so a two-object
    // element must become two SpatialElements; collapsing them onto
    // object_position[0] would put both objects at the same place.
    const bool objectBased = info.element_type == AUDIO_ELEMENT_OBJECT_BASED;
    const auto declaredObjects = info.num_objects == 0
        ? info.num_channels
        : info.num_objects;
    const auto objectCount = objectBased
        ? (std::min)({declaredObjects, info.num_channels,
              static_cast<std::uint32_t>(IAMF_ELEMENT_TAP_MAX_OBJECTS)})
        : 1u;
    for (std::uint32_t object = 0; object < objectCount; ++object) {
        TapElementData element;
        element.id = info.element_id;
        element.type = static_cast<std::uint32_t>(info.element_type);
        element.channels = objectBased ? 1u : info.num_channels;
        element.frames = frames;
        element.layout = static_cast<std::uint32_t>(info.channel_layout);
        element.numObjects = objectBased ? 1u : 0u;
        element.authoredGainComplete = authoredGainComplete;
        element.gainDb = authoredGainComplete ? 0.0f : info.gain_db;
        const auto positionIndex = objectBased ? object : 0u;
        for (std::uint32_t axis = 0; axis < 3; ++axis)
            element.position[axis] = info.object_position[positionIndex][axis];

        element.pcm.resize(static_cast<std::size_t>(element.channels) * frames);
        for (std::uint32_t channel = 0; channel < element.channels; ++channel) {
            const auto sourceChannel = objectBased ? object : channel;
            std::memcpy(
                element.pcm.data() + static_cast<std::size_t>(channel) * frames,
                info.planar + static_cast<std::size_t>(sourceChannel) *
                                  info.planar_stride + skip,
                static_cast<std::size_t>(frames) * sizeof(float));
            if (authoredGainComplete) {
                auto* destination = element.pcm.data() +
                    static_cast<std::size_t>(channel) * frames;
                for (std::uint32_t sample = 0; sample < frames; ++sample)
                    destination[sample] *= info.authored_gain_linear[skip + sample];
            }
        }
        element.planes.resize(element.channels);
        for (std::uint32_t channel = 0; channel < element.channels; ++channel)
            element.planes[channel] =
                element.pcm.data() + static_cast<std::size_t>(channel) * frames;

        if (tapFrames_ == 0) tapFrames_ = frames;
        if (tapSampleRate_ == 0) tapSampleRate_ = info.sampling_rate;
        tapElements_.push_back(std::move(element));
    }
}
#endif

void IamfAudioDecoder::EmitSpatialFrame(const std::int64_t pts100ns,
    const std::uint32_t frameCount, const bool decoderDrain) {
#if FFF_WITH_LIBIAMF
    if (!spatialSink_) return;
    // Source elements precede renderer/limiter delay and need not match the
    // number or length of post-process PCM frames. A drain without elements is
    // reported explicitly so a reference renderer can ignore that library tail.
    const auto frames = tapFrames_ != 0 ? tapFrames_ : frameCount;
    if (frames == 0) return;
    if (contentChannels_ <= 0 && tapChannels_ > 0)
        contentChannels_ = static_cast<int>(tapChannels_);

    Spatial::SpatialFrame frame;
    frame.pts = pts100ns;
    frame.sampleRate = tapSampleRate_ != 0 ? tapSampleRate_
                                           : static_cast<std::uint32_t>(sampleRate_);
    frame.frames = frames;
    frame.presentation.presentationId = activePresentationId_;
    frame.decoderPostProcessTail = decoderDrain && tapElements_.empty();
    frame.authoredGainComplete = !tapElements_.empty() &&
        std::all_of(tapElements_.begin(), tapElements_.end(),
            [](const TapElementData& element) { return element.authoredGainComplete; });
    frame.elements.reserve(tapElements_.size());

    for (const auto& source : tapElements_) {
        Spatial::SpatialElement element;
        element.id = source.id;
        element.type = ToSpatialElementType(source.type);
        element.channels = source.channels;
        element.frames = source.frames;
        element.planar = source.planes.data();
        element.layout = element.type == Spatial::ElementType::Bed
                             ? ToSpatialLayout(source.layout, source.channels)
                             : Spatial::LayoutId::Unknown;
        element.position = {source.position[0], source.position[1], source.position[2]};
        element.width = 0.0f;
        element.divergence = 0.0f;
        element.gainDb = source.gainDb;
        element.editableGain = true;
        element.editablePosition = element.type == Spatial::ElementType::Object;
        element.hoaOrder = element.type == Spatial::ElementType::Hoa
                               ? HoaOrderFromChannels(source.channels)
                               : 0;
        frame.elements.push_back(std::move(element));
    }

    spatialSink_(frame);
#else
    (void)pts100ns;
#endif
}

void IamfAudioDecoder::EmitFileSpatialFrame(const std::uint32_t frameCount,
    const bool decoderDrain) {
#if FFF_WITH_LIBIAMF
    const auto rate = tapSampleRate_ != 0 ? tapSampleRate_
        : static_cast<std::uint32_t>(sampleRate_);
    if (tapFrames_ != 0 && rate != 0 && rate != sourceTimelineRate_) {
        if (sourceTimelineRate_ != 0)
            sourceTimelineBase100ns_ += av_rescale(sourceTimelineFrames_,
                10'000'000, sourceTimelineRate_);
        sourceTimelineFrames_ = 0;
        sourceTimelineRate_ = rate;
    }
    const auto sourcePosition = sourceTimelineBase100ns_ +
        (sourceTimelineRate_ != 0 ? av_rescale(sourceTimelineFrames_,
            10'000'000, sourceTimelineRate_) : 0);
    const auto sourceFrames = tapFrames_;
    if (sourceFrames != 0) producedAnyAudio_ = true;
    auto position = sourcePosition;
    if (sourceFrames != 0 && hasSeekTrimTarget_ && sourcePosition < seekTrimTarget100ns_ &&
        sourceTimelineRate_ != 0) {
        const auto delta = seekTrimTarget100ns_ - sourcePosition;
        const auto drop = static_cast<std::uint32_t>((std::min<std::int64_t>)(
            sourceFrames, av_rescale_rnd(delta, sourceTimelineRate_,
                TicksPerSecond, AV_ROUND_UP)));
        TrimTapPrefix(drop);
        if (drop < sourceFrames) {
            position += av_rescale(drop, TicksPerSecond, sourceTimelineRate_);
        }
    }
    // A source tap frame that lies wholly before a seek target must not be turned
    // into an empty post-process frame. The source clock still advances by the
    // original amount below, so the next emitted frame keeps its real position.
    if (sourceFrames != 0 && tapFrames_ == 0) {
        sourceTimelineFrames_ += sourceFrames;
        return;
    }
    auto renderedFrameCount = frameCount;
    if (sourceFrames == 0 && renderedFrameCount != 0 && hasSeekTrimTarget_ &&
        nextPosition100ns_ < seekTrimTarget100ns_ && sampleRate_ > 0) {
        const auto drop = static_cast<std::uint32_t>((std::min<std::int64_t>)(
            renderedFrameCount, av_rescale_rnd(seekTrimTarget100ns_ - nextPosition100ns_,
                sampleRate_, TicksPerSecond, AV_ROUND_UP)));
        if (drop >= renderedFrameCount) return;
        renderedFrameCount -= drop;
        position = nextPosition100ns_ + av_rescale(drop, TicksPerSecond, sampleRate_);
    }
    EmitSpatialFrame(position, renderedFrameCount, decoderDrain);
    // second_skip/second_padding have already been removed by OnElementTap.
    // A post-process-only drain contributes no source time.
    sourceTimelineFrames_ += sourceFrames;
#else
    (void)frameCount;
    (void)decoderDrain;
#endif
}

bool IamfAudioDecoder::SetElementGain(const std::uint32_t elementId, const float gainDb) noexcept {
#if FFF_WITH_LIBIAMF
    if (handle_ == nullptr || !configured_ || !std::isfinite(gainDb)) return false;
    const auto found = std::find_if(elements_.begin(), elements_.end(),
        [elementId](const IamfElementInfo& element) { return element.id == elementId; });
    if (found == elements_.end()) return false;
    if (found->minGainDb < found->maxGainDb &&
        (gainDb < found->minGainDb || gainDb > found->maxGainDb)) return false;
    const auto result = IAMF_decoder_set_audio_element_gain_offset(
        static_cast<IAMF_DecoderHandle>(handle_), elementId, gainDb);
    if (result == IAMF_OK) found->gainDb = gainDb;
    return result == IAMF_OK;
#else
    (void)elementId;
    (void)gainDb;
    return false;
#endif
}

bool IamfAudioDecoder::GetElementGain(const std::uint32_t elementId, float& gainDb) const noexcept {
#if FFF_WITH_LIBIAMF
    if (handle_ == nullptr || !configured_) return false;
    float value = 0.0f;
    if (IAMF_decoder_get_audio_element_gain_offset(
            static_cast<IAMF_DecoderHandle>(handle_), elementId, &value) != IAMF_OK)
        return false;
    gainDb = value;
    return true;
#else
    (void)elementId;
    (void)gainDb;
    return false;
#endif
}

void IamfAudioDecoder::Close() noexcept {
    if (frame_ != nullptr) {
        av_frame_free(&frame_);
        frame_ = nullptr;
    }
#if FFF_WITH_LIBIAMF
    if (handle_ != nullptr) {
        IAMF_decoder_close(static_cast<IAMF_DecoderHandle>(handle_));
        handle_ = nullptr;
    }
#endif
    // The streaming file handle is owned here too, and RestartFile calls Close()
    // before reopening -- leaving it open would leak a handle on every seek.
    // Keep the file cancellation probe like spatialSink_: restarts must not drop
    // it. The caller clears it explicitly, or destruction releases its captures.
    if (file_ != nullptr && file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    file_ = INVALID_HANDLE_VALUE;
    used_ = 0;
    filled_ = 0;
    fileEnd_ = false;
    endOfStream_ = false;
    configured_ = false;
    elements_.clear();
    presentations_.clear();
    activePresentationId_ = 0;
    loudness_ = {};
    tapElements_.clear();
    tapFrames_ = 0;
    tapSampleRate_ = 0;
    sourceTimelineBase100ns_ = 0;
    sourceTimelineFrames_ = 0;
    sourceTimelineRate_ = 0;
    producedAnyAudio_ = false;
}

bool IamfAudioDecoder::Open(const std::uint8_t* data, const std::size_t size,
    const int soundSystem, std::string& error) {
#if !FFF_WITH_LIBIAMF
    (void)data; (void)size; (void)soundSystem;
    error = "This build has no IAMF decoder (libiamf was not linked).";
    return false;
#else
    Close();
    if (data == nullptr || size == 0) {
        error = "The IAMF stream is empty.";
        return false;
    }
    handle_ = IAMF_decoder_open();
    if (handle_ == nullptr) {
        error = "libiamf could not create a decoder.";
        return false;
    }
    auto* decoder = static_cast<IAMF_DecoderHandle>(handle_);
    IAMF_decoder_set_element_tap_callback(
        decoder, &IamfAudioDecoder::ElementTapThunk, this);

    // Output layout is the *rendering target*, and libiamf renders nothing until
    // one is chosen -- without this it fails with "Failed to activate renderer".
    // -1 means "pick the best the content offers", i.e. the layout the mix
    // presentation itself declares. Downmixing to the actual device happens later
    // in the WASAPI resampler, which already handles any channel count, so asking
    // for the full layout loses nothing on a stereo device and gains everything
    // on a multichannel one.
    int requested = soundSystem;
    if (requested < 0) requested = DefaultSoundSystemIndex;
    soundSystem_ = requested;
    {
        const auto layoutResult = IAMF_decoder_output_layout_set_sound_system(
            decoder, ToSoundSystem(requested));
        if (layoutResult != IAMF_OK) {
            error = "libiamf rejected the requested output layout.";
            Close();
            return false;
        }
    }

    // Configuration takes the descriptor OBUs. IAMF_ERR_BUFFER_TOO_SMALL means
    // "more descriptor bytes needed", which is a normal intermediate state, but
    // rsize == 0 at the same time means no progress and is terminal.
    std::size_t used = 0;
    bool configured = false;
    while (used < size) {
        const auto chunk = std::min<std::size_t>(PreferredBlockSize, size - used);
        std::uint32_t consumed = 0;
        const auto result = IAMF_decoder_configure(decoder, data + used,
            static_cast<std::uint32_t>(chunk), &consumed);
        if (result == IAMF_OK) {
            configured = true;
            used += consumed;
            break;
        }
        if (result != IAMF_ERR_BUFFER_TOO_SMALL || consumed == 0) break;
        used += consumed;
    }
    if (!configured) {
        error = "libiamf could not configure from this IAMF stream "
                "(unsupported carriage or layout).";
        Close();
        return false;
    }
    configured_ = true;

    // libiamf reports the frame geometry; the channel count comes from the
    // layout we asked for. Sizing the buffer from the library's max_frame_size
    // is what keeps a 24-channel target from overrunning a stereo-sized buffer.
    if (auto* info = IAMF_decoder_get_stream_info(decoder); info != nullptr) {
        sampleRate_ = static_cast<int>(info->iamf_stream_info.sampling_rate);
        const auto maxFrame = static_cast<std::size_t>(info->max_frame_size);
        if (soundSystem >= 0) {
            channels_ = ChannelsForSoundSystem(soundSystem);
        } else {
            // No layout requested: libiamf defaults to sound system A (stereo).
            channels_ = 2;
            soundSystem_ = 0;
        }
        // The layout the *content* declares, as opposed to the render target we asked
        // for. These differ whenever the content is smaller: measured with libiamf's own
        // iamfdec, a 7.1 file rendered at -s5 (7.1.4) still comes out 12 channels, with
        // the four speakers the content does not have filled with **digital silence**
        // (peak -inf on exactly those channels; 7.1.2 leaves 2 silent, 7.1.4 leaves
        // none). So requesting the larger layout is safe -- nothing is fabricated -- but
        // reporting it as if it were the content is misleading: a 7.1 track would show
        // as "7.1.4", and on real hardware four speakers would simply stay quiet.
        //
        // audio_elements carries the per-element truth; see ContentChannelsFromStreamInfo.
        contentChannels_ = ContentChannelsFromElements(info->iamf_stream_info.audio_elements,
            info->iamf_stream_info.audio_element_count);
        CapturePresentations(info);
        CaptureElementInfo(info);
        IAMF_decoder_free_stream_info(info);
        CaptureLoudness();
        if (!ApplyPendingPresentation(error)) {
            Close();
            return false;
        }
        if (channels_ <= 0 || sampleRate_ <= 0 || maxFrame == 0) {
            error = "libiamf reported an unusable output geometry.";
            Close();
            return false;
        }
        // 16-bit keeps the handoff small and is what the WASAPI resampler wants
        // anyway; asking for more would only add a conversion.
        bitDepth_ = 16;
        pcm_.assign(maxFrame * static_cast<std::size_t>(channels_) * 2u, 0);
    } else {
        error = "libiamf could not report stream information.";
        Close();
        return false;
    }

    frame_ = av_frame_alloc();
    if (frame_ == nullptr) {
        error = "Could not allocate an audio frame.";
        Close();
        return false;
    }
    return true;
#endif
}

bool IamfAudioDecoder::Receive(const bool draining,
    const std::function<void(AVFrame*)>& sink, std::string& error) {
#if !FFF_WITH_LIBIAMF
    (void)draining; (void)sink; (void)error;
    return false;
#else
    if (!configured_ || handle_ == nullptr) {
        error = "The IAMF decoder is not configured.";
        return false;
    }
    // A null payload drains the delay line: libiamf synthesises its tail frames
    // that way, so this is the flush path.
    std::uint32_t consumed = 0;
    BeginTapFrame();
    const auto produced = IAMF_decoder_decode(static_cast<IAMF_DecoderHandle>(handle_),
        nullptr, 0, &consumed, pcm_.data());
    if (produced < 0) {
        error = "libiamf failed while draining the decoder.";
        return false;
    }
    (void)draining;
    EmitSpatialFrame(AV_NOPTS_VALUE,
        produced > 0 ? static_cast<std::uint32_t>(produced) : 0u, true);
    return Deliver(produced, AV_NOPTS_VALUE, sink, error);
#endif
}

bool IamfAudioDecoder::Deliver(const int producedSamples, const std::int64_t pts100ns,
    const std::function<void(AVFrame*)>& sink, std::string& error) {
    if (producedSamples <= 0 || sink == nullptr) return true;
    const auto bytesPerSample = static_cast<std::size_t>(bitDepth_ / 8);
    const auto rowBytes = static_cast<std::size_t>(producedSamples) *
        static_cast<std::size_t>(channels_) * bytesPerSample;
    if (rowBytes > pcm_.size()) {
        // Defensive: the library must not exceed the max_frame_size it declared.
        error = "libiamf produced more samples than its declared maximum.";
        return false;
    }
    // Wrap interleaved S16 PCM in an AVFrame so the existing renderer path keeps
    // working unchanged (peak metering, seek anchoring, WASAPI downmix).
    av_frame_unref(frame_);
    frame_->format = AV_SAMPLE_FMT_S16;
    frame_->sample_rate = sampleRate_;
    frame_->nb_samples = producedSamples;
    frame_->pts = pts100ns;
    av_channel_layout_default(&frame_->ch_layout, channels_);
    if (av_frame_get_buffer(frame_, 0) < 0) {
        error = "Could not allocate PCM storage for the decoded IAMF frame.";
        return false;
    }
    std::memcpy(frame_->data[0], pcm_.data(), rowBytes);
    // libiamf emits its own channel order; the layout just declared is the
    // consumer's. Exchange the side/back pairs so the labels are truthful.
    ReorderFromIamfToChannelLayout(static_cast<std::uint8_t*>(frame_->data[0]),
        static_cast<std::size_t>(producedSamples), channels_, bytesPerSample);
    sink(frame_);
    av_frame_unref(frame_);
    return true;
}

bool IamfAudioDecoder::Decode(const std::uint8_t* data, const std::size_t size,
    const std::int64_t position100ns, const std::function<void(AVFrame*)>& sink,
    std::string& error) {
#if !FFF_WITH_LIBIAMF
    (void)data; (void)size; (void)position100ns; (void)sink; (void)error;
    return false;
#else
    if (!configured_ || handle_ == nullptr) {
        error = "The IAMF decoder is not configured.";
        return false;
    }
    std::uint32_t consumed = 0;
    BeginTapFrame();
    const auto produced = IAMF_decoder_decode(static_cast<IAMF_DecoderHandle>(handle_),
        data, static_cast<std::int32_t>(size), &consumed, pcm_.data());
    if (produced < 0) {
        error = "libiamf failed to decode an IAMF access unit.";
        return false;
    }
    EmitSpatialFrame(position100ns,
        produced > 0 ? static_cast<std::uint32_t>(produced) : 0u);
    return Deliver(produced, position100ns, sink, error);
#endif
}

bool IamfAudioDecoder::Flush(const std::function<void(AVFrame*)>& sink,
    std::string& error) {
    return Receive(true, sink, error);
}

// ── 流式文件解码（IAMF 专用）──────────────────────────────────────────────
//
// 为什么不能走"FFmpeg 出 packet -> 我们喂 decode"：ffmpeg 的 iamf demuxer 把
// 一个音频元素拆成 N 个子流，**每个子流一个 packet**；而 libiamf 的 decode 期望
// **一个完整访问单元**（所有子流的 OBU 在一起）。喂子流 packet 会让它报
// "Substream ID N already has an audio frame OBU" 并拒绝。
// 所以这里自己按块读原始 OBU 流来驱动解码器——这也正是参考工具的做法。
//
// 增量而非一次性：语料里最大件 328 MB，全量解码既费内存也无法 seek。

bool IamfAudioDecoder::OpenFile(const std::string& pathUtf8, std::string& error) {
#if !FFF_WITH_LIBIAMF
    (void)pathUtf8;
    error = "This build has no IAMF decoder (libiamf was not linked).";
    return false;
#else
    filePath_ = pathUtf8;
    // A fresh open anchors at the start of the file.
    seekBase100ns_ = 0;
    seekTrimTarget100ns_ = 0;
    hasSeekTrimTarget_ = false;
    return RestartFile(error);
#endif
}

bool IamfAudioDecoder::ConfigureFile(std::string& error) {
    std::vector<std::pair<AVFrame*, std::int64_t>> unused;
    constexpr std::size_t MaxConfigurePumps = 8;
    for (std::size_t attempt = 0; attempt < MaxConfigurePumps; ++attempt) {
        bool atEnd = false;
        if (!PumpFile(0, unused, atEnd, error)) return false;
        if (configured_) return true;
    }
    // PumpFile yields after at most 64 decoder calls / 256 KiB offered input.
    // Give descriptor parsing a finite larger allowance without ever entering
    // the decode/drain path (maxFrames == 0), and don't report an unopened stream
    // as successfully configured if this allowance was insufficient.
    error = "IAMF stream descriptors exceeded the bounded configuration work budget.";
    return false;
}

bool IamfAudioDecoder::RestartFileAt(const std::int64_t position100ns, std::string& error) {
    seekBase100ns_ = 0;
    seekTrimTarget100ns_ = std::max<std::int64_t>(0, position100ns);
    hasSeekTrimTarget_ = seekTrimTarget100ns_ > 0;
    return RestartFile(error);
}

bool IamfAudioDecoder::RestartFile(std::string& error) {
#if !FFF_WITH_LIBIAMF
    error = "This build has no IAMF decoder (libiamf was not linked).";
    return false;
#else
    // 完全重建解码器：libiamf 没有随机访问入口，seek 只能重新开始。
    Close();
    const auto cancelled = [this, &error]() {
        if (!fileCancellationProbe_ || !fileCancellationProbe_()) return false;
        error = "IAMF file decode cancelled.";
        return true;
    };
    if (cancelled()) return false;
    if (filePath_.empty()) { error = "No IAMF file is open."; return false; }
    if (filePath_.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)()) ||
        filePath_.find('\0') != std::string::npos) {
        error = "The IAMF file path is not valid UTF-8.";
        return false;
    }
    const auto pathBytes = static_cast<int>(filePath_.size());
    const int pathChars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
        filePath_.data(), pathBytes, nullptr, 0);
    if (pathChars <= 0) {
        error = "The IAMF file path is not valid UTF-8.";
        return false;
    }
    std::wstring wide(static_cast<std::size_t>(pathChars), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            filePath_.data(), pathBytes, wide.data(), pathChars) != pathChars) {
        error = "Could not convert the IAMF file path from UTF-8.";
        return false;
    }
    file_ = CreateFileW(wide.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file_ == INVALID_HANDLE_VALUE) {
        error = "Could not open the IAMF file for reading.";
        return false;
    }
    handle_ = IAMF_decoder_open();
    if (handle_ == nullptr) {
        CloseHandle(file_); file_ = INVALID_HANDLE_VALUE;
        error = "libiamf could not create a decoder.";
        return false;
    }
    IAMF_decoder_set_element_tap_callback(
        static_cast<IAMF_DecoderHandle>(handle_),
        &IamfAudioDecoder::ElementTapThunk, this);
    const auto requested = soundSystem_ >= 0 ? soundSystem_ : DefaultSoundSystemIndex;
    if (IAMF_decoder_output_layout_set_sound_system(
            static_cast<IAMF_DecoderHandle>(handle_), ToSoundSystem(requested)) != IAMF_OK) {
        error = "libiamf rejected the requested output layout.";
        CloseHandle(file_); file_ = INVALID_HANDLE_VALUE;
        IAMF_decoder_close(static_cast<IAMF_DecoderHandle>(handle_));
        handle_ = nullptr;
        return false;
    }
    soundSystem_ = requested;
    channels_ = ChannelsForSoundSystem(requested);
    block_.assign(PreferredBlockSize * 2, 0);
    used_ = 0;
    filled_ = 0;
    fileEnd_ = false;
    configured_ = false;
    endOfStream_ = false;
    // libiamf has no random access. A seek is a replay from byte 0, and the real
    // prefix is discarded in PumpFile before either tap or final PCM is exposed.
    // Timestamps therefore remain tied to decoded samples instead of relabelling
    // file byte 0 as the requested target.
    nextPosition100ns_ = 0;
    sourceTimelineBase100ns_ = 0;
    sourceTimelineFrames_ = 0;
    sourceTimelineRate_ = 0;
    stalledRounds_ = 0;
    sampleRate_ = 0;
    bitDepth_ = 16;
    pcm_.clear();
    producedAnyAudio_ = false;
    if (frame_ == nullptr) frame_ = av_frame_alloc();
    if (frame_ == nullptr) { error = "Could not allocate an audio frame."; return false; }
    return true;
#endif
}

bool IamfAudioDecoder::PumpFile(const std::size_t maxFrames,
    std::vector<std::pair<AVFrame*, std::int64_t>>& out, bool& atEnd,
    std::string& error) {
#if !FFF_WITH_LIBIAMF
    (void)maxFrames; (void)out; (void)atEnd;
    error = "This build has no IAMF decoder (libiamf was not linked).";
    return false;
#else
    atEnd = false;
    const auto cancelled = [this, &error]() {
        if (!fileCancellationProbe_ || !fileCancellationProbe_()) return false;
        error = "IAMF file decode cancelled.";
        return true;
    };
    if (cancelled()) return false;
    if (handle_ == nullptr || file_ == INVALID_HANDLE_VALUE) {
        error = "The IAMF file decoder is not open.";
        return false;
    }
    auto* decoder = static_cast<IAMF_DecoderHandle>(handle_);
    FilePumpBudget budget;

    // A zero-frame pump configures descriptors without decoding the first PCM.
    while (!configured_ || out.size() < maxFrames) {
        if (cancelled()) return false;
        // A fully-read empty buffer can still resolve EOF (or report a truncated
        // descriptor stream) without another decoder call. Otherwise yield with
        // the read/decode cursors untouched when this invocation's work is spent.
        if (budget.Exhausted() && !(fileEnd_ && used_ == filled_)) return true;
        // A rejected queued selection stays pending. A later PumpFile call must
        // report it again rather than accidentally decoding the default mix.
        if (configured_ && !ApplyPendingPresentation(error)) return false;
        // Two counters, deliberately distinct: `filled_` is how many bytes of the
        // buffer hold data, `used_` is how far into them libiamf has consumed.
        // Conflating them (as an earlier revision did) makes the slice handed to
        // decode() permanently empty, so it answers "0 produced, 0 consumed"
        // forever and the loop spins -- measured as a hung player.
        //
        // Compact first. Without moving the unconsumed tail to the front, a full
        // buffer holding a partial tail can never be refilled and the pump stalls
        // in exactly the same way (measured: available stayed at 24404 forever).
        if (used_ == filled_) { used_ = 0; filled_ = 0; }
        else if (used_ > 0) {
            std::memmove(block_.data(), block_.data() + used_, filled_ - used_);
            filled_ -= used_;
            used_ = 0;
        }
        if (!fileEnd_ && filled_ < block_.size()) {
            if (cancelled()) return false;
            DWORD read = 0;
            const auto want = static_cast<DWORD>((std::min)(
                block_.size() - filled_, budget.RemainingInputBytes()));
            if (ReadFile(file_, block_.data() + filled_, want, &read, nullptr) && read > 0)
                filled_ += read;
            else if (want > 0)
                fileEnd_ = true;
            if (cancelled()) return false;
        }
        const std::size_t available = filled_ - used_;

        // ⚠ 终止守卫：文件读完且缓冲里再无可用数据时必须退出。
        //   少了它，decode/configure 会持续返回"消费 0 字节"，循环永不收敛
        //   —— 实测表现为探针挂死（第一版就是这么挂的）。
        if (fileEnd_ && available == 0) {
            if (!configured_) {
                error = "libiamf could not configure from this IAMF stream.";
                return false;
            }
            while (out.size() < maxFrames) {
                if (cancelled()) return false;
                if (!budget.TryBeginCall(0)) return true;
                std::uint32_t drainConsumed = 0;
                BeginTapFrame();
                const auto tail = IAMF_decoder_decode(decoder, nullptr, 0,
                    &drainConsumed, pcm_.data());
                if (cancelled()) return false;
                if (tail < 0) { endOfStream_ = true; break; }
                EmitFileSpatialFrame(static_cast<std::uint32_t>(tail), true);
                if (tail == 0) {
                    if (tapFrames_ != 0) continue;
                    endOfStream_ = true;
                    break;
                }
                const auto skipSamples = hasSeekTrimTarget_ && sampleRate_ > 0 &&
                    nextPosition100ns_ < seekTrimTarget100ns_
                    ? static_cast<std::uint32_t>((std::min<std::int64_t>)(
                        tail, av_rescale_rnd(seekTrimTarget100ns_ - nextPosition100ns_,
                            sampleRate_, TicksPerSecond, AV_ROUND_UP)))
                    : 0u;
                producedAnyAudio_ = true;
                if (skipSamples < static_cast<std::uint32_t>(tail) &&
                    !AppendFrame(tail, nextPosition100ns_, skipSamples, out, error)) return false;
                if (sampleRate_ > 0)
                    nextPosition100ns_ += av_rescale(tail, 10'000'000, sampleRate_);
                if (cancelled()) return false;
            }
            if (cancelled()) return false;
            atEnd = endOfStream_;
            return true;
        }

        if (!configured_) {
            const auto inputBytes = budget.LimitInput(available);
            if (!budget.TryBeginCall(inputBytes)) return true;
            std::uint32_t consumed = 0;
            const auto result = IAMF_decoder_configure(decoder, block_.data(),
                static_cast<std::uint32_t>(inputBytes), &consumed);
            if (cancelled()) return false;
            const auto accepted = static_cast<std::uint32_t>((std::min)(
                static_cast<std::size_t>(consumed), inputBytes));
            if (result == IAMF_OK) {
                configured_ = true;
                std::size_t maxFrame = 0;
                if (auto* cfgInfo = IAMF_decoder_get_stream_info(decoder); cfgInfo != nullptr) {
                    sampleRate_ = static_cast<int>(cfgInfo->iamf_stream_info.sampling_rate);
                    maxFrame = static_cast<std::size_t>(cfgInfo->max_frame_size);
                    if (channels_ > 0 && maxFrame > 0)
                        pcm_.assign(maxFrame * static_cast<std::size_t>(channels_) * 2u, 0);
                    // Content layout, not the render target. This read used to live only in
                    // Open(), which is the in-memory path -- file playback goes through
                    // here, so the field stayed 0 for every real file. Read it on both.
                    contentChannels_ = ContentChannelsFromElements(cfgInfo->iamf_stream_info.audio_elements,
                        cfgInfo->iamf_stream_info.audio_element_count);
                    CapturePresentations(cfgInfo);
                    CaptureElementInfo(cfgInfo);
                    IAMF_decoder_free_stream_info(cfgInfo);
                    CaptureLoudness();
                    if (!ApplyPendingPresentation(error)) return false;
                }
                if (pcm_.empty()) {
                    error = "libiamf reported an unusable output geometry.";
                    return false;
                }
            } else if (result != IAMF_ERR_BUFFER_TOO_SMALL || consumed == 0) {
                error = "libiamf could not configure from this IAMF stream.";
                return false;
            }
            Consume(accepted);
            // No progress and no more file to read would spin forever; treat it
            // as a malformed stream rather than hanging the player.
            if (accepted == 0 && fileEnd_) {
                error = "libiamf could not configure from this IAMF stream.";
                return false;
            }
            continue;
        }

        // 解码阶段：一次调用会吃掉若干个完整访问单元
        const auto inputBytes = budget.LimitInput(available);
        if (!budget.TryBeginCall(inputBytes)) return true;
        std::uint32_t consumed = 0;
        BeginTapFrame();
        const auto produced = IAMF_decoder_decode(decoder,
            inputBytes > 0 ? block_.data() + used_ : nullptr,
            static_cast<std::int32_t>(inputBytes),
            &consumed, pcm_.data());
        if (cancelled()) return false;
        const auto accepted = static_cast<std::uint32_t>((std::min)(
            static_cast<std::size_t>(consumed), inputBytes));
        // Stall guard. libiamf can accept a stream at configure time and then never
        // produce anything from it -- measured on conv_bedonly.iamf, where configure
        // succeeds after six retries and decode then answers "0 produced, 0
        // consumed" indefinitely. Without this the player would spin here forever;
        // reporting an error instead hands the track to the FFmpeg fallback.
        if (produced <= 0 && accepted == 0) {
            if (++stalledRounds_ > 8) {
                error = "libiamf stalled while decoding this IAMF stream "
                        "(unsupported carriage or layout).";
                return false;
            }
        } else {
            stalledRounds_ = 0;
        }
        // A valid source AU can be available before delayed PCM is produced.
        if (produced >= 0)
            EmitFileSpatialFrame(static_cast<std::uint32_t>(produced));
        if (produced > 0) {
            const auto skipSamples = hasSeekTrimTarget_ && sampleRate_ > 0 &&
                nextPosition100ns_ < seekTrimTarget100ns_
                ? static_cast<std::uint32_t>((std::min<std::int64_t>)(
                    produced, av_rescale_rnd(seekTrimTarget100ns_ - nextPosition100ns_,
                        sampleRate_, TicksPerSecond, AV_ROUND_UP)))
                : 0u;
            producedAnyAudio_ = true;
            if (skipSamples < static_cast<std::uint32_t>(produced) &&
                !AppendFrame(produced, nextPosition100ns_, skipSamples, out, error)) return false;
            if (sampleRate_ > 0)
                nextPosition100ns_ += av_rescale(produced, 10'000'000, sampleRate_);
        } else if (produced < 0 && !fileEnd_) {
            error = "libiamf failed to decode an IAMF access unit.";
            return false;
        }
        Consume(accepted);

        // Nothing left to consume from a fully-read file means the guard at the top
        // of the loop takes over and drains the delay line.
    }
    if (cancelled()) return false;
    atEnd = endOfStream_;
    return true;
#endif
}

void IamfAudioDecoder::Consume(const std::uint32_t bytes) {
    if (bytes == 0) return;
    // Advance the read cursor only; the bytes stay put. The loop sizes the next
    // slice as filled_ - used_, and once the cursor reaches the end of what has
    // been read the buffer is reclaimed so the next read starts clean.
    used_ += (std::min)(static_cast<std::size_t>(bytes), filled_ - used_);
    if (used_ >= filled_) { used_ = 0; filled_ = 0; }
}

bool IamfAudioDecoder::AppendFrame(const int samples, const std::int64_t position100ns,
    const std::uint32_t skipSamples,
    std::vector<std::pair<AVFrame*, std::int64_t>>& out, std::string& error) {
    if (samples <= 0 || skipSamples >= static_cast<std::uint32_t>(samples)) return true;
    const auto outputSamples = samples - static_cast<int>(skipSamples);
    const auto bytesPerSample = static_cast<std::size_t>(bitDepth_ / 8);
    const auto rowBytes = static_cast<std::size_t>(outputSamples) *
        static_cast<std::size_t>(channels_) * bytesPerSample;
    const auto sourceOffset = static_cast<std::size_t>(skipSamples) *
        static_cast<std::size_t>(channels_) * bytesPerSample;
    if (sourceOffset > pcm_.size() || rowBytes > pcm_.size() - sourceOffset) {
        error = "libiamf produced more samples than its declared maximum.";
        return false;
    }
    auto* copy = av_frame_alloc();
    if (copy == nullptr) { error = "Could not allocate an audio frame."; return false; }
    copy->format = AV_SAMPLE_FMT_S16;
    copy->sample_rate = sampleRate_;
    copy->nb_samples = outputSamples;
    copy->pts = position100ns + av_rescale(skipSamples, TicksPerSecond, sampleRate_);
    av_channel_layout_default(&copy->ch_layout, channels_);
    if (av_frame_get_buffer(copy, 0) < 0) {
        av_frame_free(&copy);
        error = "Could not allocate PCM storage for a decoded IAMF frame.";
        return false;
    }
    std::memcpy(copy->data[0], pcm_.data() + sourceOffset, rowBytes);
    // Same side/back exchange as the streaming path: this second handoff exists
    // for the file/batch reader and must not diverge from it.
    ReorderFromIamfToChannelLayout(static_cast<std::uint8_t*>(copy->data[0]),
        static_cast<std::size_t>(outputSamples), channels_, bytesPerSample);
    out.emplace_back(copy, copy->pts);
    return true;
}

void IamfAudioDecoder::TrimTapPrefix(const std::uint32_t samples) noexcept {
    if (samples == 0) return;
    for (auto& element : tapElements_) {
        if (samples >= element.frames) {
            element.frames = 0;
            element.pcm.clear();
            element.planes.clear();
            continue;
        }
        const auto remaining = element.frames - samples;
        for (std::uint32_t channel = 0; channel < element.channels; ++channel) {
            auto* begin = element.pcm.data() +
                static_cast<std::size_t>(channel) * element.frames;
            std::memmove(begin, begin + samples,
                static_cast<std::size_t>(remaining) * sizeof(float));
        }
        element.pcm.resize(static_cast<std::size_t>(element.channels) * remaining);
        element.frames = remaining;
        element.planes.resize(element.channels);
        for (std::uint32_t channel = 0; channel < element.channels; ++channel)
            element.planes[channel] = element.pcm.data() +
                static_cast<std::size_t>(channel) * remaining;
    }
    tapElements_.erase(std::remove_if(tapElements_.begin(), tapElements_.end(),
        [](const TapElementData& element) { return element.frames == 0; }),
        tapElements_.end());
    tapFrames_ = 0;
    for (const auto& element : tapElements_)
        tapFrames_ = (std::max)(tapFrames_, element.frames);
}
