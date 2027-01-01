#pragma once

// Internal PCM pipeline contract. No device, FFmpeg or public ABI dependencies:
// the session and renderer use the same policy without moving DSP to the device
// thread. Transport/codec selection remains in AudioOutputPolicy for now.
namespace FFFPlayer::AudioPipeline {

struct PcmFrameState {
    int frames = 0;
    int channels = 0;
    bool spatiallyProcessed = false;
};

constexpr bool NativeSpatialCandidate(const PcmFrameState& frame,
    const bool endpointReady) noexcept {
    // Preserve the native bridge's policy: mono monitoring and the legacy bed
    // plug do not change its eligibility. A failed render retains source PCM.
    return endpointReady && frame.frames > 0 && frame.channels > 2 &&
        !frame.spatiallyProcessed;
}

enum class BedDisposition {
    Native,       // Outside the external bed seam; do not count a decline.
    ProbePlug,    // Ask supports(), then render or fall back to fold-down.
    Declined,     // In the seam, but too wide for its ABI; use fold-down.
};

struct BedPolicy {
    bool mono = false;
    bool plugInstalled = false;
    int outputChannels = 0;
    bool binauralWanted = false;
    int maximumPlugChannels = 0;
};

constexpr BedDisposition PlanBed(const PcmFrameState& frame,
    const BedPolicy& policy) noexcept {
    if (frame.frames <= 0) return BedDisposition::Native;
    // A processed frame has an owner already. Do not spatialize it twice.
    // Keep the legacy mono-source plug seam (one channel is NOT stereo).
    if (frame.spatiallyProcessed || policy.mono || !policy.plugInstalled ||
        policy.outputChannels != 2 || !policy.binauralWanted ||
        frame.channels <= 0 || frame.channels == 2)
        return BedDisposition::Native;
    return frame.channels > policy.maximumPlugChannels
        ? BedDisposition::Declined : BedDisposition::ProbePlug;
}

template<class Frame>
struct PcmHandoff {
    Frame* frame = nullptr;       // Borrowed source, or the rendered replacement.
    Frame* replacement = nullptr; // Caller owns this only when rendering succeeds.
};

// Worker-only input seam: observe the accepted source once, BEFORE any spatial
// or tempo transformation. The caller must reject pending/retried input first.
// A null source is drain, not a source block. A failed transform is a transparent
// fallback, not a dropped frame. Ownership never passes to the observer.
// Module-pre-spatialized and IAMF inputs may already supply rendered PCM here:
// this does not reconstruct their decoder elements or tap speculative render
// trials. Those routes keep their existing handoff semantics until migrated.
template<class Frame, class Observer, class Renderer>
PcmHandoff<Frame> PreparePcm(Frame* source, Observer&& observe,
    Renderer&& render) noexcept {
    if (source == nullptr) return {};
    observe(static_cast<const Frame*>(source));
    auto* replacement = render(source);
    return {replacement != nullptr ? replacement : source, replacement};
}

} // namespace FFFPlayer::AudioPipeline
