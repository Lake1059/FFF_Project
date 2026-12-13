#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

// One prepared filter per endpoint. Construct/load/destroy off the rendering
// thread and hand over at a block boundary; do not mutate concurrently.
class MonitorFir final {
public:
    MonitorFir() noexcept;
    ~MonitorFir();
    MonitorFir(MonitorFir&&) noexcept;
    MonitorFir& operator=(MonitorFir&&) noexcept;

    // Local RIFF/WAVE, mono (broadcast) or one IR per endpoint channel in
    // endpoint order. No resampling, peak alignment, trimming or normalisation.
    // A rejected load leaves the old filter and its history intact.
    bool LoadWav(const std::wstring& path, std::uint32_t sampleRate,
        std::uint32_t channels, std::string& error);
    bool HasFormat(std::uint32_t sampleRate, std::uint32_t channels) const noexcept;
    std::uint32_t Taps() const noexcept;
    // Extra buffering only. A designed delay inside the IR is retained.
    std::uint32_t LatencyFrames() const noexcept { return 0; }

    // Audio thread. Reset on discontinuity. Bypassing discards pending tails;
    // re-enabling starts from silence. No allocation or locking in these calls.
    void Reset() noexcept;
    void SetBypass(bool bypass) noexcept;
    bool Bypassed() const noexcept;
    void Process(float* pcm, std::size_t totalFrames) noexcept;
    void Process(std::int16_t* pcm, std::size_t totalFrames) noexcept;
    void Process(std::int32_t* pcm, std::size_t totalFrames) noexcept;

private:
    struct State;
    std::unique_ptr<State> state_;
};
