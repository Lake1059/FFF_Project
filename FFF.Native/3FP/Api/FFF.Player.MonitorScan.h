#pragma once
#include "3FR/Api/FFF.Native.Api.h"

// Optional, independent export. Synchronous: call on a worker, never a playback
// thread. No player handle. The callback and all pointers are borrowed until
// return. Return nonzero to cancel (including on Poll, from the AVIO interrupt).
// A report is committed ONLY on Success. InvalidState = cancelled, ResourceExhausted
// = another scan active. Negative stream: -2 lists tracks, -1 chooses best audio.
// Times are seconds relative to container start, [begin, end); end=0 means EOF.
enum class FFFScanKind : std::int32_t {
    Poll, Track, Progress, Format, Peak, Silence, Loud, Phase, Gap, Summary, Error,
    Presentation, Reference // appended; all v1 values and record size are unchanged
};
struct FFFScanRecord {
    FFFScanKind kind;
    std::int32_t index; // absolute stream index, or FFmpeg error for Error
    double begin, end, value, threshold;
    const char* text; // UTF-8, only valid inside callback
};
// Track: end=duration estimate, value=rate, threshold=channels, text=codec/language
// Progress: begin=decoded position, end=estimated stop (0 unknown)
// Format: value=rate, threshold=channels, text=layout; begin/end=request
// Peak(dBTP), Silence(max sample dBFS), Loud(momentary LUFS), Phase(FL/FR),
// Gap(timestamp delta seconds): begin/end=event, value=extreme, threshold=trigger
// Summary: begin/end=actual coverage bounds, value=integrated LUFS (-120 if
// ungated), threshold=LRA LU; followed by a second Summary with text="peaks",
// begin=decoded seconds, end=gated blocks, value=max dBTP, threshold=max dBFS.
using FFFScanCallback = int (__cdecl*)(void* context, const FFFScanRecord* record);
FFF_API FFFResult FFF3FP_MonitorScan(const wchar_t* path, std::int32_t stream,
    double begin, double end, double peakDbtp, double silenceDbfs,
    double silenceSeconds, double momentaryLufs, FFFScanCallback callback, void* context) noexcept;

// Lists ordinary audio Tracks or, for a raw IAMF OBU file, complete Presentations.
// Never lists IAMF substreams as independent programmes. All exports share the
// same one-scan-at-a-time guard, cancellation and local-file restrictions.
// Presentation: index=enumeration ordinal (not a stream index), value=uint32 ID
// exactly represented as double (ID 0 is valid), threshold=element count,
// text=UTF-8 label. Enumeration emits no Summary and commits no report.
FFF_API FFFResult FFF3FP_MonitorScanSources(const wchar_t* path,
    FFFScanCallback callback, void* context) noexcept;

// Independent decoder; selected before the first audio frame, sequentially
// pre-rolls from byte 0 and measures only [begin,end). Current IAMF carriage is
// raw OBUs; embedded/container IAMF is rejected with a reason, never replaced by
// one of its substreams. Uses the shared source-rate Programme reference:
// authored element + submix gain (per sample), fixed 7.1.4, reference algorithm v1.
// Monitor configuration, user gain, SOFA, normalization and limiter do not enter.
// Emits one Presentation identifying the selection, one Reference and Format,
// then the ordinary events/Summary. Only Success commits a complete report.
// Reference: index=selected ordinal, value=reference algorithm version,
// threshold=required authored-gain tap contract (2), text=layout/measurement point.
FFF_API FFFResult FFF3FP_MonitorScanPresentation(const wchar_t* path,
    std::uint32_t presentationId, double begin, double end, double peakDbtp,
    double silenceDbfs, double silenceSeconds, double momentaryLufs,
    FFFScanCallback callback, void* context) noexcept;
