#include "pch.h"
#include "3FP/Audio/MonitorAcousticsControl.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string_view>

namespace {
using U = MonitorAcousticsControl::U;
using Config = MonitorAcousticsControl::Config;
constexpr const char* DisabledReason = "SOFA disabled; using parametric binaural renderer";

bool Reject(std::string& error, const char* reason) {
    error = reason;
    return false;
}

bool AsciiLetter(std::uint16_t c) noexcept {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool ValidPath(const Config& config, std::string& error) {
    const auto* path = config.sofaPath;
    std::size_t length = 0;
    while (length < FFF3FP_MONITOR_ACOUSTICS_PATH && path[length]) ++length;
    if (length == FFF3FP_MONITOR_ACOUSTICS_PATH)
        return Reject(error, "SOFA path must be NUL-terminated within 1024 UTF-16 code units");
    if (!length) return !config.sofaEnabled || Reject(error, "SOFA enabled without an asset path");
    if (length < 3 || !AsciiLetter(path[0]) || path[1] != ':' || (path[2] != '\\' && path[2] != '/'))
        return Reject(error, "Expected an absolute local drive path to a .sofa file");
    for (std::size_t i = 0; i < length; ++i) {
        const auto c = path[i];
        if (c < 0x20 || (c >= 0x7f && c <= 0x9f) || c == '<' || c == '>' || c == '"' ||
            c == '|' || c == '?' || c == '*' || (c == ':' && i != 1))
            return Reject(error, "SOFA path contains invalid characters or an alternate data stream");
        if ((c >= 0xd800 && c <= 0xdbff &&
            (i + 1 == length || path[i + 1] < 0xdc00 || path[i + 1] > 0xdfff)) ||
            (c >= 0xdc00 && c <= 0xdfff &&
            (i == 0 || path[i - 1] < 0xd800 || path[i - 1] > 0xdbff)))
            return Reject(error, "SOFA path contains invalid UTF-16");
    }
    constexpr char suffix[] = ".sofa";
    if (length < 8) return Reject(error, "Expected a .sofa file path");
    for (std::size_t i = 0; i < sizeof(suffix) - 1; ++i) {
        auto c = path[length - (sizeof(suffix) - 1) + i];
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != static_cast<std::uint16_t>(suffix[i]))
            return Reject(error, "Expected a .sofa file path");
    }
    return true;
}

template<std::size_t N>
void CopyReason(char (&destination)[N], std::string_view source) noexcept {
    static_assert(N > 0);
    auto count = (std::min)(source.size(), N - 1);
    // Do not split the last UTF-8 code point in the public byte buffer. All
    // internal literals and engine reasons are UTF-8, including worker errors.
    if (count < source.size()) {
        while (count && (static_cast<unsigned char>(source[count]) & 0xc0) == 0x80) --count;
    }
    std::memset(destination, 0, N);
    if (count) std::memcpy(destination, source.data(), count);
}
}

MonitorAcousticsControl::Config MonitorAcousticsControl::DefaultConfig(U generation) noexcept {
    Config config{};
    config.size = sizeof(config);
    config.version = FFF3FP_MONITOR_ACOUSTICS_VERSION;
    config.generation = generation;
    return config;
}

bool MonitorAcousticsControl::Validate(const Config& config, std::string& error) {
    error.clear();
    if (config.size != sizeof(config) || config.version != FFF3FP_MONITOR_ACOUSTICS_VERSION)
        return Reject(error, "Unsupported monitor acoustics size or version");
    if (!config.generation || !config.requestId)
        return Reject(error, "Monitor acoustics requires nonzero generation and request ID");
    if (config.sofaEnabled > 1 || config.reserved[0] || config.reserved[1] ||
        config.reserved[2] || config.reservedRotation)
        return Reject(error, "Invalid monitor acoustics flag or reserved fields");
    if (!std::isfinite(config.yawDegrees) || !std::isfinite(config.pitchDegrees) ||
        !std::isfinite(config.rollDegrees) || std::fabs(config.yawDegrees) > 180.0f ||
        std::fabs(config.pitchDegrees) > 180.0f || std::fabs(config.rollDegrees) > 180.0f)
        return Reject(error, "Listener rotation requires finite yaw/pitch/roll in [-180,180]");
    return ValidPath(config, error);
}

MonitorAcousticsControl::MonitorAcousticsControl(U generation) noexcept { ResetLocked(generation); }

void MonitorAcousticsControl::ResetLocked(U generation) noexcept {
    requested_ = DefaultConfig(generation);
    snapshot_ = {};
    snapshot_.size = sizeof(snapshot_);
    snapshot_.version = FFF3FP_MONITOR_ACOUSTICS_VERSION;
    snapshot_.generation = generation;
    CopyReason(runtimeReason_, DisabledReason);
    CopyReason(failureReason_, std::string_view{});
    RefreshReasonLocked();
}

void MonitorAcousticsControl::Reset(U generation) noexcept {
    std::lock_guard lock(mutex_);
    ResetLocked(generation);
}

bool MonitorAcousticsControl::Requested(const Config& config, std::string& error) {
    if (!Validate(config, error)) return false;
    std::lock_guard lock(mutex_);
    if (config.generation != snapshot_.generation)
        return Reject(error, "Stale monitor acoustics generation");
    if (config.requestId <= requested_.requestId)
        return Reject(error, "Monitor acoustics request ID must increase within the generation");
    requested_ = config;
    snapshot_.requestId = config.requestId;
    snapshot_.sofaRequested = config.sofaEnabled;
    RefreshReasonLocked();
    return true;
}

bool MonitorAcousticsControl::Begin(U generation, U requestId, Config& out) noexcept {
    std::lock_guard lock(mutex_);
    if (!generation || generation != snapshot_.generation || !requestId ||
        requestId != requested_.requestId || snapshot_.preparingRequest ||
        snapshot_.appliedRequest == requestId || snapshot_.failedRequest == requestId) return false;
    out = requested_;
    snapshot_.preparingRequest = requestId;
    RefreshReasonLocked();
    return true;
}

bool MonitorAcousticsControl::Complete(U generation, U requestId, const SofaStatus& status,
    const Listener& listener) noexcept {
    std::lock_guard lock(mutex_);
    if (!generation || generation != snapshot_.generation || !requestId ||
        snapshot_.preparingRequest != requestId) return false;
    snapshot_.appliedRequest = requestId;
    snapshot_.preparingRequest = 0;
    PublishLocked(status, listener);
    RefreshReasonLocked();
    return true;
}

bool MonitorAcousticsControl::Fail(U generation, U requestId, const std::string& reason) noexcept {
    std::lock_guard lock(mutex_);
    if (!generation || generation != snapshot_.generation || !requestId ||
        (snapshot_.preparingRequest != requestId && requested_.requestId != requestId) ||
        snapshot_.appliedRequest == requestId || snapshot_.failedRequest == requestId) return false;
    if (snapshot_.preparingRequest == requestId) snapshot_.preparingRequest = 0;
    // A newer queued request can already have failed (e.g. enqueue failure)
    // while this older request was being prepared. Never replace that newer
    // failure receipt/reason with a late failure from the old preparation.
    if (requestId > snapshot_.failedRequest) {
        snapshot_.failedRequest = requestId;
        CopyReason(failureReason_, reason.empty() ? "Monitor acoustics preparation failed" : std::string_view(reason));
    }
    RefreshReasonLocked();
    return true;
}

bool MonitorAcousticsControl::Publish(U generation, const SofaStatus& status, const Listener& listener) noexcept {
    std::lock_guard lock(mutex_);
    if (!generation || generation != snapshot_.generation) return false;
    PublishLocked(status, listener);
    RefreshReasonLocked();
    return true;
}

void MonitorAcousticsControl::PublishLocked(const SofaStatus& status, const Listener& listener) noexcept {
    snapshot_.sofaReady = status.ready ? 1u : 0u;
    snapshot_.sofaActive = status.active && status.ready && status.requested ? 1u : 0u;
    snapshot_.sofaReprepareRequired = status.reprepareRequired ? 1u : 0u;
    snapshot_.sampleRate = status.sampleRate;
    snapshot_.yawDegrees = listener.yawDegrees;
    snapshot_.pitchDegrees = listener.pitchDegrees;
    snapshot_.rollDegrees = listener.rollDegrees;
    CopyReason(runtimeReason_, status.reason);
}

void MonitorAcousticsControl::RefreshReasonLocked() noexcept {
    if (snapshot_.requestId && snapshot_.failedRequest == snapshot_.requestId)
        CopyReason(snapshot_.reason, failureReason_);
    else if (snapshot_.requestId && snapshot_.preparingRequest == snapshot_.requestId)
        CopyReason(snapshot_.reason, "Preparing monitor acoustics request");
    else if (snapshot_.requestId != snapshot_.appliedRequest)
        CopyReason(snapshot_.reason, "Monitor acoustics request queued");
    else CopyReason(snapshot_.reason, runtimeReason_);
}

void MonitorAcousticsControl::ReadConfig(Config& out) const noexcept {
    std::lock_guard lock(mutex_);
    out = requested_;
}

void MonitorAcousticsControl::ReadSnapshot(Snapshot& out) const noexcept {
    std::lock_guard lock(mutex_);
    out = snapshot_;
}
