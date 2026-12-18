// Cost ledger + zero-copy telemetry for the perf measurement build.
//
// Compiled in only when FFF_LEDGER_BUILD=1. At runtime the collector is gated by
// FFF3FP_COST_LEDGER=1; with the gate off this TU contributes no QPC, no lock,
// no allocation and no I/O. The marker string FFF_LEDGER_B0 exists solely to
// prove the two measurement binaries apart.
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD

#include <windows.h>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

extern "C" __declspec(dllexport) const char* FFF_LedgerMarker() noexcept {
    return "FFF_LEDGER_B0";
}

namespace fff_cost {

bool LedgerEnabled() noexcept {
    static const int enabled = [] {
        wchar_t buf[4]{};
        if (GetEnvironmentVariableW(L"FFF3FP_COST_LEDGER", buf, 4) == 1 && buf[0] == L'1')
            return 1;
        return 0;
    }();
    return enabled != 0;
}

} // namespace fff_cost

// ---- Zero-copy structural counters (cumulative, lock-free) -----------------
namespace {

std::atomic<std::uint64_t> zc_directFrames{0};
std::atomic<std::uint64_t> zc_copyFrames{0};
std::atomic<std::uint64_t> zc_copyCalls{0};
std::atomic<std::uint64_t> zc_copyBytes{0};
std::atomic<std::uint64_t> zc_directBytes{0};
std::atomic<std::uint64_t> zc_barriers{0};
// reasons: 0 needsScale, 1 EL, 2 bridge, 3 nativeVP, 4 formatMismatch, 5 cpuPlane
std::atomic<std::uint64_t> zc_reasonScale{0}, zc_reasonEL{0}, zc_reasonBridge{0};
std::atomic<std::uint64_t> zc_reasonNativeVP{0}, zc_reasonFormat{0}, zc_reasonCpu{0};
std::atomic<std::uint64_t> zc_lastBound{0}, zc_lastDecoder{0};
std::atomic<std::uint64_t> zc_decodedAllocated{0}, zc_decodedW{0}, zc_decodedH{0};
std::atomic<std::uint64_t> zc_gpuCopy100ns{0}, zc_gpuCopySamples{0};
std::atomic<std::uint64_t> zc_lastGpuCopy100ns{0};
// Per-input color-conversion pass counters (one conversion expected per frame).
// kind: 0 SDR709, 1 HDR10 PQ, 2 BT2020 (non-PQ), 3 VSR/scale.
std::atomic<std::uint64_t> zc_colorSdr709{0}, zc_colorHdrPq{0};
std::atomic<std::uint64_t> zc_colorBt2020{0}, zc_colorVsr{0};
// White-point snapshot (latest frame), stored as IEEE-754 bits.
std::atomic<std::uint32_t> wp_sdrWhite{0}, wp_paperWhite{0}, wp_effective{0}, wp_targetPeak{0};

inline bool ZcOn() noexcept { return fff_cost::LedgerEnabled(); }

} // namespace

// ---- present -> display delayed-frame telemetry ----------------------------
namespace {

// Statistics lag one frame: the SyncQPCTime returned now describes the vblank of
// the previous present. Keep two stamps so the previous present-call QPC pairs
// with the current readout. `lastPresentQpc` is the QPC to pair next;
// `pendingPresentQpc` is the freshly stamped in-flight present.
std::atomic<std::int64_t> lastPresentQpc{0};
std::atomic<std::int64_t> pendingPresentQpc{0};
std::atomic<std::uint64_t> presentLast100ns{0};
std::atomic<std::uint64_t> presentSamples{0};
std::atomic<std::uint64_t> missedVblank{0};
std::atomic<std::uint64_t> lastPresentCount{0};
std::atomic<std::uint64_t> lastSyncRefresh{0};
std::atomic<std::uint32_t> presentEstimated{0};

// 144 Hz nominal panel period in 100 ns ticks (user-supplied refresh assumption).
constexpr std::uint64_t kPeriod100ns144 = 10'000'000 / 144;

std::int64_t QpcFrequency() noexcept {
    static const std::int64_t frequency = [] {
        LARGE_INTEGER value{};
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    return frequency;
}

} // namespace

// ---- seek -> first-present telemetry ---------------------------------------
namespace {

struct SeekRecord {
    bool pending = false;
    std::int64_t beginQpc = 0;
    std::uint64_t seekMs100ns = 0;
    std::uint64_t decodeBaseline = 0;
    std::uint64_t uploadBaseline = 0;
    std::uint64_t presentedAtBegin = 0;
    std::uint64_t rep = 0;
};

std::mutex seekMutex;
SeekRecord seekRec;
std::atomic<std::uint64_t> seekCount{0};

std::string SeekCsvPath() {
    wchar_t buf[1024]{};
    if (GetEnvironmentVariableW(L"FFF3FP_COST_LEDGER_SEEK_CSV", buf, ARRAYSIZE(buf)) > 0) {
        char narrow[1024]{};
        WideCharToMultiByte(CP_UTF8, 0, buf, -1, narrow, sizeof(narrow), nullptr, nullptr);
        return narrow;
    }
    return "seek_ledger.csv";
}

void SeekWriteHeaderIfNeeded(FILE* file, bool& headerWritten) {
    if (headerWritten) return;
    std::fprintf(file, "rep,seek_ms,seek_to_first_present_us,decode_us,upload_us\n");
    headerWritten = true;
}

} // namespace

extern "C" {

#define ZCEX __declspec(dllexport)

struct FFFZCSnapshot {
    std::uint64_t directFrames, copyFrames, copyCalls, copyBytes, directBytes, barriers;
    std::uint64_t reasonScale, reasonEL, reasonBridge, reasonNativeVP, reasonFormat, reasonCpu;
    std::uint64_t lastBound, lastDecoder;
    std::uint64_t decodedAllocated, decodedW, decodedH;
    std::uint64_t gpuCopy100ns, gpuCopySamples;
    // latency telemetry
    std::uint64_t presentLast100ns, presentSamples, missedVblank;
    std::uint64_t presentCount, syncRefreshCount, presentEstimated;
    std::uint64_t lastGpuCopy100ns, seekCount;
    std::uint64_t colorSdr709, colorHdrPq, colorBt2020, colorVsr;
    std::uint32_t whiteSdrWhite, whitePaperWhite, whiteEffective, whiteTargetPeak;
};

ZCEX void FFF_ZCDirect(std::uint64_t bound, std::uint64_t bytes) noexcept {
    if (!ZcOn()) return;
    zc_directFrames.fetch_add(1, std::memory_order_relaxed);
    zc_directBytes.fetch_add(bytes, std::memory_order_relaxed);
    zc_lastBound.store(bound, std::memory_order_relaxed);
}

ZCEX void FFF_ZCDecoderSet(std::uint64_t decoder) noexcept {
    if (!ZcOn()) return;
    zc_lastDecoder.store(decoder, std::memory_order_relaxed);
}

ZCEX void FFF_ZCCopyFrame(std::uint64_t reason, std::uint64_t bytes) noexcept {
    if (!ZcOn()) return;
    zc_copyFrames.fetch_add(1, std::memory_order_relaxed);
    zc_copyBytes.fetch_add(bytes, std::memory_order_relaxed);
    switch (reason) {
        case 0: zc_reasonScale.fetch_add(1, std::memory_order_relaxed); break;
        case 1: zc_reasonEL.fetch_add(1, std::memory_order_relaxed); break;
        case 2: zc_reasonBridge.fetch_add(1, std::memory_order_relaxed); break;
        case 3: zc_reasonNativeVP.fetch_add(1, std::memory_order_relaxed); break;
        case 4: zc_reasonFormat.fetch_add(1, std::memory_order_relaxed); break;
        default: zc_reasonCpu.fetch_add(1, std::memory_order_relaxed); break;
    }
}

ZCEX void FFF_ZCCopyCall(std::uint64_t from, std::uint64_t to, std::uint64_t /*bytes*/) noexcept {
    if (!ZcOn()) return;
    zc_copyCalls.fetch_add(1, std::memory_order_relaxed);
    zc_lastBound.store(to, std::memory_order_relaxed);
    zc_lastDecoder.store(from, std::memory_order_relaxed);
}

ZCEX void FFF_ZCBarrier(std::uint64_t n) noexcept {
    if (!ZcOn()) return;
    zc_barriers.fetch_add(n, std::memory_order_relaxed);
}

ZCEX void FFF_ZCDecodedTex(std::uint64_t alloc, std::uint64_t w, std::uint64_t h) noexcept {
    if (!ZcOn()) return;
    zc_decodedAllocated.store(alloc, std::memory_order_relaxed);
    zc_decodedW.store(w, std::memory_order_relaxed);
    zc_decodedH.store(h, std::memory_order_relaxed);
}

// Accumulator path kept for compatibility; records the per-frame GPU copy segment.
ZCEX void FFF_ZCGpuCopy(std::uint64_t ns100) noexcept {
    if (!ZcOn()) return;
    zc_gpuCopy100ns.fetch_add(ns100, std::memory_order_relaxed);
    zc_gpuCopySamples.fetch_add(1, std::memory_order_relaxed);
    zc_lastGpuCopy100ns.store(ns100, std::memory_order_relaxed);
}

// Record one color-conversion pass for the input class. kind: 0 SDR709, 1 HDR10 PQ,
// 2 BT2020 (non-PQ), 3 VSR/scale. A correctly single-path chain records 1 per frame.
ZCEX void FFF_ZCColorConvert(std::uint64_t kind) noexcept {
    if (!ZcOn()) return;
    switch (kind) {
        case 0: zc_colorSdr709.fetch_add(1, std::memory_order_relaxed); break;
        case 1: zc_colorHdrPq.fetch_add(1, std::memory_order_relaxed); break;
        case 2: zc_colorBt2020.fetch_add(1, std::memory_order_relaxed); break;
        case 3: zc_colorVsr.fetch_add(1, std::memory_order_relaxed); break;
        default: break;
    }
}

// Record the latest frame's white-point chain (nits). Bits are preserved in the snapshot.
ZCEX void FFF_ZCWhitePoint(float sdrWhite, float paperWhite, float effective, float targetPeak) noexcept {
    if (!ZcOn()) return;
    wp_sdrWhite.store(std::bit_cast<std::uint32_t>(sdrWhite), std::memory_order_relaxed);
    wp_paperWhite.store(std::bit_cast<std::uint32_t>(paperWhite), std::memory_order_relaxed);
    wp_effective.store(std::bit_cast<std::uint32_t>(effective), std::memory_order_relaxed);
    wp_targetPeak.store(std::bit_cast<std::uint32_t>(targetPeak), std::memory_order_relaxed);
}

// ---- present -> display recording -----------------------------------------

// Stamp the in-flight frame's present-call QPC. Call immediately before Present().
ZCEX void FFF_LedgerPresentStamp() noexcept {
    if (!ZcOn()) return;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    pendingPresentQpc.store(now.QuadPart, std::memory_order_relaxed);
}

// Pair the previous frame's present-call QPC with this statistics readout.
// presentCount / syncRefreshCount / syncQpc come from DXGI_FRAME_STATISTICS.
ZCEX void FFF_LedgerPresentComplete(std::uint64_t presentCount, std::uint64_t syncRefresh,
    std::int64_t syncQpc) noexcept {
    if (!ZcOn()) return;
    // Rotate: pair the stored previous present QPC with this readout, then carry
    // the freshly stamped present forward to the next statistics readout.
    const auto prevQpc = lastPresentQpc.exchange(pendingPresentQpc.exchange(0));
    if (prevQpc == 0) return;

    const auto prevRefresh = lastSyncRefresh.load(std::memory_order_relaxed);
    const auto refreshDelta = prevRefresh == 0 ? 0 : syncRefresh - prevRefresh;
    const auto prevPresent = lastPresentCount.load(std::memory_order_relaxed);
    const auto presentDelta = prevPresent == 0 ? 0 : presentCount - prevPresent;
    // A vblank is missed only when more refreshes elapsed than presents landed
    // (refreshDelta > presentDelta). A bare >1 refresh threshold over-counts
    // on VRR/tearing and slow cadence.
    if (prevRefresh != 0 && refreshDelta > presentDelta)
        missedVblank.fetch_add(1, std::memory_order_relaxed);

    std::uint64_t d100ns = 0;
    std::uint32_t estimated = 0;
    if (syncQpc != 0) {
        const auto freq = QpcFrequency();
        const auto delta = syncQpc - prevQpc;
        if (delta > 0 && freq > 0)
            d100ns = static_cast<std::uint64_t>(
                static_cast<double>(delta) * 10'000'000.0 / static_cast<double>(freq));
    } else {
        // Driver returned a zero SyncQPCTime: fall back to refresh-count deltas
        // against the nominal 144 Hz period. Mark every such sample as estimated.
        estimated = 1;
        d100ns = static_cast<std::uint64_t>(refreshDelta) * kPeriod100ns144;
    }

    if (d100ns > 0) {
        presentLast100ns.store(d100ns, std::memory_order_relaxed);
        presentSamples.fetch_add(1, std::memory_order_relaxed);
    }
    presentEstimated.store(estimated, std::memory_order_relaxed);
    lastPresentCount.store(presentCount, std::memory_order_relaxed);
    lastSyncRefresh.store(syncRefresh, std::memory_order_relaxed);
}

// ---- seek recording --------------------------------------------------------

// Begin a seek. decodeBaseline/uploadBaseline are the session's cumulative 100ns
// decode/upload counters at seek call time; presentedAtBegin is the presented
// frame count so completion can detect the first post-seek frame.
ZCEX void FFF_LedgerSeekBegin(std::uint64_t seekMs100ns, std::uint64_t decode100ns,
    std::uint64_t upload100ns, std::uint64_t presentedAtBegin) noexcept {
    if (!ZcOn()) return;
    std::lock_guard lock(seekMutex);
    if (seekRec.pending) return; // coalesce: one outstanding seek at a time
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    seekRec.pending = true;
    seekRec.beginQpc = now.QuadPart;
    seekRec.seekMs100ns = seekMs100ns;
    seekRec.decodeBaseline = decode100ns;
    seekRec.uploadBaseline = upload100ns;
    seekRec.presentedAtBegin = presentedAtBegin;
    seekRec.rep = seekCount.fetch_add(1, std::memory_order_relaxed) + 1;
}

// Called once the first post-seek frame has been presented. decode100ns/upload100ns
// are the current cumulative counters; writes one CSV row.
ZCEX void FFF_LedgerSeekComplete(std::uint64_t decode100ns, std::uint64_t upload100ns,
    std::uint64_t presentedNow) noexcept {
    if (!ZcOn()) return;
    std::lock_guard lock(seekMutex);
    if (!seekRec.pending) return;
    if (presentedNow <= seekRec.presentedAtBegin) return; // first post-seek frame not yet shown

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const auto freq = QpcFrequency();
    const auto toFirst100ns = freq > 0
        ? static_cast<std::uint64_t>(static_cast<double>(now.QuadPart - seekRec.beginQpc) *
            10'000'000.0 / static_cast<double>(freq)) : 0;
    const auto decode100nsDelta = decode100ns >= seekRec.decodeBaseline
        ? decode100ns - seekRec.decodeBaseline : 0;
    const auto upload100nsDelta = upload100ns >= seekRec.uploadBaseline
        ? upload100ns - seekRec.uploadBaseline : 0;

    FILE* file = std::fopen(SeekCsvPath().c_str(), "a");
    if (file != nullptr) {
        static bool headerWritten = false;
        SeekWriteHeaderIfNeeded(file, headerWritten);
        std::fprintf(file, "%llu,%llu,%.2f,%.2f,%.2f\n",
            static_cast<unsigned long long>(seekRec.rep),
            static_cast<unsigned long long>(seekRec.seekMs100ns / 10'000),
            static_cast<double>(toFirst100ns) / 10.0,
            static_cast<double>(decode100nsDelta) / 10.0,
            static_cast<double>(upload100nsDelta) / 10.0);
        std::fclose(file);
    }
    seekRec.pending = false;
}

ZCEX void FFF_ZCSnapshotGet(FFFZCSnapshot* out) noexcept {
    if (!out) return;
    out->directFrames = zc_directFrames.load(std::memory_order_relaxed);
    out->copyFrames = zc_copyFrames.load(std::memory_order_relaxed);
    out->copyCalls = zc_copyCalls.load(std::memory_order_relaxed);
    out->copyBytes = zc_copyBytes.load(std::memory_order_relaxed);
    out->directBytes = zc_directBytes.load(std::memory_order_relaxed);
    out->barriers = zc_barriers.load(std::memory_order_relaxed);
    out->reasonScale = zc_reasonScale.load(std::memory_order_relaxed);
    out->reasonEL = zc_reasonEL.load(std::memory_order_relaxed);
    out->reasonBridge = zc_reasonBridge.load(std::memory_order_relaxed);
    out->reasonNativeVP = zc_reasonNativeVP.load(std::memory_order_relaxed);
    out->reasonFormat = zc_reasonFormat.load(std::memory_order_relaxed);
    out->reasonCpu = zc_reasonCpu.load(std::memory_order_relaxed);
    out->lastBound = zc_lastBound.load(std::memory_order_relaxed);
    out->lastDecoder = zc_lastDecoder.load(std::memory_order_relaxed);
    out->decodedAllocated = zc_decodedAllocated.load(std::memory_order_relaxed);
    out->decodedW = zc_decodedW.load(std::memory_order_relaxed);
    out->decodedH = zc_decodedH.load(std::memory_order_relaxed);
    out->gpuCopy100ns = zc_gpuCopy100ns.load(std::memory_order_relaxed);
    out->gpuCopySamples = zc_gpuCopySamples.load(std::memory_order_relaxed);
    out->presentLast100ns = presentLast100ns.load(std::memory_order_relaxed);
    out->presentSamples = presentSamples.load(std::memory_order_relaxed);
    out->missedVblank = missedVblank.load(std::memory_order_relaxed);
    out->presentCount = lastPresentCount.load(std::memory_order_relaxed);
    out->syncRefreshCount = lastSyncRefresh.load(std::memory_order_relaxed);
    out->presentEstimated = presentEstimated.load(std::memory_order_relaxed);
    out->lastGpuCopy100ns = zc_lastGpuCopy100ns.load(std::memory_order_relaxed);
    out->seekCount = seekCount.load(std::memory_order_relaxed);
    out->colorSdr709 = zc_colorSdr709.load(std::memory_order_relaxed);
    out->colorHdrPq = zc_colorHdrPq.load(std::memory_order_relaxed);
    out->colorBt2020 = zc_colorBt2020.load(std::memory_order_relaxed);
    out->colorVsr = zc_colorVsr.load(std::memory_order_relaxed);
    out->whiteSdrWhite = wp_sdrWhite.load(std::memory_order_relaxed);
    out->whitePaperWhite = wp_paperWhite.load(std::memory_order_relaxed);
    out->whiteEffective = wp_effective.load(std::memory_order_relaxed);
    out->whiteTargetPeak = wp_targetPeak.load(std::memory_order_relaxed);
}

} // extern "C"

#endif
