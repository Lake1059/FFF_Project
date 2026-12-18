#pragma once

#include "3FP/Api/FFF.Player.Api.h"

// Reports the total duration of a media file without opening a playback
// session or creating a player, so a host can fill a duration column while it
// is still listing a playlist. The UTF-8 JSON output has the top-level shape
//   {"format":"...","formatLongName":"...","startTimeSeconds":<number>,
//    "duration100ns":<integer>,"durationSeconds":<number>,
//    "durationKnown":<bool>,"loopAwareImage":<bool>,"growingInput":<bool>}
//
// duration100ns is resolved exactly the way DoOpen resolves it for a playing
// session (container duration -> longest video/audio stream duration -> the
// file-size/bit-rate estimate), so the column and the transport bar cannot
// disagree. Its precise meaning follows FFF3FPSnapshot:
//   durationKnown=true  the value is what the container declares.
//   durationKnown=false the value is only an estimate; the host must offer the
//                       "unknown length" affordance instead of a hard total,
//                       exactly as it does for a session whose duration is not
//                       declared yet.
//
// Two cases report duration100ns=0 with durationKnown=false because there is no
// total length to show, not because the file is empty:
//   * a loop-aware animation (gif/apng/webp_anim/jpegxl_anim) plays forever, so
//     loopAwareImage is set and the host shows its loop affordance instead of
//     a number;
//   * a file that is still being written (a matroska whose input reports a
//     writer, or a *.part/*.crdownload style name), where growingInput is set
//     and a bit-rate guess is dropped instead of being grown into a fake total.
// A still image is NOT one of those: image2 declares its single frame's
// duration, so it reports that small value (e.g. 40 ms) with durationKnown
// true -- the very number the session publishes for the same file.
//
// The rule that outranks all of the above is that the column must not disagree
// with the session, so a container-declared estimate is reported as-is: ADTS,
// for instance, derives its duration from the bit rate, and the session shows
// that estimate too. Nothing here is "corrected" into a nicer number.
//
// A file that opens but carries no timeline is NOT an error: it succeeds with
// the flags above. Only an unopenable/non-media path fails, with
// FfmpegFailure (see FFF3FP_ProbeMediaDuration for the full code contract).
//
// The buffer contract is the same as FFF3FP_GetMediaInfo /
// FFF3FP_ProbeSubtitleStreams: *requiredSize always receives the byte count
// including the terminating NUL (at least 1); when outputUtf8 is null or
// outputSize is too short, BufferTooSmall is returned and no bytes are written.
FFFResult ProbeMediaDuration(const char* localPathUtf8, char* outputUtf8,
    std::uint32_t outputSize, std::uint32_t* requiredSize) noexcept;