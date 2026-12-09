#include "pch.h"
#include "3FP/Stream/DashAvailability.h"

#include <cmath>
#include <cstdio>
#include <ctime>

namespace FFFPlayer::Stream {
namespace {
// Parse an ISO 8601 timestamp of the form
//   YYYY-MM-DDTHH:MM:SS[.fraction][Z|±HH:MM]
// and return the normalized UTC epoch seconds. The previous sscanf-based
// reader only consumed six fields and handed the broken-down time to
// _mkgmtime as UTC, silently dropping the ±HH:MM offset and shifting every
// live boundary. An absent or unrecognized zone fails closed instead of
// being treated as UTC.
bool ParseIsoUtc(const std::string& text, std::int64_t& epochSeconds) noexcept {
    if (text.empty()) return false;
    std::size_t p = 0;
    auto readDigits = [&](const int count, int& out) -> bool {
        if (p + count > text.size()) return false;
        int value = 0;
        for (int i = 0; i < count; ++i) {
            if (text[p] < '0' || text[p] > '9') return false;
            value = value * 10 + (text[p] - '0');
            ++p;
        }
        out = value;
        return true;
    };
    int year = 0, month = 0, day = 0, hour = 0, minute = 0;
    if (!readDigits(4, year)) return false;
    if (p >= text.size() || text[p] != '-') return false; ++p;
    if (!readDigits(2, month)) return false;
    if (p >= text.size() || text[p] != '-') return false; ++p;
    if (!readDigits(2, day)) return false;
    if (p >= text.size() || (text[p] != 'T' && text[p] != 't')) return false; ++p;
    if (!readDigits(2, hour)) return false;
    if (p >= text.size() || text[p] != ':') return false; ++p;
    if (!readDigits(2, minute)) return false;
    if (p >= text.size() || text[p] != ':') return false; ++p;
    const auto secStart = p;
    while (p < text.size() &&
        ((text[p] >= '0' && text[p] <= '9') || text[p] == '.')) ++p;
    if (p == secStart) return false;
    double second = 0;
    {
        const std::string secText(text.substr(secStart, p - secStart));
        char* end = nullptr;
        const double parsed = std::strtod(secText.c_str(), &end);
        if (end != secText.c_str() + secText.size() || !std::isfinite(parsed) || parsed < 0)
            return false;
        second = parsed;
    }
    if (year < 1970 || month < 1 || month > 12 || day < 1 || day > 31 ||
        hour < 0 || hour > 23 || minute < 0 || minute > 59 ||
        second < 0 || second >= 61)
        return false;

    std::int64_t offsetSeconds = 0;
    if (p >= text.size()) return false; // zone is required: fail closed
    if (text[p] == 'Z' || text[p] == 'z') {
        ++p;
    } else if (text[p] == '+' || text[p] == '-') {
        const char sign = text[p++];
        int offsetHour = 0, offsetMinute = 0;
        if (!readDigits(2, offsetHour)) return false;
        if (p < text.size() && text[p] == ':') ++p;
        if (!readDigits(2, offsetMinute)) return false;
        if (offsetHour > 23 || offsetMinute > 59) return false;
        offsetSeconds = static_cast<std::int64_t>(offsetHour) * 3600 +
            static_cast<std::int64_t>(offsetMinute) * 60;
        if (sign == '-') offsetSeconds = -offsetSeconds;
    } else {
        return false; // unknown zone: do not fail open
    }
    if (p != text.size()) return false; // trailing garbage

    std::tm value{};
    value.tm_year = year - 1900;
    value.tm_mon = month - 1;
    value.tm_mday = day;
    value.tm_hour = hour;
    value.tm_min = minute;
    value.tm_sec = static_cast<int>(std::floor(second));
    value.tm_isdst = 0;
    const auto result = _mkgmtime(&value); // interprets the fields as UTC
    if (result < 0) return false;
    // Wall clock = UTC + offset, so UTC epoch = wall epoch - offset.
    epochSeconds = static_cast<std::int64_t>(result) - offsetSeconds;
    return true;
}
} // namespace

std::int64_t DashAvailability::ParseAvailabilityStart(
    const DashManifest& manifest) noexcept {
    std::int64_t epoch = 0;
    if (!ParseIsoUtc(manifest.availabilityStartTime, epoch)) return -1;
    return epoch;
}

bool DashAvailability::IsAvailable(const DashManifest& manifest,
    const std::size_t periodIndex, const double segmentStartSeconds,
    const double segmentDurationSeconds, const std::int64_t nowEpochSeconds) noexcept {
    if (!manifest.dynamic) return true;
    const auto availabilityStart = ParseAvailabilityStart(manifest);
    // Unknown/unparseable wall clock: fail closed rather than admitting every
    // segment; the caller must refresh the manifest before playback proceeds.
    if (availabilityStart < 0) return false;
    const auto periodStart = periodIndex < manifest.periods.size()
        ? manifest.periods[periodIndex].startSeconds : 0.0;
    const auto wallStart = static_cast<double>(availabilityStart) +
        periodStart + segmentStartSeconds;
    if (wallStart > static_cast<double>(nowEpochSeconds) + 1.0) return false;
    if (manifest.timeShiftBufferDepthSeconds > 0) {
        const auto oldest = static_cast<double>(nowEpochSeconds) -
            manifest.timeShiftBufferDepthSeconds;
        if (wallStart + segmentDurationSeconds < oldest) return false;
    }
    return true;
}

bool DashAvailability::RefreshDue(const DashManifest& manifest,
    const std::int64_t lastRefreshEpochSeconds,
    const std::int64_t nowEpochSeconds) noexcept {
    if (!manifest.dynamic || manifest.minimumUpdatePeriodSeconds <= 0) return false;
    if (lastRefreshEpochSeconds <= 0) return true;
    return static_cast<double>(nowEpochSeconds - lastRefreshEpochSeconds) >=
        manifest.minimumUpdatePeriodSeconds;
}

} // namespace FFFPlayer::Stream
