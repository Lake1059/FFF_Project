#include "pch.h"
#include "3FP/Core/PlayerSession.h"

#include <algorithm>
#include <bit>
#include <string>

namespace {
using U = std::uint32_t;

template<class T>
bool MonitorAbi(const T* value, U version) noexcept {
    return value && value->size == sizeof(T) && value->version == version;
}

std::wstring SofaPath(const std::uint16_t* path) {
    std::wstring result;
    if (!path) return result;
    for (std::size_t index = 0; index < FFF3FP_MONITOR_ACOUSTICS_PATH && path[index]; ++index)
        result.push_back(static_cast<wchar_t>(path[index]));
    return result;
}
}

int PlayerSession::HrtfPreviewControl(U generation, U rate, const float* stereo,
    U frames, U command) noexcept {
    auto& monitor = audioRuntimeState_.monitor;
    if (!generation || monitor.Generation() != generation) return -1;
    if (command == 0) {
        monitor.StopTest();
        return 0;
    }
    if (command == 2) return static_cast<int>(monitor.PreviewStatus());
    if (command != 1 || !stereo || frames != rate ||
        (rate != 44100 && rate != 48000 && rate != 96000)) return -1;
    {
        std::lock_guard lock(snapshotMutex_);
        if (publishedSnapshot_.state != FFF3FPState::Playing ||
            publishedSnapshot_.selectedAudioStream < 0) return -1;
    }
    // The device checks live volume, route, target and CUT again per packet.
    return monitor.PreviewHrtf(generation, rate, stereo, frames) ? 1 : -1;
}

FFFResult PlayerSession::SetMonitorProcessingConfig(
    const FFF3FPMonitorProcessingConfig* config) noexcept {
    if (!MonitorAbi(config, FFF3FP_MONITOR_PROCESSING_VERSION) || !config->requestId)
        return FFFResult::InvalidArgument;
    const auto generation = audioRuntimeState_.monitor.Generation();
    if (!config->generation || config->generation != generation)
        return FFFResult::InvalidState;
    // Validate everything that does not depend on a live endpoint now; Create
    // repeats the full validation against the actual format before installation.
    U rate = 48000, channels = FFF3FP_MONITOR_PROCESSING_CHANNELS, mask = 0;
    if (audioRenderer_) {
        rate = audioRenderer_->OutputSampleRate();
        channels = audioRenderer_->OutputChannels();
        mask = audioRenderer_->OutputChannelMask();
    }
    if (rate < 8000 || rate > 192000 || !channels || channels > FFF3FP_MONITOR_PROCESSING_CHANNELS) {
        rate = 48000;
        channels = FFF3FP_MONITOR_PROCESSING_CHANNELS;
        mask = 0;
    }
    if (!mask) mask = channels >= 32 ? 0xffffffffu : ((1u << channels) - 1u);
    std::string error;
    if (!MonitorProcessor::ValidateConfig(*config, rate, channels, mask, error))
        return FFFResult::InvalidArgument;
    {
        std::lock_guard lock(monitorControlMutex_);
        if (monitorProcessingConfig_.generation != generation)
            monitorProcessingConfig_ = MonitorProcessor::DefaultConfig(generation);
        monitorProcessingConfig_ = *config;
        monitorProcessingRequested_ = config->requestId;
        monitorProcessingPreparing_ = 0;
        monitorProcessingFailed_ = 0;
    }
    return Enqueue([this] { SyncMonitorControls(); })
        ? FFFResult::Success : FFFResult::InvalidState;
}

FFFResult PlayerSession::ApplyMonitorProcessingCommand(
    const FFF3FPMonitorProcessingCommand* command) noexcept {
    if (!MonitorAbi(command, FFF3FP_MONITOR_PROCESSING_VERSION))
        return FFFResult::InvalidArgument;
    if (command->generation != audioRuntimeState_.monitor.Generation())
        return FFFResult::InvalidState;
    std::shared_ptr<MonitorProcessor> processor;
    {
        std::lock_guard lock(monitorControlMutex_);
        processor = monitorProcessingPrepared_;
    }
    // Apply is the processor's own bounded mailbox; it may run concurrently
    // with the device producer and never touches a renderer pointer.
    if (!processor || !processor->Apply(*command)) return FFFResult::InvalidState;
    return FFFResult::Success;
}

FFFResult PlayerSession::SetMonitorAcousticsConfig(
    const FFF3FPMonitorAcousticsConfig* config) noexcept {
    std::string error;
    if (!MonitorAcousticsControl::Validate(*config, error)) return FFFResult::InvalidArgument;
    const auto generation = audioRuntimeState_.monitor.Generation();
    if (config->generation != generation) return FFFResult::InvalidState;
    // Endpoint replacement publishes the new monitor generation before the
    // queued SyncMonitorControls pass can roll the acoustics controller over.
    // A host that reacts to the published generation must still be able to
    // queue its first SOFA request without depending on that queue timing.
    MonitorAcousticsControl::Snapshot acoustics{};
    monitorAcoustics_.ReadSnapshot(acoustics);
    if (acoustics.generation != generation) monitorAcoustics_.Reset(generation);
    if (!monitorAcoustics_.Requested(*config, error)) return FFFResult::InvalidState;
    {
        std::lock_guard lock(monitorControlMutex_);
        monitorAcousticsRequestedConfig_ = *config;
    }
    return Enqueue([this] { SyncMonitorControls(); })
        ? FFFResult::Success : FFFResult::InvalidState;
}

void PlayerSession::SyncMonitorControls() noexcept {
    try {
        const auto generation = audioRuntimeState_.monitor.Generation();
        MonitorAcousticsControl::Config desiredAcoustics{};
        {
            std::lock_guard lock(monitorControlMutex_);
            // Closed monitor adds no locks to the audio path.
            if (!monitorProcessingRequested_ && !monitorProcessingInstalledRequest_ &&
                !monitorAcousticsRequestedConfig_.requestId) return;
            desiredAcoustics = monitorAcousticsRequestedConfig_;
        }
        if (audioRenderer_)
            audioRenderer_->SetMonitorProcessingBypass(audioRuntimeState_.monitor.DesiredBypassed());

        // ---- device monitor processor ---------------------------------------
        bool prepare = false, disable = false;
        FFF3FPMonitorProcessingConfig desired{};
        U prepareRequest = 0;
        {
            std::lock_guard lock(monitorControlMutex_);
            if (monitorProcessingConfig_.generation != generation) {
                monitorProcessingConfig_ = MonitorProcessor::DefaultConfig(generation);
                monitorProcessingPrepared_.reset();
                monitorProcessingInstalledRequest_ = 0;
                monitorProcessingPreparing_ = 0;
                monitorProcessingFailed_ = 0;
                monitorProcessingRequested_ = 0;
                monitorProcessingSnapshot_ = {};
                monitorProcessingEnabled_ = false;
            }
            if (!monitorProcessingConfig_.requestId) {
                disable = monitorProcessingInstalledRequest_ != 0;
            } else if (monitorProcessingConfig_.requestId != monitorProcessingInstalledRequest_ &&
                monitorProcessingConfig_.requestId != monitorProcessingFailed_ &&
                monitorProcessingConfig_.requestId != monitorProcessingPreparing_) {
                desired = monitorProcessingConfig_;
                prepare = true;
                prepareRequest = desired.requestId;
                monitorProcessingPreparing_ = prepareRequest;
            }
        }
        if (prepare && audioRenderer_) {
            const auto rate = audioRenderer_->OutputSampleRate();
            const auto channels = static_cast<U>(audioRenderer_->OutputChannels());
            const auto mask = audioRenderer_->OutputChannelMask();
            std::shared_ptr<MonitorProcessor> processor;
            std::string error;
            bool valid = rate >= 8000 && rate <= 192000 && channels >= 1 &&
                channels <= FFF3FP_MONITOR_PROCESSING_CHANNELS;
            if (valid && desired.enabled)
                processor = MonitorProcessor::Create(desired, rate, channels, mask,
                    MonitorProcessor::MaximumBlockFrames, error);
            if (valid && (!desired.enabled || processor) &&
                audioRenderer_->SetMonitorProcessing(processor)) {
                std::lock_guard lock(monitorControlMutex_);
                if (monitorProcessingConfig_.generation == generation &&
                    monitorProcessingConfig_.requestId == prepareRequest) {
                    monitorProcessingPrepared_ = processor;
                    monitorProcessingInstalledRequest_ = prepareRequest;
                    monitorProcessingPreparing_ = 0;
                    monitorProcessingFailed_ = 0;
                    monitorProcessingEnabled_ = desired.enabled != 0;
                    FFF3FPMonitorProcessingSnapshot snapshot{};
                    if (processor) {
                        processor->Read(snapshot);
                        snapshot.generation = generation;
                        snapshot.requestId = prepareRequest;
                        snapshot.appliedRequest = prepareRequest;
                    }
                    monitorProcessingSnapshot_ = snapshot;
                }
            } else {
                // A failed (re)prepare must not leave the previous processor in
                // the chain: the host would report the new request as failed
                // while the device kept applying an older calibration. Bypass
                // first, then record the failure and surface why.
                bool bypassInstalled = false;
                {
                    std::lock_guard lock(monitorControlMutex_);
                    if (monitorProcessingPreparing_ == prepareRequest) {
                        monitorProcessingPreparing_ = 0;
                        monitorProcessingFailed_ = prepareRequest;
                    }
                    if (monitorProcessingInstalledRequest_ != 0) {
                        monitorProcessingPrepared_.reset();
                        monitorProcessingInstalledRequest_ = 0;
                        monitorProcessingSnapshot_ = {};
                        monitorProcessingEnabled_ = false;
                        bypassInstalled = true;
                    }
                }
                if (bypassInstalled) {
                    (void)audioRenderer_->SetMonitorProcessing(nullptr);
                    ReportError(FFFResult::InvalidArgument,
                        error.empty()
                            ? std::string("The monitor processing configuration could not be applied; device calibration was bypassed instead of keeping the previous filter.")
                            : std::string("The monitor processing configuration could not be applied (") +
                                error + "); device calibration was bypassed instead of keeping the previous filter.",
                        "monitor-processing");
                }
            }
        }
        if (disable && audioRenderer_ && audioRenderer_->SetMonitorProcessing(nullptr)) {
            std::lock_guard lock(monitorControlMutex_);
            monitorProcessingPrepared_.reset();
            monitorProcessingInstalledRequest_ = 0;
            monitorProcessingSnapshot_ = {};
            monitorProcessingEnabled_ = false;
        }
        {
            std::lock_guard lock(monitorControlMutex_);
            if (monitorProcessingPrepared_ && monitorProcessingInstalledRequest_) {
                FFF3FPMonitorProcessingSnapshot snapshot{};
                monitorProcessingPrepared_->Read(snapshot);
                snapshot.generation = generation;
                snapshot.requestId = monitorProcessingInstalledRequest_;
                snapshot.appliedRequest = monitorProcessingInstalledRequest_;
                snapshot.preparingRequest = monitorProcessingPreparing_;
                snapshot.failedRequest = monitorProcessingFailed_;
                monitorProcessingSnapshot_ = snapshot;
            }
        }

        // ---- SOFA / manual listener rotation ---------------------------------
        MonitorAcousticsControl::Snapshot acoustics{};
        monitorAcoustics_.ReadSnapshot(acoustics);
        if (acoustics.generation != generation) {
            monitorAcoustics_.Reset(generation);
            {
                std::lock_guard lock(monitorControlMutex_);
                desiredAcoustics = MonitorAcousticsControl::DefaultConfig(generation);
                monitorAcousticsRequestedConfig_ = desiredAcoustics;
            }
            monitorAcousticsBridge_ = nullptr;
            monitorAcoustics_.ReadSnapshot(acoustics);
        }
        if (!spatialAudioBridge_) return;
        if (monitorAcousticsBridge_ != spatialAudioBridge_.get()) {
            // A replacement graph starts with no SOFA node and no applied pose.
            monitorAcoustics_.Reset(generation);
            {
                std::lock_guard lock(monitorControlMutex_);
                desiredAcoustics = monitorAcousticsRequestedConfig_;
            }
            if (desiredAcoustics.generation == generation && desiredAcoustics.requestId) {
                std::string error;
                monitorAcoustics_.Requested(desiredAcoustics, error);
            }
            monitorAcousticsBridge_ = spatialAudioBridge_.get();
            monitorAcoustics_.ReadSnapshot(acoustics);
        }
        MonitorAcousticsControl::Config requested{};
        monitorAcoustics_.ReadConfig(requested);
        if (requested.requestId && requested.requestId != acoustics.appliedRequest &&
            requested.requestId != acoustics.failedRequest) {
            MonitorAcousticsControl::Config preparing{};
            if (monitorAcoustics_.Begin(generation, requested.requestId, preparing)) {
                std::string error;
                bool ok = spatialAudioBridge_->SetMonitorRotation(preparing.yawDegrees,
                    preparing.pitchDegrees, preparing.rollDegrees, error);
                if (ok) {
                    if (preparing.sofaEnabled)
                        ok = spatialAudioBridge_->PrepareSofa(SofaPath(preparing.sofaPath), error);
                    else
                        spatialAudioBridge_->DisableSofa();
                }
                if (ok)
                    monitorAcoustics_.Complete(generation, requested.requestId,
                        spatialAudioBridge_->SofaStatus(), spatialAudioBridge_->MonitorRotation());
                else
                    monitorAcoustics_.Fail(generation, requested.requestId, error);
            }
        }
        monitorAcoustics_.Publish(generation, spatialAudioBridge_->SofaStatus(),
            spatialAudioBridge_->MonitorRotation());
    } catch (...) {
    }
}

void PlayerSession::PublishMonitorControls() noexcept {
    SyncMonitorControls();
}

void PlayerSession::RevokeMonitorControls() noexcept {
    try {
        const auto generation = audioRuntimeState_.monitor.Generation();
        monitorAcoustics_.Reset(generation);
        monitorAcousticsBridge_ = nullptr;
        {
            std::lock_guard lock(monitorControlMutex_);
            monitorAcousticsRequestedConfig_ = MonitorAcousticsControl::DefaultConfig(generation);
            monitorProcessingPrepared_.reset();
            monitorProcessingInstalledRequest_ = 0;
            monitorProcessingRequested_ = 0;
            monitorProcessingPreparing_ = 0;
            monitorProcessingFailed_ = 0;
            monitorProcessingSnapshot_ = {};
            monitorProcessingEnabled_ = false;
        }
        if (audioRenderer_) audioRenderer_->SetMonitorProcessing(nullptr);
    } catch (...) {
    }
}

FFFResult PlayerSession::GetMonitorBypassState(FFF3FPMonitorBypassState* out) noexcept {
    if (!MonitorAbi(out, FFF3FP_MONITOR_VERSION)) return FFFResult::InvalidArgument;
    audioRuntimeState_.monitor.ReadBypass(*out);
    return FFFResult::Success;
}

FFFResult PlayerSession::GetMonitorProcessingConfig(FFF3FPMonitorProcessingConfig* out) noexcept {
    if (!MonitorAbi(out, FFF3FP_MONITOR_PROCESSING_VERSION)) return FFFResult::InvalidArgument;
    try {
        std::lock_guard lock(monitorControlMutex_);
        const auto generation = audioRuntimeState_.monitor.Generation();
        *out = monitorProcessingConfig_.generation == generation ? monitorProcessingConfig_ :
            MonitorProcessor::DefaultConfig(generation);
        return FFFResult::Success;
    } catch (...) { return FFFResult::NativeFailure; }
}

FFFResult PlayerSession::GetMonitorProcessingSnapshot(FFF3FPMonitorProcessingSnapshot* out) noexcept {
    if (!MonitorAbi(out, FFF3FP_MONITOR_PROCESSING_VERSION)) return FFFResult::InvalidArgument;
    try {
        std::lock_guard lock(monitorControlMutex_);
        const auto generation = audioRuntimeState_.monitor.Generation();
        // A device can detach before the next worker tick. Never expose the
        // preceding endpoint's measured frames, latency or request receipts.
        *out = {};
        out->size = sizeof(*out);
        out->version = FFF3FP_MONITOR_PROCESSING_VERSION;
        out->generation = generation;
        if (monitorProcessingConfig_.generation == generation) {
            if (monitorProcessingSnapshot_.generation == generation) *out = monitorProcessingSnapshot_;
            out->requestId = monitorProcessingRequested_;
            out->preparingRequest = monitorProcessingPreparing_;
            out->failedRequest = monitorProcessingFailed_;
        }
        return FFFResult::Success;
    } catch (...) { return FFFResult::NativeFailure; }
}

FFFResult PlayerSession::GetMonitorAcousticsConfig(FFF3FPMonitorAcousticsConfig* out) noexcept {
    if (!MonitorAbi(out, FFF3FP_MONITOR_ACOUSTICS_VERSION)) return FFFResult::InvalidArgument;
    monitorAcoustics_.ReadConfig(*out);
    const auto generation = audioRuntimeState_.monitor.Generation();
    if (out->generation != generation) *out = MonitorAcousticsControl::DefaultConfig(generation);
    return FFFResult::Success;
}

FFFResult PlayerSession::GetMonitorAcousticsSnapshot(FFF3FPMonitorAcousticsSnapshot* out) noexcept {
    if (!MonitorAbi(out, FFF3FP_MONITOR_ACOUSTICS_VERSION)) return FFFResult::InvalidArgument;
    monitorAcoustics_.ReadSnapshot(*out);
    const auto generation = audioRuntimeState_.monitor.Generation();
    if (out->generation != generation) MonitorAcousticsControl(generation).ReadSnapshot(*out);
    return FFFResult::Success;
}
