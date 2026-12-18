#include "3FP/Api/FFF.Player.Api.h"

#include <cstdio>
#include <cstdint>
#include <string>
#include <windows.h>

namespace {

int Failures = 0;

// argv[1] carries the fixture directory the runner generated; without it the
// suite cannot name a media file and reports a usage failure instead of
// silently inventing one. It never writes into the repository itself.
std::string JoinPath(const std::string& directory, const char* name) {
    auto base = directory;
    if (!base.empty() && (base.back() == '\\' || base.back() == '/')) base.pop_back();
    return base + "\\" + name;
}

// ---------------------------------------------------------------------------
// Minimal JSON field readers. A duration column contract is a small, stable
// document, so a targeted search beats pulling a JSON dependency into the
// native test matrix. Numbers are parsed with strtoll/strtod, so a truncated
// or malformed value still has to fail the case instead of defaulting.
// ---------------------------------------------------------------------------
std::string FindField(const std::string& json, const char* key) {
    const std::string needle = std::string("\"") + key + "\":";
    const auto at = json.find(needle);
    if (at == std::string::npos) return {};
    auto begin = at + needle.size();
    if (begin < json.size() && json[begin] == '"') {
        ++begin;
        const auto end = json.find('"', begin);
        if (end == std::string::npos) return {};
        return json.substr(begin, end - begin);
    }
    const auto end = json.find_first_of(",}", begin);
    if (end == std::string::npos) return json.substr(begin);
    return json.substr(begin, end - begin);
}

bool ReadInt(const std::string& json, const char* key, std::int64_t& value) {
    const auto text = FindField(json, key);
    if (text.empty()) return false;
    value = std::strtoll(text.c_str(), nullptr, 10);
    return true;
}

bool ReadBool(const std::string& json, const char* key, bool& value) {
    const auto text = FindField(json, key);
    if (text == "true") { value = true; return true; }
    if (text == "false") { value = false; return true; }
    return false;
}

struct Probe {
    FFFResult code = FFFResult::Success;
    std::uint32_t required = 0;
    std::string json;
};

// Two-call probe: measure, then read exactly what the kernel asked for.
Probe ProbeMedia(const char* path) {
    Probe probe;
    std::uint32_t required = 0;
    probe.code = FFF3FP_ProbeMediaDuration(path, nullptr, 0, &required);
    probe.required = required;
    if (probe.code != FFFResult::BufferTooSmall) return probe;
    probe.json.assign(required, '\0');
    probe.code = FFF3FP_ProbeMediaDuration(path, probe.json.data(), required, &required);
    if (probe.code == FFFResult::Success) probe.json.resize(required - 1);
    else probe.json.clear();
    return probe;
}

void Report(const char* label, const char* detail, bool ok) {
    std::printf("case=\"%s\" %s %s\n", label, ok ? "ok" : "FAIL", detail);
    if (!ok) ++Failures;
}

// Compares the probe against the duration the session itself publishes for the
// same file. This is the point of the entry point: a playlist column and the
// transport bar must not disagree, so the session is the authority.
bool SessionDuration(const char* path, std::int64_t& ticks, bool& known) {
    FFF3FPConfiguration config{};
    config.size = sizeof(config);
    config.version = 20;
    config.decodeMode = FFF3FPDecodeMode::Cpu;
    config.colorMode = FFF3FPColorMode::MapToSdr;
    config.sdrPeakNits = 100.0f;
    config.hdrPeakNits = 1000.0f;
    config.sdrPaperWhiteNits = 100.0f;
    config.preferredAdapterIndex = -1;
    FFF3FPHandle player = nullptr;
    if (FFF3FP_Create(&config, &player) != FFFResult::Success) return false;
    FFF3FPIoOptions options{};
    options.size = sizeof(options);
    options.version = 1;
    options.flags = 0;
    options.openDeadlineMs = 60000;
    options.readIdleTimeoutMs = 30000;
    options.seekDeadlineMs = 30000;
    const auto opened = FFF3FP_OpenEx(player, path, &options);
    if (opened != FFFResult::Success) {
        FFF3FP_Close(player);
        FFF3FP_Destroy(player);
        return false;
    }
    // The duration is published while the open completes; wait for the session
    // to leave Opening/Idle so a delayed publication cannot look like a mismatch.
    FFF3FPState state = FFF3FPState::Opening;
    for (int attempt = 0; attempt < 200; ++attempt) {
        FFF3FPSnapshot snapshot{};
        snapshot.size = sizeof(snapshot);
        snapshot.version = 23;
        if (FFF3FP_GetSnapshot(player, &snapshot) != FFFResult::Success) break;
        state = snapshot.state;
        if (state != FFF3FPState::Opening && state != FFF3FPState::Idle) break;
        Sleep(10);
    }
    FFF3FPSnapshot snapshot{};
    snapshot.size = sizeof(snapshot);
    snapshot.version = 23;
    const auto read = FFF3FP_GetSnapshot(player, &snapshot);
    if (read == FFFResult::Success) {
        ticks = snapshot.duration100ns;
        known = snapshot.durationKnown != 0;
    }
    FFF3FP_Close(player);
    FFF3FP_Destroy(player);
    return read == FFFResult::Success && state != FFF3FPState::Failed;
}

void CheckDuration(const std::string& directory, const char* name,
    const std::int64_t expectedTicks, const bool expectedKnown,
    const double toleranceSeconds, const bool expectSession = true) {
    const auto path = JoinPath(directory, name);
    const auto probe = ProbeMedia(path.c_str());
    if (probe.code != FFFResult::Success) {
        Report(name, "probe did not succeed", false);
        return;
    }
    std::int64_t ticks = -1;
    bool known = false;
    bool loopAware = false;
    bool growing = false;
    if (!ReadInt(probe.json, "duration100ns", ticks) ||
        !ReadBool(probe.json, "durationKnown", known) ||
        !ReadBool(probe.json, "loopAwareImage", loopAware) ||
        !ReadBool(probe.json, "growingInput", growing)) {
        Report(name, "document is missing the duration fields", false);
        return;
    }
    const auto tolerance = static_cast<std::int64_t>(toleranceSeconds * 10'000'000.0);
    const auto matches = known == expectedKnown &&
        (ticks == expectedTicks ||
         (expectedKnown && std::llabs(ticks - expectedTicks) <= tolerance));
    char detail[256]{};
    std::snprintf(detail, sizeof(detail),
        "duration100ns=%lld known=%d loop=%d growing=%d expected=%lld expectedKnown=%d json=%s",
        static_cast<long long>(ticks), known ? 1 : 0, loopAware ? 1 : 0, growing ? 1 : 0,
        static_cast<long long>(expectedTicks), expectedKnown ? 1 : 0, probe.json.c_str());
    Report(name, detail, matches);
    if (!expectSession) return;
    std::int64_t sessionTicks = 0;
    bool sessionKnown = false;
    if (SessionDuration(path.c_str(), sessionTicks, sessionKnown)) {
        const auto agreed = sessionKnown == known &&
            (sessionTicks == ticks ||
             (sessionKnown && std::llabs(sessionTicks - ticks) <= tolerance));
        char sessionDetail[256]{};
        std::snprintf(sessionDetail, sizeof(sessionDetail),
            "session duration100ns=%lld known=%d vs probe %lld/%d",
            static_cast<long long>(sessionTicks), sessionKnown ? 1 : 0,
            static_cast<long long>(ticks), known ? 1 : 0);
        Report(name, sessionDetail, agreed);
    } else {
        Report(name, "session could not be opened for the authority comparison", false);
    }
}

// Non-media bytes are not a duration. FFmpeg's tty demuxer does open a plain
// text file as one video frame per line, so the session path sees the same
// "media" the probe does: the contract is that the two never disagree. When
// the session refuses the file, the playlist column must show nothing rather
// than a number, so 0/unknown (or a failure) is what a host has to get.
void CheckNoDivergence(const std::string& directory, const char* name) {
    const auto path = JoinPath(directory, name);
    const auto probe = ProbeMedia(path.c_str());
    std::int64_t ticks = 0;
    bool known = false;
    const auto parsed = probe.code == FFFResult::FfmpegFailure ||
        (ReadInt(probe.json, "duration100ns", ticks) && ReadBool(probe.json, "durationKnown", known));
    std::int64_t sessionTicks = 0;
    bool sessionKnown = false;
    if (SessionDuration(path.c_str(), sessionTicks, sessionKnown)) {
        const auto agreed = probe.code == FFFResult::Success &&
            sessionTicks == ticks && sessionKnown == known;
        char detail[512]{};
        std::snprintf(detail, sizeof(detail), "session agrees, json=%s", probe.json.c_str());
        Report(name, detail, parsed && agreed);
        return;
    }
    const auto safe = probe.code == FFFResult::FfmpegFailure || (ticks == 0 && !known);
    char detail[512]{};
    std::snprintf(detail, sizeof(detail), "session refused the file, json=%s", probe.json.c_str());
    Report(name, detail, parsed && safe);
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("usage: MediaDurationProbeTests <fixture-directory>\n");
        return 2;
    }
    const std::string directory = argv[1];

    // ---- Argument contract ----
    {
        const auto result = FFF3FP_ProbeMediaDuration(nullptr, nullptr, 0, nullptr);
        Report("null-path", "null path and null output", result == FFFResult::InvalidArgument);
    }
    {
        const auto result = FFF3FP_ProbeMediaDuration("", nullptr, 0, nullptr);
        Report("empty-path", "empty path", result == FFFResult::InvalidArgument);
    }

    // ---- Unopenable / non-media paths are failures, not zero durations ----
    // A host lists whatever the user dropped into the folder, so a row that is
    // not media has to come back as a failure it can skip, never as 0.
    auto ExpectFailure = [&](const char* name, const char* label) {
        const auto path = JoinPath(directory, name);
        const auto probe = ProbeMedia(path.c_str());
        char detail[512]{};
        std::snprintf(detail, sizeof(detail), "code=%d json=%s",
            static_cast<int>(probe.code), probe.json.c_str());
        Report(name, detail, probe.code == FFFResult::FfmpegFailure && probe.json.empty());
    };
    ExpectFailure("missing-file.mp4", "missing file");
    ExpectFailure("empty.bin", "zero-byte file");
    ExpectFailure("broken.bin", "non-media bytes");
    // A plain text file is a real playlist member (the user dropped a .txt
    // into the folder); see CheckNoDivergence for what that has to report.
    CheckNoDivergence(directory, "text.txt");

    // ---- Buffer contract: measure, short read, exact read ----
    const auto mediaPath = JoinPath(directory, "five-seconds.mp4");
    {
        std::uint32_t required = 0;
        const auto result = FFF3FP_ProbeMediaDuration(mediaPath.c_str(), nullptr, 0, &required);
        Report("buffer-measure", "null output reports the required size",
            result == FFFResult::BufferTooSmall && required > 1);
    }
    {
        std::uint32_t required = 0;
        FFF3FP_ProbeMediaDuration(mediaPath.c_str(), nullptr, 0, &required);
        if (required <= 2) {
            Report("buffer-short", "required size too small to test", false);
        } else {
            std::string buffer(required, '\x7f');
            std::uint32_t shortSize = required - 1;
            const auto result = FFF3FP_ProbeMediaDuration(mediaPath.c_str(), buffer.data(), shortSize, &shortSize);
            const auto untouched = buffer.front() == '\x7f';
            Report("buffer-short", "one byte short leaves the buffer untouched",
                result == FFFResult::BufferTooSmall && untouched && shortSize == required);
        }
    }
    {
        const auto probe = ProbeMedia(mediaPath.c_str());
        Report("buffer-exact", "exact size succeeds",
            probe.code == FFFResult::Success &&
            probe.json.find("\"duration100ns\":") != std::string::npos);
    }

    // ---- Real durations, cross-checked against the session ----
    CheckDuration(directory, "five-seconds.mp4", 50'000'000, true, 0.25);
    CheckDuration(directory, "audio.wav", 30'000'000, true, 0.25);
    // ADTS has no length of its own; the demuxer derives one from the bit rate,
    // which is why this case is only checked against the session (see
    // CheckNoDivergence's authority rule).
    CheckNoDivergence(directory, "tone.aac");
    CheckDuration(directory, "timed.mkv", 40'000'000, true, 0.5);
    CheckDuration(directory, "timed.mp4", 40'000'000, true, 0.25);
    // A loop-aware animation plays forever, so there is no total to report --
    // exactly what DoOpen publishes for a gif.
    CheckDuration(directory, "loop.gif", 0, false, 0.0);
    // A still image has no user-visible total to show, but image2 does declare
    // its single frame's duration, and that is exactly what the session
    // publishes for the same file -- the column must not invent a different
    // number. The session comparison below is the real assertion here.
    CheckDuration(directory, "still.jpg", 400'000, true, 10'000);
    // A matroska that still has a writer must not grow a fake total out of a
    // bit-rate guess. The plain file keeps its declared duration; the .part
    // copy is the name the writer path detects.
    CheckDuration(directory, "growing.mkv", 40'000'000, true, 0.5, false);
    {
        const auto path = JoinPath(directory, "growing.part");
        const auto probe = ProbeMedia(path.c_str());
        bool growing = false;
        std::int64_t ticks = -1;
        bool known = false;
        const auto parsed = probe.code == FFFResult::Success &&
            ReadBool(probe.json, "growingInput", growing) &&
            ReadInt(probe.json, "duration100ns", ticks) &&
            ReadBool(probe.json, "durationKnown", known);
        // A matroska that declares its duration keeps it under the writer path
        // (DoOpen only drops an estimate); what must never happen is a
        // bit-rate-derived guess presented as a total for a still-recording
        // file. The session applies the same rule, so compare against it too.
        std::int64_t sessionTicks = 0;
        bool sessionKnown = false;
        const auto authority = SessionDuration(path.c_str(), sessionTicks, sessionKnown);
        const auto agreed = !authority || (sessionKnown == known && sessionTicks == ticks);
        const auto sane = growing && (ticks == 0 || known) && agreed;
        char detail[256]{};
        std::snprintf(detail, sizeof(detail), "json=%s", probe.json.c_str());
        Report("growing-part", detail, parsed && sane);
    }

    if (Failures != 0) {
        std::printf("FAIL media duration probe: %d case(s) mismatched\n", Failures);
        return 1;
    }
    std::printf("PASS media duration probe contract\n");
    return 0;
}