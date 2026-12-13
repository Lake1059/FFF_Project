#pragma once
#include <cstdint>

#define FFF3FP_MONITOR_ANALYSIS_API_VERSION 1u

// Output only. Clock starts at first successful PCM submission after subscribing
// or changing generation. Includes submitted zeros; NOT media PTS or DAC time.
// Linear full-scale amplitudes. No LUFS, true peak or source QC implied.
struct FFF3FPMonitorAnalysis {
    std::uint32_t size, version, generation, channels;
    std::uint32_t rate, bins, pointCount, historyCount;
    std::uint64_t sequence, droppedBlocks;
    std::int64_t outputEnd100ns, windowEnd100ns;
    float correlation, binHz;
    std::uint32_t correlationValid, reserved;
    float rms[32], peakHold[32];
    float amplitude[2049], amplitudeHold[2049]; // first channel, k * binHz
    float phase[512]; // interleaved first two channels, pointCount pairs
    float historyPeak[300]; // oldest first, newest bucket may be partial
    std::uint32_t historyFlags[300]; // 1: sample over, 2: silence candidate, 4: gap before
    std::int64_t historyStart100ns[300];
};
static_assert(sizeof(FFF3FPMonitorAnalysis) == 23576);
