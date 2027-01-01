// Link MonitorAcousticsControl.cpp. No extra definitions or libraries, renderer,
// device, asset, file I/O or network are needed for this control-state suite.
#include "3FP/Audio/MonitorAcousticsControl.h"

#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>

namespace {
using Control = MonitorAcousticsControl;
using Config = Control::Config;
using Snapshot = Control::Snapshot;
using U = Control::U;
std::size_t checks = 0;

void Check(bool value, const char* message) {
    ++checks;
    if (!value) throw std::runtime_error(message);
}
void SetPath(Config& config, const char16_t* path) {
    std::memset(config.sofaPath, 0, sizeof(config.sofaPath));
    std::size_t i = 0;
    while (path[i] && i + 1 < FFF3FP_MONITOR_ACOUSTICS_PATH) {
        config.sofaPath[i] = path[i];
        ++i;
    }
}
Config Request(U generation, U id, bool sofa = false) {
    auto config = Control::DefaultConfig(generation);
    config.requestId = id;
    config.sofaEnabled = sofa ? 1u : 0u;
    if (sofa) SetPath(config, u"C:\\hrtf\\asset.SOFA");
    return config;
}
Snapshot State(const Control& control) {
    Snapshot snapshot{};
    control.ReadSnapshot(snapshot);
    return snapshot;
}
Control::SofaStatus Active() {
    Control::SofaStatus status;
    status.requested = status.ready = status.active = true;
    status.sampleRate = 48000;
    status.reason = "SOFA active on adopted binaural block";
    return status;
}

void TestAbiAndDefaults() {
    static_assert(std::is_standard_layout_v<Config> && std::is_trivially_copyable_v<Config>);
    static_assert(std::is_standard_layout_v<Snapshot> && std::is_trivially_copyable_v<Snapshot>);
    Check(sizeof(Config) == 2096 && offsetof(Config, sofaPath) == 48, "config ABI");
    Check(sizeof(Snapshot) == 320 && offsetof(Snapshot, reason) == 64, "snapshot ABI");
    Check(alignof(Config) == 4 && alignof(Snapshot) == 4, "ABI packing");
    const auto config = Control::DefaultConfig(7);
    Check(config.size == sizeof(config) && config.version == 1 && config.generation == 7,
        "default config header");
    Check(!config.requestId && !config.sofaEnabled && !config.yawDegrees && !config.pitchDegrees &&
        !config.rollDegrees && !config.reservedRotation && !config.sofaPath[0], "default config values");
    for (auto reserved : config.reserved) Check(!reserved, "default reserved field");
    const Control control(7);
    const auto snapshot = State(control);
    Check(snapshot.size == sizeof(snapshot) && snapshot.version == 1 && snapshot.generation == 7,
        "default snapshot header");
    Check(!snapshot.requestId && !snapshot.appliedRequest && !snapshot.preparingRequest &&
        !snapshot.failedRequest && !snapshot.sofaRequested && !snapshot.sofaReady && !snapshot.sofaActive &&
        !snapshot.sofaReprepareRequired && !snapshot.sampleRate && !snapshot.reserved, "default snapshot values");
    Check(std::strstr(snapshot.reason, "disabled") != nullptr, "default fallback reason");
}

void TestValidation() {
    std::string error = "old error";
    const auto valid = Request(1, 1, true);
    Check(Control::Validate(valid, error) && error.empty(), "valid uppercase extension clears error");
    auto config = valid;
    config.yawDegrees = -180;
    config.pitchDegrees = 180;
    config.rollDegrees = -180;
    Check(Control::Validate(config, error), "inclusive rotation bounds");
    config.yawDegrees = 180;
    config.pitchDegrees = -180;
    config.rollDegrees = 180;
    Check(Control::Validate(config, error), "opposite rotation bounds");
    for (unsigned axis = 0; axis < 3; ++axis) {
        for (const float invalid : {180.01f, -180.01f, std::numeric_limits<float>::infinity(),
            -std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()}) {
            config = valid;
            if (axis == 0) config.yawDegrees = invalid;
            else if (axis == 1) config.pitchDegrees = invalid;
            else config.rollDegrees = invalid;
            Check(!Control::Validate(config, error) && !error.empty(), "invalid listener rotation");
        }
    }
    config = valid;
    config.generation = 0;
    Check(!Control::Validate(config, error), "generation zero");
    config = valid;
    config.requestId = 0;
    Check(!Control::Validate(config, error), "request zero");
    config = valid;
    config.size -= 4;
    Check(!Control::Validate(config, error), "wrong size");
    config = valid;
    config.version = 2;
    Check(!Control::Validate(config, error), "wrong version");
    for (unsigned i = 0; i < 3; ++i) {
        config = valid;
        config.reserved[i] = 1;
        Check(!Control::Validate(config, error), "reserved field");
    }
    config = valid;
    config.reservedRotation = 1;
    Check(!Control::Validate(config, error), "reserved rotation");
    config = valid;
    config.sofaEnabled = 2;
    Check(!Control::Validate(config, error), "flag bound");
    config = Request(1, 1);
    Check(Control::Validate(config, error), "disabled empty path");
    config.sofaEnabled = 1;
    Check(!Control::Validate(config, error), "enabled empty path");
    const char16_t* invalidPaths[] = {
        u"relative.sofa", u"C:asset.sofa", u"\\\\server\\asset.sofa", u"https://asset.sofa",
        u"C:\\asset.sofa:ads", u"C:\\asset?.sofa", u"C:\\asset.wav", u"C:\\a\n.sofa"
    };
    for (const auto* path : invalidPaths) {
        SetPath(config, path);
        Check(!Control::Validate(config, error), "invalid enabled path");
        config.sofaEnabled = 0;
        Check(!Control::Validate(config, error), "invalid dormant path");
        config.sofaEnabled = 1;
    }
    SetPath(config, u"C:/hrtf/\u4e2d\U0001F3A7.sofa");
    Check(Control::Validate(config, error), "valid UTF-16 surrogate pair");
    config.sofaPath[8] = 0xd800;
    Check(!Control::Validate(config, error), "unpaired high surrogate");
    SetPath(config, u"C:/hrtf/asset.sofa");
    config.sofaPath[8] = 0xdc00;
    Check(!Control::Validate(config, error), "unpaired low surrogate");
    for (auto& unit : config.sofaPath) unit = 'a';
    Check(!Control::Validate(config, error), "unterminated path");
}

void TestRequestsAndFailures() {
    Control control(7);
    std::string error;
    auto first = Request(7, 1, true);
    first.yawDegrees = 30;
    Check(control.Requested(first, error), "accept first");
    auto snapshot = State(control);
    Check(snapshot.requestId == 1 && !snapshot.appliedRequest && snapshot.sofaRequested &&
        !snapshot.sofaReady && !snapshot.sofaActive && !snapshot.yawDegrees, "request publishes intent only");
    Config out{};
    control.ReadConfig(out);
    Check(out.requestId == 1 && out.yawDegrees == 30, "read accepted config");
    Check(!control.Requested(first, error), "reject duplicate ID");
    auto invalid = Request(7, 99);
    invalid.rollDegrees = 181;
    Check(!control.Requested(invalid, error), "invalid request rejected");
    control.ReadConfig(out);
    Check(out.requestId == 1 && State(control).requestId == 1, "invalid request preserves accepted config");
    out.requestId = 123;
    Check(!control.Begin(7, 99, out) && out.requestId == 123, "unknown begin preserves output");
    auto active = Active();
    Control::Listener pose;
    pose.yawDegrees = 30;
    Check(!control.Complete(7, 1, active, pose), "unbegun completion rejected");
    Check(control.Begin(7, 1, out) && out.requestId == 1, "begin first");
    Check(State(control).preparingRequest == 1 && !State(control).appliedRequest, "preparing receipt");
    Check(control.Requested(Request(7, 2), error), "accept next while first prepares");
    Check(!control.Begin(7, 2, out), "only one preparation");
    Check(control.Complete(7, 1, active, pose), "old inflight completion accepted");
    snapshot = State(control);
    Check(snapshot.requestId == 2 && snapshot.appliedRequest == 1 && !snapshot.preparingRequest &&
        !snapshot.sofaRequested && snapshot.sofaActive && snapshot.yawDegrees == 30,
        "intent and applied runtime remain distinct");
    Check(!control.Complete(7, 1, active, pose) && !control.Fail(7, 1, "late"), "applied receipt is final");
    Check(control.Begin(7, 2, out), "begin second");
    Check(control.Fail(7, 2, "asset unavailable"), "second fails");
    snapshot = State(control);
    Check(snapshot.failedRequest == 2 && snapshot.appliedRequest == 1 && snapshot.sofaActive &&
        snapshot.yawDegrees == 30 && !snapshot.preparingRequest, "failure preserves graph and pose");
    active.reason = "updated runtime";
    Check(control.Publish(7, active, pose), "publish surviving runtime");
    snapshot = State(control);
    Check(std::strcmp(snapshot.reason, "asset unavailable") == 0 && snapshot.failedRequest == 2 &&
        snapshot.appliedRequest == 1, "runtime publication preserves latest failure");
    Check(!control.Begin(7, 2, out) && !control.Complete(7, 2, active, pose) &&
        !control.Fail(7, 2, "duplicate"), "failed receipt is final");
    Check(control.Requested(Request(7, 3, true), error) && control.Requested(Request(7, 4, true), error),
        "queue replacements");
    Check(!control.Begin(7, 3, out), "skip superseded queued request");
    Check(!control.Requested(Request(7, 3), error), "reject decreasing ID");
    Check(control.Begin(7, 4, out), "begin newest request");
    Check(control.Requested(Request(7, 5), error), "queue fifth");
    Check(control.Fail(7, 5, "new enqueue failed"), "queued failure allowed");
    Check(control.Fail(7, 4, "old preparation failed"), "old inflight failure retires");
    snapshot = State(control);
    Check(!snapshot.preparingRequest && snapshot.failedRequest == 5 &&
        std::strcmp(snapshot.reason, "new enqueue failed") == 0, "late failure cannot replace newer failure");
    Check(control.Requested(Request(7, 6, true), error) && control.Begin(7, 6, out), "recovery begins");
    Check(control.Complete(7, 6, active, pose), "recovery completes");
    snapshot = State(control);
    Check(snapshot.appliedRequest == 6 && snapshot.failedRequest == 5 &&
        std::strcmp(snapshot.reason, "updated runtime") == 0, "successful recovery shows runtime reason");

    Check(control.Requested(Request(7, 7), error) && control.Begin(7, 7, out), "begin seventh");
    Check(control.Requested(Request(7, 8), error) && control.Fail(7, 8, "eighth enqueue failed"),
        "new failure during preparation");
    Check(control.Complete(7, 7, active, pose), "older success after new failure");
    snapshot = State(control);
    Check(snapshot.appliedRequest == 7 && snapshot.failedRequest == 8 && snapshot.sofaActive &&
        std::strcmp(snapshot.reason, "eighth enqueue failed") == 0, "older success preserves latest failure");
    Check(!control.Fail(7, 99, "unknown"), "unknown failure rejected");
}

void TestRuntimeAndGenerations() {
    Control control(11);
    std::string error;
    Config out{};
    Check(control.Requested(Request(11, 1, true), error) && control.Begin(11, 1, out), "begin prepared node");
    auto status = Active();
    status.active = false;
    Control::Listener pose;
    pose.yawDegrees = 10;
    pose.pitchDegrees = -20;
    pose.rollDegrees = 30;
    Check(control.Complete(11, 1, status, pose), "apply prepared node");
    auto snapshot = State(control);
    Check(snapshot.appliedRequest == 1 && snapshot.sofaReady && !snapshot.sofaActive &&
        snapshot.sampleRate == 48000 && snapshot.yawDegrees == 10 && snapshot.pitchDegrees == -20 &&
        snapshot.rollDegrees == 30, "prepared does not mean audible");
    status.active = true;
    Check(control.Publish(11, status, pose) && State(control).sofaActive, "adopted block publishes active");
    status.ready = false;
    Check(control.Publish(11, status, pose) && !State(control).sofaActive, "active requires ready");
    status.ready = true;
    status.requested = false;
    Check(control.Publish(11, status, pose) && !State(control).sofaActive, "active requires runtime requested");
    status.ready = false;
    status.active = false;
    status.reprepareRequired = true;
    status.reason = "Graph invalidated; prepare required";
    Check(control.Publish(11, status, pose), "publish invalidated graph");
    snapshot = State(control);
    Check(snapshot.sofaReprepareRequired && !snapshot.sofaReady && !snapshot.sofaActive &&
        snapshot.appliedRequest == 1 && std::strcmp(snapshot.reason, status.reason.c_str()) == 0,
        "runtime invalidation keeps applied receipt");
    Check(control.Requested(Request(11, 2), error) && control.Begin(11, 2, out), "begin before reset");
    control.Reset(12);
    snapshot = State(control);
    Check(snapshot.generation == 12 && !snapshot.requestId && !snapshot.appliedRequest &&
        !snapshot.failedRequest && !snapshot.preparingRequest && !snapshot.sofaActive &&
        !snapshot.sofaReady && !snapshot.sofaReprepareRequired && !snapshot.yawDegrees &&
        !snapshot.pitchDegrees && !snapshot.rollDegrees && !snapshot.sampleRate, "reset revokes previous state");
    control.ReadConfig(out);
    Check(out.generation == 12 && !out.requestId && !out.sofaEnabled && !out.sofaPath[0], "reset revokes config");
    Check(!control.Publish(11, status, pose) && !control.Complete(11, 2, status, pose) &&
        !control.Fail(11, 2, "stale") && !control.Begin(11, 2, out), "stale worker generation rejected");
    Check(!control.Requested(Request(11, 3), error), "stale request generation rejected");
    Check(control.Requested(Request(12, 1), error) && control.Begin(12, 1, out), "new generation restarts IDs");
    std::string utf8 = "x";
    for (int i = 0; i < 100; ++i) utf8 += "\xe6\xb1\x89";
    Check(control.Fail(12, 1, utf8), "long UTF-8 failure");
    snapshot = State(control);
    Check(std::strlen(snapshot.reason) == 253 && snapshot.reason[255] == 0 &&
        static_cast<unsigned char>(snapshot.reason[252]) == 0x89, "failure reason truncates at UTF-8 boundary");
    Check(control.Requested(Request(12, 2), error) && control.Begin(12, 2, out), "begin UTF-8 runtime");
    status.reason = utf8;
    Check(control.Complete(12, 2, status, pose), "publish UTF-8 runtime");
    Check(std::strcmp(State(control).reason, snapshot.reason) == 0, "runtime reason also truncates safely");
    control.Reset(0);
    Check(!control.Requested(Request(12, 3), error) && !control.Publish(0, status, pose) &&
        !control.Begin(0, 1, out), "closed generation accepts no work");
    snapshot = State(control);
    Check(!snapshot.generation && !snapshot.requestId && !snapshot.appliedRequest && !snapshot.sofaActive,
        "closed snapshot has no previous runtime");
}

void TestConcurrentReads() {
    Control control(19);
    std::atomic<bool> done{false}, started{false}, coherent{true};
    std::thread reader([&] {
        do {
            const auto snapshot = State(control);
            Config config{};
            control.ReadConfig(config);
            if (snapshot.size != sizeof(snapshot) || snapshot.version != 1 || snapshot.generation != 19 ||
                snapshot.appliedRequest > snapshot.requestId || snapshot.yawDegrees != snapshot.pitchDegrees ||
                snapshot.pitchDegrees != snapshot.rollDegrees || snapshot.yawDegrees != static_cast<float>(snapshot.appliedRequest % 180) ||
                config.size != sizeof(config) || config.generation != 19 ||
                config.yawDegrees != config.pitchDegrees || config.pitchDegrees != config.rollDegrees ||
                config.yawDegrees != static_cast<float>(config.requestId % 180)) {
                coherent.store(false, std::memory_order_relaxed);
            }
            started.store(true, std::memory_order_release);
        } while (!done.load(std::memory_order_acquire));
    });
    while (!started.load(std::memory_order_acquire)) std::this_thread::yield();
    const auto live = Active();
    std::string error;
    Config out{};
    bool writerOkay = true;
    for (U id = 1; id <= 3000; ++id) {
        auto request = Request(19, id, true);
        request.yawDegrees = request.pitchDegrees = request.rollDegrees = static_cast<float>(id % 180);
        Control::Listener listener;
        listener.yawDegrees = listener.pitchDegrees = listener.rollDegrees = request.yawDegrees;
        if (!control.Requested(request, error) || !control.Begin(19, id, out) ||
            !control.Complete(19, id, live, listener)) {
            writerOkay = false;
            break;
        }
    }
    done.store(true, std::memory_order_release);
    reader.join();
    Check(writerOkay && State(control).appliedRequest == 3000, "3000 concurrent requests complete");
    Check(coherent.load(std::memory_order_relaxed), "concurrent reads observe whole snapshots and configs");
}
} // namespace

int main() {
    try {
        TestAbiAndDefaults();
        TestValidation();
        TestRequestsAndFailures();
        TestRuntimeAndGenerations();
        TestConcurrentReads();
        std::printf("MonitorAcousticsControlTests PASS checks=%zu config=%zu snapshot=%zu concurrent_requests=3000\n",
            checks, sizeof(Config), sizeof(Snapshot));
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "MonitorAcousticsControlTests FAIL after %zu checks: %s\n", checks, error.what());
        return 1;
    }
}
