#pragma once
#include <cstdint>

// Additive, fixed-width ABI. Every mask/index is in the opened physical PCM
// endpoint's interleaved order. Both branches share that endpoint and format.
#define FFF3FP_MONITOR_PROCESSING_VERSION 1u
#define FFF3FP_MONITOR_PROCESSING_CHANNELS 24u
#define FFF3FP_MONITOR_PROCESSING_PATH 1024u

struct FFF3FPMonitorProcessingBranch {
    std::uint32_t matrixEnabled, layoutConfirmed, smallMask, subwooferMask;
    // Original LFE is identified before the matrix, independently of bass
    // redirected from small speakers. Muting an installed sub does not remove it.
    std::uint32_t lfeInputMask, subwooferMuteMask, firEnabled, firDelayFrames;
    float crossoverHz, redirectedGainDb, lfeGainDb;
    std::uint32_t polarityMask;
    // Row-major [physical output * 24 + input]; ignored when matrixEnabled=0.
    float matrix[FFF3FP_MONITOR_PROCESSING_CHANNELS * FFF3FP_MONITOR_PROCESSING_CHANNELS];
    float trimDb[FFF3FP_MONITOR_PROCESSING_CHANNELS];
    float delayMs[FFF3FP_MONITOR_PROCESSING_CHANNELS]; // relative physical-speaker delay
    // NUL-terminated UTF-16 local WAV path, never an owned pointer. A declared
    // FIR delay is a reference delay already IN the IR; no peak trimming occurs.
    std::uint16_t firPath[FFF3FP_MONITOR_PROCESSING_PATH];
};

struct FFF3FPMonitorProcessingConfig {
    std::uint32_t size, version, generation, requestId;
    std::uint32_t enabled, selectedBranch, fadeFrames, minimumMatchFrames;
    float headroomDb; // positive dB below digital full scale; default 1 dB
    std::uint32_t reserved[3];
    FFF3FPMonitorProcessingBranch branch[2];
};

// Commands are accepted atomically and applied at a Process block boundary.
// Keep generation equal to the prepared config; a stale device is rejected.
struct FFF3FPMonitorProcessingCommand {
    std::uint32_t size, version, generation, requestId;
    // 1 select branch (value 0/1), 2 start RMS matching, 3 lock matching,
    // 4 clear matching, 5 report external limiter/clipping (value ignored).
    // RMS matching uses the simultaneous same-segment, aligned PCM, not LUFS.
    std::uint32_t action, value;
};

#define FFF3FP_MONITOR_MATCH_OFF 0u
#define FFF3FP_MONITOR_MATCH_MEASURING 1u
#define FFF3FP_MONITOR_MATCH_VALID 2u
#define FFF3FP_MONITOR_MATCH_INVALID 3u
#define FFF3FP_MONITOR_MATCH_WARMING 1u
#define FFF3FP_MONITOR_MATCH_TOO_SHORT 2u
#define FFF3FP_MONITOR_MATCH_SILENT 4u
#define FFF3FP_MONITOR_MATCH_INPUT_CLIPPED 8u
#define FFF3FP_MONITOR_MATCH_BRANCH_CLIPPED 16u
#define FFF3FP_MONITOR_MATCH_LIMITED 32u
#define FFF3FP_MONITOR_MATCH_DISCONTINUITY 64u
#define FFF3FP_MONITOR_MATCH_DISABLED 128u
#define FFF3FP_MONITOR_MATCH_NONFINITE 256u
#define FFF3FP_MONITOR_MATCH_HEADROOM 512u
#define FFF3FP_MONITOR_MATCH_EXTERNAL_GAIN 1024u

struct FFF3FPMonitorProcessingSnapshot {
    std::uint32_t size, version, generation, requestId;
    std::uint32_t appliedRequest, enabled, channels, sampleRate;
    std::uint32_t channelMask, selectedBranch, targetBranch, transitioning;
    std::uint32_t matchState, invalidReason, segment, warmed;
    // ONLY commonLatencyFrames belongs in the global audio/video ledger.
    // relativeDelayFrames is the greatest user speaker delay, reported once
    // separately; it must not be added to the common delay a second time.
    std::uint32_t commonLatencyFrames, branchLatencyFrames[2], alignmentFrames[2];
    std::uint32_t relativeDelayFrames[2], firTaps[2], warmupRemainingFrames;
    std::uint64_t processedFrames, measuredFrames, matchStartFrame, matchEndFrame, appliedFrame;
    float matchGainDb[2], rmsDb[2], peakDb[2], headroomDb[2];
    // Session integration overlays the two asynchronous worker receipts.
    std::uint32_t overloadMask, sequence, preparingRequest, failedRequest;
};

static_assert(sizeof(FFF3FPMonitorProcessingBranch) == 4592);
static_assert(sizeof(FFF3FPMonitorProcessingConfig) == 9232);
static_assert(sizeof(FFF3FPMonitorProcessingCommand) == 24);
static_assert(sizeof(FFF3FPMonitorProcessingSnapshot) == 192);
