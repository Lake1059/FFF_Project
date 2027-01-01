#pragma once
#include "3FP/Api/FFF.Player.MonitorAcoustics.h"
#include "3FP/Spatial/SpatialTypes.h"
#include <cstdint>
#include <mutex>
#include <string>

// PlayerSession-owned control and worker receipts. This class neither reads a
// renderer nor calls a device/bridge. All methods take its short state mutex;
// none may be called by an audio device callback. The caller serializes actual
// graph preparation/application on the spatial worker outside this mutex.
class MonitorAcousticsControl final {
public:
    using U = std::uint32_t;
    using Config = FFF3FPMonitorAcousticsConfig;
    using Snapshot = FFF3FPMonitorAcousticsSnapshot;
    using SofaStatus = FFFPlayer::Spatial::SofaNodeStatus;
    using Listener = FFFPlayer::Spatial::ListenerState;

    static Config DefaultConfig(U generation = 0) noexcept;
    // Pure validation, including bounded UTF-16/local .sofa path syntax. It
    // performs no file I/O: availability and content are checked by the worker.
    static bool Validate(const Config& config, std::string& error);
    explicit MonitorAcousticsControl(U generation = 0) noexcept;
    MonitorAcousticsControl(const MonitorAcousticsControl&) = delete;
    MonitorAcousticsControl& operator=(const MonitorAcousticsControl&) = delete;

    // A generation change revokes pending work, applied receipts and old pose.
    // The session must also revoke its worker graph before rendering again.
    void Reset(U generation) noexcept;
    // Accept one strictly increasing, nonzero request in the current nonzero
    // generation. This publishes intent only and never claims it was applied.
    bool Requested(const Config& config, std::string& error);
    // The serial worker skips superseded queued requests. Once begun, a request
    // may finish even if another request arrives; its receipt keeps its own ID.
    bool Begin(U generation, U requestId, Config& out) noexcept;
    bool Complete(U generation, U requestId, const SofaStatus& status,
        const Listener& listener) noexcept;
    // Failure preserves the previous applied receipt, pose and graph flags.
    // Publish can subsequently refresh that surviving graph's actual status.
    bool Fail(U generation, U requestId, const std::string& reason) noexcept;
    // Worker only, e.g. after an adopted Pump. This never advances applied IDs;
    // UI reads use the fixed copy and never dereference the spatial renderer.
    bool Publish(U generation, const SofaStatus& status, const Listener& listener) noexcept;
    void ReadConfig(Config& out) const noexcept;
    void ReadSnapshot(Snapshot& out) const noexcept;

private:
    void ResetLocked(U generation) noexcept;
    void PublishLocked(const SofaStatus& status, const Listener& listener) noexcept;
    void RefreshReasonLocked() noexcept;
    mutable std::mutex mutex_;
    Config requested_{};
    Snapshot snapshot_{};
    char runtimeReason_[FFF3FP_MONITOR_ACOUSTICS_REASON]{};
    char failureReason_[FFF3FP_MONITOR_ACOUSTICS_REASON]{};
};
