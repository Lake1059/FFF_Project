#include "pch.h"
#include "3FP/Core/PlayerSession.h"
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}
#include <algorithm>
#include "3FP/Core/MediaText.h"

using PlayerMediaText::EscapeJson;

std::string PlayerSession::DiscStatus() const {
    std::lock_guard lock(snapshotMutex_); return discStatus_;
}
FFFResult PlayerSession::DiscNavigate(int command, int value, int y) noexcept {
    if (command < 0 || command > static_cast<int>(DiscInput::Command::Subtitle)) return FFFResult::InvalidArgument;
    const auto state = state_.load();
    if (state != FFF3FPState::Playing && state != FFF3FPState::Ready && state != FFF3FPState::Paused)
        return FFFResult::InvalidState;
    Enqueue([this, command, value, y] {
        const auto current = state_.load();
        if (current != FFF3FPState::Playing && current != FFF3FPState::Ready && current != FFF3FPState::Paused) return;
        if (!disc_) { ReportError(FFFResult::InvalidState, "No disc is open.", "disc-navigation"); return; }
        const auto action = static_cast<DiscInput::Command>(command);
        if (!disc_->Navigate(action, value, y)) {
            if (disc_->Failed()) Fail(FFFResult::FfmpegFailure, disc_->Error(), "disc-navigation");
            else if (action == DiscInput::Command::RootMenu)
                ReportError(FFFResult::NotSupported, "Could not open the Blu-ray top menu.", "disc-navigation");
            return;
        }
        const bool menuAction = action == DiscInput::Command::RootMenu || action == DiscInput::Command::Back ||
            action == DiscInput::Command::Activate || action == DiscInput::Command::MouseActivate;
        const bool jumped = disc_->RestartRequired() && !disc_->Held();
        if (jumped && !ReopenDiscDemux()) return;
        if (current != FFF3FPState::Playing && menuAction && (jumped || disc_->MenuActivationPending())) Play();
        PublishDisc();
    });
    return FFFResult::Success;
}
void PlayerSession::PublishDisc() {
    if (!disc_) return;
    const int selectedAudio = disc_->AudioStream(format_);
    if (selectedAudio >= 0 && selectedAudio != audioStream_ && !disc_->RestartRequired()) {
        AVCodecContext* replacement = nullptr;
        if (OpenDecoder(format_, selectedAudio, false, &replacement) == FFFResult::Success) {
            ClearPacketQueue(pendingAudioPackets_, pendingAudioPacketBytes_);
            FreeDecoderContext(&audioDecoder_); audioDecoder_ = replacement;
            audioStream_ = selectedAudio; snapshot_.selectedAudioStream = audioStream_;
            RebuildMediaInfo();
        }
    }
    { std::lock_guard lock(snapshotMutex_); discStatus_ = state_.load() == FFF3FPState::Failed ? "{}" : disc_->StatusJson(); }
    if (disc_->Duration() > 0) snapshot_.duration100ns = disc_->Duration();
    videoRenderer_.SetDiscAspect(disc_->Aspect());
    const auto& graphics = disc_->Graphics();
    if (graphics.sequence == discGraphicsSequence_) return;
    TimedTextRenderLayer layer;
    layer.canvasWidth = graphics.width; layer.canvasHeight = graphics.height;
    if (!graphics.pixels.empty() && graphics.width > 0 && graphics.height > 0) {
        TimedTextRenderCommand command;
        command.type = FFF3FPTimedTextCommandType::Bitmap;
        command.bitmap = graphics.pixels;
        command.bitmapWidth = graphics.width; command.bitmapHeight = graphics.height;
        command.width = static_cast<float>(graphics.width); command.height = static_cast<float>(graphics.height);
        command.bitmapStride = graphics.width * 4;
        layer.commands.push_back(std::move(command));
    }
    videoRenderer_.SetTimedTextLayer(std::move(layer), TimedTextLayerSlot::Disc);
    discGraphicsSequence_ = graphics.sequence;
}
bool PlayerSession::ReopenDiscDemux() {
    if (!disc_) return false;
    const bool playing = state_.load() == FFF3FPState::Playing;
    if (audioRenderer_) { audioRenderer_->Stop(); audioRenderer_.reset(); }
    ClearVideoQueue();
    ClearPacketQueue(pendingVideoPackets_, pendingVideoPacketBytes_);
    ClearPacketQueue(pendingAudioPackets_, pendingAudioPacketBytes_);
    FreeDecoderContext(&videoDecoder_); FreeDecoderContext(&audioDecoder_);
    disc_->CloseDemux(&format_);
    disc_->AcknowledgeRestart();
    if (!disc_->OpenDemux(&format_)) {
        Fail(FFFResult::FfmpegFailure, disc_->Error(), "disc-demux"); return false;
    }
    videoStream_ = std::max(-1, av_find_best_stream(format_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0));
    audioStream_ = std::max(-1, av_find_best_stream(format_, AVMEDIA_TYPE_AUDIO, -1, videoStream_, nullptr, 0));
    if (videoStream_ >= 0) {
        // The same two rules as every other open: a route the GPU already refused for
        // this stream is not asked again, and a refusal that happens now is reported
        // as a fallback instead of being left for the snapshot to imply.
        const auto tryHardware = decodeMode_ == FFF3FPDecodeMode::Gpu &&
            !HardwareRouteKnownUnsupported(format_->streams[videoStream_]);
        std::string hardwareFailureReason;
        auto result = tryHardware
            ? OpenHardwareVideoDecoder(format_, videoStream_, &videoDecoder_, &hardwareFailureReason)
            : OpenDecoder(format_, videoStream_, true, &videoDecoder_, -1, nullptr, false);
        auto hardwareFallback = false;
        if (result != FFFResult::Success && tryHardware) {
            result = OpenDecoder(format_, videoStream_, true, &videoDecoder_, -1, nullptr, false);
            hardwareFallback = result == FFFResult::Success;
        } else if (result == FFFResult::Success && !tryHardware) {
            hardwareFallback = true;
            hardwareFailureReason = "The GPU decoder was rejected for this stream earlier in this session; playback is using CPU decoding.";
        }
        snapshot_.decodeMode = result == FFFResult::Success && tryHardware
            ? decodeMode_ : FFF3FPDecodeMode::Cpu;
        if (result != FFFResult::Success) { Fail(result, "Could not decode disc video."); return false; }
        if (hardwareFallback)
            Emit(FFF3FPEvent::DeviceChanged,
                "{\"type\":\"video\",\"decodeMode\":1,\"fallback\":true,\"reason\":\"" +
                EscapeJson(hardwareFailureReason.empty()
                    ? "The GPU rejected the disc video; playback is using CPU decoding."
                    : hardwareFailureReason) + "\"}");
    }
    if (audioStream_ >= 0 && OpenDecoder(format_, audioStream_, false, &audioDecoder_) != FFFResult::Success)
        audioStream_ = -1;
    if (videoStream_ < 0 && audioStream_ < 0) { Fail(FFFResult::NotSupported, "No audio/video at the current disc position."); return false; }
    videoRenderer_.ConfigureHdrStream(videoStream_ >= 0 ? format_->streams[videoStream_]->codecpar : nullptr);
    if (audioStream_ >= 0) {
        std::string error;
        if (RecreateAudioRenderer(audioEndpointId_, audioExclusive_, true, error) != FFFResult::Success) {
            Fail(FFFResult::DeviceFailure, error, "disc-audio"); return false;
        }
    }
    if (!programmePreserveScope_) BeginProgrammeGroup();
    discPositionOffset_ = disc_->Menu() ? 0 : disc_->Position();
    snapshot_.position100ns = discPositionOffset_;
    snapshot_.duration100ns = disc_->Duration();
    snapshot_.durationKnown = snapshot_.duration100ns > 0 ? 1u : 0u;
    snapshot_.selectedVideoStream = videoStream_; snapshot_.selectedAudioStream = audioStream_;
    snapshot_.videoWidth = videoDecoder_ ? videoDecoder_->width : 0;
    snapshot_.videoHeight = videoDecoder_ ? videoDecoder_->height : 0;
    snapshot_.frameIndex = -1; snapshot_.framePts = AV_NOPTS_VALUE;
    ++snapshot_.timelineGeneration;
    framePtsIndex_.clear(); framePtsIndexBase_ = 0;
    nextUntimedVideoPosition100ns_ = discPositionOffset_;
    seekTarget100ns_ = seekTargetFrame_ = -1;
    lastVideoFrameDuration100ns_ = 0;
    draining_ = demuxEnded_ = audioDecoderDrained_ = externalAudioDrained_ = audioClockFinished_ = discDrained_ = false;
    ResetTempo(discPositionOffset_);
    ResetClock(discPositionOffset_);
    if (audioRenderer_) audioRenderer_->Reset(discPositionOffset_, programmePreserveScope_);
    ArmAudioUntilVideoFrame();
    if (playing) playbackPreroll_ = true;
    RebuildMediaInfo(); PublishSnapshot(); PublishDisc();
    return true;
}
bool PlayerSession::HoldDisc() {
    if (!disc_) return false;
    if (disc_->Still()) {
        PublishDisc();
        const auto redraw = videoRenderer_.Redraw();
        if (redraw != FFFResult::Success && redraw != FFFResult::InvalidState) {
            Fail(redraw, videoRenderer_.LastError(), "disc-still-redraw");
            return true;
        }
    }
    if (disc_->Still() && !videoFrameQueue_.empty()) {
        // A finite disc still is a presentation boundary. Keep the decoded
        // frame visible while the navigation VM waits; do not reopen the
        // demuxer or let the next VOBU replace it early.
        PumpVideoPresentation();
        if (videoRenderer_.HasPendingVideoPresentation()) return true;
    }
    TryReleaseAudioAfterVideoPresentation();
    ResolveAudioPrerollPressure();
    TryCompletePlaybackPreroll();
    if (PumpPendingAudioOutput()) return true;
    if (!pendingAudioPackets_.empty() && AudioNeedsData()) {
        DecodePendingPacket(false);
        return true;
    }
    // Start one complete EOF batch only when it can be admitted. When audio is
    // full, continue the video side below instead of flushing over pressure or
    // waiting on a first-video gate that this same worker still has to release.
    if (!audioDecoderDrained_ && pendingAudioPackets_.empty() &&
        !audioDecoderOutputPending_ && AudioNeedsData()) {
        audioDecoderDrained_ = true;
        if (audioDecoder_) DecodePacket(audioDecoder_, nullptr, false, format_);
        if (audioRenderer_ && tempoGraph_) (void)TempoAudio(nullptr, 0);
        if (audioRenderer_ && audioRenderer_->Finish() != FFFResult::Success) {
            Fail(FFFResult::FfmpegFailure, "Could not drain disc audio output.", "disc-audio-drain");
            return true;
        }
    }
    if (!pendingVideoPackets_.empty()) {
        if (VideoQueueSaturated()) {
            TryCompletePlaybackPreroll();
            TryReleaseAudioAfterVideoPresentation();
            UpdateDrainedAudioClock();
            if (!PumpVideoPresentation()) Sleep(1);
            return true;
        }
        DecodePendingPacket(true);
        return true;
    }
    if (!draining_) {
        draining_ = true;
        if (videoDecoder_) DecodePacket(videoDecoder_, nullptr, true, format_);
    }
    if (disc_->Still() && videoFrameQueue_.empty() && videoDecoder_) {
        // MPEG-2 still cells can hold delayed reference frames behind the first
        // drain call. Give the decoder a bounded second drain before the VM
        // timer is allowed to release the still.
        for (int attempt = 0; attempt < 4 && videoFrameQueue_.empty(); ++attempt)
            DecodePacket(videoDecoder_, nullptr, true, format_);
    }
    if (audioBlockedUntilVideoFrame_ && videoFrameQueue_.empty()) ReleaseAudioWithoutVideo();
    TryCompletePlaybackPreroll();
    // The last video frame can be later than the final audio sample. Once
    // audio drains, advance the clock before waiting for queued video.
    UpdateDrainedAudioClock();
    if (!videoFrameQueue_.empty()) {
        if (!PumpVideoPresentation()) Sleep(1);
        return true;
    }
    if (!audioDecoderDrained_) { Sleep(1); return true; }
    if (audioRenderer_ && audioRenderer_->Buffered100ns() > 0) {
        TryReleaseAudioAfterVideoPresentation(); Sleep(2); return true;
    }
    PublishDisc();
    if (!disc_->PollHold(true)) { Sleep(10); return true; }
    if (disc_->RestartRequired()) return ReopenDiscDemux();
    if (format_->pb) { format_->pb->eof_reached = 0; format_->pb->error = 0; }
    avformat_flush(format_);
    if (videoDecoder_) avcodec_flush_buffers(videoDecoder_);
    if (audioDecoder_) FlushDecoderContext(audioDecoder_);
    audioDecoderDrained_ = false;
    draining_ = discDrained_ = false;
    return true;
}
