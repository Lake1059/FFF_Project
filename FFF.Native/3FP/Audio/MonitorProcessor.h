#pragma once
#include "3FP/Api/FFF.Player.MonitorProcessing.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

// Immutable prepared configuration plus bounded DSP history. Create and release
// the last owner on a worker, never on a device callback. One producer calls
// Process/Reset; Apply/Read/GetConfig may run concurrently with that producer.
class MonitorProcessor final {
public:
    using U = std::uint32_t;
    static constexpr U Max = FFF3FP_MONITOR_PROCESSING_CHANNELS;
    static constexpr U MaximumBlockFrames = 4096;
    static constexpr U MaximumDelayMs = 500;

    // Defaults to disabled transparent identity, A selected, 10 ms linear fade,
    // 400 ms minimum same-segment RMS window, 1 dB sample-peak reserve.
    static FFF3FPMonitorProcessingConfig DefaultConfig(U generation = 0) noexcept;
    // Checks the configuration without opening FIR files or building DSP state.
    // Create repeats validation against the actual endpoint before installation.
    static bool ValidateConfig(const FFF3FPMonitorProcessingConfig& config,
        U rate, U channels, U mask, std::string& error);
    // Worker only. Validates all values before allocating/loading local WAV FIRs.
    // maxBlockFrames bounds scratch; larger Process calls are sliced internally.
    // Failure returns null and leaves any previously installed processor intact.
    static std::shared_ptr<MonitorProcessor> Create(
        const FFF3FPMonitorProcessingConfig& config, U sampleRate, U channels,
        U channelMask, U maxBlockFrames, std::string& error);
    ~MonitorProcessor();
    MonitorProcessor(const MonitorProcessor&) = delete;
    MonitorProcessor& operator=(const MonitorProcessor&) = delete;

    bool HasFormat(U sampleRate, U channels, U channelMask) const noexcept;
    U LatencyFrames() const noexcept;
    // EOS zero-input frames to preserve relative delay and the entire FIR tail;
    // includes a conservative four-period LR4 settling bound. This is NOT an
    // extra common A/V delay and must never be added to LatencyFrames().
    U TailFrames() const noexcept;
    void GetConfig(FFF3FPMonitorProcessingConfig& out) const noexcept;
    // Multi-caller safe, bounded mailbox. False means invalid/stale command or
    // mailbox busy/full, never an ambiguous accepted command. Retry on worker.
    bool Apply(const FFF3FPMonitorProcessingCommand& command) noexcept;
    void Read(FFF3FPMonitorProcessingSnapshot& out) const noexcept;
    // Producer only, before the next block following a seek/loop/format gap.
    // Clears stale tails and matching. Segment 0 advances the previous segment.
    void Reset(U segment = 0) noexcept;
    // Producer only, at a boundary where upstream gain changes. Keeps FIR/delay
    // tails and branch crossfade, clears RMS evidence and returns match gain to
    // unity with a short ramp. An active match becomes INVALID/EXTERNAL_GAIN.
    // New matching waits for old-gain tails to leave without pausing A/B fades.
    // Call again when queued PCM first reaches the producer with the new gain.
    void NotifyExternalGainChange() noexcept;
    // Single producer, same opened format, before master volume. No allocation,
    // file I/O, blocking locks or destruction. Float retains downstream headroom;
    // integer conversion saturates, invalidating a locked match on clipping.
    // dynamicGain describes these consumed samples, after pending commands apply.
    // It excludes changing upstream gain from matching without restarting a unity ramp.
    void Process(float* pcm, std::size_t frames, bool dynamicGain = false) noexcept;
    void Process(std::int16_t* pcm, std::size_t frames, bool dynamicGain = false) noexcept;
    void Process(std::int32_t* pcm, std::size_t frames, bool dynamicGain = false) noexcept;

private:
    struct State;
    explicit MonitorProcessor(std::unique_ptr<State> state) noexcept;
    std::unique_ptr<State> state_;
};
