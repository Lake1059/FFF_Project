#pragma once

#include <cstdint>

// Session-worker ownership of the latest adopted source block. A bridge may
// measure an untimed/rejected block while history still ends at an older timed
// source. Neither that meter's tail nor EOS may be attributed to the old cutoff.
// Access under the session's programme mutex; this object owns no history data.
class MonitorProgrammeAcceptance final {
public:
    void Reset() noexcept {
        accepted_ = false;
        revision_ = segment_ = 0;
    }

    void Observe(const bool accepted, const std::uint64_t revision,
        const std::uint64_t segment) noexcept {
        accepted_ = accepted && segment != 0;
        revision_ = accepted_ ? revision : 0;
        segment_ = accepted_ ? segment : 0;
    }

    bool Accepts(const std::uint64_t revision, const std::uint64_t segment) const noexcept {
        return accepted_ && revision_ == revision && segment_ == segment;
    }

private:
    std::uint64_t revision_ = 0;
    std::uint64_t segment_ = 0;
    bool accepted_ = false;
};
