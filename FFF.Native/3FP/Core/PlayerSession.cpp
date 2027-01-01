#include "pch.h"
#include "Shared/Windows/Utf8.h"
#include "3FP/Core/PlaybackTimeMath.h"

#include <initializer_list>
#include <optional>
#include <string_view>
#include <atomic>
#include <new>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <emmintrin.h>
#include "3FP/Core/AvifIlocShim.h"
#include "3FP/Core/GainMapProbe.h"
#include "3FP/Core/IccProfileParser.h"
#include "3FP/Core/AvifItemProbe.h"
#include "3FP/Core/DecodeDeviceSelection.h"
#include "3FP/Core/Fmp4FragmentScanner.h"
#include "3FP/Core/MediaText.h"
#include "3FP/Core/PlayerSession.h"
#include "3FP/Audio/CodecRouter.h"
#include "3FP/Audio/AudioOutputPolicy.h"
#include "3FP/Audio/AudioPipeline.h"
#include "3FP/Audio/AsrAudioReadAhead.h"
#include "3FP/Core/ThreadNaming.h"
#include "3FP/Core/MemoryBudgetMath.h"
#include "3FP/Render/CicpSupport.h"
#include "3FP/Api/FFF.Player.CpuPlacement.h"
#include "3FP/Api/FFF.Player.DecodeAdapter.h"
#include "3FP/Prefetch/PrefetchService.h"


extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavcodec/codec_desc.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavcodec/packet.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/buffer.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d12va.h>
#include <libavutil/imgutils.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/spherical.h>
#include <libavutil/display.h>
#include <libavutil/pixdesc.h>
#include <libavutil/dict.h>
#include <libavutil/opt.h>
#include <libavutil/samplefmt.h>
// IAMF stream groups carry the real channel layout; the audio element and mix
// presentation types are only declared here.
#include <libavutil/iamf.h>
}

#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <cmath>
#include <chrono>
#include <cstring>

namespace {
using PlayerMediaText::FfmpegError;
using PlayerMediaText::AppendDictionaryJson;
using PlayerMediaText::EscapeJson;
using PlayerMediaText::CodecTagName;

// Experimental decoder-output pool: 3FP creates the D3D12 textures and hands
// them to FFmpeg through AVHWFramesContext.pool. FFmpeg's D3D12VA get_buffer
// only requires each pool entry to start with an AVD3D12VAFrame, so no FFmpeg
// allocation code runs on this path. The textures are ordinary single-slice
// NV12/P010 resources, which is exactly the layout the Video Processor can
// consume. The decoder still writes them through its own video queue; the
// per-frame fence is signalled by FFmpeg and waited on by the renderer.
struct ExternalDecodeTexture {
    AVD3D12VAFrame frame{};
    ID3D12Resource* texture = nullptr;
    ID3D12Fence* fence = nullptr;
    HANDLE event = nullptr;

    ~ExternalDecodeTexture() {
        if (texture != nullptr) texture->Release();
        if (fence != nullptr) fence->Release();
        if (event != nullptr) CloseHandle(event);
    }
};

static_assert(offsetof(ExternalDecodeTexture, frame) == 0,
    "AVBuffer data must point at the AVD3D12VAFrame prefix");

struct ExternalDecodePool {
    ID3D12Device* device = nullptr;
    UINT width = 0;
    UINT height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    std::atomic<unsigned> created{0};

    ~ExternalDecodePool() {
        if (device != nullptr) device->Release();
    }
};

void ExternalFrameBufferFree(void*, uint8_t* data) noexcept {
    delete reinterpret_cast<ExternalDecodeTexture*>(data);
}

AVBufferRef* ExternalFrameBufferAlloc(void* opaque, size_t) noexcept {
    auto* pool = static_cast<ExternalDecodePool*>(opaque);
    auto* item = new (std::nothrow) ExternalDecodeTexture();
    if (item == nullptr) return nullptr;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Alignment = 0;
    desc.Width = pool->width;
    desc.Height = pool->height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = pool->format;
    desc.SampleDesc = {1, 0};
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // Keep the texture exclusive by default. The renderer's CanImport check
    // accepts it through FFF3FP_D3D12_DECODER_EXCLUSIVE=1; the experiment
    // toggles that switch when testing VP input contracts.
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    wchar_t simultaneous[8]{};
    const auto simultaneousLength = GetEnvironmentVariableW(
        L"FFF3FP_D3D12_EXTERNAL_TEXTURE_SIMULTANEOUS", simultaneous, 8);
    if (simultaneousLength > 0 && simultaneousLength < 8 && simultaneous[0] == L'1')
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;

    HRESULT hr = pool->device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
        &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        IID_PPV_ARGS(&item->texture));
    if (FAILED(hr)) {
        delete item;
        return nullptr;
    }
    hr = pool->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&item->fence));
    if (FAILED(hr)) {
        delete item;
        return nullptr;
    }
    item->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (item->event == nullptr) {
        delete item;
        return nullptr;
    }

    item->frame.texture = item->texture;
    item->frame.subresource_index = 0;
    item->frame.sync_ctx.fence = item->fence;
    item->frame.sync_ctx.event = item->event;
    item->frame.sync_ctx.fence_value = 0;
    item->frame.flags = AV_D3D12VA_FRAME_FLAG_NONE;

    AVBufferRef* ref = av_buffer_create(reinterpret_cast<uint8_t*>(&item->frame),
        sizeof(ExternalDecodeTexture), ExternalFrameBufferFree, nullptr, 0);
    if (ref == nullptr) {
        delete item;
        return nullptr;
    }
    const auto index = pool->created.fetch_add(1);
    static const bool traceTextures = [] {
        wchar_t value[8]{};
        const auto length = GetEnvironmentVariableW(
            L"FFF3FP_D3D12_EXTERNAL_TEXTURE_TRACE", value, 8);
        return length > 0 && length < 8 && value[0] == L'1';
    }();
    if (index < (traceTextures ? 32u : 4u)) {
        std::fprintf(stderr,
            "[d3d12] external decoder texture #%u: %ux%u fmt=%d flags=0x%x texture=%p fence=%p\n",
            index, pool->width, pool->height, static_cast<int>(pool->format),
            static_cast<unsigned>(desc.Flags), static_cast<void*>(item->texture),
            static_cast<void*>(item->fence));
    }
    return ref;
}

void ExternalPoolFree(void* opaque) noexcept {
    delete static_cast<ExternalDecodePool*>(opaque);
}

void ExternalFramesFree(AVHWFramesContext* frames) noexcept {
    // AVHWFramesContext.pool is caller-owned; libavutil does not uninit it in
    // hwframe_ctx_free(). Drop our reference here, after all frames are gone.
    av_buffer_pool_uninit(&frames->pool);
}

bool ConfigureExternalDecodeFrames(AVBufferRef* framesRef, AVBufferRef* deviceRef,
    AVPixelFormat swFormat, int width, int height, int poolSize) noexcept {
    if (framesRef == nullptr || deviceRef == nullptr || width <= 0 || height <= 0 ||
        poolSize <= 0) return false;
    auto* frames = reinterpret_cast<AVHWFramesContext*>(framesRef->data);
    auto* device = reinterpret_cast<AVHWDeviceContext*>(deviceRef->data);
    auto* d3d12Device = reinterpret_cast<AVD3D12VADeviceContext*>(device->hwctx);
    if (frames == nullptr || d3d12Device == nullptr || d3d12Device->device == nullptr)
        return false;

    auto* pool = new (std::nothrow) ExternalDecodePool();
    if (pool == nullptr) return false;
    pool->device = d3d12Device->device;
    pool->device->AddRef();
    pool->width = static_cast<UINT>(width);
    pool->height = static_cast<UINT>(height);
    pool->format = swFormat == AV_PIX_FMT_P010 ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;

    frames->format = AV_PIX_FMT_D3D12;
    frames->sw_format = swFormat;
    frames->width = width;
    frames->height = height;
    frames->initial_pool_size = poolSize;
    frames->free = ExternalFramesFree;

    auto* hw = reinterpret_cast<AVD3D12VAFramesContext*>(frames->hwctx);
    hw->format = pool->format;
    hw->resource_flags = D3D12_RESOURCE_FLAG_NONE;
    hw->flags = AV_D3D12VA_FRAME_FLAG_NONE;

    auto* bufferPool = av_buffer_pool_init2(sizeof(ExternalDecodeTexture), pool,
        ExternalFrameBufferAlloc, ExternalPoolFree);
    if (bufferPool == nullptr) {
        delete pool;
        return false;
    }
    frames->pool = bufferPool;
    return true;
}

constexpr std::int64_t TicksPerSecond = 10'000'000;
// The published snapshot carries its own version, separate from PlayerApiVersion:
// the export surface is append-only and rarely moves, while this number moves
// every time the struct grows. Keep one current version for publication and
// requests. The explicitly supported older layouts are bounded reads: the v21
// prefix and the full v23/v24 layouts. Keep each frozen layout when adding a tail.
// 22 -> 23: FFF3FPSnapshot gained the audio bitstream passthrough diagnostics at
// its tail (audioPassthroughActive/Mode/Codec). Hosts must be
// rebuilt in lockstep with the header; the export surface itself is untouched.
// 23 -> 24: FFF3FPSnapshot gained decodeSkipRung/decodeSkipReason at its tail.
// A v23 host still gets its 608-byte layout through the bounded previous-layout
// read; it simply cannot see the skip state.
// 24 -> 25: FFF3FPSnapshot gained audioNeedsModule/audioModuleReason at its tail
// (616 -> 624). A v24 host keeps its bounded 616-byte read and cannot see the
// licensed-audio gate; a rebuilt host requests the full 624-byte layout.
constexpr std::uint32_t SnapshotVersion = 25;
constexpr std::uint32_t SnapshotPreviousVersion = 24;
constexpr std::uint32_t SnapshotPreviousSize = 616;
constexpr std::uint32_t SnapshotV23Version = 23;
constexpr std::uint32_t SnapshotV23Size = 608;
constexpr std::uint32_t SnapshotPrefixVersion = 21;
constexpr std::uint32_t SnapshotPrefixSize = offsetof(FFF3FPSnapshot, corruptPackets);
static_assert(SnapshotPrefixSize == 512, "v21 snapshot prefix changed");
static_assert(offsetof(FFF3FPSnapshot, decodeSkipRung) + 4 == SnapshotV23Size,
    "v23 snapshot size changed");
static_assert(SnapshotPreviousSize == 616, "v24 snapshot size changed");
// Every snapshot timing field counts 100 ns units; this keeps the new split
// counters from repeating the duration_cast boilerplate at each site.
inline std::uint64_t To100ns(const std::chrono::steady_clock::duration& d) noexcept {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(d).count();
    return static_cast<std::uint64_t>(ns > 0 ? ns / 100 : 0);
}

// Opt-in seek profiling. It is deliberately separate from FFF_SEEK_TRACE: the
// latter reports decode-loop work, while this reports the queue, demux, IOCP
// reset and target-presentation boundaries that explain where wall time went.
bool SeekProfileEnabled() noexcept {
    static const bool enabled = []() noexcept {
        wchar_t text[8]{};
        const auto length = GetEnvironmentVariableW(L"FFF_SEEK_PROFILE", text, 8);
        return length > 0 && length < 8 && !(text[0] == L'0' && text[1] == L'\0');
    }();
    return enabled;
}

// Seek-time AVDISCARD_NONREF is a decoder-side optimization, not a container
// flag. Only codecs whose decoder implements the reference-frame predicate can
// use it; AV1/VVC are deliberately absent. libdav1d commits its decode-frame
// type at init, so changing avctx->skip_frame per packet does not reach it, and
// FFmpeg's native AV1 decoder ignores NONREF; FFmpeg's VVC decoder has no
// AVDISCARD branch and does not yet expose reliable key/reference flags.
bool SeekSkipCodecSupported(const AVCodecID codec) noexcept {
    return codec == AV_CODEC_ID_H264 || codec == AV_CODEC_ID_HEVC;
}

// Hardware decoders are not required to implement skip_frame; some drivers
// ignore it, and VA-API has shown seek-time stutter when it is forced. D3D11VA
// is the route this kernel ships on Windows and its wrapper does honour
// skip_frame (measured on 4K H.264/HEVC: same target PTS, 46->26 decoded
// pictures), so it is enabled by default there. Other hardware routes stay
// opt-in via FFF_SEEK_SKIP_HW=1; FFF_SEEK_SKIP_HW=0 still forces them off.
bool SeekSkipHardwareDisabled() noexcept {
    static const bool disabled = []() noexcept {
        wchar_t text[4]{};
        const auto length = GetEnvironmentVariableW(L"FFF_SEEK_SKIP_HW", text, 4);
        return length > 0 && text[0] == L'0';
    }();
    return disabled;
}

bool SeekSkipHardwareOptIn() noexcept {
    static const bool enabled = []() noexcept {
        wchar_t text[4]{};
        const auto length = GetEnvironmentVariableW(L"FFF_SEEK_SKIP_HW", text, 4);
        return length > 0 && text[0] == L'1';
    }();
    return enabled;
}

bool SeekSkipRouteSupported(const AVCodecContext* decoder) noexcept {
    if (decoder == nullptr) return false;
    if (decoder->hw_device_ctx == nullptr) return true;
    if (SeekSkipHardwareDisabled()) return false;
    if (SeekSkipHardwareOptIn()) return true;
    const auto* device = reinterpret_cast<const AVHWDeviceContext*>(decoder->hw_device_ctx->data);
    // D3D12VA is the renderer-bound hardware route on Windows 10/11. It uses the
    // same FFmpeg skip_frame path as D3D11VA; measured on the 1080p H.264 and
    // 4K H.264/HEVC fixtures, non-reference pictures drop while the target
    // frameIndex/framePts stay identical. Keep both DXVA routes default-on;
    // CUDA still needs the explicit opt-in because its cuvid wrapper has not
    // been measured here.
    return device != nullptr &&
        (device->type == AV_HWDEVICE_TYPE_D3D11VA || device->type == AV_HWDEVICE_TYPE_D3D12VA);
}

inline double ElapsedMs(const std::chrono::steady_clock::time_point& begin,
    const std::chrono::steady_clock::time_point& end) noexcept {
    return std::chrono::duration<double, std::milli>(end - begin).count();
}

class SeekStageProfile final {
public:
    explicit SeekStageProfile(const std::int64_t target100ns) noexcept
        : enabled_(SeekProfileEnabled()), targetMs_(target100ns / 10'000.0),
          begin_(std::chrono::steady_clock::now()), mark_(begin_) {}

    ~SeekStageProfile() {
        if (!enabled_) return;
        const auto end = std::chrono::steady_clock::now();
        std::fprintf(stderr,
            "[seek-profile] do total=%.2fms stage=%s target=%.3fms\n",
            ElapsedMs(begin_, end), stage_, targetMs_);
    }

    void Mark(const char* stage) noexcept {
        if (!enabled_) return;
        const auto end = std::chrono::steady_clock::now();
        std::fprintf(stderr,
            "[seek-profile] do stage=%s ms=%.2f target=%.3fms\n",
            stage, ElapsedMs(mark_, end), targetMs_);
        mark_ = end;
        stage_ = stage;
    }

private:
    bool enabled_;
    double targetMs_;
    std::chrono::steady_clock::time_point begin_;
    std::chrono::steady_clock::time_point mark_;
    const char* stage_ = "begin";
};
// fMP4 前向 seek 的顺序预滚包数上限（R2.5 防死滚保险丝）。正常预滚只需滚过目标
// 之前的少数几个 moof；上限只对病态文件（无限 moof 链、判停点永不满足）生效。
// 2e6 包 ≈ 9 小时 60fps / 18 小时 30fps 的参考流样本总量，超过它判定目标不可达，
// 转 B2 重开还原而不是无限预滚（过大→卡顿，过小→大文件长跳失败率上升）。
constexpr std::int64_t MaximumSeekPrerollPackets = 2'000'000;
// Network seeks get one wall-clock budget across av_seek_frame, fragmented
// preroll, a demux reopen, and the decode-to-target loop. Local seeks keep the
// existing unbounded behavior; a slow local disk is still allowed to finish.
constexpr ULONGLONG NetworkSeekDeadlineMs = 30000;
constexpr ULONGLONG NetworkOpenDeadlineMs = 60000;
// Pre-roll is additionally capped by bytes for network inputs: packet count
// alone can still read gigabytes before the packet fuse trips.
constexpr std::int64_t MaximumNetworkSeekPrerollBytes = 64LL * 1024 * 1024;

class ScopedInputDeadline final {
public:
    ScopedInputDeadline(std::atomic<ULONGLONG>& deadline, const ULONGLONG budgetMs) noexcept
        : deadline_(deadline), previous_(deadline.exchange(GetTickCount64() + budgetMs)) {}
    ~ScopedInputDeadline() { deadline_.store(previous_); }
    ScopedInputDeadline(const ScopedInputDeadline&) = delete;
    ScopedInputDeadline& operator=(const ScopedInputDeadline&) = delete;
private:
    std::atomic<ULONGLONG>& deadline_;
    ULONGLONG previous_;
};
// 预滚循环内检查 terminate_（acquire）与刷新扫描表快照的包间隔（契约上限 1024），
// 决定关闭请求的最坏响应延迟。
constexpr std::int64_t SeekPrerollInterruptInterval = 1024;
constexpr std::size_t MaxQueuedVideoFrames = 8;
constexpr std::size_t MinimumQueuedVideoFrames = 3;
constexpr std::size_t MinimumMemoryBoundVideoFrames = 2;
// Low-memory pool prototype: keep the default behavior unchanged, but let the
// diagnostic host shrink the queue floor to 1..4 frames. The product mapping can
// later reuse the same numbers from a low-resource profile instead of an env var.
bool LowMemoryPoolEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t value[8] = {};
        const auto length = GetEnvironmentVariableW(L"FFF3FP_POOL_LOW_MEM", value, 8);
        return length > 0 && value[0] != L'0';
    }();
    return enabled;
}
std::size_t LowMemoryPoolFrames() noexcept {
    static const std::size_t frames = [] {
        wchar_t value[8] = {};
        const auto length = GetEnvironmentVariableW(L"FFF3FP_POOL_LOW_FRAMES", value, 8);
        const auto requested = length > 0 && length < 8 ? _wtoi(value) : 2;
        return static_cast<std::size_t>(std::clamp(requested, 1, 4));
    }();
    return frames;
}
std::size_t MinimumQueueFrames() noexcept {
    return LowMemoryPoolEnabled() ? LowMemoryPoolFrames() : MinimumQueuedVideoFrames;
}
std::size_t MinimumQueueMemoryFrames() noexcept {
    return LowMemoryPoolEnabled() ? std::size_t{1} : MinimumMemoryBoundVideoFrames;
}
std::size_t LowMemoryPoolFallbackBudgetBytes() noexcept {
    static const std::size_t bytes = [] {
        wchar_t value[16] = {};
        const auto length = GetEnvironmentVariableW(L"FFF3FP_POOL_LOW_BUDGET_MB", value, 16);
        const auto parsed = length > 0 && length < 16 ? _wtoi(value) : 0;
        const auto mib = parsed >= 8 && parsed <= 128 ? parsed : 32;
        return static_cast<std::size_t>(mib) * 1024 * 1024;
    }();
    return bytes;
}
// The old resolution tier capped software look-ahead at 8/12/16 frames. The new
// policy derives the cap from source fps and VideoLookAhead100ns instead; 16 is
// only a hard stop for a pathological 240 fps / 8K combination.
constexpr std::size_t MaximumSoftwareLookAheadFrames = 16;
constexpr std::size_t DecodedVideoQueueBudgetBytes = 128 * 1024 * 1024;
// Single-route profile: a lone session must not inherit the whole machine budget
// (which can reach 8 GiB and let the pool ladder climb to 2 GiB). The caps below
// are admission ceilings, not preallocation: the first frame still opens at three
// frames, then the real frame size decides how far the queue may grow.
constexpr std::size_t SingleRouteSoftwareBudgetCapBytes = 640 * 1024 * 1024;
constexpr std::size_t SingleRouteHardwareBudgetCapBytes = 256 * 1024 * 1024;
constexpr std::size_t SingleRouteEmptyQueueFrames = 3;
constexpr std::size_t SingleRouteFrameCap(std::size_t bytesPerFrame) noexcept {
    if (bytesPerFrame <= 16 * 1024 * 1024) return 8;
    if (bytesPerFrame <= 32 * 1024 * 1024) return 5;
    if (bytesPerFrame <= 64 * 1024 * 1024) return 3;
    return 2;
}
// Hardware decode does not need the software path's deep look-ahead: the GPU
// already holds its own DPB, and every queued picture is a full VRAM surface.
// Four 4K NV12 / three 4K P010 / two 8K pictures cover the bounded queue and
// one copy in flight; the hardware budget below still enforces the byte cap.
std::size_t SingleRouteHardwareFrameCap(std::size_t bytesPerFrame) noexcept {
    if (bytesPerFrame <= 16 * 1024 * 1024) return 4;
    if (bytesPerFrame <= 32 * 1024 * 1024) return 3;
    if (bytesPerFrame <= 64 * 1024 * 1024) return 2;
    return 2;
}
bool SingleRouteProfileEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t value[8] = {};
        const auto length = GetEnvironmentVariableW(L"FFF3FP_SINGLE_ROUTE", value, 8);
        return length == 0 || value[0] != L'0';
    }();
    return enabled;
}
bool PauseDeepReclaimEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t value[8] = {};
        const auto length = GetEnvironmentVariableW(L"FFF3FP_PAUSE_DEEP", value, 8);
        return length == 0 || value[0] != L'0';
    }();
    return enabled;
}
// The auxiliary layer decodes on the GPU whenever the base layer does, because a
// hardware surface carries the same frame side data while costing no CPU. That
// path is new, so it keeps an explicit way back: FFF3FP_AUX_SOFTWARE=1 pins the
// layer to the software decoder it always used, which is both the A/B control and
// the escape hatch for a machine where the second hardware session misbehaves.
bool AuxiliarySoftwareDecodeForced() noexcept {
    static const bool forced = [] {
        wchar_t value[8] = {};
        const auto length = GetEnvironmentVariableW(L"FFF3FP_AUX_SOFTWARE", value, 8);
        return length > 0 && value[0] != L'0';
    }();
    return forced;
}
bool AuxiliaryTraceEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t value[8] = {};
        const auto length = GetEnvironmentVariableW(L"FFF3FP_AUX_TRACE", value, 8);
        return length > 0 && value[0] != L'0';
    }();
    return enabled;
}
// P1: nine hardware sessions share one VRAM queue budget. The old fixed
// 128 MB/8-frame per session multiplied to 1.15 GB before any decoder-internal
// reference surface was counted. The claim is resized as the real surface size
// becomes known and released in DoClose.
std::mutex HardwareQueueMutex;
std::uint64_t HardwareQueueUsedBytes = 0;
std::atomic<std::uint64_t> HardwareQueueCapacityBytes{0};

std::uint64_t HardwareQueueCapacity() noexcept {
    auto capacity = HardwareQueueCapacityBytes.load(std::memory_order_acquire);
    if (capacity != 0) return capacity;
    wchar_t value[16] = {};
    const auto length = GetEnvironmentVariableW(L"FFF_HWDEC_TOTAL_MB", value, 16);
    std::uint64_t mib = 2048;
    if (length > 0 && length < 16) {
        const auto parsed = _wtoi(value);
        if (parsed >= 256 && parsed <= 16384) mib = static_cast<std::uint64_t>(parsed);
    }
    capacity = mib * 1024 * 1024;
    HardwareQueueCapacityBytes.store(capacity, std::memory_order_release);
    return capacity;
}

bool ResizeHardwareQueueClaim(const std::uint64_t oldBytes, const std::uint64_t newBytes,
    std::uint64_t& grantedBytes) noexcept {
    std::lock_guard lock(HardwareQueueMutex);
    const auto capacity = HardwareQueueCapacity();
    if (oldBytes > HardwareQueueUsedBytes) return false;
    const auto base = HardwareQueueUsedBytes - oldBytes;
    const auto bounded = (std::min)(newBytes, capacity > base ? capacity - base : 0);
    if (bounded < 16ull * 1024 * 1024 && newBytes >= 16ull * 1024 * 1024) {
        grantedBytes = 0;
        return false;
    }
    HardwareQueueUsedBytes = base + bounded;
    grantedBytes = bounded;
    return true;
}
// The software decoding look-ahead pool, staged like the thread ladder. A rung is
// only a wider admission bound -- it never pre-allocates -- so the floor is pure
// declared headroom: 128 MB already holds the four-frame look-ahead for anything up
// to 4K 10-bit 4:2:0, and small-frame content saves the declaration outright. Rung 3
// reproduces the fixed pair the upstream patch shipped (512 MB / 8 frames); the steps
// above it keep the same cadence for streams that keep starving (768 / 2048 MB).
// The top rung was widened from 1024 MiB / 16 frames to 2048 MiB / 24 frames to match
// the relaxed memory budget ceiling: a deeper look-ahead for the largest frames.
constexpr std::size_t SoftwarePoolBudgets[] = { 128ULL * 1024 * 1024,
                                                256ULL * 1024 * 1024,
                                                384ULL * 1024 * 1024,
                                                512ULL * 1024 * 1024,
                                                768ULL * 1024 * 1024,
                                                2048ULL * 1024 * 1024 };
constexpr std::size_t SoftwarePoolFrameCaps[] = { 4, 4, 6, 8, 12, 24 };
// The pool's opening rung must fit at least this many frames: the saturation gate
// closes one frame below the queue limit, so a two-frame queue gates the demux feed
// almost continuously while the stream is still filling its pipeline (see the
// opening-rung block in OpenDecoder).
constexpr std::size_t MinimumPoolLookAheadFrames = 4;
constexpr std::size_t SoftwarePoolRungCount =
    sizeof(SoftwarePoolBudgets) / sizeof(SoftwarePoolBudgets[0]);
// Queue depth a pool rung actually admits for a frame of this size: the budget
// divided by the frame, clamped to the rung's frame cap. The in-flight subtraction
// VideoQueueLimit applies on top is constant across rungs for one media, so this
// relative depth is what the climb gate compares.
constexpr std::size_t SoftwarePoolRungDepth(std::size_t rung,
                                            std::size_t bytesPerFrame) noexcept {
    const auto cap = SoftwarePoolFrameCaps[rung];
    if (bytesPerFrame == 0) return cap;
    const auto byBudget = SoftwarePoolBudgets[rung] / bytesPerFrame;
    return byBudget < 2 ? std::size_t{2} : (std::min)(byBudget, cap);
}
// Pin the ladder's shape and the widened top rung: the table, the opening-rung scan
// and the climb all index by count, and the top values are the contract this round
// bumped (1024 MiB / 16 -> 2048 MiB / 24).
static_assert(SoftwarePoolRungCount == 6, "the software pool ladder has six rungs");
static_assert(SoftwarePoolBudgets[SoftwarePoolRungCount - 1] == 2048ULL * 1024 * 1024,
    "top rung of the software pool ladder is 2048 MiB");
static_assert(SoftwarePoolFrameCaps[SoftwarePoolRungCount - 1] == 24,
    "top rung of the software pool ladder admits 24 frames");
static_assert(sizeof(SoftwarePoolBudgets) / sizeof(SoftwarePoolBudgets[0]) ==
              sizeof(SoftwarePoolFrameCaps) / sizeof(SoftwarePoolFrameCaps[0]),
    "budget and frame-cap tables must stay the same length");
// The pool climbs only when the pool itself starved the pipeline. A window that
// misses the source rate is equally produced by a decode-limited or a
// presentation-limited stream, and a deeper cushion helps neither of those (the
// thread ladder and the placement path already cover them). The verdict below
// separates the three from the evidence the window already collects, and only a
// pool-starved stream earns the next rung. Shares are of pump ticks in the window.
constexpr double PoolBoundRatioFloor = 0.80;      // ticks that found the queue at its admission bound
constexpr double PoolStarvedRatioCeiling = 0.20;  // ticks with the queue below its minimum
constexpr double PoolUploadSaturateShare = 0.80;  // upload cost / frame period that marks presentation saturation
constexpr double PoolUploadHeadroomShare = 0.50;  // below this the upload path still has room to spare
// Pre-climb symptom gate (docs/110): the pool ladder used to require an actual dropped
// frame before it would deepen. A window that sits pinned at the admission bound the
// whole time (boundRatio ~= 1.0) but has not dropped yet is the night before the drop --
// the queue is one jitter away from rejecting frames. Let that window earn the next rung
// WITHOUT a drop, but only up to PoolPreClimbMaxRung: the 384 MiB rung. Past rung 2 a
// real dropped frame is still required, so a 4 GiB box cannot open up the pool on a
// hunch (the arbiter's Overcommitted() check still governs the actual grant).
constexpr double PoolPreClimbBoundRatio = 0.95;   // bound the whole window: drop is imminent
constexpr std::size_t PoolPreClimbMaxRung = 2;    // pre-climb tops out at the 384 MiB rung
static_assert(PoolPreClimbBoundRatio > PoolBoundRatioFloor,
    "pre-climb threshold must sit above the ordinary bound floor");
// Frame-delay tiers for libdav1d, keyed on the same per-frame byte estimate that
// sizes the decode pool (no pixel-format enumeration): dav1d's automatic
// ceil(sqrt(workers)) frame contexts under-serve any large frame, so at or above
// HeavyDecoderFrameBytes the delay follows the worker count; at or above
// CappedDecoderFrameBytes it is bounded so the resident pipeline stays finite on
// the largest frames (an 8K context is ~100 MB). See the dav1d block in OpenDecoder.
constexpr std::size_t HeavyDecoderFrameBytes = 32 * 1024 * 1024;
constexpr std::size_t CappedDecoderFrameBytes = 64 * 1024 * 1024;
constexpr int MaximumDecoderFrameDelay = 16;
// Adaptive presentation pacing. Discarding late pictures keeps A/V in sync but
// judders; presenting every picture at a slower cadence is smooth, and on a
// variable-refresh panel the panel simply follows the slower cadence (G-SYNC /
// FreeSync) instead of dropping the surplus. The trade is bounded: a picture may
// fall behind the audio clock by at most the drift cap, past which the classic
// discard behaviour resumes and burns the lag back down. Only the "pipeline fell
// behind" bucket engages -- a frame the panel itself cannot scan out is not
// something a slower cadence can fix.
constexpr std::uint32_t PaceEngageLateFrames = 12;      // consecutive pipeline-late pictures
constexpr std::uint32_t PaceOverDeliverFrames = 16;     // consecutive late pops that found a newer picture queued
constexpr std::int64_t PaceDriftCap100ns = 2'500'000;   // 250 ms of A/V lag bounds the smooth trade
constexpr double PaceMinimumHz = 10.0;                  // never hold a picture longer than this
constexpr double PaceDeficitFraction = 0.95;            // only a measured deficit is worth pacing
constexpr std::int64_t PaceEstimateMinSpan100ns = 1'000'000; // 100 ms of streak for a rate estimate
constexpr std::uint32_t PaceWindowFrames = 32;              // rolling window for oscillating deficits
constexpr double PaceWindowLateShare = 0.40;                // late share inside it that counts as a deficit
// Video decode-skip ladder: the fourth output of the load analyzer below, next to the
// thread ladder, the software pool and the placement path. Coarse, and strictly up-only:
// a rung is never undone by the mechanism itself -- not by a rate change, not by a pause,
// not by a seek. Only opening/closing the media re-arms it (a new decode baseline), which
// is also the only point where a descent cannot strand a reference chain. See
// EvaluateVideoSkipRung.
constexpr std::uint32_t SkipMaxRung = 2;                 // 0 = decode all, 1 = non-reference frames, 2 = keyframes only
constexpr std::int64_t SkipWindow100ns = 20'000'000;     // 2 s, the same window the thread ladder uses
// The software look-ahead pool is the first response to load: a pool rung move gets
// one full evaluation window to show its effect before the skip ladder may change
// rung. If the pool is already at its ceiling, or the pool verdict says a deeper
// queue cannot help, no settle is armed and the skip ladder keeps its old timing.
constexpr std::int64_t PoolSettling100ns = 20'000'000;   // 2 s, one pool evaluation window
constexpr std::uint64_t SkipPresentationDropMin = 3;     // one-off drops are not a bottleneck
constexpr std::uint64_t SkipPresentationDropDivisor = 5; // >= 20% of the decoded window
constexpr double SkipDecodeSaturationShare = 0.70;       // decoder must spend most of the frame budget
constexpr double SkipDecodeSupplyShare = 0.90;           // decoded fps must actually miss the demand
constexpr std::uint32_t SkipReasonDecode = 1u << 0;
constexpr std::uint32_t SkipReasonPresentation = 1u << 1;
constexpr std::int64_t SkipStarvationGrace100ns = 80'000'000; // 80 ms: a real queue hole, not the normal 1-frame cadence gap
constexpr std::uint32_t SkipRecoverWindows = 3;          // healthy windows before one rung is given back
constexpr double SkipKeyframeRateFloor = 4.0;            // NONKEY is a slideshow; only where that is the expected look
constexpr std::uint32_t SkipEscalateWindows = 2;         // consecutive deficit windows that earn a rung
constexpr std::uint32_t MaximumSoftwareDecoderThreads = 8;
// Thread budget for the software decoder. Its workers share the machine with the
// threads the player itself runs -- the worker (demux, decode drive, present pacing),
// the audio renderer and the video present thread -- plus one core of scheduler
// headroom; the decoder may never claim so much that those push the total to the CPU
// count. See DecoderThreadBudget.
constexpr std::uint32_t ReservedPlaybackThreads = 3;     // worker + audio + present
constexpr std::uint32_t SchedulerHeadroomThreads = 1;    // one core left for the OS
// A hardware decoder is driven from the calling thread and never runs a worker pool,
// so its decode part is exactly one thread.
constexpr std::uint32_t HardwareDecoderThreads = 1;
// Buffered100ns includes both application PCM and samples already submitted to
// WASAPI.  Keep the complete audible queue short so seek, stream/volume changes
// and the information overlay reflect a low-latency local playback pipeline.
// The target itself (audioTargetBuffer100ns_) is a per-round adaptive member --
// see PlayerSession.h; this file deliberately keeps no copy of the default.
constexpr std::size_t MaximumIndexedVideoFrames = 32'768;
constexpr std::size_t MaximumPendingVideoPackets = 64;
constexpr std::size_t MaximumPendingVideoPacketBytes = 16 * 1024 * 1024;
constexpr std::size_t MaximumPendingAudioPackets = 512;
constexpr std::size_t MaximumPendingAudioPacketBytes = 8 * 1024 * 1024;
// Frame side-data ring (CopyFrameSideDataAfter). Sized from measurement, not
// guesswork -- see 3fp/tools/sidedata_size_probe.cpp, compiled against the
// bundled FFmpeg headers: a dynamic HDR metadata side-data blob is a
// self-relative structure of 48 B of offsets + 20 B external-metadata header + 5144 B data
// mapping + 196 B colour metadata + 76 B per display-management extension
// (~5.5-7.5 KB in practice), AV_FRAME_DATA_DYNAMIC_HDR_PLUS is 11304 B,
// AV_FRAME_DATA_DYNAMIC_HDR_VIVID 1372 B, AV_FRAME_DATA_FILM_GRAIN_PARAMS
// 10848 B. Everything a colour analyser can use fits under 16 KiB; ICC
// profiles and motion vectors are far larger and are no use here, so they are
// skipped rather than inflating the budget.
constexpr std::size_t MaximumCachedSideDataBlobBytes = 16 * 1024;
constexpr std::size_t MaximumSideDataRingFrames = 120;        // ~2 s at 60 fps
constexpr std::size_t MaximumSideDataRingBytes = 1024 * 1024; // hard stop
// Optional auxiliary video layer. The frame queue only needs to cover decoder
// reorder plus PTS jitter between the two tracks; the request ring mirrors the
// side-data ring's horizon so a host polling at the same rate cannot outrun it.
constexpr std::size_t MaximumAuxiliaryQueuedFrames = 12;
// The same queue on a hardware decoder. Every queued frame holds one GPU surface,
// so the depth is what the extra_hw_frames request above has to cover; it only has
// to span decoder reorder plus the PTS jitter between the two tracks, which eight
// frames does with room to spare. Software keeps the twelve-frame horizon.
constexpr std::size_t MaximumAuxiliaryHardwareQueuedFrames = 8;
// A dual-layer file interleaves BL and EL packets 1:1. The presentation queue
// can emit a base frame every tick, but the EL decoder only advances when this
// worker pops its packet; one packet per tick halves the EL rate and builds a
// fixed lag. This bound lets a tick catch up without giving the auxiliary
// track an unlimited share of the demuxer.
constexpr int MaximumAuxiliaryPacketsPerTick = 4;
// How long one base frame may wait for its auxiliary counterpart. The wait is
// for demux and decode of the paired packet, not for media time, so the real
// figure is a few milliseconds; this is a bound, not a target. Keeping it short
// also bounds the damage when the second video stream is not an enhancement
// layer at all (the hold then costs one budget per frame until it gives up).
constexpr std::uint64_t AuxiliaryPairWaitBudgetMs = 250;
constexpr std::size_t MaximumAuxiliaryCompositionRequests = 256;
// Stream-level side-data cache (CopyStreamSideData). A container configuration
// record is a one-shot, stream-level constant, so the bounds are much smaller
// than the ring's: there is nothing per-frame to accumulate, just the handful
// of records a demuxer attaches to codecpar at binding time. The per-blob
// bound reuses MaximumCachedSideDataBlobBytes: the payloads on this path are
// of the same kind, and anything larger is of no use to a colour analyser.
constexpr std::size_t MaximumStreamSideDataBlobs = 32;
constexpr std::size_t MaximumStreamSideDataBytes = 64 * 1024;

// Monotonic tick in 100 ns units, for the decoder thread ladder's timing. Uses
// steady_clock rather than av_gettime_relative because PlayerSession does not include
// libavutil/time.h, and a monotonic source is what the ladder wants anyway.
std::int64_t CurrentSteadyTicks() noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() / 100;
}

std::size_t EstimateDecodedFrameBytes(const AVFrame* frame) noexcept {
    if (frame == nullptr || frame->width <= 0 || frame->height <= 0) return 0;
    auto format = static_cast<AVPixelFormat>(frame->format);
    if (frame->hw_frames_ctx != nullptr) {
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
        if (frames != nullptr) format = frames->sw_format;
    }
    const auto size = av_image_get_buffer_size(format, frame->width, frame->height, 1);
    if (size > 0) return static_cast<std::size_t>(size);
    const auto pixels = static_cast<std::uint64_t>(frame->width) * frame->height;
    return static_cast<std::size_t>(std::min<std::uint64_t>(
        pixels * 4u, std::numeric_limits<std::size_t>::max()));
}

// Single-DLL A/B gate for the animated queue accounting below: setting
// FFF_ANIM_QUEUE_RESERVE=0 restores the old budget split without a rebuild, so a
// timing batch can interleave the two behaviours inside one binary.
bool AnimQueueReserveEnabled() noexcept {
    static const auto enabled = [] {
        wchar_t value[8] = {};
        if (GetEnvironmentVariableW(L"FFF_ANIM_QUEUE_RESERVE", value,
            static_cast<DWORD>(sizeof(value) / sizeof(value[0]))) == 0) return true;
        return value[0] != L'0';
    }();
    return enabled;
}

// Monotonic 100 ns stamp for the budget hysteresis gates. Integer math only:
// this runs on every saturation check, so a double division per tick would be
// paid on the hot path for no benefit.
std::int64_t SessionQpcNow100ns() noexcept {
    static const std::int64_t frequency = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? f.QuadPart : 1;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return (now.QuadPart / frequency) * 10'000'000 +
        ((now.QuadPart % frequency) * 10'000'000) / frequency;
}

// Source frame rate used by the queue target. av_guess_frame_rate covers VFR
// streams whose average rate is not a useful divisor; the fallbacks are only for
// containers that do not expose a usable rate at all, where 30 fps is the safest
// neutral assumption.
double SourceVideoFrameRate(const AVFormatContext* format, int streamIndex) noexcept {
    if (format == nullptr || streamIndex < 0 ||
        static_cast<std::size_t>(streamIndex) >= format->nb_streams)
        return 30.0;
    const auto* stream = format->streams[streamIndex];
    if (stream == nullptr) return 30.0;
    AVRational rate = av_guess_frame_rate(const_cast<AVFormatContext*>(format),
        const_cast<AVStream*>(stream), nullptr);
    if (rate.num <= 0 || rate.den <= 0) rate = stream->avg_frame_rate;
    if (rate.num <= 0 || rate.den <= 0) rate = stream->r_frame_rate;
    if (rate.num <= 0 || rate.den <= 0) return 30.0;
    const double fps = static_cast<double>(rate.num) / rate.den;
    if (!std::isfinite(fps) || fps < 1.0) return 30.0;
    return (std::min)(fps, 240.0);
}

// `pipelineFrames` is how many decoded pictures the decoder itself is holding
// before it can hand one out. A frame-threaded decoder keeps up to thread_count
// of them in flight, and those are charged to the same budget as the queue, so
// the queue may only be sized with what is left over. Passing 0 reproduces the
// older accounting, which counted the whole 128 MB to the queue and therefore
// under-counted the real peak by exactly the depth of the pipeline.
std::size_t VideoFrameQueueLimit(const std::deque<AVFrame*>& queue,
    const std::size_t pipelineFrames, const bool softwareVideo,
    const std::size_t softwareBudgetBytes,
    const std::size_t softwareFrameCap,
    const std::size_t hardwareBudgetBytes,
    const std::size_t hardwareFrameCap,
    const bool singleRoute) noexcept {
    if (queue.empty()) {
        const auto emptyFrames = LowMemoryPoolEnabled()
            ? LowMemoryPoolFrames() : SingleRouteEmptyQueueFrames;
        return singleRoute
            ? (std::min)(hardwareFrameCap, emptyFrames)
            : hardwareFrameCap;
    }
    const auto bytesPerFrame = EstimateDecodedFrameBytes(queue.back());
    if (bytesPerFrame == 0) return hardwareFrameCap;
    // Software decoding needs look-ahead while the session feeds audio and uploads;
    // its budget is the arbiter grant (or the pool fallback), and its frame cap is
    // the time/fps target computed by VideoLookAheadFrames. Hardware uses the
    // session's VRAM-derived budget instead of the old fixed 128 MB / 8 frames.
    const auto software = softwareVideo && queue.back()->hw_frames_ctx == nullptr;
    const auto budget = software ? softwareBudgetBytes : hardwareBudgetBytes;
    const auto cap = software ? softwareFrameCap : hardwareFrameCap;
    const auto memoryBound = static_cast<std::size_t>(budget / bytesPerFrame);
    const auto queueBound = memoryBound > pipelineFrames ? memoryBound - pipelineFrames : 0;
    return std::clamp(queueBound, MinimumQueueMemoryFrames(), cap);
}

// Classification comes from the STREAM declaration (container tags + coded side
// data, re-resolved on display/target changes but never per frame) -- the info
// surfaces read file data, so a frame without HDR10+ SEI must not pull the
// reported caliber back while the next frame pushes it forward again. Only the
// per-frame metadata diagnostics and the external transform path are live
// readouts of the renderer state.
void ApplyHdrState(FFF3FPSnapshot& snapshot, const HdrFrameState& stream,
    const HdrFrameState& frame) noexcept {
    const auto toUnsigned = [](const float value, const float scale = 1.0f) {
        if (!std::isfinite(value) || value <= 0.0f) return 0u;
        return static_cast<std::uint32_t>(std::lround(std::min(
            static_cast<double>(value) * scale,
            static_cast<double>(std::numeric_limits<std::uint32_t>::max()))));
    };
    snapshot.hdrFormat = stream.format;
    snapshot.compatibleHdrFormats = stream.compatibility;
    // The source format stays stream-scoped. External transforms are a live
    // processing path and can only be reported while the renderer uses one.
    const bool externalTransform = frame.dynamic.externalTransform;
    snapshot.hdrProcessingPath = externalTransform ? frame.processingPath : stream.processingPath;
    snapshot.reservedHdrProfile = 0;  // reserved legacy slot
    snapshot.reservedHdrLevel = 0;  // reserved legacy slot
    snapshot.hasReservedHdrMetadata = 0;  // reserved legacy slot
    snapshot.hasReservedEnhancementLayer = 0;  // reserved legacy slot
    snapshot.reservedEnhancementLayer = FFF3FPReservedEnhancementLayer::None;
    snapshot.dynamicHdrMetadataActive = (stream.dynamicMetadata || externalTransform) ? 1u : 0u;
    snapshot.hdrFallbackActive = stream.fallback ? 1u : 0u;
    snapshot.displayMinLuminanceMilliNits = toUnsigned(stream.display.minimumNits, 1000.0f);
    snapshot.displayPeakNits = toUnsigned(stream.display.maximumNits);
    snapshot.displayFullFramePeakNits = toUnsigned(stream.display.maximumFullFrameNits);
    snapshot.effectiveTargetPeakNits = toUnsigned(stream.targetPeakNits);
    snapshot.isHdrSource = stream.format == FFF3FPHdrFormat::Sdr ? 0u : 1u;
    snapshot.dynamicMetadataWindows = frame.dynamic.windowCount;
    snapshot.dynamicMetadataDegrade =
        static_cast<std::uint32_t>(frame.dynamic.degrade);
    snapshot.dynamicMetadataSerial = frame.dynamic.serial;
    snapshot.dynamicMetadataHeldFrames = frame.dynamic.heldFrames;
    snapshot.dynamicMetadataTargetedNits =
        toUnsigned(frame.dynamic.targetedDisplayNits);
}

bool ReadLeb128(const std::uint8_t* data, const std::size_t size,
    std::size_t& offset, std::uint64_t& value) noexcept {
    value = 0;
    for (unsigned shift = 0; shift < 56 && offset < size; shift += 7) {
        const auto current = data[offset++];
        value |= static_cast<std::uint64_t>(current & 0x7f) << shift;
        if ((current & 0x80) == 0) return true;
    }
    return false;
}

void PrepareAv1HardwarePacket(const AVCodecContext* decoder,
    AVPacket* packet, bool needKeyframe) noexcept {
    if (decoder == nullptr || packet == nullptr || packet->data == nullptr || packet->size <= 0 ||
        decoder->codec_id != AV_CODEC_ID_AV1 || decoder->hw_device_ctx == nullptr) return;

    auto* source = packet->data;
    const auto sourceSize = static_cast<std::size_t>(packet->size);
    bool sequenceHeader = false, keyframe = false;
    const auto readObu = [&](std::size_t& offset, std::size_t& obuStart,
        std::size_t& obuEnd, bool& remove) noexcept {
        obuStart = offset;
        const auto header = source[offset++];
        if ((header & 0x81) != 0) return false;
        const auto type = static_cast<unsigned>((header >> 3) & 0x0f);
        const auto hasExtension = (header & 0x04) != 0;
        const auto hasSize = (header & 0x02) != 0;
        if (hasExtension) {
            if (offset >= sourceSize) return false;
            ++offset;
        }
        if (!hasSize) return false;
        std::uint64_t payloadSize = 0;
        if (!ReadLeb128(source, sourceSize, offset, payloadSize) ||
            payloadSize > sourceSize - offset) return false;
        const auto payloadStart = offset;
        obuEnd = offset + static_cast<std::size_t>(payloadSize);
        // A libaom temporal unit can start with a hidden KEY_FRAME but end
        // with a displayed INTER_FRAME. FFmpeg may leave AV_PKT_FLAG_KEY clear.
        // Only the first frame after an in-band, non-reduced sequence header
        // can reopen the gate. Its first bits are show_existing_frame, frame_type.
        if (needKeyframe) {
            if (type == 1)
                sequenceHeader = payloadSize > 0 && !(source[payloadStart] & 0x08);
            if (type == 3 || type == 6) {
                keyframe = sequenceHeader && payloadSize > 0 && !(source[payloadStart] & 0xe0);
                needKeyframe = false;
            }
        }
        remove = false;
        if (type == 5 && payloadSize > 0) {
            std::size_t metadataOffset = payloadStart;
            std::uint64_t metadataType = 0;
            // NVIDIA's AV1 encoder can emit metadata_type=5 timecode OBUs that
            // libdav1d tolerates but FFmpeg's hardware parsers reject. Timecode
            // is not needed for presentation; retain every other metadata type,
            // including HDR CLL/MDCV and ITU-T T.35 dynamic metadata.
            remove = ReadLeb128(source, obuEnd, metadataOffset, metadataType) && metadataType == 5;
        }
        offset = obuEnd;
        return true;
    };

    std::size_t read = 0;
    std::size_t filteredSize = 0;
    bool removedTimecode = false;
    while (read < sourceSize) {
        std::size_t obuStart = 0;
        std::size_t obuEnd = 0;
        bool remove = false;
        if (!readObu(read, obuStart, obuEnd, remove)) return;
        if (remove) removedTimecode = true;
        else filteredSize += obuEnd - obuStart;
    }
    if (keyframe && !(packet->flags & AV_PKT_FLAG_CORRUPT)) packet->flags |= AV_PKT_FLAG_KEY;
    if (!removedTimecode || filteredSize == 0 || filteredSize > static_cast<std::size_t>(INT_MAX)) return;
    if (av_packet_make_writable(packet) < 0) return;
    source = packet->data;
    read = 0;
    std::size_t write = 0;
    while (read < sourceSize) {
        std::size_t obuStart = 0;
        std::size_t obuEnd = 0;
        bool remove = false;
        if (!readObu(read, obuStart, obuEnd, remove)) return;
        if (remove) continue;
        const auto obuSize = obuEnd - obuStart;
        std::memmove(packet->data + write, source + obuStart, obuSize);
        write += obuSize;
    }
    av_shrink_packet(packet, static_cast<int>(filteredSize));
}

// True when the packet itself contains a KEY_FRAME random access point, rather
// than trusting AV_PKT_FLAG_KEY (which FFmpeg's AV1 parser clears on superframe
// temporal units whose last displayed frame is INTER, and which broken MP4
// indexes set on 3-byte show_existing_frame packets). The first frame OBU must
// not be show_existing_frame and must have frame_type == KEY_FRAME; a hidden
// KEY_FRAME (show_frame == 0) additionally needs a non-reduced sequence header
// in the same packet so a flushed hardware decoder can initialize from it.
bool IsAv1RandomAccessPacket(const AVPacket* packet) noexcept {
    if (packet == nullptr || packet->data == nullptr || packet->size <= 0) return false;
    const auto* source = packet->data;
    const auto sourceSize = static_cast<std::size_t>(packet->size);
    bool sequenceHeader = false;
    std::size_t offset = 0;
    while (offset < sourceSize) {
        const auto header = source[offset++];
        if ((header & 0x81) != 0) return false;
        const auto type = static_cast<unsigned>((header >> 3) & 0x0f);
        const bool hasExtension = (header & 0x04) != 0;
        const bool hasSize = (header & 0x02) != 0;
        if (hasExtension) {
            if (offset >= sourceSize) return false;
            ++offset;
        }
        std::uint64_t payloadSize = sourceSize - offset;
        if (hasSize && (!ReadLeb128(source, sourceSize, offset, payloadSize) ||
            payloadSize > sourceSize - offset)) return false;
        const auto* payload = source + offset;
        if (type == 1) {
            if (payloadSize > 0 && !(payload[0] & 0x08)) sequenceHeader = true;
        } else if (type == 3 || type == 6) {
            if (payloadSize == 0 || (payload[0] & 0x80) != 0) return false;
            if (((payload[0] >> 5) & 3u) != 0) return false;
            return (payload[0] & 0x10) != 0 || sequenceHeader;
        }
        offset += static_cast<std::size_t>(payloadSize);
    }
    return false;
}

// Matroska packets carry block->bin.pos in AVPacket::pos, whereas
// matroska_reset_status() needs the enclosing Cluster's level-1 element offset.
// Recover that Cluster offset from EBML headers in a read-only window.
std::int64_t FindMatroskaClusterStart(AVFormatContext* scanFormat,
    std::int64_t blockPos, std::int64_t fileSize,
    std::vector<std::uint8_t>& windowBuffer,
    std::int64_t& windowStart, std::int64_t& windowEnd) noexcept {
    if (scanFormat == nullptr || scanFormat->pb == nullptr || blockPos < 0) return -1;
    constexpr std::int64_t MaxWindowBack = 16ll * 1024 * 1024;
    const auto wantStart = std::max<std::int64_t>(0, blockPos - MaxWindowBack);
    const auto wantEnd = std::min(fileSize > 0 ? fileSize : blockPos + 4096, blockPos + 4096);
    if (blockPos < windowStart || blockPos >= windowEnd || windowStart < 0 ||
        windowBuffer.size() < static_cast<std::size_t>(windowEnd - windowStart)) {
        const auto span = wantEnd - wantStart;
        if (span <= 0 || span > 32 * 1024 * 1024) return -1;
        windowBuffer.resize(static_cast<std::size_t>(span));
        if (avio_seek(scanFormat->pb, wantStart, SEEK_SET) < 0) return -1;
        std::int64_t got = 0;
        while (got < span) {
            const auto read = avio_read(scanFormat->pb, windowBuffer.data() + got,
                static_cast<int>(span - got));
            if (read <= 0) break;
            got += read;
        }
        windowStart = wantStart;
        windowEnd = wantStart + got;
        if (blockPos < windowStart || blockPos >= windowEnd) return -1;
    }
    int64_t best = -1;
    const auto size = static_cast<std::size_t>(windowEnd - windowStart);
    for (std::size_t i = 0; i + 12 <= size; ++i) {
        const auto* p = windowBuffer.data() + i;
        if (p[0] != 0x1f || p[1] != 0x43 || p[2] != 0xb6 || p[3] != 0x75) continue;
        const auto firstSizeByte = p[4];
        if (firstSizeByte == 0) continue;
        unsigned len = 0;
        std::uint8_t mask = 0x80;
        while (len < 8 && !(firstSizeByte & mask)) { ++len; mask >>= 1; }
        if (len == 0 || len > 7 || i + 5 + len >= size) continue;
        std::uint64_t payloadSize = firstSizeByte & (mask - 1);
        for (unsigned k = 0; k < len; ++k) payloadSize = (payloadSize << 8) | p[5 + k];
        const auto vintBytes = static_cast<unsigned>(len + 1);
        const bool unknownSize = payloadSize == ((std::uint64_t{1} << (7 * vintBytes)) - 1);
        const auto childId = p[4 + vintBytes];
        // First Cluster child observed in files: CRC-32 (0xBF), Position (0xA7),
        // Timestamp (0xE7), Void (0xEC), SimpleBlock (0xA3), BlockGroup (0xA0).
        if (childId != 0xbf && childId != 0xa7 && childId != 0xe7 &&
            childId != 0xec && childId != 0xa3 && childId != 0xa0) continue;
        const auto headerBytes = 4 + static_cast<std::int64_t>(vintBytes);
        const auto clusterStart = windowStart + static_cast<std::int64_t>(i);
        std::int64_t clusterEnd = std::numeric_limits<std::int64_t>::max();
        if (!unknownSize) {
            if (payloadSize > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() - headerBytes))
                continue;
            clusterEnd = clusterStart + headerBytes + static_cast<std::int64_t>(payloadSize);
            if (fileSize > 0 && clusterEnd > fileSize + 16) continue;
        }
        if (clusterStart <= blockPos && blockPos < clusterEnd && clusterStart > best)
            best = clusterStart;
    }
    return best;
}

std::uint64_t TimedTextContentKey(const std::uint64_t contentId, const char* text,
    const char* fontFamily) noexcept {
    std::uint64_t hash = 1469598103934665603ull;
    const auto append = [&hash](const char* value) noexcept {
        for (auto* current = reinterpret_cast<const unsigned char*>(value); *current != 0; ++current) {
            hash ^= *current;
            hash *= 1099511628211ull;
        }
        hash ^= 0xffu;
        hash *= 1099511628211ull;
    };
    for (std::size_t index = 0; index < sizeof(contentId); ++index) {
        hash ^= reinterpret_cast<const std::uint8_t*>(&contentId)[index];
        hash *= 1099511628211ull;
    }
    append(text); append(fontFamily);
    return hash == 0 ? 1 : hash;
}

std::string ChannelLayoutName(const AVChannelLayout& layout) {
    char text[256]{};
    return av_channel_layout_describe(&layout, text, sizeof(text)) >= 0 ? text : std::string{};
}

std::string ToUtf8(const wchar_t* value) {
    if (value == nullptr || *value == L'\0') return {};
    const auto length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1) return {};
    std::string result(length, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, result.data(), length, nullptr, nullptr);
    result.resize(length - 1);
    return result;
}

bool IsHttpMediaUrl(const std::wstring& path) noexcept {
    return path.size() >= 7 && _wcsnicmp(path.c_str(), L"http://", 7) == 0 ||
        path.size() >= 8 && _wcsnicmp(path.c_str(), L"https://", 8) == 0;
}

bool IsRealtimeMediaUrl(const std::wstring& path) noexcept {
    static constexpr const wchar_t* schemes[] = {
        L"rtsp://", L"rtsps://", L"rtmp://", L"rtmps://", L"ftp://", L"ftps://" };
    for (const auto scheme : schemes) {
        const auto length = std::wcslen(scheme);
        if (path.size() >= length && _wcsnicmp(path.c_str(), scheme, length) == 0)
            return true;
    }
    return false;
}

bool IsRealtimeMediaUrlUtf8(const std::string& path) noexcept {
    return IsRealtimeMediaUrl(FFFText::FromUtf8(path.c_str()));
}

// FFmpeg's dash demuxer reads the MPD through its own AVIO and does not honor
// a caller-installed custom pb. A .mpd HTTP URL therefore takes the native
// protocol path; HLS keeps the custom byte source and the two share the same
// PlayerSession admission/deadline policy. Query strings are ignored because
// signed CDN URLs commonly append them after the extension.
bool IsDashManifestUrl(const std::string& path) noexcept {
    const auto query = path.find_first_of("?#");
    const std::string_view clean = query == std::string::npos
        ? std::string_view(path) : std::string_view(path).substr(0, query);
    if (clean.size() < 4) return false;
    const std::string_view tail = clean.substr(clean.size() - 4);
    return _stricmp(std::string(tail).c_str(), ".mpd") == 0;
}

bool IsHlsManifestUrl(const std::string& path) noexcept {
    const auto query = path.find_first_of("?#");
    const std::string_view clean = query == std::string::npos
        ? std::string_view(path) : std::string_view(path).substr(0, query);
    if (clean.size() < 5) return false;
    const std::string_view tail = clean.substr(clean.size() - 5);
    return _stricmp(std::string(tail).c_str(), ".m3u8") == 0;
}

// P6 route pool: a fixed byte pool divided into per-route slices. Defaults
// preserve the nine-route comparison contract; deployments can set
// FFF_IO_ROUTE_CAPACITY_MB / FFF_IO_ROUTE_BYTES_MB before the first open to fit
// a smaller machine or a larger 4K batch. Admission happens before the first
// packet, so an over-capacity host call gets a synchronous ResourceExhausted.
constexpr std::uint64_t DefaultRouteReservationBytes = 64ull * 1024 * 1024;
std::uint64_t EnvMegabytes(const wchar_t* name, const std::uint64_t fallbackMiB,
    const std::uint64_t minimumMiB, const std::uint64_t maximumMiB) noexcept {
    wchar_t value[32] = {};
    const auto length = GetEnvironmentVariableW(name, value, 32);
    if (length == 0 || length >= 32) return fallbackMiB * 1024ull * 1024ull;
    wchar_t* end = nullptr;
    const auto parsed = _wcstoui64(value, &end, 10);
    if (end == value || *end != L'\0') return fallbackMiB * 1024ull * 1024ull;
    const auto clamped = std::clamp<std::uint64_t>(
        parsed, minimumMiB, maximumMiB);
    return clamped * 1024ull * 1024ull;
}
std::uint64_t RouteReservationBytes() noexcept {
    return EnvMegabytes(L"FFF_IO_ROUTE_BYTES_MB", 64, 16, 512);
}
std::uint64_t RoutePoolCapacityBytes() noexcept {
    const auto reservation = RouteReservationBytes();
    return EnvMegabytes(L"FFF_IO_ROUTE_CAPACITY_MB", 9 * 64, 16, 4096);
}
std::uint64_t NowMs() noexcept {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
FFFPlayer::Io::RouteBudgetArbiter& SessionRouteBudget() noexcept {
    static FFFPlayer::Io::RouteBudgetArbiter budget(RoutePoolCapacityBytes());
    return budget;
}

// P1 compatibility switch. The custom Range/ledger source is the default;
// FFF_IO_V2=0 routes HTTP through FFmpeg's native protocol stack so a host can
// reproduce the pre-P1 path without rebuilding. Parsing is intentionally
// strict ("0" only) so an empty or typo value cannot silently disable it.
bool IoV2Enabled() noexcept {
    const char* value = std::getenv("FFF_IO_V2");
    return value == nullptr || std::strcmp(value, "0") != 0;
}

using FFFText::FromUtf8;
using FFFText::TryFromUtf8;

constexpr std::uint32_t HardwareFormatSelectionMagic = 0x48465331; // "HFS1"
struct HardwareFormatSelection {
    std::uint32_t magic = HardwareFormatSelectionMagic;
    AVPixelFormat format = AV_PIX_FMT_NONE;
    AVBufferRef* frames = nullptr;

    ~HardwareFormatSelection() {
        if (frames != nullptr) av_buffer_unref(&frames);
    }
};

// A get_format callback can run during avcodec_open2() and again lazily when
// the first slice is parsed, on a different thread. The selection therefore
// cannot be a single process-global record: two sessions (or a hardware trial
// followed by a software retry) would overwrite it and reuse each other's
// frames. Keep one ref-counted record per AVCodecContext instead, and release
// the record through FreeDecoderContext before avcodec_free_context.
std::mutex HardwareFormatSelectionsMutex;
std::unordered_map<AVCodecContext*, std::shared_ptr<HardwareFormatSelection>>
    HardwareFormatSelections;

std::shared_ptr<HardwareFormatSelection> FindHardwareFormatSelection(
    AVCodecContext* context) noexcept {
    if (context == nullptr) return {};
    try {
        std::lock_guard lock(HardwareFormatSelectionsMutex);
        const auto it = HardwareFormatSelections.find(context);
        return it == HardwareFormatSelections.end()
            ? std::shared_ptr<HardwareFormatSelection>{} : it->second;
    } catch (...) {
        return {};
    }
}

bool RegisterHardwareFormatSelection(AVCodecContext* context,
    const AVPixelFormat format, AVBufferRef* frames) noexcept {
    if (context == nullptr) return false;
    try {
        auto selection = std::make_shared<HardwareFormatSelection>();
        {
            std::lock_guard lock(HardwareFormatSelectionsMutex);
            HardwareFormatSelections[context] = selection;
            selection->format = format;
            selection->frames = frames; // ownership transfers to the record
        }
        // Kept for diagnostics and for callers that inspect opaque; the
        // authoritative lookup is the per-context map above.
        context->opaque = selection.get();
        return true;
    } catch (...) {
        return false;
    }
}

void ReleaseHardwareFormatSelection(AVCodecContext* context) noexcept {
    if (context == nullptr) return;
    std::shared_ptr<HardwareFormatSelection> released;
    try {
        std::lock_guard lock(HardwareFormatSelectionsMutex);
        const auto it = HardwareFormatSelections.find(context);
        if (it != HardwareFormatSelections.end()) {
            released = std::move(it->second);
            HardwareFormatSelections.erase(it);
        }
    } catch (...) {
    }
    // `released` (and its frames ref) is destroyed after the lock is released.
}

AVPixelFormat SelectHardwareFormat(AVCodecContext* context, const AVPixelFormat* formats) {
    auto selection = FindHardwareFormatSelection(context);
    static bool loggedEntry = false;
    if (!loggedEntry) {
        loggedEntry = true;
        std::fprintf(stderr, "[d3d12] get_format entry opaque=%p active=%p formats=",
            static_cast<void*>(context != nullptr ? context->opaque : nullptr),
            static_cast<void*>(selection.get()));
        for (int i = 0; i < 8 && formats != nullptr && formats[i] != AV_PIX_FMT_NONE; ++i)
            std::fprintf(stderr, "%d,", static_cast<int>(formats[i]));
        std::fprintf(stderr, "\n");
    }
    AVPixelFormat expected;
    static bool loggedSelection = false;
    if (selection != nullptr) {
        expected = selection->format;
        if (!loggedSelection) {
            loggedSelection = true;
            std::fprintf(stderr,
                "[d3d12] get_format: expected=%d frames=%p hw_frames=%p\n",
                static_cast<int>(expected), static_cast<void*>(selection->frames),
                static_cast<void*>(context->hw_frames_ctx));
        }
        // ff_get_format() unrefs hw_frames_ctx before invoking this callback.
        // Reattach the caller-owned pool context so FFmpeg's D3D12VA get_buffer
        // wraps the textures 3FP created instead of allocating its own surface.
        if (selection->frames != nullptr &&
            (context->hw_frames_ctx == nullptr ||
                context->hw_frames_ctx->data != selection->frames->data)) {
            av_buffer_unref(&context->hw_frames_ctx);
            context->hw_frames_ctx = av_buffer_ref(selection->frames);
        }
    } else {
        // Registration owns opaque now; it is a pointer to the selection, not
        // the legacy integer format. Never reinterpret it as an AVPixelFormat
        // if the map lookup misses: fail the format negotiation cleanly.
        expected = AV_PIX_FMT_NONE;
    }
    for (auto format = formats; *format != AV_PIX_FMT_NONE; ++format)
        if (*format == expected) return *format;
    return AV_PIX_FMT_NONE;
}

// The predictive D3D11 capability probe is OFF by default. It asks the driver
// whether a decoder configuration exists, which is exact for what it asks, but it
// is a prediction about one backend only and the authoritative answer is the trial
// decode (see HardwareDecoderProducesFrame). Keep it behind a flag for A/B work.
bool HardwareCapabilityProbeEnabled() noexcept {
    wchar_t value[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_HWCAP_PROBE", value, 8) == 0) return false;
    return value[0] == L'1' && value[1] == L'\0';
}

// The trial decode is the gate, so it is on by default. FFF3FP_HWCAP_TRIAL=0
// restores "open the decoder and hope", which is what an A/B measurement needs.
bool HardwareTrialDecodeEnabled() noexcept {
    wchar_t value[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_HWCAP_TRIAL", value, 8) == 0) return true;
    return !(value[0] == L'0' && value[1] == L'\0');
}

// The trial opens the same media a second time. For a high-RTT HLS manifest
// that is two extra serial round trips before the first picture, so the startup
// gate opts out and relies on DecodePacket's existing runtime fallback. Local
// files and progressive HTTP keep the trial: their reopen is cheap.
bool HardwareTrialDecodeEnabledFor(const char* url) noexcept {
    if (!HardwareTrialDecodeEnabled()) return false;
    if (url == nullptr || url[0] == '\0') return true;
    return !IsHlsManifestUrl(url);
}

// Remembering a refused hardware route skips the second attempt. On by default
// because the memory only covers answers the GPU itself gave; FFF3FP_HWCAP_MEMORY=0
// restores "ask again every time" for A/B work.
bool HardwareRouteMemoryEnabled() noexcept {
    wchar_t value[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_HWCAP_MEMORY", value, 8) == 0) return true;
    return !(value[0] == L'0' && value[1] == L'\0');
}

// Stills ask D3D11VA first because its surfaces are sampled as-is; this decides
// whether CUDA joins the list as a refusal fallback. Default on: the measured cost of
// the CUDA route for a still (a frame transfer, and not bit-exact -- see
// OpenHardwareVideoDecoder) is only paid after D3D11VA has already refused, when the
// alternative is the CPU decoder. FFF3FP_HWCAP_STILL_CUDA=0 restores the D3D11VA-only
// list for A/B work.
bool StillCudaFallbackEnabled() noexcept {
    wchar_t value[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_HWCAP_STILL_CUDA", value, 8) == 0) return true;
    return !(value[0] == L'0' && value[1] == L'\0');
}

// Hardware decoding asks the playback device first, then the remaining hardware
// adapters in DXGI order, and only then yields to the CPU decoder. Default on;
// FFF3FP_DECODE_ADAPTER_FALLBACK=0 restores the single-device order. The host's
// manual adapter index is honoured in both modes.
bool MultiAdapterDecodeFallbackEnabled() noexcept {
    wchar_t value[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_DECODE_ADAPTER_FALLBACK", value, 8) == 0) return true;
    return !(value[0] == L'0' && value[1] == L'\0');
}

// JPEG stills stay on the CPU decoder by policy: opening the hardware session costs
// ~204 ms per open, the same for a 320x240 and a 1920x1080 frame, and a second open in
// the same process is not cheaper (docs/123 section 16), while the two routes differ by
// at most 3/255 on 4:2:0. FFF3FP_STILL_JPEG_HW=1 restores the hardware attempt for A/B.
bool StillJpegHardwareEnabled() noexcept {
    wchar_t value[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_STILL_JPEG_HW", value, 8) == 0) return false;
    return value[0] == L'1' && value[1] == L'\0';
}

// The side-lane still cache is a pure derived value. Taking a hit is on by
// default; FFF3FP_PREFETCH_HIT=0 restores the untouched decode path for A/B.
bool PrefetchHitEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t value[8]{};
        if (GetEnvironmentVariableW(L"FFF3FP_PREFETCH_HIT", value, 8) == 0) return true;
        return !(value[0] == L'0' && value[1] == L'\0');
    }();
    return enabled;
}

// P1-a: a remembered hardware-trial refusal is pure derived data, just like
// the still cache. Restoring it is on by default; FFF3FP_PREFETCH_ROUTE=0
// turns the whole arm off so an A/B run sees the untouched decoder path.
bool PrefetchRouteEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t value[8]{};
        if (GetEnvironmentVariableW(L"FFF3FP_PREFETCH_ROUTE", value, 8) == 0) return true;
        return !(value[0] == L'0' && value[1] == L'\0');
    }();
    return enabled;
}

// P0-b conservative lane. Default OFF: shortening find_stream_info can
// degrade duration / avg_frame_rate / probe_score / bit_rate reported by
// RebuildMediaInfo, and that parity is still U until an A/B run compares
// media-info JSON and the four colour labels field by field.
bool PrefetchFastFormatEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t value[8]{};
        return GetEnvironmentVariableW(L"FFF3FP_PREFETCH_FASTFORMAT", value, 8) != 0 &&
            value[0] == L'1' && value[1] == L'\0';
    }();
    return enabled;
}

bool IsJpegCodec(const AVCodecID codecId) noexcept {
    return codecId == AV_CODEC_ID_MJPEG || codecId == AV_CODEC_ID_MJPEGB ||
        codecId == AV_CODEC_ID_LJPEG;
}

// What the hardware route is capable of depends on the codec, the profile, the pixel
// format and the frame size, and on nothing else in the stream description. Two files
// that agree on those four agree on the answer, which is what makes a key out of them
// safe to reuse.
std::uint64_t HardwareRouteKey(const AVCodecParameters* parameters, const bool d3d12) noexcept {
    if (parameters == nullptr) return 0;
    const auto mix = [](const std::uint64_t value, const std::uint64_t seed) noexcept {
        return seed ^ (value + 0x9e3779b97f4a7c15ull + (seed << 6) + (seed >> 2));
    };
    auto key = mix(static_cast<std::uint32_t>(parameters->codec_id), 0ull);
    key = mix(static_cast<std::uint32_t>(parameters->profile), key);
    key = mix(static_cast<std::uint32_t>(parameters->format), key);
    key = mix(static_cast<std::uint32_t>(parameters->width), key);
    key = mix(static_cast<std::uint32_t>(parameters->height), key);
    return d3d12 ? mix(12, key) : key;
}

// A hardware decode of the auxiliary track always comes back as P010: chroma is
// interleaved in one plane, at the same 10-bit depth as the software decoder's
// output. Both renderer EL paths index three separate 10-bit planes, and the
// D3D12 one requires AV_PIX_FMT_YUV420P10LE exactly, so the samples are repacked
// here -- same values, only the chroma layout changes. Skipping this is not a
// cosmetic loss: a composition request the renderer cannot honour also withholds
// the caller's colour table (cachedElTransformBlocked_), which disables the whole
// injection for as long as the layer is requested.
AVFrame* RepackP010ToPlanar(const AVFrame* source) noexcept {
    if (source == nullptr || source->format != AV_PIX_FMT_P010LE ||
        source->width <= 0 || source->height <= 0 ||
        source->data[0] == nullptr || source->data[1] == nullptr)
        return nullptr;
    AVFrame* planar = av_frame_alloc();
    if (planar == nullptr) return nullptr;
    planar->format = AV_PIX_FMT_YUV420P10LE;
    planar->width = source->width;
    planar->height = source->height;
    if (av_frame_get_buffer(planar, 32) < 0) {
        av_frame_free(&planar);
        return nullptr;
    }
    // Side data, timestamps and colour tags travel with the repack; the pairing
    // and the side-data ring both read them off this frame.
    av_frame_copy_props(planar, source);
    const int width = source->width;
    const int height = source->height;
    // BOTH planes need a shift, not just a re-layout. P010 keeps its ten valid bits in
    // the TOP of each 16-bit word (word == code << 6); YUV420P10LE stores the code
    // itself. The renderer's planar path uploads the plane as R16_UINT and the shader
    // reads the texel as a code, so a plain memcpy hands it 32896 where it expects 514
    // -- measured exactly that way ([elprobe] sw code=32896 for a layer whose word was
    // the round 0x8080). The residual then evaluates to (32896 - 512) >> 2 and every
    // pixel clamps, which is why the picture went uniformly magenta instead of merely
    // looking soft. Keep this next to the surface path's ElSampleCode, which applies
    // the same >> 6 on the GPU.
    const auto shiftPlane = [](const std::uint16_t* in, std::uint16_t* out,
        const int words) noexcept {
        int x = 0;
        for (; x + 8 <= words; x += 8) {
            const auto batch = _mm_loadu_si128(reinterpret_cast<const __m128i*>(in + x));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(out + x), _mm_srli_epi16(batch, 6));
        }
        for (; x < words; ++x) out[x] = in[x] >> 6;
    };
    for (int y = 0; y < height; ++y)
        shiftPlane(reinterpret_cast<const std::uint16_t*>(
                source->data[0] + static_cast<std::ptrdiff_t>(y) * source->linesize[0]),
            reinterpret_cast<std::uint16_t*>(
                planar->data[0] + static_cast<std::ptrdiff_t>(y) * planar->linesize[0]),
            width);
    const int chromaWidth = width / 2;
    for (int y = 0; y < height / 2; ++y) {
        const auto* interleaved = reinterpret_cast<const std::uint16_t*>(
            source->data[1] + static_cast<std::ptrdiff_t>(y) * source->linesize[1]);
        auto* u = reinterpret_cast<std::uint16_t*>(
            planar->data[1] + static_cast<std::ptrdiff_t>(y) * planar->linesize[1]);
        auto* v = reinterpret_cast<std::uint16_t*>(
            planar->data[2] + static_cast<std::ptrdiff_t>(y) * planar->linesize[2]);
        for (int x = 0; x < chromaWidth; ++x) {
            u[x] = interleaved[2 * x] >> 6;
            v[x] = interleaved[2 * x + 1] >> 6;
        }
    }
    return planar;
}

AVPixelFormat FindHardwareFormat(const AVCodec* codec, const AVHWDeviceType deviceType) noexcept {
    if (codec == nullptr) return AV_PIX_FMT_NONE;
    const auto expectedFormat = deviceType == AV_HWDEVICE_TYPE_D3D11VA
        ? AV_PIX_FMT_D3D11 : deviceType == AV_HWDEVICE_TYPE_D3D12VA ? AV_PIX_FMT_D3D12 :
            deviceType == AV_HWDEVICE_TYPE_CUDA ? AV_PIX_FMT_CUDA : AV_PIX_FMT_NONE;
    if (expectedFormat == AV_PIX_FMT_NONE) return AV_PIX_FMT_NONE;
    for (int configIndex = 0;; ++configIndex) {
        const auto* hardware = avcodec_get_hw_config(codec, configIndex);
        if (hardware == nullptr) break;
        if (hardware->device_type == deviceType && hardware->pix_fmt == expectedFormat &&
            (hardware->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0)
            return expectedFormat;
    }
    return AV_PIX_FMT_NONE;
}

bool IsDedicatedCudaDecoder(const AVCodec* codec) noexcept {
    return codec != nullptr && codec->name != nullptr &&
        std::string_view(codec->name).ends_with("_cuvid");
}

bool IsHardwareFrame(const AVFrame* frame) noexcept {
    if (frame == nullptr) return false;
    const auto* descriptor = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(frame->format));
    return descriptor != nullptr && (descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0;
}

// A hardware frame transferred back to CPU memory comes out semi-planar (U and V packed
// into one plane). Reported source formats must not depend on which route decoded the
// picture, so name the planar layout that holds the same samples.
AVPixelFormat PlanarEquivalent(const AVPixelFormat format) noexcept {
    switch (format) {
    case AV_PIX_FMT_NV12: case AV_PIX_FMT_NV21: return AV_PIX_FMT_YUV420P;
    case AV_PIX_FMT_NV16: return AV_PIX_FMT_YUV422P;
    case AV_PIX_FMT_NV24: return AV_PIX_FMT_YUV444P;
    case AV_PIX_FMT_NV20: case AV_PIX_FMT_P010: return AV_PIX_FMT_YUV420P10LE;
    case AV_PIX_FMT_P012: return AV_PIX_FMT_YUV420P12LE;
    case AV_PIX_FMT_P016: return AV_PIX_FMT_YUV420P16LE;
    case AV_PIX_FMT_P210: return AV_PIX_FMT_YUV422P10LE;
    case AV_PIX_FMT_P212: return AV_PIX_FMT_YUV422P12LE;
    case AV_PIX_FMT_P216: return AV_PIX_FMT_YUV422P16LE;
    case AV_PIX_FMT_P410: return AV_PIX_FMT_YUV444P10LE;
    case AV_PIX_FMT_P412: return AV_PIX_FMT_YUV444P12LE;
    case AV_PIX_FMT_P416: return AV_PIX_FMT_YUV444P16LE;
    default: return format;
    }
}

bool IsLoopAwareImageDemuxer(const AVInputFormat* inputFormat) noexcept {
    if (inputFormat == nullptr || inputFormat->name == nullptr) return false;
    const std::string_view name(inputFormat->name);
    return name == "gif" || name == "apng" || name == "webp_anim" || name == "jpegxl_anim";
}

// APNG's demuxer drops frames on repeated wraps; loop it with DoSeek(0) instead.
bool DemuxerLosesFrameOnWrap(const AVInputFormat* inputFormat) noexcept {
    if (inputFormat == nullptr || inputFormat->name == nullptr) return false;
    return std::string_view(inputFormat->name) == "apng";
}

// Set ignore_loop before decoding: APNG uses session rewind; WebP must use
// demuxer looping because its seek does not resume reads. GIF/JXL keep defaults.
bool ApplyLoopingOptions(AVFormatContext* format, const std::string_view demuxerName) noexcept {
    if (format == nullptr) return true;
    if (demuxerName == "apng") return av_opt_set_int(format->priv_data, "ignore_loop", 1, 0) >= 0;
    if (demuxerName == "webp_anim") return av_opt_set_int(format->priv_data, "ignore_loop", 0, 0) >= 0;
    return true;  // GIF/JXL: default single pass + the session rewind works.
}

bool IsStaticImageDemuxer(const AVInputFormat* inputFormat) noexcept {
    if (inputFormat == nullptr || inputFormat->name == nullptr) return false;
    const std::string_view name(inputFormat->name);
    // FFmpeg's single-image demuxers are image2 or codec-specific *_pipe
    // demuxers. JPEG MPF is the UltraHDR carrier: it is a still image even
    // though its demuxer name does not end in _pipe. Animated image demuxers
    // deliberately remain timed video.
    return name == "image2" || name == "image2pipe" || name == "ico" ||
        name == "jpeg_mpf" ||
        (name.size() > 5 && name.ends_with("_pipe"));
}

// Prefer frame count for still-image detection (AVIF/HEIC use mov); when the
// count is unknown, fall back to image demuxer names.
bool IsStillImage(const AVFormatContext* format, const std::int32_t streamIndex) noexcept {
    if (format == nullptr || streamIndex < 0 ||
        streamIndex >= static_cast<std::int32_t>(format->nb_streams)) return false;
    // Animated image formats stay timed video even when they report one frame:
    // they have a real timeline and are expected to play.
    if (IsLoopAwareImageDemuxer(format->iformat)) return false;
    const auto frameCount = format->streams[streamIndex]->nb_frames;
    if (frameCount > 1) return false;  // image sequences and multi-frame sources are video
    if (frameCount == 1) return true;
    return IsStaticImageDemuxer(format->iformat);
}

// A still image must fit a single D3D11 texture (maximum side: 16384).
constexpr std::int32_t MaxStillImageDimension = 16384;

// Only a still-image container can carry a layered item, and only those files are
// read whole on the way to the demuxer: everything else keeps its file-backed
// input. 256 MiB is far above any still image that reaches here.
constexpr std::int64_t MaxRepairedStillImageBytes = 256 * 1024 * 1024;
// The meta box of an AVIF/HEIC still is normally in the first few KiB. This cap
// keeps the read-only property probe cheap even for a huge grid image.
constexpr std::int64_t MaxAvifProbeBytes = 16 * 1024 * 1024;

bool HasExtension(std::string_view path, std::initializer_list<std::string_view> candidates) noexcept {
    const auto dot = path.find_last_of('.');
    if (dot == std::string_view::npos) return false;
    const auto extension = path.substr(dot + 1);
    for (const auto candidate : candidates) {
        if (std::equal(extension.begin(), extension.end(), candidate.begin(), candidate.end(),
            [](char a, char b) { return (a >= 'A' && a <= 'Z' ? a - 'A' + 'a' : a) == b; })) return true;
    }
    return false;
}

// Only AVIF/HEIC stills go through the iloc repair.
bool IsStillImageContainerName(const std::string& path) noexcept {
    return HasExtension(path, {"avif", "avifs", "heic", "heif", "heics", "heifs"});
}

// RawStillSource creates this synthetic context instead of letting a demuxer
// own it. It has no AVIO and no demuxer private state, so avformat_close_input
// is the wrong teardown: avformat_free_context is the matching destructor.
bool IsSyntheticRawFormat(const AVFormatContext* format) noexcept {
    return format != nullptr && format->iformat != nullptr &&
        format->iformat->name != nullptr &&
        std::string_view(format->iformat->name) == "3fp_raw_pipe";
}

// The probe can recognize JPEG/UltraHDR and WebP gainmap carriers even though
// they are not ISO-BMFF still images. Keep this predicate separate from
// IsStillImageContainerName: the latter gates iloc/layered repair and must stay
// AVIF/HEIC-only.
bool IsGainMapContainerName(const std::string& path) noexcept {
    return IsStillImageContainerName(path) || HasExtension(path, {"jpg", "jpeg", "webp"});
}

bool IsIncompleteDownloadName(const std::string& path) noexcept {
    return HasExtension(path, {"xltd", "part", "crdownload", "download"});
}

// LibRaw gets first refusal for .raw, but FFmpeg may still open raw audio/video.
bool IsAmbiguousRawFallbackName(const std::string& path) noexcept {
    return HasExtension(path, {"raw"});
}

// The FFmpeg fallback is only valid when it found real media. A camera raw
// (or an unrelated TIFF) opened through FFmpeg's still-image demuxer must
// stay NotSupported, otherwise the embedded preview looks like a decode.
bool HasOnlyStillImageStreams(const AVFormatContext* format) noexcept {
    if (format == nullptr) return true;
    bool hasStream = false;
    for (unsigned index = 0; index < format->nb_streams; ++index) {
        const AVCodecParameters* parameters = format->streams[index] == nullptr
            ? nullptr : format->streams[index]->codecpar;
        if (parameters == nullptr) continue;
        if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) return false;
        if (parameters->codec_type != AVMEDIA_TYPE_VIDEO) continue;
        hasStream = true;
        switch (parameters->codec_id) {
        case AV_CODEC_ID_TIFF:
        case AV_CODEC_ID_JPEG2000:
        case AV_CODEC_ID_PNG:
        case AV_CODEC_ID_WEBP:
        case AV_CODEC_ID_BMP:
        case AV_CODEC_ID_MJPEG:
            continue;
        default:
            return false;
        }
    }
    return hasStream;
}

std::int64_t EstimateDuration100ns(const AVFormatContext* format, bool* declared = nullptr) noexcept {
    if (declared) *declared = false;
    if (format == nullptr) return 0;
    if (format->duration > 0) {
        if (declared) *declared = true;
        return av_rescale(format->duration, 10, 1);
    }

    std::int64_t streamDuration = 0;
    std::int64_t streamBitRate = 0;
    for (unsigned index = 0; index < format->nb_streams; ++index) {
        const auto* stream = format->streams[index];
        const auto* parameters = stream->codecpar;
        if (parameters->codec_type != AVMEDIA_TYPE_VIDEO &&
            parameters->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        if ((stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) continue;

        if (stream->duration > 0 && stream->duration != AV_NOPTS_VALUE &&
            stream->time_base.num > 0 && stream->time_base.den > 0) {
            streamDuration = std::max(streamDuration,
                av_rescale_q(stream->duration, stream->time_base,
                    AVRational{1, static_cast<int>(TicksPerSecond)}));
        } else if (parameters->codec_type == AVMEDIA_TYPE_VIDEO && stream->nb_frames > 0) {
            const auto frameRate = stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0
                ? stream->avg_frame_rate : stream->r_frame_rate;
            if (frameRate.num > 0 && frameRate.den > 0) {
                streamDuration = std::max(streamDuration,
                    av_rescale_q(stream->nb_frames, av_inv_q(frameRate),
                        AVRational{1, static_cast<int>(TicksPerSecond)}));
            }
        }
        if (parameters->bit_rate > 0)
            streamBitRate += parameters->bit_rate;
    }
    if (streamDuration > 0) {
        if (declared) *declared = true;
        return streamDuration;
    }

    const auto fileSize = format->pb == nullptr ? 0 : avio_size(format->pb);
    const auto bitRate = format->bit_rate > 0 ? format->bit_rate : streamBitRate;
    if (fileSize <= 0 || bitRate <= 0) return 0;
    return av_rescale(fileSize, 8 * TicksPerSecond, bitRate);
}

// IAMF puts one audio element's channels across SEVERAL elementary streams, and
// libavformat/iamfdec.c marks every one of them AV_DISPOSITION_DEPENDENT when the
// element has more than one substream -- none is DEFAULT:
//
//     else if (audio_element->nb_layers > 1 || layers[0].substream_count > 1)
//         st->disposition |= AV_DISPOSITION_DEPENDENT;
//
// FindDefaultOrFirstStream therefore fell through to "the first audio stream",
// which for a 7.1.4 element is a single stereo pair: the player reported stereo
// for a 12-channel source and silently dropped the other ten channels. Verified
// against those same out-of-tree fixtures -- one
// substream decodes to 2 channels while the full mix is 12.
//
// This resolves the layout the IAMF mix presentation actually asks for, so the
// reported channel count is the truth rather than one substream's share.
struct IamfLayoutInfo {
    bool isIamf = false;
    // Channels the mix presentation targets (0 when no presentation is found).
    std::uint32_t presentationChannels = 0;
    std::string presentationLayoutName;
    // Audio elements carry the channel breakdown; used when there is no presentation.
    std::uint32_t elementChannels = 0;
    // Number of elementary streams the element is split across.
    std::uint32_t substreamCount = 0;
};

std::string DescribeLayout(const AVChannelLayout& layout) noexcept {
    if (layout.nb_channels <= 0) return {};
    char text[256]{};
    return av_channel_layout_describe(&layout, text, sizeof(text)) >= 0
        ? std::string(text) : std::string{};
}

IamfLayoutInfo ResolveIamfLayout(const AVFormatContext* format) noexcept {
    IamfLayoutInfo info{};
    if (format == nullptr || format->iformat == nullptr || format->iformat->name == nullptr)
        return info;
    // Only the "iamf" demuxer produces these stream groups.
    if (std::string_view(format->iformat->name).find("iamf") == std::string_view::npos)
        return info;
    info.isIamf = true;
    if (format->stream_groups == nullptr) return info;

    for (unsigned g = 0; g < format->nb_stream_groups; ++g) {
        const auto* group = format->stream_groups[g];
        if (group == nullptr) continue;
        if (group->type == AV_STREAM_GROUP_PARAMS_IAMF_AUDIO_ELEMENT) {
            const auto* element = group->params.iamf_audio_element;
            if (element == nullptr) continue;
            info.substreamCount = 0;
            if (group->entries != nullptr) {
                for (unsigned entryIndex = 0; entryIndex < group->nb_entries; ++entryIndex) {
                    const auto* groupEntry = group->entries[entryIndex];
                    if (groupEntry != nullptr &&
                        groupEntry->type == AV_STREAM_GROUP_ENTRY_STREAM)
                        ++info.substreamCount;
                }
            }
            // Sum the element's layer channel counts: that is how many channels the
            // element contributes before any mix presentation is applied.
            // AVIAMFLayer exposes only ch_layout (no substream count), and for a
            // channel-based element one substream carries one layer's channels.
            std::uint32_t channels = 0;
            for (unsigned l = 0; l < element->nb_layers; ++l) {
                const auto* layer = element->layers[l];
                if (layer == nullptr) continue;
                channels += static_cast<std::uint32_t>(
                    std::max(0, layer->ch_layout.nb_channels));
            }
            if (channels > info.elementChannels) info.elementChannels = channels;
        } else if (group->type == AV_STREAM_GROUP_PARAMS_IAMF_MIX_PRESENTATION) {
            const auto* mix = group->params.iamf_mix_presentation;
            if (mix == nullptr) continue;
            // A presentation may offer SEVERAL submix layouts (measured: stereo and
            // 5.1(side) in the same file). Report the largest, because that is the
            // best rendering the content actually carries -- reporting the first or
            // smallest would understate the file just as the old code did.
            for (unsigned s = 0; s < mix->nb_submixes; ++s) {
                const auto* submix = mix->submixes[s];
                if (submix == nullptr) continue;
                for (unsigned l = 0; l < submix->nb_layouts; ++l) {
                    const auto* layout = submix->layouts[l];
                    if (layout == nullptr) continue;
                    const auto channels = static_cast<std::uint32_t>(
                        layout->sound_system.nb_channels);
                    if (channels > info.presentationChannels) {
                        info.presentationChannels = channels;
                        info.presentationLayoutName = DescribeLayout(layout->sound_system);
                    }
                }
            }
        }
    }
    // Ambisonic / scene-only fixtures legitimately carry no mix presentation, so the
    // presentation fields stay 0. Fall back to the element's channel total: it is the
    // only layout information the file has, and reporting 0 would look like a parse
    // failure rather than "this file declares no presentation".
    if (info.presentationChannels == 0 && info.elementChannels > 0) {
        info.presentationChannels = info.elementChannels;
        if (info.presentationLayoutName.empty())
            info.presentationLayoutName = "(element, no mix presentation)";
    }
    return info;
}

std::int32_t FindDefaultOrFirstStream(AVFormatContext* format, AVMediaType type) noexcept {
    if (format == nullptr) return -1;
    std::int32_t first = -1;
    for (unsigned index = 0; index < format->nb_streams; ++index) {
        const auto* stream = format->streams[index];
        if (stream->codecpar->codec_type != type ||
            (type == AVMEDIA_TYPE_VIDEO && (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0)) continue;
        if (first < 0) first = static_cast<std::int32_t>(index);
        if ((stream->disposition & AV_DISPOSITION_DEFAULT) != 0) return static_cast<std::int32_t>(index);
    }
    return first;
}

// The first video stream that is not the base layer: cover art is skipped the
// same way FindDefaultOrFirstStream skips it. Only consulted when the host has
// asked for an auxiliary composition, so a file with several video tracks pays
// nothing until then.
std::int32_t FindAuxiliaryVideoStream(AVFormatContext* format,
    const std::int32_t primary) noexcept {
    if (format == nullptr) return -1;
    for (unsigned index = 0; index < format->nb_streams; ++index) {
        if (static_cast<std::int32_t>(index) == primary) continue;
        const auto* stream = format->streams[index];
        if (stream == nullptr || stream->codecpar == nullptr) continue;
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) continue;
        if ((stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) continue;
        return static_cast<std::int32_t>(index);
    }
    return -1;
}

// AVIF/HEIC sequences may put a still item first. Select a later animated track
// only when the mov-family container and frame counts make that unambiguous.
std::int32_t FindAnimatedImageStream(AVFormatContext* format) noexcept {
    if (format == nullptr || format->iformat == nullptr || format->iformat->name == nullptr) return -1;
    const std::string_view demuxer(format->iformat->name);
    if (demuxer.find("mov") == std::string_view::npos) return -1;
    std::int32_t first = -1;
    std::int32_t busiest = -1;
    std::int64_t busiestFrames = 1;
    for (unsigned index = 0; index < format->nb_streams; ++index) {
        const auto* stream = format->streams[index];
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_VIDEO ||
            (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) continue;
        if (first < 0) first = static_cast<std::int32_t>(index);
        if (stream->nb_frames > busiestFrames) {
            busiestFrames = stream->nb_frames;
            busiest = static_cast<std::int32_t>(index);
        }
    }
    if (first < 0 || busiest < 0 || busiest == first) return -1;
    if (format->streams[first]->nb_frames > 1) return -1;
    return busiest;
}

// APNG and timed AVIF/HEIC rewind per pass; other demuxers loop internally.
bool IsAnimatedImageSequence(AVFormatContext* format) noexcept {
    if (format == nullptr) return false;
    if (IsLoopAwareImageDemuxer(format->iformat)) return true;
    return FindAnimatedImageStream(format) >= 0;
}

std::int32_t FindCoverArtStream(AVFormatContext* format) noexcept {    if (format == nullptr) return -1;
    for (unsigned index = 0; index < format->nb_streams; ++index) {
        const auto* stream = format->streams[index];
        if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
            (stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0) return static_cast<std::int32_t>(index);
    }
    return -1;
}

const char* MediaTypeName(const AVMediaType type) noexcept {
    switch (type) { case AVMEDIA_TYPE_VIDEO: return "video"; case AVMEDIA_TYPE_AUDIO: return "audio";
    case AVMEDIA_TYPE_SUBTITLE: return "subtitle"; default: return "other"; }
}

int PixelFormatBitDepth(const AVPixelFormat format) noexcept {
    const auto* descriptor = av_pix_fmt_desc_get(format);
    return descriptor != nullptr && descriptor->nb_components > 0 ? descriptor->comp[0].depth : 0;
}

std::string HardwareAccelerationName(const AVCodecContext* decoder) {
    if (decoder == nullptr || decoder->hw_device_ctx == nullptr || decoder->hw_device_ctx->data == nullptr)
        return {};
    const auto* context = reinterpret_cast<const AVHWDeviceContext*>(decoder->hw_device_ctx->data);
    const auto* type = av_hwdevice_get_type_name(context->type);
    if (type == nullptr) return {};
    if (context->type == AV_HWDEVICE_TYPE_D3D11VA) return "DXVA (D3D11VA)";
    if (context->type == AV_HWDEVICE_TYPE_D3D12VA) return "DXVA (D3D12VA)";
    return type;
}
}

// "No preference" is answered, not refused: the GPU is the default route and the
// CPU is what a refusal falls back to. Every decision downstream reads decodeMode_,
// so normalizing once here keeps the rest of the session a two-valued question
// (D3D11 or Cpu) and has the snapshot report the route that is actually attempted.
PlayerSession::PlayerSession(const FFF3FPConfiguration& configuration)
    : decodeMode_(configuration.decodeMode == FFF3FPDecodeMode::Unspecified
              ? FFF3FPDecodeMode::Gpu
              : configuration.decodeMode),
      callback_(configuration.eventCallback),
      callbackContext_(configuration.eventCallbackContext), terminate_(false), format_(nullptr),
      playbackPacket_(nullptr), stillImagePacket_(nullptr), externalAudioPacket_(nullptr), videoDecodeFrame_(nullptr),
      videoTransferFrame_(nullptr), audioDecodeFrame_(nullptr), externalAudioDecodeFrame_(nullptr),
      videoDecoder_(nullptr), videoStream_(-1),
      audioStream_(-1), coverArtStream_(-1), coverArtFrame_(nullptr), stillImageFrame_(nullptr),
      externalFormat_(nullptr), externalAudioDecoder_(nullptr),
      externalAudioStream_(-1), externalAudioOffset100ns_(0), audioDelay100ns_(0),
      videoRenderer_([this] { NotifyVideoRecovery(); }), audioExclusive_(false), volume_(1.0f), muted_(false),
      clockOriginPosition100ns_(0), clockOriginQpc_(0), playbackPosition100ns_(0),
      playbackClockSampleQpc_(0), playbackClockLimit100ns_(0), playbackClockSequence_(0),
      state_(FFF3FPState::Idle), qpcFrequency_(0), seekTarget100ns_(-1), seekTargetFrame_(-1),
      keyframeSeekPending_(false), lastVideoFrameDuration100ns_(0), nextUntimedVideoPosition100ns_(0),
      framePtsIndexBase_(0),
      seekIndexKeyframePts_(AV_NOPTS_VALUE),
      rebuildingFrameIndex_(false),
      rebuildPacketIndex_(false),
      audioBlockedUntilVideoFrame_(false),
      playbackPreroll_(false),
      audioUnblockVideoGeneration_(0), audioResumePendingAfterVideoFrame_(false),
      stepScheduled_(false), stepRepeatRequested_(false), pendingStepOperation_(StepOperation::Frame),
      pendingStepDirection_(0), pendingVideoPacketBytes_(0), pendingAudioPacketBytes_(0),
      publishedBitRateSecond_(-1),
      draining_(false), demuxEnded_(false), audioDecoderDrained_(false),
      externalAudioDrained_(false), audioClockFinished_(false),
      staticImage_(false), animatedImage_(false), sessionWrapLoop_(false), sessionWrapFailures_(0),
      tileGrid_(false), tileGridWidth_(0), tileGridHeight_(0), tileGridBackground_{},
      layeredStillImage_(false),
      hardwareFallbackPending_(false), internalAudioFailurePending_(false),
      internalAudioFailureResult_(FFFResult::Success), internalAudioDecodeErrorCount_(0) {
    programmeObserver_ = [this](const std::int64_t pts100ns, const std::uint32_t frames,
        const std::uint32_t rate, const std::uint32_t channels,
        const FFFPlayer::Spatial::LoudnessSnapshot& value) {
        AppendProgrammeReference(pts100ns, frames, rate, channels, value);
    };
    monitorAcousticsRequestedConfig_ = MonitorAcousticsControl::DefaultConfig(1);
    snapshot_ = {};
    rawOptions_ = DefaultRawOptions();
    snapshot_.size = sizeof(snapshot_); snapshot_.version = SnapshotVersion; snapshot_.state = FFF3FPState::Idle;
    snapshot_.decodeMode = decodeMode_; snapshot_.requestedColorMode = configuration.colorMode;
    snapshot_.actualColorMode = FFF3FPColorMode::MapToSdr; snapshot_.frameIndex = -1;
    snapshot_.framePts = AV_NOPTS_VALUE; snapshot_.selectedVideoStream = -1; snapshot_.selectedAudioStream = -1;
    LARGE_INTEGER frequency{}; QueryPerformanceFrequency(&frequency); qpcFrequency_ = frequency.QuadPart;
    if (configuration.audioEndpointIdUtf8 != nullptr) audioEndpointId_ = FromUtf8(configuration.audioEndpointIdUtf8);
    videoRenderer_.SetWindow(static_cast<HWND>(configuration.outputWindow));
    // Must be applied before the first EnsureDevice(),
    // which happens lazily on the render path — hence here in the constructor.
    videoRenderer_.SetPreferredAdapterIndex(configuration.preferredAdapterIndex);
    videoRenderer_.SetScalingQuality(configuration.videoScalingQuality);
    // Adaptive downscale-before-upload: opt-in, and only ever engages for software
    // decoding with sustained dropped frames. Gated on the host's reported struct
    // size: these fields were appended, so a host built against the older
    // FFF3FPConfiguration must not have them read, or the read walks past the end of
    // its struct. Treat a short struct as "disabled", which matches the default.
    const auto hasAdaptiveDownscale = configuration.size >=
        offsetof(FFF3FPConfiguration, adaptiveDownscaleDropPercent) + sizeof(std::uint32_t);
    videoRenderer_.ConfigureAdaptiveDownscale(
        hasAdaptiveDownscale && configuration.adaptiveDownscaleBeforeUpload != 0,
        hasAdaptiveDownscale ? configuration.adaptiveDownscaleDropPercent : 20u);
    // Adaptive software-decoder thread tier. Gated the same way: these fields were
    // also appended, so a host built against an older header must not have them read.
    const auto hasAdaptiveThreads = configuration.size >=
        offsetof(FFF3FPConfiguration, decoderShrinkDropPercent) + sizeof(std::uint32_t);
    if (hasAdaptiveThreads) {
        adaptiveThreadsEnabled_ = configuration.adaptiveDecoderThreads != 0;
        threadLadderMin_ = std::clamp(configuration.minSoftwareDecoderThreads, 1u, 64u);
        threadLadderMax_ = std::clamp(configuration.maxSoftwareDecoderThreads, 1u, 64u);
        if (threadLadderMax_ < threadLadderMin_) std::swap(threadLadderMax_, threadLadderMin_);
    }
    // No cadence bound is read from the configuration: see the note on
    // FFF3FPConfiguration's tail -- reading a field that is not there would require
    // widening sizeof, and FFF3FP_Create rejects any host that has not been rebuilt
    // alongside this struct. The bound is therefore computed in the renderer instead.
    // Applied before the colour mode: SetColorMode evaluates the scRGB gate and
    // must already know the SDR presentation policy.
    videoRenderer_.SetSdrScRgbMode(configuration.sdrScRgbMode);
    videoRenderer_.SetColorMode(configuration.colorMode, configuration.sdrPeakNits,
        configuration.hdrPeakNits, configuration.sdrPaperWhiteNits,
        configuration.forceHdrOutput != 0);
    snapshot_.actualColorMode = videoRenderer_.ActualColorMode();
    publishedSnapshot_ = snapshot_;
    // The host selects its renderer after Create. Allocate the chosen device
    // on demand so DX12 and audio-only sessions never warm a DX11 renderer.
    worker_ = std::thread(&PlayerSession::Worker, this);
}

PlayerSession::~PlayerSession() {
    discCancel_.store(true);
    { std::lock_guard lock(mutex_); terminate_ = true; commands_.clear(); }
    commandCondition_.notify_all();
    if (worker_.joinable()) worker_.join();
    // The plug's context is the kernel's from the install that took it, so releasing
    // the session releases it. This runs after the join on purpose: the renderer only
    // ever borrows the pointer, so nothing can be inside plug->render()/reset() here,
    // and its own teardown (a member destructor, below) must not try to free it again.
    {
        FFF3FPAudioRenderPlug held{};
        bool holding = false;
        std::vector<FFF3FPAudioRenderPlug> retired;
        {
            std::lock_guard lock(audioPlugMutex_);
            if (audioPlugInstalled_) { held = audioPlug_; holding = true; }
            audioPlug_ = {};
            audioPlugName_.clear();
            audioPlugInstalled_ = false;
            // Commands were cleared above, so a replacement whose release had not
            // run yet is still parked here. Release it rather than leak the context
            // the kernel took ownership of.
            retired.swap(audioPlugRetired_);
        }
        for (const auto& plug : retired)
            if (plug.destroy != nullptr && plug.context != nullptr)
                plug.destroy(plug.context);
        if (holding && held.destroy != nullptr && held.context != nullptr)
            held.destroy(held.context);
    }
    // Passthrough parser scratch belongs to the worker; the join above guarantees
    // nothing is inside av_parser_parse2. The lane destructor (member teardown)
    // destroys the module context it still owns, same ownership rule as the plug.
    ReleasePassthroughParserState();
    // Must run AFTER the join: the worker's P3 still-image path
    // (ConvertPrimariesToBt2020) is still using the gamutGraph_ filter graph, so
    // releasing it first would be a use-after-free. DoClose(Closed) on the worker's
    // way out already released it; this call is the belt-and-braces no-op.
    ReleasePrimariesCarrierFilter();
}

bool PlayerSession::Enqueue(Command command) noexcept {
    try {
        {
            std::lock_guard lock(mutex_);
            if (terminate_) return false;
            commands_.push_back(std::move(command));
        }
        commandCondition_.notify_one();
        return true;
    } catch (...) {
        ReportError(FFFResult::NativeFailure, "Could not queue the playback command.");
        return false;
    }
}

void PlayerSession::NotifyAudioRestart() noexcept {
    commandCondition_.notify_one();
}

void PlayerSession::NotifyVideoRecovery() noexcept {
    commandCondition_.notify_one();
}

bool PlayerSession::ShouldDelayAudioUntilVideoFrame() const noexcept {
    return audioBlockedUntilVideoFrame_ && ShouldGateAudioAtVideoStart();
}

std::int64_t PlayerSession::TimelineOrigin100ns(const AVFormatContext* owner) const noexcept {
    if (owner == nullptr) return 0;
    if (owner->start_time != AV_NOPTS_VALUE)
        return av_rescale_q(owner->start_time, AV_TIME_BASE_Q,
            AVRational{1, static_cast<int>(TicksPerSecond)});

    // Some raw/transport demuxers do not publish a format start. Use the
    // earliest stream timestamp so selected audio and video still share one
    // media origin instead of silently acquiring a stream-dependent offset.
    std::int64_t origin = AV_NOPTS_VALUE;
    for (unsigned index = 0; index < owner->nb_streams; ++index) {
        const auto* stream = owner->streams[index];
        if (stream == nullptr || stream->start_time == AV_NOPTS_VALUE) continue;
        const auto value = av_rescale_q(stream->start_time, stream->time_base,
            AVRational{1, static_cast<int>(TicksPerSecond)});
        origin = origin == AV_NOPTS_VALUE ? value : std::min(origin, value);
    }
    return origin == AV_NOPTS_VALUE ? 0 : origin;
}

// 病态容器字段（极端 dts/duration）可把 av_rescale_q 推到不可表示的结果
// （FFmpeg 返回 INT64_MIN），随后的加减会有符号溢出（UB）。饱和化处理：
// 时间轴极端值裁到 int64 边界，避免未定义行为（G.INT.OVERFLOW.001）。
namespace {
using FFFPlaybackTime::SaturatingAddInt64;
using FFFPlaybackTime::SaturatingSubInt64;
} // namespace

void PlayerSession::FreeDecoderContext(AVCodecContext** context) noexcept {
    if (context == &audioDecoder_) audioDecoderOutputPending_ = false;
    if (context == &externalAudioDecoder_) externalAudioDecoderOutputPending_ = false;
    if (context == nullptr || *context == nullptr) return;
    ReleaseHardwareFormatSelection(*context);
    avcodec_free_context(context);
}

void PlayerSession::FlushDecoderContext(AVCodecContext* context) noexcept {
    if (context == nullptr) return;
    if (context == audioDecoder_) audioDecoderOutputPending_ = false;
    if (context == externalAudioDecoder_) externalAudioDecoderOutputPending_ = false;
    avcodec_flush_buffers(context);
}

std::int64_t PlayerSession::StreamTimestampPosition100ns(const AVFormatContext* owner,
    const std::int32_t streamIndex, const std::int64_t timestamp) const noexcept {
    if (owner == nullptr || streamIndex < 0 ||
        streamIndex >= static_cast<std::int32_t>(owner->nb_streams) ||
        timestamp == AV_NOPTS_VALUE) return AV_NOPTS_VALUE;
    const auto* stream = owner->streams[streamIndex];
    if (stream == nullptr) return AV_NOPTS_VALUE;
    const auto position = av_rescale_q(timestamp, stream->time_base,
        AVRational{1, static_cast<int>(TicksPerSecond)});
    if (position == AV_NOPTS_VALUE) return AV_NOPTS_VALUE;
    return SaturatingAddInt64(SaturatingSubInt64(position, TimelineOrigin100ns(owner)),
        disc_ && owner == format_ ? discPositionOffset_ : 0);
}

bool PlayerSession::ShouldGateAudioAtVideoStart() const noexcept {
    if (format_ == nullptr || videoStream_ < 0 ||
        videoStream_ >= static_cast<std::int32_t>(format_->nb_streams)) return false;
    const auto* stream = format_->streams[videoStream_];
    if (stream == nullptr || stream->start_time == AV_NOPTS_VALUE) return true;
    const auto start = av_rescale_q(stream->start_time, stream->time_base,
        AVRational{1, static_cast<int>(TicksPerSecond)});
    // If the first video timestamp is materially later than the common media
    // origin, audio is valid before the first picture and must not be gated.
    constexpr std::int64_t GateTolerance100ns = 100'000;
    return start - TimelineOrigin100ns(format_) <= GateTolerance100ns;
}

void PlayerSession::ArmAudioUntilVideoFrame() noexcept {
    // Opening an animation while stopped must present its first frame without
    // Playing-only preroll. Play() arms preroll when playback starts.
    playbackPreroll_ = videoStream_ >= 0 && !staticImage_ && !animatedImage_;
    audioBlockedUntilVideoFrame_ = ShouldGateAudioAtVideoStart();
    audioUnblockVideoGeneration_ = 0;
    audioResumePendingAfterVideoFrame_ = audioBlockedUntilVideoFrame_ &&
        state_.load() == FFF3FPState::Playing;
    if ((audioResumePendingAfterVideoFrame_ || playbackPreroll_) && audioRenderer_)
        audioRenderer_->SetPaused(true);
}

bool PlayerSession::SingleRouteProfileActive() const noexcept {
    if (!SingleRouteProfileEnabled()) return false;
    const auto& arbiter = FFFPlayer::MemoryBudgetArbiter::Instance();
    return memoryBudgetAttached_ && arbiter.Active() && arbiter.LiveSessions() == 1;
}

std::size_t PlayerSession::VideoQueuePipelineReservation() const noexcept {
    // Scoped to animated images: this accounting can only ever shorten the queue,
    // and the video path's pacing has its own large regression body behind it. The
    // measured problem aimed at here is a 4K animation's per-loop memory peak, so
    // the change is validated there and left byte-identical for video.
    if (!animatedImage_ || !AnimQueueReserveEnabled()) return 0;
    if (videoDecoder_ == nullptr) return 0;
    // active_thread_type is what the codec actually ended up using; thread_type is
    // only what was asked for at open time. A decoder that never runs frame threads
    // hands pictures out as it decodes them and holds no pipeline to charge.
    if ((videoDecoder_->active_thread_type & FF_THREAD_FRAME) == 0) return 0;
    return static_cast<std::size_t>(std::max(0, videoDecoder_->thread_count));
}

std::size_t PlayerSession::VideoQueueLimit() const noexcept {
    const auto pipelineFrames = VideoQueuePipelineReservation();
    const auto singleRoute = SingleRouteProfileActive();
    // docs/108 V-01: while the ledger is live it owns the budget. With
    // FFF3FP_MEMARB=0 nothing is attached, grantBytes stays 0 and this function
    // is bit-identical to the rung-table build.
    const auto& arbiter = FFFPlayer::MemoryBudgetArbiter::Instance();
    std::uint64_t grantBytes = arbiter.Active() && memoryBudgetAttached_
        ? arbiter.Granted(FFFPlayer::MemConsumer::VideoFrameQueue) : 0ull;
    if (memoryBudgetAttached_ && !videoFrameQueue_.empty()) {
        // The claim is a function of frame size and source fps; refresh it here so a
        // profile change or a late-resolved frame rate cannot leave the old 256 MB
        // target in place. EnsureVideoBudgetClaim returns without a Claim when the
        // floor and target are unchanged.
        EnsureVideoBudgetClaim(grantBytes);
        grantBytes = arbiter.Granted(FFFPlayer::MemConsumer::VideoFrameQueue);
    }
    const auto bytesPerFrame = videoFrameQueue_.empty()
        ? std::size_t{0} : EstimateDecodedFrameBytes(videoFrameQueue_.back());
    const auto baseFrameCap = VideoLookAheadFrames();
    // A single route gets a frame-size-aware cap instead of the multi-route time
    // look-ahead alone. 4K 10-bit (24.9 MB) lands at five frames, 8K P010 at two;
    // the empty-queue arm below opens at three regardless, then grows once the
    // first real frame is known.
    const auto frameCap = singleRoute && bytesPerFrame != 0
        ? (std::min)(baseFrameCap, SingleRouteFrameCap(bytesPerFrame))
        : baseFrameCap;
    // GPU pictures are also the renderer's input surface; keep a shallower queue
    // than the software path even when the time-based look-ahead would allow more.
    const auto hardwareFrameCap = singleRoute && bytesPerFrame != 0
        ? (std::min)(baseFrameCap, SingleRouteHardwareFrameCap(bytesPerFrame))
        : frameCap;
    auto budgetBytes = grantBytes != 0
        ? static_cast<std::size_t>(grantBytes) : SoftwarePoolBudgets[softwarePoolRung_];
    if (LowMemoryPoolEnabled())
        budgetBytes = (std::min)(budgetBytes, LowMemoryPoolFallbackBudgetBytes());
    if (singleRoute) budgetBytes = (std::min)(budgetBytes, SingleRouteSoftwareBudgetCapBytes);
    // Hardware decode used to be pinned at 128 MB / 8 frames regardless of whether
    // the surface was a 640x360 NV12 texture or a 4K 10-bit P010 one. Derive the
    // per-session VRAM queue from the actual frame and the same time-based look-
    // ahead, with FFF_HWDEC_BUDGET_MB as an explicit global cap. The 1.5x factor
    // reserves decoder-internal reference surfaces that are not in this queue.
    std::size_t hardwareBudget = DecodedVideoQueueBudgetBytes;
    std::size_t hardwareCap = hardwareFrameCap;
    if (!videoFrameQueue_.empty()) {
        // Process-wide test override. Reading the environment on every
        // saturation check is pure syscall overhead; the value cannot change
        // while the process owns the session.
        static const std::size_t configuredHwBudget = [] {
            wchar_t hwEnv[16]{};
            const auto hwLength = GetEnvironmentVariableW(L"FFF_HWDEC_BUDGET_MB", hwEnv, 16);
            return hwLength > 0 && hwLength < 16
                ? static_cast<std::size_t>(std::max(0, _wtoi(hwEnv))) * 1024 * 1024 : 0;
        }();
        const auto derived = bytesPerFrame == 0 ? DecodedVideoQueueBudgetBytes :
            bytesPerFrame * (hardwareFrameCap + 2) * 3 / 2;
        hardwareBudget = configuredHwBudget != 0
            ? configuredHwBudget : std::clamp<std::size_t>(derived, 32ull * 1024 * 1024,
                512ull * 1024 * 1024);
        hardwareBudget = std::min(hardwareBudget, 512ull * 1024 * 1024);
        if (singleRoute)
            hardwareBudget = (std::min)(hardwareBudget, SingleRouteHardwareBudgetCapBytes);
        // P1: claim this session's share of the process VRAM queue. A failed
        // resize keeps the previously granted budget; a session that never got
        // a claim falls back to three real surfaces, never the old 128 MB.
        if (hardwareBudget != hardwareQueueClaimBytes_) {
            std::uint64_t granted = hardwareQueueClaimBytes_;
            if (ResizeHardwareQueueClaim(hardwareQueueClaimBytes_, hardwareBudget, granted)) {
                hardwareQueueClaimBytes_ = granted;
            }
        }
        if (hardwareQueueClaimBytes_ != 0) {
            hardwareBudget = static_cast<std::size_t>(hardwareQueueClaimBytes_);
            if (bytesPerFrame != 0) {
                hardwareCap = std::clamp<std::size_t>(
                    hardwareBudget / bytesPerFrame > 2 ? hardwareBudget / bytesPerFrame - 2 : 1,
                    MinimumQueueMemoryFrames(), hardwareFrameCap);
            }
        } else {
            hardwareBudget = bytesPerFrame == 0 ? 32ull * 1024 * 1024 :
                std::min<std::size_t>(bytesPerFrame * 3, 32ull * 1024 * 1024);
            hardwareCap = MinimumQueueMemoryFrames();
        }
    }
    const auto originalLimit = VideoFrameQueueLimit(videoFrameQueue_, pipelineFrames,
        !staticImage_ && !animatedImage_, budgetBytes, frameCap,
        hardwareBudget, hardwareCap, singleRoute);
    const auto limit = std::max(MinimumQueueMemoryFrames(),
        originalLimit - std::min(originalLimit - 1, static_cast<std::size_t>(softwareVideoOutputLimit_ - 1)));
    if (grantBytes == 0) return limit;
    // docs/108 V-03: the limit is what the queue may hold, so recomputing it on
    // every saturation check would make the admission bound follow every
    // millisecond of system memory noise. Shrinking is immediate (a too-deep queue
    // is the defect being fixed); growing must clear both the dead zone and the
    // 2 s interval, otherwise the same 8 frames would flap between two values.
    const auto now100ns = SessionQpcNow100ns();
    const bool queueEmpty = videoFrameQueue_.empty();
    const bool contextChanged = queueEmpty != arbiterVideoCacheEmptySource_ ||
        singleRoute != arbiterVideoCacheSingleRoute_;
    std::size_t effectiveLimit = limit;
    if (arbiterVideoLimitFrames_ == 0) {
        arbiterVideoLimitFrames_ = limit;
        arbiterVideoLimitStamp100ns_ = now100ns;
        arbiterVideoGrantSeenBytes_ = grantBytes;
        arbiterVideoCacheEmptySource_ = queueEmpty;
        arbiterVideoCacheSingleRoute_ = singleRoute;
    } else if (contextChanged) {
        // The cached number was derived under a different admission context: the queue
        // went empty<->non-empty, or the single-route profile attached/detached. The
        // opening three-frame count is an admission seed for an empty queue, not a
        // steady-state bound: once real frames exist the seed must not stay pinned
        // behind the grant-movement growth gate (a static grant never crosses the dead
        // zone, so a seed left here would never climb back to the real cap). Readopt
        // the freshly computed limit on this discrete transition. Steady-state
        // grant/memory-noise replans still go through the shrink/equal/growth branches
        // below, so this adds no per-frame syscall or QPC beyond the context compare.
        ++arbiterVideoRecomputeCount_;
        arbiterVideoLimitFrames_ = limit;
        arbiterVideoLimitStamp100ns_ = now100ns;
        arbiterVideoGrantSeenBytes_ = grantBytes;
        arbiterVideoCacheEmptySource_ = queueEmpty;
        arbiterVideoCacheSingleRoute_ = singleRoute;
    } else if (limit < arbiterVideoLimitFrames_) {
        if (arbiterVideoLimitFrames_ - limit >= 1) {
            ++arbiterVideoRecomputeCount_;
            arbiterVideoLimitFrames_ = limit;
            arbiterVideoLimitStamp100ns_ = now100ns;
            arbiterVideoGrantSeenBytes_ = grantBytes;
            arbiterVideoCacheEmptySource_ = queueEmpty;
            arbiterVideoCacheSingleRoute_ = singleRoute;
        } else {
            effectiveLimit = arbiterVideoLimitFrames_;
        }
    } else if (limit == arbiterVideoLimitFrames_) {
        arbiterVideoGrantSeenBytes_ = grantBytes;
    } else {
        const std::uint64_t grantDelta = grantBytes > arbiterVideoGrantSeenBytes_
            ? grantBytes - arbiterVideoGrantSeenBytes_
            : arbiterVideoGrantSeenBytes_ - grantBytes;
        const auto deadZoneBytes = FFFPlayer::MemBudgetMath::DeadZoneBytes(
            videoBudgetFloorBytes_, videoBudgetCeilingBytes_);
        const bool grantMoved = grantDelta > deadZoneBytes;
        const bool intervalElapsed = arbiterVideoLimitStamp100ns_ == 0 ||
            now100ns - arbiterVideoLimitStamp100ns_ >= 20'000'000;   // 2 s == 20'000'000 x 100 ns
        if (grantMoved && intervalElapsed) {
            ++arbiterVideoRecomputeCount_;
            arbiterVideoLimitFrames_ = limit;
            arbiterVideoLimitStamp100ns_ = now100ns;
            arbiterVideoGrantSeenBytes_ = grantBytes;
            arbiterVideoCacheEmptySource_ = queueEmpty;
            arbiterVideoCacheSingleRoute_ = singleRoute;
        } else {
            ++arbiterVideoSuppressCount_;
            // A growth replan this tick WOULD have run, but the grant delta stayed inside
            // the dead zone (max(floor/8, ceiling/16)) or the 2 s interval has not elapsed.
            // Hand that suppressed replan to the arbiter singleton so its detach summary can
            // print suppresses next to the recompute count. This branch -- not every tick --
            // is the only place a replan is actually withheld, so the count stays honest.
            FFFPlayer::MemoryBudgetArbiter::Instance().NoteReplanSuppressed();
            effectiveLimit = arbiterVideoLimitFrames_;
        }
    }
    // The two numbers this slice stands on, said by the kernel itself: whether frame
    // threading is really active for this decoder, and the depth the budget then
    // allows. Without them "the honest queue is shorter" cannot be checked against
    // the probe's queued-frames readout.
    return effectiveLimit;
}

// ── Memory budget ledger plumbing (docs/108) ─────────────────────────────────

std::uint64_t PlayerSession::AudioBytesPerSecond() const noexcept {
    if (audioRenderer_ == nullptr) return 0;
    const auto sampleRate = audioRenderer_->OutputSampleRate();
    const auto channels = audioRenderer_->OutputChannels();
    if (sampleRate == 0 || channels == 0) return 0;
    // WasapiRenderer mixes to 32-bit float, so one frame is channels * 4 bytes.
    // Seconds, not 100 ns: 48 kHz stereo is 384000 bytes/s, i.e. 0.0384 bytes per
    // 100 ns, and an integer per-100 ns quantity is zero for every real format --
    // which is exactly what silently zeroed the audio floor and the PCM cap.
    return static_cast<std::uint64_t>(sampleRate) * channels * 4ull;
}

std::size_t PlayerSession::VideoLookAheadFrames() const noexcept {
    const auto fps = SourceVideoFrameRate(format_, videoStream_);
    // 150 ms default, 75 ms in the low-resource profile, 300 ms in the deep profile.
    // Two extra frames absorb decode/present jitter; the hard bounds keep a bad
    // frame-rate guess from turning into an unbounded queue.
    const auto lookAheadSeconds =
        static_cast<double>(performance_.VideoLookAhead100ns()) / 10'000'000.0;
    const auto frames = static_cast<std::size_t>(std::ceil(fps * lookAheadSeconds)) + 2;
    if (LowMemoryPoolEnabled())
        return (std::min)(frames, LowMemoryPoolFrames());
    return std::clamp(frames, MinimumQueuedVideoFrames, MaximumSoftwareLookAheadFrames);
}

void PlayerSession::AttachMemoryBudgetLedger() noexcept {
    auto& arbiter = FFFPlayer::MemoryBudgetArbiter::Instance();
    if (!arbiter.Active()) return;
    if (memoryBudgetAttached_) {
        arbiter.DetachSession(memoryBudgetToken_);
        memoryBudgetAttached_ = false;
        memoryBudgetToken_ = 0;
    }

    FFFPlayer::SessionBudgetContext context{};
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) {
        context.physicalBytes = static_cast<std::uint64_t>(status.ullTotalPhys);
        context.availablePhysBytes = static_cast<std::uint64_t>(status.ullAvailPhys);
        context.commitLimitBytes = static_cast<std::uint64_t>(status.ullTotalPageFile);
        const std::uint64_t commitAvailable = static_cast<std::uint64_t>(status.ullAvailPageFile);
        context.commitAvailableBytes = commitAvailable < context.commitLimitBytes
            ? commitAvailable : context.commitLimitBytes;
    }
    context.profileVideo = performance_.video;
    context.profileAudio = performance_.audio;
    memoryBudgetToken_ = arbiter.AttachSession(context);
    if (memoryBudgetToken_ == 0) {
        // Another live session owns the process ledger. Do not overwrite its claims;
        // this session keeps the software-pool fallback and the route/byte budget.
        memoryBudgetAttached_ = false;
        return;
    }

    // Audio: floor = 1 x AudioMaximum (240 ms at profile 0), ceiling = 2 x floor.
    // That is the same 90/180 KiB the scheme quotes for stereo float32.
    const std::uint64_t audioBytesPerSecond = AudioBytesPerSecond();
    if (audioBytesPerSecond != 0) {
        FFFPlayer::MemClaim claim{};
        claim.floorBytes = static_cast<std::uint64_t>(performance_.AudioMaximum100ns()) *
            audioBytesPerSecond / 10'000'000ull;
        claim.ceilingBytes = claim.floorBytes * 2;
        claim.targetBytes = claim.floorBytes;
        claim.priority = 3;
        arbiter.Claim(FFFPlayer::MemConsumer::AudioPcmQueue, claim);
    }

    // Prefetch: the only consumer whose floor is zero, so it is the first to
    // yield. The 1 GiB ceiling is intentional: its pages are marked low
    // priority by the prefetch worker, so the memory manager can page them
    // back to disk instead of letting them compete with playback memory.
    {
        FFFPlayer::MemClaim claim{};
        claim.floorBytes = 0;
        claim.targetBytes = 1024ull * 1024 * 1024;
        claim.ceilingBytes = 1024ull * 1024 * 1024;
        claim.priority = 0;
        arbiter.Claim(FFFPlayer::MemConsumer::PrefetchCache, claim);
    }

    // Decode surfaces and the render slot are registered with a zero floor here and
    // re-claimed once a frame size exists (EnsureVideoBudgetClaim); registering
    // them now is what makes the Σfloor verdict include them from the first tick.
    arbiter.Claim(FFFPlayer::MemConsumer::DecodeSurfaces, FFFPlayer::MemClaim{});
    arbiter.Claim(FFFPlayer::MemConsumer::RenderSlot, FFFPlayer::MemClaim{});

    memoryBudgetAttached_ = true;
    nextMemoryBudgetSample100ns_ = 0;
    lastMemoryBudgetMask_ = 0;
    memoryBudgetInvariantSeen_ = 0;
    videoBudgetFloorBytes_ = 0;
    videoBudgetTargetBytes_ = 0;
    videoBudgetCeilingBytes_ = 0;
    arbiterVideoGrantSeenBytes_ = 0;
    arbiterVideoLimitFrames_ = 0;
    arbiterVideoLimitStamp100ns_ = 0;
    arbiterVideoRecomputeCount_ = 0;
    arbiterVideoSuppressCount_ = 0;
    arbiterVideoCacheEmptySource_ = true;
    arbiterVideoCacheSingleRoute_ = false;
    lastMemoryBudgetMask_ = arbiter.Evaluate();
}

void PlayerSession::DetachMemoryBudgetLedger() noexcept {
    if (!memoryBudgetAttached_) return;
    FFFPlayer::MemoryBudgetArbiter::Instance().DetachSession(memoryBudgetToken_);
    memoryBudgetAttached_ = false;
    memoryBudgetToken_ = 0;
    // A borrow cannot outlive the session that took it.
    audioBorrowedBytes_ = 0;
    audioBorrowDeadline100ns_ = 0;
    arbiterVideoLimitFrames_ = 0;
    arbiterVideoGrantSeenBytes_ = 0;
    arbiterVideoCacheEmptySource_ = true;
    arbiterVideoCacheSingleRoute_ = false;
    videoBudgetFloorBytes_ = 0;
    videoBudgetTargetBytes_ = 0;
    videoBudgetCeilingBytes_ = 0;
    nextMemoryBudgetSample100ns_ = 0;
    // The audio cap goes back to "unlimited" so a re-open starts from the old
    // behaviour until the ledger is attached again.
    if (audioRenderer_ != nullptr) audioRenderer_->SetPcmBudgetBytes(0, 0);
}

void PlayerSession::MaybeLowerAudioWatermark() noexcept {
    if (audioRenderer_ == nullptr) return;
    // Profile 2 is the "halve the headroom" profile: lowering on top of it would
    // stack two independent reductions and produce underruns nobody asked for.
    if (performance_.audio == 2) return;
    const auto now100ns = SessionQpcNow100ns();
    const auto underruns = audioRenderer_->UnderrunCount();
    if (now100ns < audioDecreaseLockUntil100ns_) {
        // docs/109 A-04: an underrun inside the cooldown means the last step went
        // one notch too far. Put it back, then refuse to move again for a minute --
        // repeated sawtooth correction is worse than a level that is 30 ms too deep.
        if (underruns > audioWatermarkUnderrunBaseline_) {
            audioTargetBuffer100ns_ = (std::min)(performance_.AudioMaximum100ns(),
                audioTargetBuffer100ns_ + kAudioTargetBufferStep100ns);
            ++audioRollbackCount_;
            audioWatermarkUnderrunBaseline_ = underruns;
            audioDecreaseLockUntil100ns_ = now100ns + 60'000'000;   // 60 s == 60'000'000 x 100 ns
            ApplyAudioMemoryCap();
        }
        return;
    }
    audioWatermarkUnderrunBaseline_ = underruns;
    const auto deviceFloor = audioRenderer_->DeviceBufferDuration100ns();
    // The floor is the scheme's max(2 x device buffer, 120 ms): below the device
    // buffer the renderer cannot help but starve, and 120 ms is the move floor the
    // policy already uses for interactive moves.
    const auto minimumTarget100ns = (std::max)(deviceFloor * 2, performance_.AudioMoveFloor100ns());
    if (audioTargetBuffer100ns_ <= minimumTarget100ns) return;
    const auto buffered = audioRenderer_->Buffered100ns();
    // Calm means "comfortably fed but not pinned at the ceiling": between half and
    // ninety percent of the target. Above 90% the queue is doing its job; below
    // half we are one hiccup away from an underrun.
    const bool calm = buffered >= audioTargetBuffer100ns_ / 2 &&
        buffered < audioTargetBuffer100ns_ * 9 / 10;
    audioQuietBufferedTicks_ = calm ? audioQuietBufferedTicks_ + 1 : 0;
    if (audioQuietBufferedTicks_ < 300) return;   // 300 pump ticks == about 3 s
    if (audioLastDecrease100ns_ != 0 && now100ns - audioLastDecrease100ns_ < 30'000'000) return;
    if (interactiveMove_.load(std::memory_order_acquire)) return;
    audioTargetBuffer100ns_ = (std::max)(minimumTarget100ns,
        audioTargetBuffer100ns_ - kAudioTargetBufferStep100ns);
    audioQuietBufferedTicks_ = 0;
    audioLastDecrease100ns_ = now100ns;
    audioDecreaseLockUntil100ns_ = now100ns + 3'000'000;   // 3 s cooldown
    ApplyAudioMemoryCap();
}

FFFResult PlayerSession::PrecheckMemoryBudget() noexcept {
    precheckFloorStep_ = 0;
    precheckDecoderThreadCap_ = 0;
    // Nothing here charges a floor worth refusing: audio-only and still-image
    // sessions allocate lazily and tile their pictures, so the pool never has to
    // hold a decoded video pipeline for them.
    if (format_ == nullptr || videoStream_ < 0 || rawStill_ != nullptr || staticImage_)
        return FFFResult::Success;
    const auto* stream = format_->streams[videoStream_];
    const auto* params = stream != nullptr ? stream->codecpar : nullptr;
    if (params == nullptr || params->width <= 0 || params->height <= 0)
        return FFFResult::Success;
    if (!FFFPlayer::MemoryBudgetArbiter::Instance().Active()) return FFFResult::Success;

    // bytesPerFrame comes from the stream parameters -- the quantity
    // EstimateDecodedFrameBytes derives from a decoded frame -- so the verdict and
    // the later claim agree on what one picture costs.
    auto bytesPerFrame = params->format == AV_PIX_FMT_NONE ? 0 :
        av_image_get_buffer_size(static_cast<AVPixelFormat>(params->format),
            params->width, params->height, 1);
    if (bytesPerFrame <= 0)
        bytesPerFrame = static_cast<int>(static_cast<std::uint64_t>(params->width) * params->height * 4u);
    const std::uint64_t frameBytes = static_cast<std::uint64_t>(bytesPerFrame);

    FFFPlayer::MemBudgetMath::FloorSet floors{};
    floors.videoBytes = 3 * frameBytes;      // three decoded pictures
    floors.decodeBytes = 8 * frameBytes;     // the thread ladder's 8 frame threads
    floors.renderBytes = frameBytes;         // the single texture slot
    floors.audioBytes = static_cast<std::uint64_t>(performance_.AudioMaximum100ns()) *
        AudioBytesPerSecond() / 10'000'000ull;
    floors.prefetchBytes = 0;                // the cache has no floor by design

    FFFPlayer::MemBudgetMath::MemorySample sample{};
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status)) {
        sample.physicalBytes = static_cast<std::uint64_t>(status.ullTotalPhys);
        sample.availablePhysBytes = static_cast<std::uint64_t>(status.ullAvailPhys);
        const std::uint64_t commitLimit = static_cast<std::uint64_t>(status.ullTotalPageFile);
        const std::uint64_t commitAvailable = static_cast<std::uint64_t>(status.ullAvailPageFile);
        sample.commitAvailableBytes = commitAvailable < commitLimit ? commitAvailable : commitLimit;
    }
    const auto budget = FFFPlayer::MemBudgetMath::ComputeTotalBudget(sample);
    const auto verdict = FFFPlayer::MemBudgetMath::ResolveFloors(budget, floors);
    precheckFloorStep_ = static_cast<std::uint8_t>(verdict.step);
    // docs/108 M-17: step 2 (DecodeFourThreads) is a 4-worker decode floor. Honour it on
    // the real decoder: the worker count is held at this cap for the whole open, so the
    // resident decode surfaces match the Σfloor the arbiter actually granted. 0 = no cap.
    constexpr std::uint32_t kArbiterStep2DecoderThreads = 4u;
    static_assert(kArbiterStep2DecoderThreads == 4,
        "ResolveFloors step 2 halves the 8-frame-thread ladder, i.e. to 4 workers");
    precheckDecoderThreadCap_ =
        precheckFloorStep_ >= static_cast<std::uint8_t>(
            FFFPlayer::MemBudgetMath::DegradeStep::DecodeFourThreads)
        ? kArbiterStep2DecoderThreads : 0;
    if (verdict.step != FFFPlayer::MemBudgetMath::DegradeStep::Reject) return FFFResult::Success;

    char message[512]{};
    std::snprintf(message, sizeof(message),
        "Memory budget refused this file: floors %.0f MiB exceed the pool's %.0f MiB "
        "even after degrading to 2 video frames and 4 decode threads (%ux%u, %.1f MiB per frame). "
        "(assumes software decoding at 8 threads; hardware decoding may still play if the "
        "driver can decode this stream). Use a smaller picture or lower bit depth if it "
        "also fails with hardware decoding.",
        static_cast<double>(verdict.sumBytes) / (1024.0 * 1024.0),
        static_cast<double>(budget) / (1024.0 * 1024.0),
        params->width, params->height,
        static_cast<double>(frameBytes) / (1024.0 * 1024.0));
    Fail(FFFResult::ResourceExhausted, message, "memory-budget");
    // Nothing has been created yet -- no decoder, no surface, no worker. What is
    // open is the demuxer, and DoClose is the one place that closes it, publishes
    // the final state and detaches the ledger, so nothing is left half-open.
    DoClose(FFF3FPState::Failed);
    return FFFResult::ResourceExhausted;
}

void PlayerSession::EnsureVideoBudgetClaim(std::uint64_t grantedBytes) const noexcept {
    if (!memoryBudgetAttached_ || videoFrameQueue_.empty()) return;
    auto& arbiter = FFFPlayer::MemoryBudgetArbiter::Instance();
    if (!arbiter.Active()) return;
    const auto* frame = videoFrameQueue_.back();
    const std::size_t bytesPerFrame = EstimateDecodedFrameBytes(frame);
    if (bytesPerFrame == 0) return;
    // The target is the actual look-ahead need, not a fixed 256 MiB reservation:
    // look-ahead frames = ceil(source fps * profile look-ahead) + jitter slack.
    // Profile 2 halves the profile look-ahead; profile 1 doubles it.
    const std::uint64_t desiredBytes = static_cast<std::uint64_t>(VideoLookAheadFrames()) *
        bytesPerFrame;
    // Re-claim only when the frame size or the target moved: Claim replaces, so a
    // resolution/profile change must refresh the floor instead of stacking on the
    // previous one. A degraded precheck (docs/108 §4.3 step 1) claims the 2-frame floor.
    std::uint64_t videoFloorFrames = precheckFloorStep_ >= 1 ? 2ull : 3ull;
    if (LowMemoryPoolEnabled())
        videoFloorFrames = (std::min)(videoFloorFrames,
            static_cast<std::uint64_t>(LowMemoryPoolFrames()));
    const std::uint64_t floorBytes = videoFloorFrames * bytesPerFrame;
    auto ceilingBytes = (std::max)(floorBytes,
        static_cast<std::uint64_t>(performance_.VideoBudget(1024ull * 1024 * 1024)));
    if (SingleRouteProfileActive())
        ceilingBytes = (std::min)(ceilingBytes,
            static_cast<std::uint64_t>(SingleRouteSoftwareBudgetCapBytes));
    const std::uint64_t targetBytes = (std::max)(floorBytes, (std::min)(desiredBytes, ceilingBytes));
    if (grantedBytes != 0 && videoBudgetFloorBytes_ == floorBytes &&
        videoBudgetTargetBytes_ == targetBytes && videoBudgetCeilingBytes_ == ceilingBytes)
        return;
    FFFPlayer::MemClaim claim{};
    claim.floorBytes = floorBytes;                    // docs/108 M-16: 3 frames, not 128 MiB
    claim.targetBytes = targetBytes;
    claim.ceilingBytes = ceilingBytes;
    claim.priority = 2;
    videoBudgetFloorBytes_ = claim.floorBytes;
    videoBudgetTargetBytes_ = claim.targetBytes;
    videoBudgetCeilingBytes_ = claim.ceilingBytes;
    arbiter.Claim(FFFPlayer::MemConsumer::VideoFrameQueue, claim);

    // Decode surfaces: a frame-threaded software decoder holds thread_count frames.
    // Hardware decoding holds none of these in system memory, so the floor is 0.
    if (frame->hw_frames_ctx == nullptr && videoDecoder_ != nullptr &&
        (videoDecoder_->active_thread_type & FF_THREAD_FRAME) != 0) {
        const auto threads = static_cast<std::uint64_t>(
            (std::max)(1, videoDecoder_->thread_count));
        FFFPlayer::MemClaim decode{};
        decode.floorBytes = threads * bytesPerFrame;
        decode.targetBytes = decode.floorBytes;
        decode.ceilingBytes = decode.floorBytes;
        decode.priority = 3;
        arbiter.Claim(FFFPlayer::MemConsumer::DecodeSurfaces, decode);
    }
    FFFPlayer::MemClaim render{};
    render.floorBytes = bytesPerFrame;                    // the single texture slot
    render.targetBytes = render.floorBytes;
    render.ceilingBytes = render.floorBytes;
    render.priority = 3;
    arbiter.Claim(FFFPlayer::MemConsumer::RenderSlot, render);
}

void PlayerSession::RefreshMemoryBudgetLedger() noexcept {
    if (!memoryBudgetAttached_) return;
    auto& arbiter = FFFPlayer::MemoryBudgetArbiter::Instance();
    if (!arbiter.Active()) return;
    const auto now100ns = SessionQpcNow100ns();
    if (nextMemoryBudgetSample100ns_ != 0 && now100ns < nextMemoryBudgetSample100ns_) return;
    // 250 ms: fast enough that a memory-pressure step reaches the queue before the
    // queue refills, slow enough that GlobalMemoryStatusEx is not a per-tick cost.
    nextMemoryBudgetSample100ns_ = now100ns + 2'500'000;
    const auto changedMask = arbiter.Evaluate();
    if (changedMask != 0) ApplyMemoryBudgetMask(changedMask);
    const auto violations = arbiter.InvariantViolations();
    if (violations != memoryBudgetInvariantSeen_) {
        memoryBudgetInvariantSeen_ = violations;
    }
}

void PlayerSession::ApplyMemoryBudgetMask(std::uint32_t changedMask) noexcept {
    const auto audioBit = 1u << static_cast<unsigned>(FFFPlayer::MemConsumer::AudioPcmQueue);
    const auto videoBit = 1u << static_cast<unsigned>(FFFPlayer::MemConsumer::VideoFrameQueue);
    if ((changedMask & audioBit) != 0) ApplyAudioMemoryCap();
    if ((changedMask & videoBit) != 0) {
        // The video limit is read on the saturation path, so a changed grant is
        // picked up there; stamping the interval keeps the growth gate honest even
        // when the queue is empty and nothing reads it.
        arbiterVideoLimitStamp100ns_ = 0;
    }
    lastMemoryBudgetMask_ = changedMask;
}

// Test-only pressure switch (docs/109 A-02): FFF_AUDIO_CAP_KB caps the dynamic PCM
// pool ceiling, in whole KiB, so a real playback can drive producer backpressure on the
// pressure side. Read once per process. 0 / unset / non-numeric / absurdly large =
// off; the switch may only SHRINK the derived ceiling, never widen it. It no longer
// rejects decoded frames: a complete output frame is admitted, then feeding pauses.
static std::uint64_t ReadAudioCapTestKib() noexcept {
    wchar_t buf[16] = {};
    constexpr std::size_t kBufs = sizeof(buf) / sizeof(buf[0]);
    const auto got = GetEnvironmentVariableW(L"FFF_AUDIO_CAP_KB", buf, static_cast<DWORD>(kBufs));
    if (got <= 0 || got >= static_cast<int>(kBufs)) return 0;   // unset, or value did not fit
    std::uint64_t kb = 0;
    for (const wchar_t* p = buf; *p != L'\0'; ++p) {
        if (*p < L'0' || *p > L'9') return 0;          // illegal characters -> ignore
        kb = kb * 10 + static_cast<std::uint64_t>(*p - L'0');
        if (kb > 64ull * 1024ull) return 0;            // sanity ceiling: <= 64 MiB
    }
    return kb;
}

void PlayerSession::ApplyAudioMemoryCap() noexcept {
    if (!memoryBudgetAttached_ || audioRenderer_ == nullptr) return;
    const auto& arbiter = FFFPlayer::MemoryBudgetArbiter::Instance();
    if (!arbiter.Active()) {
        audioRenderer_->SetPcmBudgetBytes(0, 0);
        return;
    }
    const std::uint64_t grantBytes =
        arbiter.Granted(FFFPlayer::MemConsumer::AudioPcmQueue);
    const std::uint64_t bytesPerSecond = AudioBytesPerSecond();
    const std::uint64_t targetBytes = bytesPerSecond == 0 ? 0
        : static_cast<std::uint64_t>(audioTargetBuffer100ns_) * bytesPerSecond / 10'000'000ull;
    // Dynamic PCM pool: the grant is the steady-state allowance, but it must not
    // squeeze a low-load queue. Keep an elastic floor of four adaptive watermarks
    // or 1 MiB, whichever is larger. Crossing it delays subsequent production;
    // admitted PCM stays intact until normal playback consumes it.
    // A 4-second TrueHD timestamp gap is logical silence and consumes no pool
    // bytes at all, so it can no longer trip a cap or deadlock the producer.
    auto poolLimitBytes = grantBytes + audioBorrowedBytes_;
    const auto elasticFloor = (std::max)(targetBytes * 4,
        static_cast<std::uint64_t>(1ull << 20));
    poolLimitBytes = (std::max)(poolLimitBytes, elasticFloor);
    // FFF_AUDIO_CAP_KB test switch: min the derived ceiling down so a real playback
    // can exercise backpressure. The renderer keeps at least one target of PCM
    // available to preroll and never substitutes silence for an admitted frame.
    static const std::uint64_t testCapKib = ReadAudioCapTestKib();
    if (testCapKib != 0) {
        poolLimitBytes = (std::min)(poolLimitBytes, testCapKib * 1024ull);
    }
    audioRenderer_->SetPcmBudgetBytes(poolLimitBytes, targetBytes);
}

void PlayerSession::TryAudioHeadroomBorrow() noexcept {
    if (!memoryBudgetAttached_ || audioRenderer_ == nullptr) {
        // Trace the skip too: "borrow never happened" and "borrow missed" are
        // different results, and a measurement that cannot tell them apart is useless.
        return;
    }
    auto& arbiter = FFFPlayer::MemoryBudgetArbiter::Instance();
    if (!arbiter.Active()) return;
    // Settle any previous borrow first: two overlapping borrows would each widen the
    // cap without a matching return, and the ledger would leak into the next seek.
    ReconcileAudioHeadroomBorrow();
    std::uint64_t bytesPerSecond = AudioBytesPerSecond();
    if (bytesPerSecond == 0 && audioDecoder_ != nullptr && audioDecoder_->sample_rate > 0 &&
        audioDecoder_->ch_layout.nb_channels > 0) {
        // The renderer publishes its endpoint format only once the device is running,
        // and a seek can land before that. The decoded format is the honest stand-in:
        // the mixer renders 32-bit float, exactly what AudioBytesPerSecond counts.
        bytesPerSecond = static_cast<std::uint64_t>(audioDecoder_->sample_rate) *
            static_cast<std::uint64_t>(audioDecoder_->ch_layout.nb_channels) * 4ull;
    }
    if (bytesPerSecond == 0) {
        return;
    }
    // What a seek or a track switch needs on top of the steady grant is exactly one
    // device buffer: enough for the pre-seek tail to drain while the new position
    // fills, and small enough that it is a transient rather than a new watermark.
    auto deviceBuffer100ns = audioRenderer_->DeviceBufferDuration100ns();
    if (deviceBuffer100ns <= 0) deviceBuffer100ns = performance_.AudioInitial100ns();
    const std::uint64_t extraBytes =
        bytesPerSecond * static_cast<std::uint64_t>(deviceBuffer100ns) / 10'000'000ull;
    if (!arbiter.TryBorrow(FFFPlayer::MemConsumer::AudioPcmQueue, extraBytes)) {
        ++audioBorrowMisses_;
        // Degrade by continuing: no blocking, no extra pre-read, no queue surgery.
        // The granted cap stays the only gate, so a miss behaves exactly like a seek
        // before the pool existed -- a brief hole at worst, never a stall.
        return;
    }
    audioBorrowedBytes_ = extraBytes;
    audioBorrowDeadline100ns_ = SessionQpcNow100ns() + 50'000'000;   // cap: 5 s == 50'000'000 x 100 ns
    ++audioBorrowHits_;
    ApplyAudioMemoryCap();   // the widened cap is in force from this tick
}

void PlayerSession::ReconcileAudioHeadroomBorrow() noexcept {
    if (audioBorrowedBytes_ == 0) return;
    const auto now100ns = SessionQpcNow100ns();
    const bool expired = now100ns >= audioBorrowDeadline100ns_;
    // The transient is over as soon as the queue is back under three quarters of the
    // target: holding on past that only hides the true headroom from the video side.
    const bool drained = audioRenderer_ != nullptr &&
        audioRenderer_->Buffered100ns() < audioTargetBuffer100ns_ * 3 / 4;
    if (!expired && !drained) return;
    const auto returned = audioBorrowedBytes_;
    audioBorrowedBytes_ = 0;
    audioBorrowDeadline100ns_ = 0;
    FFFPlayer::MemoryBudgetArbiter::Instance().ReturnExtra(
        FFFPlayer::MemConsumer::AudioPcmQueue, returned);
    if (memoryBudgetAttached_) ApplyAudioMemoryCap();
}

bool PlayerSession::VideoQueueSaturated() const noexcept {
    if (videoFrameQueue_.empty()) return false;
    const auto lookAhead = VideoFramePosition(videoFrameQueue_.back()) - ClockPosition();
    const auto queueLimit = VideoQueueLimit();
    return videoFrameQueue_.size() >= std::max<std::size_t>(1, queueLimit - 1) ||
        (videoFrameQueue_.size() >= MinimumQueueFrames() &&
            lookAhead >= performance_.VideoLookAhead100ns());
}

bool PlayerSession::AudioNeedsData() const noexcept {
    // The first accepted keyframe chooses the new seek epoch and resets tempo
    // and the renderer. Do not produce PCM into that provisional epoch.
    if (keyframeSeekPending_) return false;
    if (!audioRenderer_) return true;
    if (audioRenderer_->PcmFeedBlocked()) return false;
    // A pause stops the endpoint without dropping the frames it already owns,
    // and those frames stay in Buffered100ns(). If the application PCM queue is
    // empty the render loop has nothing to submit, so it cannot release/restart
    // and that pending lead never drains: the buffered gate alone would then
    // stall the resume forever. An empty queue always needs data.
    if (audioRenderer_->PcmQueueEmpty()) return true;
    return audioRenderer_->Buffered100ns() < audioTargetBuffer100ns_;
}

bool PlayerSession::PumpPendingAudioOutput() noexcept {
    if (!AudioNeedsData()) return false;
    if (externalFormat_ != nullptr && externalAudioDecoderOutputPending_ && externalAudioDecoder_) {
        bool reachedEof = false;
        const auto result = DecodePacket(externalAudioDecoder_, nullptr, false,
            externalFormat_, true, &reachedEof);
        if (reachedEof) externalAudioSourceDrained_ = true;
        if (result != FFFResult::Success && state_.load() != FFF3FPState::Failed)
            Fail(result, "External audio decoder output failed.", "external-audio");
        return true;
    }
    if (externalFormat_ == nullptr && audioDecoderOutputPending_ && audioDecoder_) {
        bool reachedEof = false;
        const auto result = DecodePacket(audioDecoder_, nullptr, false,
            format_, true, &reachedEof);
        if (reachedEof) audioSourceDrained_ = true;
        (void)result; // DecodePacket routes internal failures through its recovery policy.
        return true;
    }
    return false;
}

void PlayerSession::ResolveAudioPrerollPressure() noexcept {
    if (!audioRenderer_ || keyframeSeekPending_ || state_.load() != FFF3FPState::Playing ||
        (!playbackPreroll_ && !ShouldDelayAudioUntilVideoFrame()) ||
        !videoFrameQueue_.empty() || !pendingVideoPackets_.empty()) return;
    const auto audioPacketsFull = pendingAudioPackets_.size() >= MaximumPendingAudioPackets ||
        pendingAudioPacketBytes_ >= MaximumPendingAudioPacketBytes;
    if (!audioPacketsFull) return;
    // A long audio prefix can fill both bounded queues before the first video
    // packet arrives. Start the retained audio rather than discard it or keep
    // allocating while a paused renderer cannot drain. Later video joins the
    // ordinary media clock. Normal preroll still waits for its first picture.
    const auto position = clockOriginPosition100ns_.load();
    playbackPreroll_ = false;
    ReleaseAudioWithoutVideo();
    ResetClock(position);
    ApplyAudioPlaybackPause(true);
}

void PlayerSession::TryCompletePlaybackPreroll() noexcept {
    if (!playbackPreroll_ || state_.load() != FFF3FPState::Playing) return;
    if (ShouldDelayAudioUntilVideoFrame() && videoRenderer_.HasOutputWindow()) return;
    const auto packetBound = pendingVideoPackets_.size() >= MaximumPendingVideoPackets ||
        pendingVideoPacketBytes_ >= MaximumPendingVideoPacketBytes ||
        pendingAudioPackets_.size() >= MaximumPendingAudioPackets ||
        pendingAudioPacketBytes_ >= MaximumPendingAudioPacketBytes;
    if (!draining_ && !(disc_ && disc_->Menu() && snapshot_.framePts != AV_NOPTS_VALUE) && !VideoQueueSaturated() &&
        !(packetBound && !videoFrameQueue_.empty())) return;
    const auto audioDrained = externalFormat_ != nullptr ? externalAudioDrained_ : audioDecoderDrained_;
    if (!draining_ && !packetBound && audioRenderer_ && !audioDrained &&
        audioRenderer_->Buffered100ns() < audioTargetBuffer100ns_ &&
        !audioRenderer_->PcmFeedBlocked()) return;
    if (snapshot_.framePts == AV_NOPTS_VALUE && !videoFrameQueue_.empty() &&
        videoRenderer_.HasOutputWindow()) {
        auto* frame = videoFrameQueue_.front();
        AVFrame* transferred = nullptr;
        // A CUDA surface is the one hardware frame the renderer can take without a
        // transfer; CanImportCudaFrame is its cheap half (format, gate, refusal latch,
        // frames-context). Probe still decides for real inside Render, and a refusal
        // there falls back to the download route, so letting the frame through cannot
        // leave the preroll without a picture. D3D11 retained-surface frames skip the
        // transfer the same way, now decided by format directly.
        if (IsHardwareFrame(frame) && !CanPresentHardwareFrameDirectly(frame, videoRenderer_) &&
            !videoRenderer_.CanImportCudaFrame(frame)) {
            transferred = av_frame_alloc();
            if (transferred == nullptr || av_hwframe_transfer_data(transferred, frame, 0) < 0) {
                av_frame_free(&transferred);
                if (snapshot_.decodeMode == FFF3FPDecodeMode::Gpu &&
                    FallbackToSoftwareVideoDecoder("Hardware video preroll transfer failed; continuing with CPU decoding.") == FFFResult::Success)
                    return;
                Fail(FFFResult::FfmpegFailure, "Could not prepare the initial hardware video frame.", "preroll");
                return;
            }
            av_frame_copy_props(transferred, frame);
            frame = transferred;
        }
        const auto result = videoRenderer_.Render(frame, HdrProcessor::kUnknownFrameIndex, false, false, true);
        av_frame_free(&transferred);
        if (result != FFFResult::Success) {
            if (result == FFFResult::DeviceFailure && videoRenderer_.RequestRecoveryIfDeviceLost()) return;
            if (result == FFFResult::NotSupported && snapshot_.decodeMode == FFF3FPDecodeMode::Gpu &&
                FallbackToSoftwareVideoDecoder("The hardware preroll format is unsupported; continuing with CPU decoding.") == FFFResult::Success)
                return;
            Fail(result, videoRenderer_.LastError(), "preroll");
            return;
        }
    }
    const auto position = clockOriginPosition100ns_.load();
    playbackPreroll_ = false;
    ResetClock(position);
    ApplyAudioPlaybackPause(true);
}

void PlayerSession::UpdateDrainedAudioClock() noexcept {
    if (audioClockFinished_ || playbackPreroll_ || !audioRenderer_) return;
    const auto drained = externalFormat_ != nullptr ? externalAudioDrained_ : audioDecoderDrained_;
    if (!drained || audioRenderer_->Buffered100ns() > 0) return;
    const auto position = AudioMediaPosition(audioRenderer_->Position100ns());
    audioClockFinished_ = true;
    ResetClock(position);
}

void PlayerSession::DrainInternalAudio() noexcept {
    if (!demuxEnded_ || !pendingAudioPackets_.empty() || audioDecoderDrained_ ||
        externalFormat_ != nullptr || PassthroughOwnsTrack()) return;

    // A module frame or atempo output already pulled from its source must reach
    // the renderer before another source frame is admitted. The module helper
    // reads at most one frame per tick and retains its continuation state.
    if (moduleAudioOutputPending_) {
        if (AudioNeedsData()) (void)PumpLicensedSpatialOutput();
        return;
    }

    const bool hasSpatialInput = spatialInput_ != nullptr && spatialInput_->HasStream();
    const bool hasLicensedModule = licensedSpatial_ != nullptr && licensedSpatial_->HasStream();
    if (!audioSourceDrained_) {
        if (hasSpatialInput) {
            if (!moduleAudioDrainSent_) {
                (void)HandleLicensedSpatialPacket(nullptr);
                return;
            }
            // Drain was sent; PumpLicensedSpatialOutput will set source EOF only
            // when the module reports END_OF_STREAM.
            return;
        }
        if (hasLicensedModule) {
            (void)HandleLicensedSpatialPacket(nullptr);
            return;
        }
        if (iamfDecoder_ != nullptr) {
            // PumpIamfAudio owns this source and marks EOF after its bounded pump.
            return;
        }
        if (audioDecoderOutputPending_) { (void)PumpPendingAudioOutput(); return; }
        if (!AudioNeedsData()) return;
        bool reachedEof = false;
        FFFResult result = FFFResult::Success;
        if (audioDecoder_ != nullptr) {
            if (!audioDecoderFlushSent_) {
                bool packetAccepted = false;
                result = DecodePacket(audioDecoder_, nullptr, false, format_, false,
                    &reachedEof, &packetAccepted);
                audioDecoderFlushSent_ = packetAccepted;
            } else {
                result = DecodePacket(audioDecoder_, nullptr, false, format_, true, &reachedEof);
            }
        }
        if (result != FFFResult::Success || state_.load() == FFF3FPState::Failed) return;
        if (audioDecoder_ != nullptr && !reachedEof) return;
        audioSourceDrained_ = true;
    }

    if (!audioOutputFinalizationStarted_) {
        FinalizeProgramme(true);
        audioOutputFinalizationStarted_ = true;
        if (audioRenderer_ != nullptr && tempoGraph_ != nullptr) {
            const auto result = TempoAudio(nullptr, 0, 0, 0);
            if (result != FFFResult::Success) {
                Fail(result, "Could not signal end of tempo audio.", "audio-drain");
                return;
            }
        } else {
            tempoDrained_ = true;
        }
    }
    if (!tempoDrained_) {
        return;
    }
    if (audioRenderer_ != nullptr) {
        const auto result = audioRenderer_->Finish();
        if (result != FFFResult::Success) {
            Fail(result, audioRenderer_->LastError().empty()
                ? "Could not drain audio output." : audioRenderer_->LastError(), "audio-drain");
            return;
        }
    }
    audioDecoderDrained_ = true;
}

void PlayerSession::TryReleaseAudioAfterVideoPresentation() noexcept {
    if (!ShouldDelayAudioUntilVideoFrame() || audioUnblockVideoGeneration_ == 0 ||
        videoRenderer_.PresentedVideoGeneration() < audioUnblockVideoGeneration_)
        return;
    audioBlockedUntilVideoFrame_ = false;
    audioUnblockVideoGeneration_ = 0;
    if (!playbackPreroll_ && audioResumePendingAfterVideoFrame_ && audioRenderer_)
        audioRenderer_->SetPaused(false);
    audioResumePendingAfterVideoFrame_ = false;
}

void PlayerSession::ReleaseAudioWithoutVideo() noexcept {
    audioBlockedUntilVideoFrame_ = false;
    audioUnblockVideoGeneration_ = 0;
    if (!playbackPreroll_ && audioResumePendingAfterVideoFrame_ && audioRenderer_)
        audioRenderer_->SetPaused(false);
    audioResumePendingAfterVideoFrame_ = false;
}

void PlayerSession::ApplyAudioPlaybackPause(const bool playing) noexcept {
    if (!audioRenderer_) {
        audioResumePendingAfterVideoFrame_ = false;
        if (!videoRenderer_.HasOutputWindow()) ReleaseAudioWithoutVideo();
        return;
    }
    if (!playing) {
        audioResumePendingAfterVideoFrame_ = false;
        audioRenderer_->SetPaused(true);
        return;
    }
    if (playbackPreroll_) {
        audioResumePendingAfterVideoFrame_ = true;
        audioRenderer_->SetPaused(true);
        if (!videoRenderer_.HasOutputWindow()) ReleaseAudioWithoutVideo();
        return;
    }
    if (!ShouldDelayAudioUntilVideoFrame()) {
        audioResumePendingAfterVideoFrame_ = false;
        audioRenderer_->SetPaused(false);
        return;
    }
    if (videoRenderer_.HasOutputWindow()) {
        audioResumePendingAfterVideoFrame_ = true;
        audioRenderer_->SetPaused(true);
    } else {
        // A headless session has no visible Present boundary. Its audio clock
        // may start immediately, but a later window bind will re-arm the gate.
        ReleaseAudioWithoutVideo();
        audioRenderer_->SetPaused(false);
    }
}

void PlayerSession::ResumeInputAfterDirectRead(const bool directRead,
    const int result) noexcept {
    if (!directRead || result < 0 || !inputCachePaused_) return;
    inputCachePaused_ = false;
    inputStarvedSinceMs_ = 0;
    if (state_.load() == FFF3FPState::Playing)
        ApplyAudioPlaybackPause(true);
    Emit(FFF3FPEvent::OperationCompleted,
        "{\"operation\":\"buffering\",\"active\":false}");
}

bool PlayerSession::PresentAudioBoundary() noexcept {
    if (!ShouldDelayAudioUntilVideoFrame() ||
        audioUnblockVideoGeneration_ == 0) return true;
    if (videoRenderer_.PresentedVideoGeneration() < audioUnblockVideoGeneration_) {
        // The first visible frame is the transition boundary for audio.
        // Present it synchronously once so an earlier blank-overlay Present
        // cannot consume the asynchronous wake and stall the media clock.
        const auto result = videoRenderer_.PresentTimedText();
        if (result != FFFResult::Success) {
            if (result == FFFResult::DeviceFailure &&
                videoRenderer_.RequestRecoveryIfDeviceLost()) return false;
            Fail(result, videoRenderer_.LastError(), "first-frame-present");
            return false;
        }
    }
    TryReleaseAudioAfterVideoPresentation();
    return true;
}

FFFResult PlayerSession::ConfigurePlaybackPerformance(
    const std::int32_t decodeAdapterIndex, const std::uint32_t videoBufferPolicy,
    const std::uint32_t audioBufferPolicy) noexcept {
    if (decodeAdapterIndex < -1 || decodeAdapterIndex > 15 ||
        videoBufferPolicy > 2 || audioBufferPolicy > 2)
        return FFFResult::InvalidArgument;
    if (state_.load(std::memory_order_acquire) != FFF3FPState::Idle)
        return FFFResult::InvalidState;
    Enqueue([this, decodeAdapterIndex, videoBufferPolicy, audioBufferPolicy] {
        decodeAdapterIndex_ = decodeAdapterIndex;
        performance_ = {videoBufferPolicy, audioBufferPolicy};
        audioTargetBuffer100ns_ = performance_.AudioInitial100ns();
        // docs/108 M-14: the audio floor is 1 x AudioMaximum, so a profile switch
        // changes the claim itself. Re-attaching re-samples the budget and re-places
        // every claim with the new profile instead of leaving the old floor behind.
        if (memoryBudgetAttached_) AttachMemoryBudgetLedger();
        unsupportedHardwareRoutes_.clear();
    });
    return FFFResult::Success;
}

FFFResult PlayerSession::Open(const char* path) noexcept {
    ioOptionsConfigured_ = false;
    return OpenWithPolicy(path, false);
}

FFFResult PlayerSession::OpenNetwork(const char* path) noexcept {
    ioOptionsConfigured_ = false;
    return OpenWithPolicy(path, true);
}

FFFResult PlayerSession::OpenEx(const char* path, const FFFPlayer::Io::IoOptions& options,
    const bool allowNetwork) noexcept {
    ioOptions_ = options;
    ioOptionsConfigured_ = true;
    return OpenWithPolicy(path, allowNetwork);
}

FFFResult PlayerSession::OpenWithPolicy(const char* path, bool allowNetwork) noexcept {
    std::string normalized, error;
    if (!(allowNetwork ? NormalizeNetworkPath : NormalizeLocalPath)(path, normalized, error)) {
        ReportError(FFFResult::InvalidArgument, std::move(error), "open");
        return FFFResult::InvalidArgument;
    }
    if (state_.exchange(FFF3FPState::Opening) == FFF3FPState::Opening) return FFFResult::InvalidState;
    if (!routeLease_.Active()) {
        std::uint64_t leaseBytes = 0;
        const auto reservation = ioOptionsConfigured_
            ? std::clamp<std::uint64_t>(ioOptions_.maxBytesInFlight,
                16ull * 1024 * 1024, 512ull * 1024 * 1024)
            : RouteReservationBytes();
        if (!SessionRouteBudget().TryAcquireLease(reservation, leaseBytes)) {
            state_.store(FFF3FPState::Failed, std::memory_order_release);
            { std::lock_guard lock(snapshotMutex_); publishedSnapshot_.state = FFF3FPState::Failed; }
            ReportError(FFFResult::ResourceExhausted,
                "The route I/O budget is full; close another session or raise FFF_IO_ROUTE_CAPACITY_MB.",
                "open", true);
            return FFFResult::ResourceExhausted;
        }
        routeLease_ = FFFPlayer::Io::RouteBudgetLease(SessionRouteBudget(), leaseBytes);
    }
    { std::lock_guard lock(snapshotMutex_); publishedSnapshot_.state = FFF3FPState::Opening; }
    bool networkInput = normalized.starts_with("\\\\") ||
        IsHttpMediaUrl(FromUtf8(normalized.c_str())) ||
        IsRealtimeMediaUrl(FromUtf8(normalized.c_str()));
    if (!networkInput && normalized.size() >= 2 && normalized[1] == ':') {
        const wchar_t root[] = {static_cast<wchar_t>(normalized[0]), L':', L'\\', L'\0'};
        networkInput = GetDriveTypeW(root) == DRIVE_REMOTE;
    }
    // Interrupt any old media read promptly; the queued open owns its teardown.
    const auto generation = inputCancelGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
    closeRequested_.store(false, std::memory_order_release);
    discCancel_.store(false);
    firstFramePresentedEmitted_.store(false, std::memory_order_release);
    Emit(FFF3FPEvent::StateChanged, "{\"state\":1}");
    try {
        if (Enqueue([this, value = std::move(normalized), networkInput, generation] {
            DoOpen(value, networkInput, generation);
        })) return FFFResult::Success;
    } catch (...) {
    }
    state_.store(FFF3FPState::Failed, std::memory_order_release);
    { std::lock_guard lock(snapshotMutex_); publishedSnapshot_.state = FFF3FPState::Failed; }
    // Failed open must return the route lease immediately: otherwise it stays
    // held until Close/teardown and other sessions cannot spend the budget.
    // Release is idempotent (Active()/Release() guard on the arbiter pointer).
    routeLease_.Release();
    ReportError(FFFResult::NativeFailure, "Could not queue the media open request.", "open", true);
    return FFFResult::NativeFailure;
}
FFFResult PlayerSession::Play() noexcept {
    // A LibRaw still has no timeline and no decoder: Play is a no-op, exactly
    // like the existing still-image path, but without entering the decode loop.
    if (rawStill_ != nullptr) return FFFResult::Success;
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Paused &&
        state != FFF3FPState::Ended) return FFFResult::InvalidState;
    Enqueue([this] {
        const auto current = state_.load();
        if (current == FFF3FPState::Ended) DoSeek(0);
        const bool resumeFromDeepPause = videoDecoderReleasedForPause_;
        const bool resumeFromSidecarPreview = demuxerNeedsResync_;
        if (!RestoreSoftwareVideoDecoderAfterPause()) {
            ReportError(FFFResult::NativeFailure,
                "Could not reopen the software video decoder after pause.", "play");
            return;
        }
        if ((resumeFromDeepPause || resumeFromSidecarPreview) &&
            DoSeek(snapshot_.position100ns, -1, false) != FFFResult::Success) {
            ReportError(FFFResult::NativeFailure,
                "Could not re-prime the timeline after the paused preview.", "play");
            return;
        }
        if (ResumeAudioRenderer() != FFFResult::Success) return;
        if (videoStream_ >= 0 && !staticImage_) playbackPreroll_ = true;
        ResetClock(snapshot_.position100ns);
        ApplyAudioPlaybackPause(true);
        progressWatchdog_.SetPaused(false, NowMs());
        progressWatchdog_.MarkPlaying();
        SetState(FFF3FPState::Playing, "play");
    });
    return FFFResult::Success;
}
FFFResult PlayerSession::Pause() noexcept {
    if (state_.load() != FFF3FPState::Playing) return FFFResult::InvalidState;
    Enqueue([this] {
        snapshot_.position100ns = ClockPosition();
        // A pause leaves the current texture on screen. Future decoded pictures are
        // pure residency until resume; keep only the next frame so resume is cheap
        // while an 8K 10-bit session stops holding several 50-100 MB pictures.
        TrimQueuedVideoForPause();
        // The visible queue is only half the residency. A single-route software
        // decoder also pins its DPB (8 frame threads × ~25 MB on 4K10), so release
        // that context once the queue is trimmed; resume reopens it locally and
        // re-primes the current GOP with a seek.
        ReleaseSoftwareVideoDecoderForPause();
        // PumpPlayback only runs in Playing, so while paused the audio borrow's 5 s expiry
        // is never reconciled (it would otherwise wait until the first tick after resume).
        // Settle any expired/drained borrow here, before the renderer suspends, so the
        // raised audio headroom ceiling is not left up across the pause.
        ReconcileAudioHeadroomBorrow();
        SuspendAudioRenderer(true);
        audioResumePendingAfterVideoFrame_ = false;
        progressWatchdog_.SetPaused(true, NowMs());
        SetState(FFF3FPState::Paused, "pause");
    });
    return FFFResult::Success;
}

FFFResult PlayerSession::DiscardAudioOutput() noexcept {
    const auto currentState = state_.load();
    if (currentState != FFF3FPState::Ready && currentState != FFF3FPState::Playing &&
        currentState != FFF3FPState::Paused && currentState != FFF3FPState::Ended)
        return FFFResult::InvalidState;

    struct Completion final {
        std::mutex mutex;
        std::condition_variable condition;
        bool finished = false;
        FFFResult result = FFFResult::NativeFailure;
    };

    auto completion = std::make_shared<Completion>();
    try {
        {
            std::lock_guard lock(mutex_);
            if (terminate_) return FFFResult::InvalidState;
            commands_.push_back([this, completion] {
                auto result = FFFResult::Success;
                try {
                    const auto state = state_.load();
                    if (state == FFF3FPState::Playing)
                        snapshot_.position100ns = ClockPosition();
                    if (audioRenderer_) {
                        audioRenderer_->Stop();
                        audioRenderer_.reset();
                    }
                    audioBlockedUntilVideoFrame_ = false;
                    audioUnblockVideoGeneration_ = 0;
                    audioResumePendingAfterVideoFrame_ = false;
                    audioRuntimeState_.ClearValues();
                    ResetClock(std::max<std::int64_t>(0, snapshot_.position100ns));
                    UpdateAudioDiagnostics();
                    if (state == FFF3FPState::Playing) SetState(FFF3FPState::Paused, "pause");
                    else PublishSnapshot();
                } catch (...) {
                    result = FFFResult::NativeFailure;
                }
                {
                    std::lock_guard completionLock(completion->mutex);
                    completion->result = result;
                    completion->finished = true;
                }
                completion->condition.notify_one();
            });
        }
        commandCondition_.notify_one();
        std::unique_lock completionLock(completion->mutex);
        if (!completion->condition.wait_for(completionLock, std::chrono::seconds(5),
            [&completion] { return completion->finished; })) {
            ReportError(FFFResult::NativeFailure,
                "Timed out while stopping the previous audio output.", "discard-audio");
            return FFFResult::NativeFailure;
        }
        if (completion->result != FFFResult::Success)
            ReportError(completion->result, "Could not stop the previous audio output.", "discard-audio");
        return completion->result;
    } catch (...) {
        ReportError(FFFResult::NativeFailure,
            "Could not queue the previous audio output for stopping.", "discard-audio");
        return FFFResult::NativeFailure;
    }
}
FFFResult PlayerSession::Stop() noexcept {
    const auto state = state_.load();
    if (state != FFF3FPState::Opening && state != FFF3FPState::Ready &&
        state != FFF3FPState::Playing && state != FFF3FPState::Paused &&
        state != FFF3FPState::Ended) return FFFResult::InvalidState;
    inputCancelGeneration_.fetch_add(1, std::memory_order_acq_rel);
    closeRequested_.store(true, std::memory_order_release);
    discCancel_.store(true, std::memory_order_release);
    // Abort the top-level reader from the caller thread too: the worker may be
    // blocked inside av_seek_frame/av_read_frame on the retained formatIo_ after
    // DoSeek already stopped the pump, so the queued DoClose cannot run to cancel
    // it. Abort is idempotent and ClearAbort runs when the next pump/seek starts.
    if (formatIo_) formatIo_->Abort();
    SharedFileInput::AbortNestedIo(this);
    return Enqueue([this] { DoClose(FFF3FPState::Idle); })
        ? FFFResult::Success : FFFResult::NativeFailure;
}
FFFResult PlayerSession::Close() noexcept {
    inputCancelGeneration_.fetch_add(1, std::memory_order_acq_rel);
    closeRequested_.store(true, std::memory_order_release);
    discCancel_.store(true, std::memory_order_release);
    // The worker may be inside a blocked HTTP/WebDAV read or a slow seek.
    // Abort the top-level reader and the registered nested readers from the
    // caller thread before queueing DoClose: the queued command cannot run until
    // that read returns, so without this a stalled origin keeps Close behind
    // its full receive timeout. AbortNestedIo takes the registry lock itself,
    // so this does not race with the worker installing or removing formatIo_.
    if (formatIo_) formatIo_->Abort();
    SharedFileInput::AbortNestedIo(this);
    return Enqueue([this] { DoClose(); }) ? FFFResult::Success : FFFResult::NativeFailure;
}
FFFResult PlayerSession::Seek(const std::int64_t value) noexcept {
    if (value < 0) return FFFResult::InvalidArgument;
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing && state != FFF3FPState::Paused && state != FFF3FPState::Ended) return FFFResult::InvalidState;
    if (!seekSupported_.load(std::memory_order_acquire)) return FFFResult::NotSupported;
    if (rawStill_ != nullptr) { Enqueue([this] { Emit(FFF3FPEvent::OperationCompleted, "{\"operation\":\"seek\",\"position100ns\":0}"); }); return FFFResult::Success; }
    {
        std::lock_guard lock(seekRequestMutex_);
        const auto activeTarget = activeSeekTarget100ns_.load(std::memory_order_acquire);
        if (coalescedSeekActive_.load(std::memory_order_acquire) && activeTarget == value) {
            if (SeekProfileEnabled())
                std::fprintf(stderr, "[seek-profile] coalesce dedup active target=%.3fms\n",
                    value / 10'000.0);
            return FFFResult::Success;
        }
        if (seekRequestPending_ && pendingSeekTarget100ns_ == value) {
            if (SeekProfileEnabled())
                std::fprintf(stderr, "[seek-profile] coalesce dedup pending target=%.3fms\n",
                    value / 10'000.0);
            return FFFResult::Success;
        }
        pendingSeekTarget100ns_ = value;
        pendingSeekGeneration_ = seekRequestGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
        seekRequestPending_ = true;
        if (seekPumpQueued_) {
            if (SeekProfileEnabled())
                std::fprintf(stderr,
                    "[seek-profile] coalesce replace target=%.3fms gen=%llu pending=1\n",
                    value / 10'000.0,
                    static_cast<unsigned long long>(pendingSeekGeneration_));
            return FFFResult::Success;
        }
        seekPumpQueued_ = true;
    }
    if (SeekProfileEnabled())
        std::fprintf(stderr, "[seek-profile] coalesce start target=%.3fms\n",
            value / 10'000.0);
    Enqueue([this] { RunSeekPump(); });
    return FFFResult::Success;
}

bool PlayerSession::CoalescedSeekSuperseded() const noexcept {
    if (!coalescedSeekActive_.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(seekRequestMutex_);
    return seekRequestPending_ &&
        pendingSeekTarget100ns_ != activeSeekTarget100ns_.load(std::memory_order_acquire);
}

void PlayerSession::RunSeekPump() noexcept {
    auto cancelForClose = [this] {
        {
            std::lock_guard lock(seekRequestMutex_);
            seekRequestPending_ = false;
            seekPumpQueued_ = false;
            coalescedSeekActive_.store(false, std::memory_order_release);
            activeSeekTarget100ns_.store(-1, std::memory_order_release);
        }
        cachedSeekPackets_.clear();
        cachedSeekPacketIndex_ = 0;
        seekTarget100ns_ = -1;
        seekTargetFrame_ = -1;
        keyframeSeekPending_ = false;
    };
    if (closeRequested_.load(std::memory_order_acquire)) {
        cancelForClose();
        return;
    }
    // This is the only queued "seek" command. Every Seek() call updates the
    // pending target instead of enqueueing another command; the worker always
    // takes the newest target and abandons work for a superseded one.
    while (!terminate_.load(std::memory_order_acquire) &&
        !closeRequested_.load(std::memory_order_acquire)) {
        std::int64_t target = 0;
        std::uint64_t generation = 0;
        {
            std::lock_guard lock(seekRequestMutex_);
            if (!seekRequestPending_) {
                seekPumpQueued_ = false;
                coalescedSeekActive_.store(false, std::memory_order_release);
                return;
            }
            target = pendingSeekTarget100ns_;
            generation = pendingSeekGeneration_;
            seekRequestPending_ = false;
        }
        activeSeekTarget100ns_.store(target, std::memory_order_release);
        coalescedSeekActive_.store(true, std::memory_order_release);
        const auto pumpStartTick = GetTickCount64();
        seekProfileStartTick_ = pumpStartTick;
        if (SeekProfileEnabled())
            std::fprintf(stderr,
                "[seek-profile] coalesce take target=%.3fms gen=%llu state=%u\n",
                target / 10'000.0, static_cast<unsigned long long>(generation),
                static_cast<unsigned>(state_.load()));
        // A slider drag emits several targets back-to-back. Give a short burst a
        // chance to settle before the expensive part: while new targets keep
        // arriving, only the pending value is updated, and no old pipeline is
        // touched. Capped so a continuous drag cannot starve pause/stop handling.
        if (networkInput_) {
            for (int settle = 0; settle < 4; ++settle) {
                Sleep(6);
                std::lock_guard lock(seekRequestMutex_);
                if (!seekRequestPending_) break;
                target = pendingSeekTarget100ns_;
                generation = pendingSeekGeneration_;
                seekRequestPending_ = false;
                activeSeekTarget100ns_.store(target, std::memory_order_release);
            }
        }
        if (closeRequested_.load(std::memory_order_acquire)) {
            cancelForClose();
            return;
        }
        // DoSeek clears the old video queue, flushes both decoders and installs
        // target; if a newer request arrives during DoSeek, the decode pass below
        // is skipped and the loop immediately installs the newer target.
        {
            // A newer target already queued while this one was being set up: drop
            // it before touching the old pipeline, otherwise a slider drag would
            // still pay one reopen per intermediate position.
            std::lock_guard lock(seekRequestMutex_);
            if (seekRequestPending_) {
                if (SeekProfileEnabled())
                    std::fprintf(stderr,
                        "[seek-profile] coalesce skip-before-open gen=%llu\n",
                        static_cast<unsigned long long>(generation));
                continue;
            }
        }
        const auto seeked = DoSeek(target, -1, true, true);
        if (closeRequested_.load(std::memory_order_acquire)) {
            cancelForClose();
            return;
        }
        if (seeked != FFFResult::Success) {
            bool hasPending = false;
            {
                std::lock_guard lock(seekRequestMutex_);
                hasPending = seekRequestPending_;
                if (!hasPending) {
                    seekPumpQueued_ = false;
                    coalescedSeekActive_.store(false, std::memory_order_release);
                }
            }
            if (hasPending) continue;
            seekProfileStartTick_ = 0;
            return;
        }
        if (state_.load() != FFF3FPState::Playing && rawStill_ == nullptr)
            DecodeUntilSeekTarget();
        if (state_.load() == FFF3FPState::Failed) return;
        if (CoalescedSeekSuperseded()) {
            std::int64_t nextTarget = -1;
            {
                std::lock_guard lock(seekRequestMutex_);
                nextTarget = pendingSeekTarget100ns_;
            }
            if (SeekProfileEnabled())
                std::fprintf(stderr,
                    "[seek-profile] coalesce drop gen=%llu next=%.3fms\n",
                    static_cast<unsigned long long>(generation),
                    nextTarget / 10'000.0);
            continue;
        }
        {
            std::lock_guard lock(seekRequestMutex_);
            if (seekRequestPending_) continue;
            seekPumpQueued_ = false;
            coalescedSeekActive_.store(false, std::memory_order_release);
        }
        if (SeekProfileEnabled())
            std::fprintf(stderr,
                "[seek-profile] coalesce done target=%.3fms gen=%llu total=%.2fms\n",
                target / 10'000.0, static_cast<unsigned long long>(generation),
                static_cast<double>(GetTickCount64() - pumpStartTick));
        seekProfileStartTick_ = 0;
        if (state_.load() != FFF3FPState::Playing &&
            (seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 || keyframeSeekPending_ ||
             seekTargetUnresolved_)) {
            ReportError(FFFResult::FfmpegFailure,
                "Seek did not reach its target before EOF.", "seek", false);
            return;
        }
        Emit(FFF3FPEvent::OperationCompleted,
            "{\"operation\":\"seek\",\"position100ns\":" +
            std::to_string(snapshot_.position100ns) + "}");
        return;
    }
    {
        std::lock_guard lock(seekRequestMutex_);
        seekPumpQueued_ = false;
        coalescedSeekActive_.store(false, std::memory_order_release);
    }
}
FFFResult PlayerSession::SeekKeyframe(const std::int64_t value) noexcept {
    if (value < 0) return FFFResult::InvalidArgument;
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused && state != FFF3FPState::Ended) return FFFResult::InvalidState;
    if (!seekSupported_.load(std::memory_order_acquire)) return FFFResult::NotSupported;
    Enqueue([this, value] {
        // Pause may release the software decoder; DoSeek restores it. Do not
        // decide "no video" from a temporarily null decoder, or a keyframe seek
        // silently degrades to an exact time seek with no decoded picture.
        const auto hasVideo = videoStream_ >= 0;
        if (hasVideo && format_ != nullptr && videoStream_ >= 0 &&
            format_->streams[videoStream_] != nullptr &&
            GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0)) {
            auto* stream = format_->streams[videoStream_];
            const auto idx = av_index_search_timestamp(stream, value, AVSEEK_FLAG_BACKWARD);
            const auto* entry = idx >= 0 ? avformat_index_get_entry(stream, idx) : nullptr;
            std::fwprintf(stderr,
                L"[seek] keyframe index count=%d idx=%d pos=%lld ts=%lld flags=0x%x\n",
                avformat_index_get_entries_count(stream), idx,
                entry != nullptr ? static_cast<long long>(entry->pos) : -1LL,
                entry != nullptr ? static_cast<long long>(entry->timestamp) : -1LL,
                entry != nullptr ? entry->flags : 0);
        }
        if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
            std::fwprintf(stderr, L"[seek] keyframe request hasVideo=%d stream=%d decoder=%p state=%d\n",
                hasVideo ? 1 : 0, videoStream_, static_cast<void*>(videoDecoder_),
                static_cast<int>(state_.load()));
        // A paused preview can consume the keyframe packet itself. This is the
        // only path that avoids asking the demuxer to rebuild its cluster state
        // from a remote index; exact playback seeks never enter it.
        if (hasVideo && state_.load() != FFF3FPState::Playing &&
            TryDirectKeyframePreview(value)) {
            Emit(FFF3FPEvent::OperationCompleted,
                "{\"operation\":\"seek-keyframe\",\"position100ns\":" +
                std::to_string(snapshot_.position100ns) + "}");
            return;
        }
        const auto seeked = DoSeek(value, -1, !hasVideo, true, true);
        if (seeked != FFFResult::Success) return;
        if (hasVideo && state_.load() != FFF3FPState::Playing)
            DecodeUntilSeekTarget();
        if (state_.load() == FFF3FPState::Failed) return;
        if (hasVideo && state_.load() != FFF3FPState::Playing &&
            (keyframeSeekPending_ || seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 ||
             seekTargetUnresolved_)) {
            // Do not turn an unresolved keyframe landing into a completed seek.
            ReportError(FFFResult::FfmpegFailure,
                "Keyframe seek did not produce a keyframe before EOF.", "seek", false);
            return;
        }
        Emit(FFF3FPEvent::OperationCompleted, "{\"operation\":\"seek-keyframe\",\"position100ns\":" +
            std::to_string(snapshot_.position100ns) + "}");
    });
    return FFFResult::Success;
}
FFFResult PlayerSession::SeekFrame(const std::int64_t value) noexcept {
    if (DiscStatus() != "{}") return FFFResult::NotSupported;
    if (value < 0) return FFFResult::InvalidArgument;
    const auto state = state_.load();
    { std::lock_guard lock(snapshotMutex_); if ((state != FFF3FPState::Ready && state != FFF3FPState::Playing && state != FFF3FPState::Paused && state != FFF3FPState::Ended) || publishedSnapshot_.selectedVideoStream < 0) return FFFResult::InvalidState; }
    if (!seekSupported_.load(std::memory_order_acquire)) return FFFResult::NotSupported;
    if (rawStill_ != nullptr) {
        Enqueue([this] {
            Emit(FFF3FPEvent::OperationCompleted,
                "{\"operation\":\"seek-frame\",\"frame\":0}");
        });
        return FFFResult::Success;
    }
    Enqueue([this, value] {
        const auto end = framePtsIndexBase_ + static_cast<std::int64_t>(framePtsIndex_.size());
        if (value >= framePtsIndexBase_ && value < end) {
            const auto seeked = DoSeek(StreamTimestampPosition100ns(format_, videoStream_,
                framePtsIndex_[static_cast<std::size_t>(value - framePtsIndexBase_)]), value, true, true);
            if (seeked != FFFResult::Success) return;
        } else {
            // Preserve exact frame navigation outside the bounded index window.
            // Rebuild the sparse rolling index from the stream start while decoding.
            framePtsIndex_.clear(); framePtsIndexBase_ = 0; rebuildingFrameIndex_ = true;
            seekIndexKeyframePts_ = AV_NOPTS_VALUE; rebuildPacketIndex_ = false;
            const auto seeked = DoSeek(0, value, true, true);
            if (seeked != FFFResult::Success) return;
            // DoSeek stores targetFrame-1 so a normal exact frame seek can
            // resume at the requested ordinal. A rebuild must count from zero
            // while decoding the stream prefix toward that ordinal.
            snapshot_.frameIndex = -1;
            PublishSnapshot();
        }
        if (state_.load() != FFF3FPState::Playing) DecodeUntilSeekTarget();
        if (state_.load() == FFF3FPState::Failed) return;
        if (state_.load() != FFF3FPState::Playing &&
            (seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 || keyframeSeekPending_ ||
             seekTargetUnresolved_)) {
            ReportError(FFFResult::FfmpegFailure,
                "Seek did not reach the requested frame before EOF.", "seek", false);
            return;
        }
        Emit(FFF3FPEvent::OperationCompleted, "{\"operation\":\"seek-frame\",\"frame\":" +
            std::to_string(snapshot_.frameIndex) + "}");
    });
    return FFFResult::Success;
}
FFFResult PlayerSession::StepFrame(const std::int32_t direction) noexcept {
    if (DiscStatus() != "{}") return FFFResult::NotSupported;
    if (direction != -1 && direction != 1) return FFFResult::InvalidArgument;
    const auto state = state_.load();
    {
        std::lock_guard lock(snapshotMutex_);
        if ((state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
            state != FFF3FPState::Paused && state != FFF3FPState::Ended) ||
            publishedSnapshot_.selectedVideoStream < 0) return FFFResult::InvalidState;
    }
    return ScheduleStep(StepOperation::Frame, direction);
}

FFFResult PlayerSession::ScheduleStep(const StepOperation operation,
    const std::int32_t direction) noexcept {
    try {
        {
            std::lock_guard lock(mutex_);
            if (terminate_) return FFFResult::InvalidState;
            pendingStepOperation_ = operation;
            pendingStepDirection_ = direction;
            if (stepScheduled_) {
                stepRepeatRequested_ = true;
                return FFFResult::Success;
            }
            stepScheduled_ = true;
            stepRepeatRequested_ = false;
            commands_.push_back([this] { ProcessStep(); });
        }
        commandCondition_.notify_one();
    } catch (...) {
        {
            std::lock_guard lock(mutex_);
            stepScheduled_ = false;
            stepRepeatRequested_ = false;
        }
        ReportError(FFFResult::NativeFailure, "Could not queue media stepping.", "step");
        return FFFResult::NativeFailure;
    }
    return FFFResult::Success;
}

void PlayerSession::ProcessStep() noexcept {
    StepOperation operation = StepOperation::Frame;
    std::int32_t direction = 0;
    {
        std::lock_guard lock(mutex_);
        operation = pendingStepOperation_;
        direction = pendingStepDirection_;
        stepRepeatRequested_ = false;
    }
    try {
        if (operation == StepOperation::Frame) DoStepFrame(direction);
        else DoStepKeyframe(direction);
    } catch (...) {
        ReportError(FFFResult::NativeFailure, "An unhandled media-step exception occurred.", "step");
    }

    try {
        std::lock_guard lock(mutex_);
        if (!terminate_ && stepRepeatRequested_) {
            stepRepeatRequested_ = false;
            commands_.push_back([this] { ProcessStep(); });
        } else {
            stepScheduled_ = false;
        }
    } catch (...) {
        {
            std::lock_guard lock(mutex_);
            stepScheduled_ = false;
            stepRepeatRequested_ = false;
        }
        ReportError(FFFResult::NativeFailure, "Could not queue the trailing media step.", "step");
    }
    commandCondition_.notify_one();
}

void PlayerSession::DoStepFrame(const std::int32_t direction) {
    if (format_ == nullptr || videoStream_ < 0 || videoDecoder_ == nullptr) return;
    SuspendAudioRenderer(true);
    auto* stream = format_->streams[videoStream_];
    const auto originalPosition = snapshot_.position100ns;
    auto currentPts = snapshot_.framePts;
    if (currentPts == AV_NOPTS_VALUE) {
        currentPts = av_rescale_q(originalPosition + TimelineOrigin100ns(format_),
            AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base);
    }

    // Repeated key messages at the media boundary must not trigger an expensive
    // seek/decode cycle for the same first frame.
    if ((direction < 0 && originalPosition <= 0) ||
        (direction > 0 && snapshot_.duration100ns > 0 &&
            originalPosition >= snapshot_.duration100ns)) {
        SetState(FFF3FPState::Paused, "step-frame");
        Emit(FFF3FPEvent::OperationCompleted,
            "{\"operation\":\"step-frame\",\"direction\":" +
            std::to_string(direction) + ",\"position100ns\":" +
            std::to_string(originalPosition) + ",\"boundary\":true}");
        return;
    }

    std::int64_t targetPosition = 0;
    auto targetPts = AV_NOPTS_VALUE;
    if (direction < 0) {
        auto previous = std::lower_bound(framePtsIndex_.begin(), framePtsIndex_.end(), currentPts);
        if (previous != framePtsIndex_.begin()) targetPts = *--previous;
    } else {
        const auto next = std::upper_bound(framePtsIndex_.begin(), framePtsIndex_.end(), currentPts);
        if (next != framePtsIndex_.end()) targetPts = *next;
    }

    if (targetPts != AV_NOPTS_VALUE) {
        targetPosition = StreamTimestampPosition100ns(format_, videoStream_, targetPts);
    } else {
        auto frameQuantum = lastVideoFrameDuration100ns_;
        if (frameQuantum <= 0) {
            const auto frameRate = av_guess_frame_rate(format_, stream, nullptr);
            if (frameRate.num > 0 && frameRate.den > 0) {
                frameQuantum = av_rescale_q(1, av_inv_q(frameRate),
                    AVRational{1, static_cast<int>(TicksPerSecond)});
            }
        }
        if (frameQuantum <= 0) {
            frameQuantum = av_rescale_q(1, stream->time_base,
                AVRational{1, static_cast<int>(TicksPerSecond)});
        }
        frameQuantum = std::max<std::int64_t>(1, frameQuantum);
        targetPosition = originalPosition + direction * frameQuantum;
    }
    // An unknown duration is not an upper bound. Loop-aware image demuxers publish
    // duration100ns == 0 on purpose (see the IsLoopAwareImageDemuxer branch in DoOpen),
    // and clamping to it pinned every forward step back onto frame 0. DoSeek() right
    // below already treats a non-positive duration as "no upper bound".
    const auto stepUpperBound = snapshot_.duration100ns > 0 ? snapshot_.duration100ns : targetPosition;
    targetPosition = std::max<std::int64_t>(0, std::min(targetPosition, stepUpperBound));
    DoSeek(targetPosition);
    DecodeUntilSeekTarget();
    if (state_.load() == FFF3FPState::Failed) return;

    // Rounding a VFR timestamp to 100 ns can select the original frame again.
    // The first decode has populated the local PTS index, so retry its strict
    // predecessor without making the user press the key a second time.
    if (direction < 0 && snapshot_.framePts != AV_NOPTS_VALUE && snapshot_.framePts >= currentPts) {
        auto previous = std::lower_bound(framePtsIndex_.begin(), framePtsIndex_.end(), currentPts);
        if (previous != framePtsIndex_.begin()) {
            const auto strictPreviousPts = *--previous;
            const auto strictPreviousPosition = std::max<std::int64_t>(0,
                StreamTimestampPosition100ns(format_, videoStream_, strictPreviousPts));
            DoSeek(strictPreviousPosition);
            DecodeUntilSeekTarget();
            if (state_.load() == FFF3FPState::Failed) return;
        }
    }

    SetState(FFF3FPState::Paused, "step-frame");
    Emit(FFF3FPEvent::OperationCompleted,
        "{\"operation\":\"step-frame\",\"direction\":" +
        std::to_string(direction) + ",\"position100ns\":" +
        std::to_string(snapshot_.position100ns) + "}");
}

FFFResult PlayerSession::StepKeyframe(const std::int32_t direction) noexcept {
    if (DiscStatus() != "{}") return FFFResult::NotSupported;
    if (direction != -1 && direction != 1) return FFFResult::InvalidArgument;
    const auto state = state_.load();
    {
        std::lock_guard lock(snapshotMutex_);
        if ((state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
            state != FFF3FPState::Paused && state != FFF3FPState::Ended) ||
            publishedSnapshot_.selectedVideoStream < 0) return FFFResult::InvalidState;
    }
    return ScheduleStep(StepOperation::Keyframe, direction);
}

void PlayerSession::DoStepKeyframe(const std::int32_t direction) {
    StopSoftwareVideoDecode();
    if (format_ == nullptr || videoStream_ < 0 || videoDecoder_ == nullptr) return;
    SuspendAudioRenderer(true);
    if ((direction < 0 && snapshot_.position100ns <= 0) ||
        (direction > 0 && snapshot_.duration100ns > 0 &&
            snapshot_.position100ns >= snapshot_.duration100ns)) {
        SetState(FFF3FPState::Paused, "step-keyframe");
        Emit(FFF3FPEvent::OperationCompleted,
            "{\"operation\":\"step-keyframe\",\"direction\":" +
            std::to_string(direction) + ",\"position100ns\":" +
            std::to_string(snapshot_.position100ns) + ",\"boundary\":true}");
        return;
    }

    auto* stream = format_->streams[videoStream_];
    auto currentTimestamp = snapshot_.framePts;
    if (currentTimestamp == AV_NOPTS_VALUE) {
        currentTimestamp = av_rescale_q(snapshot_.position100ns + TimelineOrigin100ns(format_),
            AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base);
    }
    // —— C-STEP-KEYFRAME-FRAGMENTED@1 分派（fragmentedMp4_ 只在这个块里生效）——
    // K2：fragmented 且扫描表非空 → 用后台扫描表选目标 fragment。CopyTable 随时返回
    // 前缀快照（部分表容忍）：按 K2 语义"表前缀内无满足项"是正常情况，直接走边界
    // 分支收尾，不等待扫描完成（无阻塞 join）、不把部分表当全量真值。
    // current 与 entry 时间同轴：两侧都用 StreamTimestampPosition100ns 公式
    // （av_rescale_q + TimelineOrigin100ns 已减）换算到 100ns 播放时间轴，
    // 与 snapshot_.position100ns 同一坐标系，直接比较，不再换算。
    if (fragmentedMp4_ && fragmentScanner_ != nullptr) {
        std::vector<Fmp4FragmentEntry> fragments;
        bool tableUsable = false;
        try { tableUsable = fragmentScanner_->CopyTable(fragments) > 0; }
        catch (...) { tableUsable = false; }   // 表快照分配失败 → 按 K1 回退现有逻辑
        if (tableUsable) {
            const auto current100ns = StreamTimestampPosition100ns(
                format_, videoStream_, currentTimestamp);
            const Fmp4FragmentEntry* target = nullptr;
            bool tableHasKeyframe = false;
            if (current100ns != AV_NOPTS_VALUE) {
                for (const auto& fragment : fragments) {
                    if (!fragment.hasKeyframe) continue;
                    tableHasKeyframe = true;
                    if (direction < 0) {
                        // 向后：满足 startDecodeTime100ns < current 的最大 hasKeyframe entry。
                        if (fragment.startDecodeTime100ns < current100ns &&
                            (target == nullptr ||
                                fragment.startDecodeTime100ns > target->startDecodeTime100ns))
                            target = &fragment;
                    } else {
                        // 向前：满足 startDecodeTime100ns > current 的最小 hasKeyframe entry。
                        if (fragment.startDecodeTime100ns > current100ns &&
                            (target == nullptr ||
                                fragment.startDecodeTime100ns < target->startDecodeTime100ns))
                            target = &fragment;
                    }
                }
            }
            if (target != nullptr) {
                // 命中目标：DoSeek 经 C-SEEK-FRAGMENTED@1 分派——目标在已解析前缀内
                // 走 F2 av_seek_frame，越过前缀走 F3 顺序预滚。
                if (DoSeek(target->startDecodeTime100ns, -1, false) != FFFResult::Success) {
                    // DoSeek 失败（如预滚未命中走 B2 还原后报 FfmpegFailure）：按现有
                    // 失败语义收尾——不发 OperationCompleted，状态 Paused。
                    SetState(FFF3FPState::Paused, "step-keyframe");
                    return;
                }
                DecodeUntilSeekTarget();
                if (state_.load() == FFF3FPState::Failed) return;
                SetState(FFF3FPState::Paused, "step-keyframe");
                Emit(FFF3FPEvent::OperationCompleted,
                    "{\"operation\":\"step-keyframe\",\"direction\":" +
                    std::to_string(direction) + ",\"position100ns\":" +
                    std::to_string(snapshot_.position100ns) + "}");
                return;
            }
            if (tableHasKeyframe) {
                // 表非空且有 hasKeyframe entry、但没有满足方向条件的 entry（向后：
                // 已扫前缀内退无可退；向前：无更晚关键帧 fragment）→ 与现有边界分支
                // 同语义（R4.3），事件协议逐字一致（boundary:true）。
                SetState(FFF3FPState::Paused, "step-keyframe");
                Emit(FFF3FPEvent::OperationCompleted,
                    "{\"operation\":\"step-keyframe\",\"direction\":" +
                    std::to_string(direction) + ",\"position100ns\":" +
                    std::to_string(snapshot_.position100ns) + ",\"boundary\":true}");
                return;
            }
            // K3：表非空但无任何 hasKeyframe entry（病态文件）→ 回退 K1 现有逻辑。
        }
        // K1：非 fragmented 或 CopyTable 为空表 → 现有逻辑原样（R4.2）。
    }

    const auto searchTimestamp = currentTimestamp + direction;
    const auto flags = direction < 0 ? AVSEEK_FLAG_BACKWARD : 0;
    const auto entryIndex = av_index_search_timestamp(stream, searchTimestamp, flags);
    const auto* entry = entryIndex >= 0 ? avformat_index_get_entry(stream, entryIndex) : nullptr;

    // F-C keyframe stepping (C-K1-STEP@2, direction a): the FFmpeg 8 runtime's
    // av_index_search_timestamp is keyframe-aware ("only keyframes otherwise"
    // unless AVSEEK_FLAG_ANY is passed), so the hit entry is already a keyframe
    // entry. DoSeek's internal av_seek_frame BACKWARD keyframe alignment always
    // lands one keyframe earlier (measured invariant): a +1 step handed the hit
    // entry directly would stay on the current GOP head, so +1 selects the NEXT
    // keyframe entry after the hit one and the fixed one-keyframe pull lands
    // exactly on the expected next keyframe. A -1 step keeps its pre-fix chain
    // verbatim - the hit "previous keyframe" entry pulled one further back is
    // precisely the expected previous-keyframe landing (probe baseline:
    // audio_test 95.05s / noaudio_test 95.00s). The DoSeek call shape (-1, false)
    // is unchanged.
    if (entry != nullptr) {
        if (direction < 0) {
            // -1: pre-fix behaviour verbatim (C-K1-STEP@2 §2, zero change).
            const auto targetPosition = std::max<std::int64_t>(0,
                StreamTimestampPosition100ns(format_, videoStream_, entry->timestamp));
            DoSeek(targetPosition, -1, false);
        } else {
            // +1 (C-K1-STEP@2 §1): first keyframe entry strictly after the hit
            // entry; none left → boundary (the hit entry is the last keyframe).
            const auto entryCount = avformat_index_get_entries_count(stream);
            int nextKeyframeIndex = -1;
            for (int i = entryIndex + 1; i < entryCount; ++i) {
                const auto* candidate = avformat_index_get_entry(stream, i);
                if (candidate != nullptr && (candidate->flags & AVINDEX_KEYFRAME) != 0) {
                    nextKeyframeIndex = i;
                    break;
                }
            }
            if (nextKeyframeIndex >= 0) {
                const auto* nextKeyframeEntry =
                    avformat_index_get_entry(stream, nextKeyframeIndex);
                const auto targetPosition = std::max<std::int64_t>(0,
                    StreamTimestampPosition100ns(format_, videoStream_,
                        nextKeyframeEntry->timestamp));
                DoSeek(targetPosition, -1, false);
            } else {
                // The hit entry is the last keyframe in the index → boundary: stay
                // where we are, same semantics as the K2 tableHasKeyframe branch
                // above (SetState + boundary:true event, position untouched).
                SetState(FFF3FPState::Paused, "step-keyframe");
                Emit(FFF3FPEvent::OperationCompleted,
                    "{\"operation\":\"step-keyframe\",\"direction\":" +
                    std::to_string(direction) + ",\"position100ns\":" +
                    std::to_string(snapshot_.position100ns) + ",\"boundary\":true}");
                return;
            }
        }
    } else {
        if (av_seek_frame(format_, videoStream_, searchTimestamp, flags) < 0) {
            SetState(FFF3FPState::Paused, "step-keyframe");
            return;
        }
        ClearVideoQueue();
        if (videoDecodeFrame_ != nullptr) av_frame_unref(videoDecodeFrame_);
        if (videoTransferFrame_ != nullptr) av_frame_unref(videoTransferFrame_);
        avcodec_flush_buffers(videoDecoder_);
        if (audioDecoder_) FlushDecoderContext(audioDecoder_);
        hardwareKeyframeGate_ = videoStream_ >= 0 && snapshot_.decodeMode == FFF3FPDecodeMode::Gpu;
        hardwareKeyframeGatePackets_ = 0;
        hardwarePacketErrorStreak_ = 0;
        hardwareDecoderRecoveryAttempts_ = 0;
        hardwarePacketErrorWindowStartMs_ = 0;
        seekTarget100ns_ = -1;
        seekTargetFrame_ = -1;
        keyframeSeekPending_ = true;
        draining_ = false;
        demuxEnded_ = audioDecoderDrained_ = externalAudioDrained_ = audioClockFinished_ = false;
        // 只清内容周期，不清帧率散布：DoStepKeyframe 是同一个文件里的单帧步进，而
        // "恒定/可变"是这个文件的属性，步进一次就把判词退回"还没测出来"是错的。
        // 散布只在媒体身份变化处清（DoOpen / DoClose）。
        lastVideoFrameDuration100ns_ = 0;
        snapshot_.frameIndex = -1;
        PublishSnapshot();
    }
    DecodeUntilSeekTarget();
    if (state_.load() == FFF3FPState::Failed) return;
    SetState(FFF3FPState::Paused, "step-keyframe");
    Emit(FFF3FPEvent::OperationCompleted,
        "{\"operation\":\"step-keyframe\",\"direction\":" +
        std::to_string(direction) + ",\"position100ns\":" +
        std::to_string(snapshot_.position100ns) + "}");
}
FFFResult PlayerSession::SelectVideoStream(const std::int32_t index) noexcept { const auto state = state_.load(); if (state != FFF3FPState::Ready && state != FFF3FPState::Playing && state != FFF3FPState::Paused && state != FFF3FPState::Ended) return FFFResult::InvalidState; Enqueue([this, index] { DoSelectStream(index, true); }); return FFFResult::Success; }
FFFResult PlayerSession::SelectAudioStream(const std::int32_t index) noexcept { const auto state = state_.load(); if (state != FFF3FPState::Ready && state != FFF3FPState::Playing && state != FFF3FPState::Paused && state != FFF3FPState::Ended) return FFFResult::InvalidState; Enqueue([this, index] { DoSelectStream(index, false); }); return FFFResult::Success; }

FFFResult PlayerSession::LoadExternalAudio(const char* path, const std::int32_t index, const std::int64_t offset) noexcept {
    if (DiscStatus() != "{}") return FFFResult::NotSupported;
    const auto state = state_.load(); if (state != FFF3FPState::Ready && state != FFF3FPState::Playing && state != FFF3FPState::Paused && state != FFF3FPState::Ended) return FFFResult::InvalidState;
    std::string normalized, error; if (!NormalizeLocalPath(path, normalized, error)) return FFFResult::InvalidArgument;
    Enqueue([this, value = std::move(normalized), index, offset] { DoLoadExternalAudio(value, index, offset); }); return FFFResult::Success;
}
FFFResult PlayerSession::ClearExternalAudio() noexcept {
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused && state != FFF3FPState::Ended)
        return FFFResult::InvalidState;
    Enqueue([this] {
        const auto position = state_.load() == FFF3FPState::Playing
            ? ClockPosition() : snapshot_.position100ns;
        if (externalAudioDecoder_) FreeDecoderContext(&externalAudioDecoder_);
        CloseFormat(&externalFormat_, externalFormatIo_);
        externalAudioStream_ = -1;
        externalAudioPath_.clear();
        // The offset has to go with the track it belongs to; DoClose resets both, and
        // leaving the snapshot carrying a stale offset makes the host report a delay
        // that no longer applies to any stream.
        externalAudioOffset100ns_ = 0;
        snapshot_.externalAudioOffset100ns = 0;
        snapshot_.isExternalAudio = 0;
        // Main-container audio packets were intentionally skipped while the
        // external track was active. A full seek is required to put demux,
        // video, audio and the resampler back on one timeline.
        DoSeek(position);
        Emit(FFF3FPEvent::OperationCompleted, "{\"operation\":\"clear-external-audio\"}");
    });
    return FFFResult::Success;
}
FFFResult PlayerSession::SetExternalAudioOffset(const std::int64_t offset) noexcept {
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused && state != FFF3FPState::Ended) return FFFResult::InvalidState;
    Enqueue([this, offset] {
        // Capture the current media position before changing the mapping of
        // external samples or resetting the renderer, just like SetAudioDelay.
        const auto position = state_.load() == FFF3FPState::Playing
            ? ClockPosition() : snapshot_.position100ns;
        externalAudioOffset100ns_ = offset;
        snapshot_.externalAudioOffset100ns = offset;
        if (externalFormat_) DoSeek(position);
        else PublishSnapshot();
    });
    return FFFResult::Success;
}

FFFResult PlayerSession::SetVideoRenderBackend(const std::uint32_t backend) noexcept {
    if (backend > 1) return FFFResult::InvalidArgument;
    if (state_.load() != FFF3FPState::Idle) return FFFResult::InvalidState;
    videoRenderer_.SetRenderBackend(backend);
    return FFFResult::Success;
}

FFFResult PlayerSession::SetAudioDelay(const std::int64_t delay) noexcept {
    // ±10 minutes: larger values are almost certainly caller bugs, and the
    // renderer's silence-insertion alignment was never designed for wider gaps.
    if (delay < -6000000000LL || delay > 6000000000LL) return FFFResult::InvalidArgument;
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused && state != FFF3FPState::Ended) return FFFResult::InvalidState;
    Enqueue([this, delay] {
        // The published/session snapshot is not advanced on every audio-only
        // playback tick. Read the live renderer clock before resetting it, or a
        // delay change during audio-only playback can seek back to the last stale
        // snapshot (often near the beginning of the file).
        const auto position = state_.load() == FFF3FPState::Playing
            ? ClockPosition() : snapshot_.position100ns;
        audioDelay100ns_ = delay;
        snapshot_.position100ns = position;
        snapshot_.audioDelay100ns = delay;
        // Frames already queued carry positions computed with the old delay, so re-seek:
        // that flushes them and re-demuxes from the current position -- the same repair
        // SetExternalAudioOffset makes when an external track owns the audio, except that
        // here it is unconditional because there is always an internal timeline to move.
        // This is the only writer of the member and DoClose never touches it,
        // which is what the header's "survives Close/Open" claim rests on.
        DoSeek(position);
    });
    return FFFResult::Success;
}
FFFResult PlayerSession::SetLicensedSpatialModulePath(const char* const pathUtf8) noexcept {
    if (pathUtf8 == nullptr) return FFFResult::InvalidArgument;
    try {
        std::lock_guard lock(licensedSpatialPathMutex_);
        licensedSpatialModulePath_ = pathUtf8;
        return FFFResult::Success;
    } catch (...) {
        return FFFResult::NativeFailure;
    }
}

FFFResult PlayerSession::GetSpatialElementCount(std::uint32_t* const count) noexcept {
    if (count == nullptr) return FFFResult::InvalidArgument;
    std::lock_guard lock(spatialElementMutex_);
    *count = static_cast<std::uint32_t>(spatialElementsCache_.size());
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialElementInfo(const std::uint32_t index,
    FFF3FPSpatialElementInfo* const info) noexcept {
    if (info == nullptr) return FFFResult::InvalidArgument;
    std::lock_guard lock(spatialElementMutex_);
    if (index >= spatialElementsCache_.size()) return FFFResult::NotFound;
    const auto& element = spatialElementsCache_[index];
    *info = {};
    info->size = sizeof(*info);
    info->version = FFF3FP_SPATIAL_API_VERSION;
    info->id = element.id;
    info->type = element.type;
    info->channels = element.channels;
    info->minGainDb = element.minGainDb;
    info->maxGainDb = element.maxGainDb;
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialScene(FFF3FPSpatialScene* const scene) noexcept {
    if (scene == nullptr) return FFFResult::InvalidArgument;
    if (scene->size != 0 && scene->size < sizeof(FFF3FPSpatialScene))
        return FFFResult::InvalidArgument;

    FFF3FPSpatialScene out{};
    out.size = sizeof(out);
    out.version = FFF3FP_SPATIAL_API_VERSION;

    // An engaged burst lane owns the endpoint and has no rendered scene. Do not
    // leave the host looking at the previous track's native bridge snapshot.
    if (ptLane_.Engaged()) {
        out.route = FFF3FPSpatialRoute::ModulePassthrough;
        *scene = out;
        return FFFResult::Success;
    }

    // The unified engine owns the live native scene. Prefer its snapshot over
    // the old metadata caches so the host stage shows what is actually being
    // rendered (bed/object/HOA), not just what the demuxer enumerated.
    if (spatialAudioBridge_ != nullptr) {
        const auto snapshot = spatialAudioBridge_->Snapshot();
        if (!snapshot.elements.empty()) {
            switch (snapshot.route) {
                case FFFPlayer::Spatial::Route::ModuleInput:
                case FFFPlayer::Spatial::Route::ModulePreSpatialized:
                    out.route = FFF3FPSpatialRoute::ModuleLicensed;
                    break;
                case FFFPlayer::Spatial::Route::Passthrough:
                    out.route = FFF3FPSpatialRoute::ModulePassthrough;
                    break;
                case FFFPlayer::Spatial::Route::Locked:
                    out.route = FFF3FPSpatialRoute::Locked;
                    break;
                default:
                    out.route = FFF3FPSpatialRoute::KernelNative;
                    break;
            }
            out.headTracking = snapshot.capabilities.headTracking ? 1u : 0u;
            for (const auto& element : snapshot.elements) {
                if (out.sourceCount >= FFF3FP_SPATIAL_MAX_SOURCES) break;
                auto& source = out.sources[out.sourceCount++];
                source.size = sizeof(source);
                source.version = FFF3FP_SPATIAL_API_VERSION;
                source.id = element.id;
                switch (element.type) {
                    case FFFPlayer::Spatial::ElementType::Object:
                        source.type = FFF3FPSpatialSourceType::Object;
                        break;
                    case FFFPlayer::Spatial::ElementType::Hoa:
                        source.type = FFF3FPSpatialSourceType::Hoa;
                        break;
                    case FFFPlayer::Spatial::ElementType::Binaural:
                        source.type = FFF3FPSpatialSourceType::Aux;
                        break;
                    default:
                        source.type = FFF3FPSpatialSourceType::Bed;
                        break;
                }
                source.channelCount = element.channels;
                switch (element.layout) {
                    case FFFPlayer::Spatial::LayoutId::Mono:
                        source.layout = FFF3FPSpatialChannelLayout::Mono;
                        break;
                    case FFFPlayer::Spatial::LayoutId::Stereo:
                        source.layout = FFF3FPSpatialChannelLayout::Stereo;
                        break;
                    case FFFPlayer::Spatial::LayoutId::Layout5_1:
                        source.layout = FFF3FPSpatialChannelLayout::Surround51;
                        break;
                    case FFFPlayer::Spatial::LayoutId::Layout7_1:
                        source.layout = FFF3FPSpatialChannelLayout::Surround71;
                        break;
                    case FFFPlayer::Spatial::LayoutId::Layout5_1_4:
                    case FFFPlayer::Spatial::LayoutId::Layout7_1_2:
                    case FFFPlayer::Spatial::LayoutId::Layout7_1_4:
                    case FFFPlayer::Spatial::LayoutId::Layout9_1_6:
                        source.layout = FFF3FPSpatialChannelLayout::Immersive714;
                        break;
                    default:
                        source.layout = FFF3FPSpatialChannelLayout::Unknown;
                        break;
                }
                source.position[0] = element.position.x;
                source.position[1] = element.position.y;
                source.position[2] = element.position.z;
                source.gainDb = element.gainDb;
                source.spread = std::clamp(element.width + element.divergence, 0.0f, 1.0f);
                source.polar = 0;
            }
            *scene = out;
            return FFFResult::Success;
        }
    }

    {
        std::lock_guard lock(spatialElementMutex_);
        if (!spatialElementsCache_.empty()) {
            out.route = FFF3FPSpatialRoute::KernelNative;
            for (const auto& element : spatialElementsCache_) {
                if (out.sourceCount >= FFF3FP_SPATIAL_MAX_SOURCES) break;
                auto& source = out.sources[out.sourceCount++];
                source.size = sizeof(source);
                source.version = FFF3FP_SPATIAL_API_VERSION;
                source.id = element.id;
                // libiamf: 0=channel-based, 1=scene-based, 2=object-based.
                // The public scene model uses Bed/Object/HOA/Aux, so a direct
                // cast would turn objects into HOA and scenes into objects.
                source.type = element.type == 2u ? FFF3FPSpatialSourceType::Object
                    : element.type == 1u ? FFF3FPSpatialSourceType::Hoa
                    : FFF3FPSpatialSourceType::Bed;
                source.channelCount = element.channels;
                source.layout = element.channels == 1 ? FFF3FPSpatialChannelLayout::Mono
                    : element.channels == 2 ? FFF3FPSpatialChannelLayout::Stereo
                    : FFF3FPSpatialChannelLayout::Unknown;
                source.gainDb = element.gainDb;
                source.spread = 0.0f;
            }
            *scene = out;
            return FFFResult::Success;
        }
    }

    {
        std::lock_guard lock(licensedSceneMutex_);
        if (licensedSceneValid_) {
            out.route = FFF3FPSpatialRoute::ModuleLicensed;
            out.headTracking = licensedSceneCache_.headTracking;
            const auto count = std::min<std::uint32_t>(
                licensedSceneCache_.elementCount, FFF3FP_SPATIAL_MAX_SOURCES);
            for (std::uint32_t index = 0; index < count; ++index) {
                const auto& element = licensedSceneCache_.elements[index];
                auto& source = out.sources[out.sourceCount++];
                source.size = sizeof(source);
                source.version = FFF3FP_SPATIAL_API_VERSION;
                source.id = element.id;
                source.type = static_cast<FFF3FPSpatialSourceType>(
                    element.type <= static_cast<std::uint32_t>(FFF3FPSpatialSourceType::Aux)
                        ? element.type : static_cast<std::uint32_t>(FFF3FPSpatialSourceType::Bed));
                source.channelCount = element.channels;
                source.layout = element.channels == 1 ? FFF3FPSpatialChannelLayout::Mono
                    : element.channels == 2 ? FFF3FPSpatialChannelLayout::Stereo
                    : FFF3FPSpatialChannelLayout::Unknown;
                source.gainDb = element.defaultGainDb;
                source.spread = 0.0f;
            }
            *scene = out;
            return FFFResult::Success;
        }
    }

    // A native fallback exposes a PCM bed even before its first rendered frame.
    if (!licensedNativeFallbackActive_ && audioStream_ >= 0 && format_ != nullptr &&
        audioStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
        const auto decision = FFFPlayer::Spatial::ClassifyCodec(
            format_->streams[audioStream_]->codecpar->codec_id);
        if (decision.route == FFFPlayer::Spatial::CodecRoute::Licensed ||
            decision.route == FFFPlayer::Spatial::CodecRoute::Passthrough) {
            out.route = FFF3FPSpatialRoute::Locked;
            *scene = out;
            return FFFResult::Success;
        }
    }

    out.route = FFF3FPSpatialRoute::KernelNative;
    if (audioStream_ >= 0 && format_ != nullptr &&
        audioStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
        auto& source = out.sources[0];
        source.size = sizeof(source);
        source.version = FFF3FP_SPATIAL_API_VERSION;
        source.type = FFF3FPSpatialSourceType::Bed;
        source.channelCount = static_cast<std::uint32_t>(std::max(0,
            format_->streams[audioStream_]->codecpar->ch_layout.nb_channels));
        source.layout = source.channelCount == 1 ? FFF3FPSpatialChannelLayout::Mono
            : source.channelCount == 2 ? FFF3FPSpatialChannelLayout::Stereo
            : source.channelCount == 6 ? FFF3FPSpatialChannelLayout::Surround51
            : source.channelCount == 8 ? FFF3FPSpatialChannelLayout::Surround71
            : FFF3FPSpatialChannelLayout::Unknown;
        out.sourceCount = 1;
    }
    *scene = out;
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialIamfInfo(FFF3FPSpatialIamfInfo* const info) noexcept {
    if (info == nullptr) return FFFResult::InvalidArgument;
    if (info->size != 0 && info->size < sizeof(*info)) return FFFResult::InvalidArgument;
    std::lock_guard lock(spatialIamfMutex_);
    auto out = spatialIamfInfo_;
    out.size = sizeof(out);
    out.version = 1;
    out.normalizationTargetLkfs = spatialIamfNormalizationTarget_;
    *info = out;
    return FFFResult::Success;
}

FFFResult PlayerSession::SetSpatialIamfNormalization(const float targetLkfs) noexcept {
    if (!std::isfinite(targetLkfs) || targetLkfs > 0.0f || targetLkfs < -40.0f)
        return FFFResult::InvalidArgument;
    {
        std::lock_guard lock(spatialIamfMutex_);
        spatialIamfNormalizationTarget_ = targetLkfs;
    }
    // Recompute on the worker; if the session is idle the preference is kept
    // and applied the next time an IAMF track configures its presentation.
    (void)Enqueue([this] { UpdateSpatialIamfInfo(); });
    return FFFResult::Success;
}

namespace {

bool SpatialRenderValuesFinite(const std::initializer_list<float> values) noexcept {
    for (const auto value : values) {
        if (!std::isfinite(value)) return false;
    }
    return true;
}

// Clamps one host-supplied tuning block into the ranges the engine can render.
// Structural problems (NaN/Inf) are rejected instead of silently replaced.
bool SanitizeSpatialRenderConfig(FFF3FPSpatialRenderConfig& config) noexcept {
    if (!SpatialRenderValuesFinite({
            config.masterGainDb, config.hrtfHeadWidthScale, config.hrtfEarHeight,
            config.hrtfItdScale, config.hrtfBrightnessDb, config.hrtfCrossfeed,
            config.bassCrossoverHz, config.bassGainDb, config.limiterThresholdDb,
            config.limiterReleaseMs, config.objectWidthScale,
            config.objectDivergenceScale})) {
        return false;
    }
    config.masterGainDb = std::clamp(config.masterGainDb, -96.0f, 24.0f);
    config.hrtfHeadWidthScale = std::clamp(config.hrtfHeadWidthScale, 0.5f, 2.0f);
    config.hrtfEarHeight = std::clamp(config.hrtfEarHeight, -1.0f, 1.0f);
    config.hrtfItdScale = std::clamp(config.hrtfItdScale, 0.5f, 2.0f);
    config.hrtfBrightnessDb = std::clamp(config.hrtfBrightnessDb, -24.0f, 24.0f);
    config.hrtfCrossfeed = std::clamp(config.hrtfCrossfeed, 0.0f, 0.5f);
    config.bassManagement = config.bassManagement != 0 ? 1u : 0u;
    config.bassCrossoverHz = std::clamp(config.bassCrossoverHz, 20.0f, 400.0f);
    config.bassGainDb = std::clamp(config.bassGainDb, -24.0f, 24.0f);
    config.limiter = config.limiter != 0 ? 1u : 0u;
    config.limiterThresholdDb = std::clamp(config.limiterThresholdDb, -60.0f, 0.0f);
    config.limiterReleaseMs = std::clamp(config.limiterReleaseMs, 1.0f, 1000.0f);
    if (config.bedPolicy > static_cast<std::uint32_t>(FFFPlayer::Spatial::BedPolicy::Off))
        return false;
    config.hoaMaxOrder = std::min(config.hoaMaxOrder, 2u);
    config.monoMonitor = config.monoMonitor != 0 ? 1u : 0u;
    config.objectWidthScale = std::clamp(config.objectWidthScale, 0.0f, 2.0f);
    config.objectDivergenceScale = std::clamp(config.objectDivergenceScale, 0.0f, 2.0f);
    config.reserved = 0;
    return true;
}

void CopySpatialRenderTuning(const FFF3FPSpatialRenderConfig& source,
    FFFPlayer::Spatial::SpatialRenderConfig& target) noexcept {
    target.masterGainDb = source.masterGainDb;
    target.bedPolicy = static_cast<FFFPlayer::Spatial::BedPolicy>(source.bedPolicy);
    target.hoaMaxOrder = source.hoaMaxOrder;
    target.monoMonitor = source.monoMonitor != 0;
    target.objectWidthScale = source.objectWidthScale;
    target.objectDivergenceScale = source.objectDivergenceScale;
    target.hrtfHeadWidthScale = source.hrtfHeadWidthScale;
    target.hrtfEarHeight = source.hrtfEarHeight;
    target.hrtfItdScale = source.hrtfItdScale;
    target.hrtfBrightnessDb = source.hrtfBrightnessDb;
    target.hrtfCrossfeed = source.hrtfCrossfeed;
    target.bassManagement = source.bassManagement != 0;
    target.bassCrossoverHz = source.bassCrossoverHz;
    target.bassGainDb = source.bassGainDb;
    target.limiter = source.limiter != 0;
    target.limiterThresholdDb = source.limiterThresholdDb;
    target.limiterReleaseMs = source.limiterReleaseMs;
}

FFF3FPSpatialRenderConfig MakeSpatialRenderConfigAbi(
    const FFFPlayer::Spatial::SpatialRenderConfig& tuning) noexcept {
    FFF3FPSpatialRenderConfig out{};
    out.size = sizeof(out);
    out.version = FFF3FP_SPATIAL_RENDER_API_VERSION;
    out.masterGainDb = tuning.masterGainDb;
    out.bedPolicy = static_cast<std::uint32_t>(tuning.bedPolicy);
    out.hoaMaxOrder = tuning.hoaMaxOrder;
    out.monoMonitor = tuning.monoMonitor ? 1u : 0u;
    out.objectWidthScale = tuning.objectWidthScale;
    out.objectDivergenceScale = tuning.objectDivergenceScale;
    out.hrtfHeadWidthScale = tuning.hrtfHeadWidthScale;
    out.hrtfEarHeight = tuning.hrtfEarHeight;
    out.hrtfItdScale = tuning.hrtfItdScale;
    out.hrtfBrightnessDb = tuning.hrtfBrightnessDb;
    out.hrtfCrossfeed = tuning.hrtfCrossfeed;
    out.bassManagement = tuning.bassManagement ? 1u : 0u;
    out.bassCrossoverHz = tuning.bassCrossoverHz;
    out.bassGainDb = tuning.bassGainDb;
    out.limiter = tuning.limiter ? 1u : 0u;
    out.limiterThresholdDb = tuning.limiterThresholdDb;
    out.limiterReleaseMs = tuning.limiterReleaseMs;
    return out;
}

} // namespace

FFFResult PlayerSession::GetSpatialRenderConfig(
    FFF3FPSpatialRenderConfig* const config) noexcept {
    if (config == nullptr) return FFFResult::InvalidArgument;
    if (config->size != 0 && config->size < sizeof(FFF3FPSpatialRenderConfig))
        return FFFResult::InvalidArgument;
    FFFPlayer::Spatial::SpatialRenderConfig tuning;
    {
        std::lock_guard lock(spatialRenderMutex_);
        tuning = spatialRenderTuning_;
    }
    *config = MakeSpatialRenderConfigAbi(tuning);
    return FFFResult::Success;
}

FFFResult PlayerSession::SetSpatialRenderConfig(
    const FFF3FPSpatialRenderConfig* const config) noexcept {
    if (config == nullptr) return FFFResult::InvalidArgument;
    if (config->size < sizeof(FFF3FPSpatialRenderConfig) ||
        config->version != FFF3FP_SPATIAL_RENDER_API_VERSION) {
        return FFFResult::InvalidArgument;
    }
    auto sanitized = *config;
    if (!SanitizeSpatialRenderConfig(sanitized)) return FFFResult::InvalidArgument;

    FFFPlayer::Spatial::SpatialRenderConfig tuning;
    {
        std::lock_guard lock(spatialRenderMutex_);
        tuning = spatialRenderTuning_;
        CopySpatialRenderTuning(sanitized, tuning);
        spatialRenderTuning_ = tuning;
    }
    // Apply live when a bridge already exists; otherwise the value is picked up
    // by EnsureSpatialAudioBridge before the first rendered frame.
    if (!Enqueue([this, tuning] {
            if (spatialAudioBridge_ == nullptr) return;
            std::string error;
            if (!spatialAudioBridge_->ApplyTuning(tuning, error)) {
                ReportError(FFFResult::NativeFailure, error, "SpatialRenderConfig");
            }
        })) {
        return FFFResult::InvalidState;
    }
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialRenderCapabilities(
    FFF3FPSpatialRenderCapabilities* const capabilities) noexcept {
    if (capabilities == nullptr) return FFFResult::InvalidArgument;
    if (capabilities->size != 0 && capabilities->size < sizeof(FFF3FPSpatialRenderCapabilities))
        return FFFResult::InvalidArgument;
    FFF3FPSpatialRenderCapabilities out{};
    out.size = sizeof(out);
    out.version = FFF3FP_SPATIAL_RENDER_API_VERSION;
    {
        std::lock_guard lock(spatialRenderMutex_);
        if (spatialRenderEndpointReady_ && !ptLane_.Engaged()) {
            using namespace FFFPlayer::Spatial;
            const auto& layout = GetLayout(LayoutForChannels(spatialRenderOutputChannels_));
            const auto end = layout.speakers.begin() + layout.channels;
            out.outputChannels = layout.channels;
            out.sampleRate = spatialRenderSampleRate_;
            out.headphone = spatialRenderHeadphone_ && layout.channels == 2;
            out.renderChannels = out.headphone ? GetLayout(LayoutId::Layout7_1_4).channels : layout.channels;
            out.bassManagement = !out.headphone &&
                std::find(layout.speakers.begin(), end, SpeakerId::LowFrequency) != end;
            // Parametric HRTF remains available without a measured SOFA file.
            out.hrtf = out.hrtfPersonalization = out.headphone;
            out.limiter = out.meter = out.loudness = 1;
            out.bedPolicy = out.hoa = 1;
            out.monoMonitor = out.objectWidth = out.objectDivergence = layout.channels > 1;
        }
    }
    *capabilities = out;
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialRenderMeter(
    FFF3FPSpatialRenderMeter* const meter) noexcept {
    if (meter == nullptr) return FFFResult::InvalidArgument;
    if (meter->size != 0 && meter->size < sizeof(FFF3FPSpatialRenderMeter))
        return FFFResult::InvalidArgument;
    FFFPlayer::Spatial::SpatialMeter snapshot;
    {
        std::lock_guard lock(spatialMeterMutex_);
        snapshot = spatialMeter_;
    }
    FFF3FPSpatialRenderMeter out{};
    out.size = sizeof(out);
    out.version = FFF3FP_SPATIAL_RENDER_API_VERSION;
    out.channelCount = std::min(snapshot.channelCount, FFF3FP_SPATIAL_RENDER_MAX_CHANNELS);
    out.clipCount = snapshot.clipCount;
    out.inputPeak = snapshot.inputPeak;
    out.outputPeak = snapshot.outputPeak;
    out.outputRms = snapshot.outputRms;
    out.limiterGainDb = snapshot.limiterGainDb;
    out.lfePeak = snapshot.lfePeak;
    for (std::uint32_t channel = 0; channel < out.channelCount; ++channel)
        out.channelPeak[channel] = snapshot.channelPeak[channel];
    *meter = out;
    return FFFResult::Success;
}

FFFResult PlayerSession::ResetSpatialRenderMeter() noexcept {
    {
        std::lock_guard lock(spatialMeterMutex_);
        spatialMeter_ = {};
    }
    const auto queued = Enqueue([this] {
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->ResetMeters();
    });
    (void)queued;
    return FFFResult::Success;
}

FFFResult PlayerSession::SetSpatialElementGain(const std::uint32_t elementId,
    const float gainDb) noexcept {
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused) return FFFResult::InvalidState;
    const auto queued = Enqueue([this, elementId, gainDb] {
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->SetElementGain(elementId, gainDb);
        if (iamfDecoder_ == nullptr) return;
        if (!iamfDecoder_->SetElementGain(elementId, gainDb)) return;
        // The scene feed is read from this cache; publishing the new trim here
        // keeps the slider from snapping back before the next decoded frame.
        std::lock_guard lock(spatialElementMutex_);
        for (auto& element : spatialElementsCache_) {
            if (element.id == elementId) {
                element.gainDb = gainDb;
                break;
            }
        }
    });
    return queued ? FFFResult::Success : FFFResult::InvalidState;
}

FFFResult PlayerSession::GetSpatialElementMeterCount(std::uint32_t* const count) noexcept {
    if (count == nullptr) return FFFResult::InvalidArgument;
    std::lock_guard lock(spatialElementMeterMutex_);
    *count = static_cast<std::uint32_t>(spatialElementMetersCache_.size());
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialElementMeter(const std::uint32_t index,
    FFF3FPSpatialElementMeter* const meter) noexcept {
    if (meter == nullptr) return FFFResult::InvalidArgument;
    if (meter->size != 0 && meter->size < sizeof(FFF3FPSpatialElementMeter))
        return FFFResult::InvalidArgument;
    std::lock_guard lock(spatialElementMeterMutex_);
    if (index >= spatialElementMetersCache_.size()) return FFFResult::NotFound;
    const auto& source = spatialElementMetersCache_[index];
    FFF3FPSpatialElementMeter out{};
    out.size = sizeof(out);
    out.version = FFF3FP_SPATIAL_RENDER_API_VERSION;
    out.id = source.id;
    out.type = static_cast<std::uint32_t>(source.type);
    out.channels = source.channels;
    out.mute = source.mute ? 1u : 0u;
    out.solo = source.solo ? 1u : 0u;
    out.gainDb = source.gainDb;
    out.peak = source.peak;
    out.rms = source.rms;
    *meter = out;
    return FFFResult::Success;
}

FFFResult PlayerSession::SetSpatialElementMute(const std::uint32_t elementId,
    const bool mute) noexcept {
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused) return FFFResult::InvalidState;
    const auto queued = Enqueue([this, elementId, mute] {
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->SetElementMute(elementId, mute);
        std::lock_guard lock(spatialElementMeterMutex_);
        for (auto& meter : spatialElementMetersCache_) {
            if (meter.id == elementId) {
                meter.mute = mute;
                break;
            }
        }
    });
    return queued ? FFFResult::Success : FFFResult::InvalidState;
}

FFFResult PlayerSession::SetSpatialElementSolo(const std::uint32_t elementId,
    const bool solo) noexcept {
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused) return FFFResult::InvalidState;
    const auto queued = Enqueue([this, elementId, solo] {
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->SetElementSolo(elementId, solo);
        std::lock_guard lock(spatialElementMeterMutex_);
        for (auto& meter : spatialElementMetersCache_) {
            if (meter.id == elementId) {
                meter.solo = solo;
                break;
            }
        }
    });
    return queued ? FFFResult::Success : FFFResult::InvalidState;
}

FFFResult PlayerSession::ClearSpatialElementSolo() noexcept {
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused) return FFFResult::InvalidState;
    const auto queued = Enqueue([this] {
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->ClearElementSolo();
        std::lock_guard lock(spatialElementMeterMutex_);
        for (auto& meter : spatialElementMetersCache_) meter.solo = false;
    });
    return queued ? FFFResult::Success : FFFResult::InvalidState;
}

FFFResult PlayerSession::GetSpatialLoudnessMeter(
    FFF3FPSpatialLoudnessMeter* const meter) noexcept {
    if (meter == nullptr) return FFFResult::InvalidArgument;
    if (meter->size != 0 && meter->size < sizeof(FFF3FPSpatialLoudnessMeter))
        return FFFResult::InvalidArgument;
    FFFPlayer::Spatial::LoudnessSnapshot snapshot;
    {
        std::lock_guard lock(spatialLoudnessMutex_);
        snapshot = spatialLoudness_;
    }
    FFF3FPSpatialLoudnessMeter out{};
    out.size = sizeof(out);
    out.version = FFF3FP_SPATIAL_RENDER_API_VERSION;
    out.valid = snapshot.valid ? 1u : 0u;
    out.channelCount = snapshot.channelCount;
    out.blockCount = snapshot.blockCount;
    out.momentaryLufs = snapshot.momentaryLufs;
    out.shortTermLufs = snapshot.shortTermLufs;
    out.integratedLufs = snapshot.integratedLufs;
    out.loudnessRangeLu = snapshot.loudnessRangeLu;
    out.truePeakDbtp = snapshot.truePeakDbtp;
    out.maxTruePeakDbtp = snapshot.maxTruePeakDbtp;
    out.samplePeakDbfs = snapshot.samplePeakDbfs;
    *meter = out;
    return FFFResult::Success;
}

FFFResult PlayerSession::ResetSpatialLoudnessMeter() noexcept {
    {
        std::lock_guard lock(spatialLoudnessMutex_);
        spatialLoudness_ = {};
    }
    const auto queued = Enqueue([this] {
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->ResetLoudness();
    });
    (void)queued;
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialElementLoudness(const std::uint32_t elementId,
    FFF3FPSpatialElementLoudness* const loudness) noexcept {
    if (loudness == nullptr) return FFFResult::InvalidArgument;
    if (loudness->size != 0 && loudness->size < sizeof(FFF3FPSpatialElementLoudness))
        return FFFResult::InvalidArgument;
    FFFPlayer::Spatial::SpatialElementLoudness source;
    bool found = false;
    {
        std::lock_guard lock(spatialElementLoudnessMutex_);
        for (const auto& item : spatialElementLoudnessCache_) {
            if (item.id != elementId) continue;
            source = item;
            found = true;
            break;
        }
    }
    if (!found) return FFFResult::NotFound;
    FFF3FPSpatialElementLoudness out{};
    out.size = sizeof(out);
    out.version = FFF3FP_SPATIAL_RENDER_API_VERSION;
    out.id = source.id;
    out.channels = source.channels;
    out.valid = source.valid ? 1u : 0u;
    out.momentaryLufs = source.momentaryLufs;
    out.integratedLufs = source.integratedLufs;
    out.truePeakDbtp = source.truePeakDbtp;
    out.blockCount = source.blockCount;
    *loudness = out;
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialIamfPresentationCount(std::uint32_t* const count) noexcept {
    if (count == nullptr) return FFFResult::InvalidArgument;
    std::lock_guard lock(spatialIamfPresentationMutex_);
    *count = static_cast<std::uint32_t>(spatialIamfPresentations_.size());
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialIamfPresentation(const std::uint32_t index,
    FFF3FPSpatialIamfPresentation* const presentation) noexcept {
    if (presentation == nullptr) return FFFResult::InvalidArgument;
    if (presentation->size != 0 &&
        presentation->size < sizeof(FFF3FPSpatialIamfPresentation))
        return FFFResult::InvalidArgument;
    FFF3FPSpatialIamfPresentation out{};
    {
        std::lock_guard lock(spatialIamfPresentationMutex_);
        if (index >= spatialIamfPresentations_.size()) return FFFResult::NotFound;
        out = spatialIamfPresentations_[index];
    }
    out.size = sizeof(out);
    out.version = FFF3FP_SPATIAL_RENDER_API_VERSION;
    *presentation = out;
    return FFFResult::Success;
}

FFFResult PlayerSession::SetSpatialIamfPresentation(const std::uint32_t presentationId) noexcept {
    {
        std::lock_guard lock(spatialIamfPresentationMutex_);
        if (!spatialIamfPresentations_.empty()) {
            const auto found = std::find_if(spatialIamfPresentations_.begin(),
                spatialIamfPresentations_.end(), [presentationId](const auto& item) {
                    return item.id == presentationId;
                });
            if (found == spatialIamfPresentations_.end()) return FFFResult::NotFound;
        }
        spatialIamfDesiredPresentation_ = presentationId;
        spatialIamfDesiredPresentationValid_ = true;
    }
    if (iamfDecoder_ == nullptr) return FFFResult::Success;
    // Before the descriptor pass populates the list there is no valid id to
    // apply. 0 is not a "default" in IAMF: it is just an id. Keep the desired
    // value staged for RefreshSpatialIamfPresentations instead of teaching
    // libiamf a bogus pending selection that later rejects the whole track.
    {
        std::lock_guard lock(spatialIamfPresentationMutex_);
        if (spatialIamfPresentations_.empty()) return FFFResult::Success;
    }
    const auto queued = Enqueue([this, presentationId] {
        if (iamfDecoder_ != nullptr) {
            if (!iamfDecoder_->SetPresentation(presentationId)) return;
            RefreshSpatialIamfPresentations();
            UpdateSpatialIamfInfo();
        }
    });
    return queued ? FFFResult::Success : FFFResult::InvalidState;
}
FFFResult PlayerSession::GetSpatialSpeakerCalibrationCount(std::uint32_t* const count) noexcept {
    if (count == nullptr) return FFFResult::InvalidArgument;
    std::uint32_t channels = 0;
    {
        std::lock_guard lock(spatialRenderMutex_);
        channels = spatialRenderOutputChannels_;
    }
    const auto layout = FFFPlayer::Spatial::LayoutForChannels(channels);
    *count = layout == FFFPlayer::Spatial::LayoutId::Unknown
        ? 0U : FFFPlayer::Spatial::GetLayout(layout).channels;
    return FFFResult::Success;
}

FFFResult PlayerSession::GetSpatialSpeakerCalibration(const std::uint32_t index,
    FFF3FPSpatialSpeakerCalibration* const calibration) noexcept {
    if (calibration == nullptr) return FFFResult::InvalidArgument;
    if (calibration->size != 0 &&
        calibration->size < sizeof(FFF3FPSpatialSpeakerCalibration))
        return FFFResult::InvalidArgument;
    std::uint32_t channels = 0;
    {
        std::lock_guard lock(spatialRenderMutex_);
        channels = spatialRenderOutputChannels_;
    }
    const auto layout = FFFPlayer::Spatial::LayoutForChannels(channels);
    if (layout == FFFPlayer::Spatial::LayoutId::Unknown) return FFFResult::InvalidState;
    const auto& definition = FFFPlayer::Spatial::GetLayout(layout);
    if (index >= definition.channels) return FFFResult::NotFound;
    const auto speaker = definition.speakers[index];
    FFFPlayer::Spatial::SpeakerCalibration source;
    source.id = speaker;
    {
        std::lock_guard lock(spatialSpeakerCalibrationMutex_);
        for (const auto& item : spatialSpeakerCalibration_) {
            if (item.id != speaker) continue;
            source = item;
            break;
        }
    }
    FFF3FPSpatialSpeakerCalibration out{};
    out.size = sizeof(out);
    out.version = FFF3FP_SPATIAL_RENDER_API_VERSION;
    out.speaker = static_cast<std::uint32_t>(source.id);
    out.enabled = source.enabled ? 1U : 0U;
    out.trimDb = source.trimDb;
    out.delayMs = source.delayMs;
    out.bassSend = source.bassSend ? 1U : 0U;
    out.bassSendDb = source.bassSendDb;
    *calibration = out;
    return FFFResult::Success;
}

FFFResult PlayerSession::SetSpatialSpeakerCalibration(
    const FFF3FPSpatialSpeakerCalibration* const calibration) noexcept {
    if (calibration == nullptr) return FFFResult::InvalidArgument;
    if (calibration->size < sizeof(FFF3FPSpatialSpeakerCalibration) ||
        calibration->version != FFF3FP_SPATIAL_RENDER_API_VERSION)
        return FFFResult::InvalidArgument;
    const auto id = static_cast<FFFPlayer::Spatial::SpeakerId>(calibration->speaker);
    if (id <= FFFPlayer::Spatial::SpeakerId::Unknown ||
        id > FFFPlayer::Spatial::SpeakerId::LowFrequency2)
        return FFFResult::InvalidArgument;
    FFFPlayer::Spatial::SpeakerCalibration source;
    source.id = id;
    source.enabled = calibration->enabled != 0;
    source.trimDb = std::isfinite(calibration->trimDb) ? calibration->trimDb : 0.0f;
    source.delayMs = std::isfinite(calibration->delayMs) ? calibration->delayMs : 0.0f;
    source.bassSend = calibration->bassSend != 0;
    source.bassSendDb = std::isfinite(calibration->bassSendDb) ? calibration->bassSendDb : 0.0f;
    {
        std::lock_guard lock(spatialSpeakerCalibrationMutex_);
        const auto found = std::find_if(spatialSpeakerCalibration_.begin(),
            spatialSpeakerCalibration_.end(), [id](const auto& item) {
                return item.id == id;
            });
        if (found == spatialSpeakerCalibration_.end())
            spatialSpeakerCalibration_.push_back(source);
        else
            *found = source;
    }
    const auto queued = Enqueue([this, source] {
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->SetSpeakerCalibration(source);
    });
    return queued ? FFFResult::Success : FFFResult::InvalidState;
}

FFFResult PlayerSession::ResetSpatialSpeakerCalibration() noexcept {
    {
        std::lock_guard lock(spatialSpeakerCalibrationMutex_);
        spatialSpeakerCalibration_.clear();
    }
    const auto queued = Enqueue([this] {
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->ClearSpeakerCalibration();
    });
    return queued ? FFFResult::Success : FFFResult::InvalidState;
}

FFFResult PlayerSession::SetSpatialTestSignal(const std::uint32_t speaker,
    const std::uint32_t mode, const float levelDb, const bool enabled) noexcept {
    auto& monitor = audioRuntimeState_.monitor;
    if (!enabled) { monitor.StopTest(); return FFFResult::Success; }
    if (!speaker || speaker > 17 || mode < 1 || mode > 2 || !std::isfinite(levelDb))
        return FFFResult::InvalidArgument;
    float trim = 0, delay = 0;
    {
        std::lock_guard lock(spatialSpeakerCalibrationMutex_);
        for (const auto& c : spatialSpeakerCalibration_) {
            if (static_cast<std::uint32_t>(c.id) != speaker) continue;
            if (!c.enabled) return FFFResult::InvalidState;
            trim = c.trimDb; delay = c.delayMs; break;
        }
    }
    return monitor.Test(speaker, mode, levelDb, trim, delay) ? FFFResult::Success : FFFResult::InvalidState;
}
FFFResult PlayerSession::ApplyMonitorCommand(const FFF3FPMonitorCommand* command) noexcept {
    if (!command || command->size < sizeof(*command) || command->version != 1) return FFFResult::InvalidArgument;
    if (!audioRuntimeState_.monitor.Apply(*command)) return FFFResult::InvalidState;
    // A paused session only wakes for work. Keep bridge and graph changes on
    // the worker while CUT and test cancellation stay on the immediate path.
    if (command->action == 7) Enqueue([this] { SyncMonitorControls(); });
    if (command->action == 2 || command->action == 3) {
        if (command->action == 2) programmeResetRevision_.fetch_add(1, std::memory_order_release);
        Enqueue([this] { SyncProgrammeSubscription(); });
    }
    return FFFResult::Success;
}
FFFResult PlayerSession::GetMonitorAnalysis(FFF3FPMonitorAnalysis* out) noexcept {
    if (!out || out->size < sizeof(*out)) return FFFResult::InvalidArgument;
    return audioRuntimeState_.analyzer.Read(*out) ? FFFResult::Success : FFFResult::InvalidState;
}
FFFResult PlayerSession::SetMonitorAnalysis(const std::uint32_t enabled) noexcept {
    if (enabled > 1) return FFFResult::InvalidArgument;
    try { audioRuntimeState_.analyzer.SetEnabled(enabled != 0); }
    catch (...) { return FFFResult::NativeFailure; }
    return FFFResult::Success;
}

FFFResult PlayerSession::SetPresentConfig(const bool enableTearing) noexcept {
    // Pacing preference: safe in any state; the renderer applies it on the next
    // present and remembers the request across device/chain re-creation.
    Enqueue([this, enableTearing] { videoRenderer_.SetPresentConfig(enableTearing); });
    return FFFResult::Success;
}
FFFResult PlayerSession::SetVrrEnabled(const bool enable) noexcept {
    // Same lifetime as SetPresentConfig: a presentation preference, not a
    // playback-state transition. The renderer applies it on its next frame.
    Enqueue([this, enable] { videoRenderer_.SetVrrEnabled(enable); });
    return FFFResult::Success;
}
FFFResult PlayerSession::GetPresentPacingStatus(
    FFF3FPPresentPacingStatus& status) noexcept {
    // Same contract as GetRenderTargetInfo: the caller declares the layout it allocated by
    // size and version, and nothing is written past it.
    if (status.size < sizeof(FFF3FPPresentPacingStatus) || status.version != 20)
        return FFFResult::InvalidArgument;
    const auto pacing = videoRenderer_.QueryPresentPacing();
    status.size = sizeof(status);
    status.version = 20;
    status.declaredRefreshHz = pacing.declaredRefreshHz;
    status.measuredRefreshHz = pacing.measuredRefreshHz;
    status.frameRateBoundHz = pacing.frameRateBoundHz;
    status.gridLocked = pacing.gridLocked;
    status.pacingBypass = pacing.pacingBypass;
    status.lastSlotError100ns = pacing.lastSlotError100ns;
    status.holdSampled = pacing.holdSampled;
    status.holdWithinRounding = pacing.holdWithinRounding;
    status.holdWorstDeviationRefreshes = pacing.holdWorstDeviationRefreshes;
    status.neverCompositedPresents = pacing.neverCompositedPresents;
    status.displayRateDiscardedFrames = displayRateDiscardedFrames_.load(std::memory_order_relaxed);
    return FFFResult::Success;
}
FFFResult PlayerSession::SetColorMode(const FFF3FPColorMode mode, const float sdr, const float hdr,
    const float paper, const bool forceHdrOutput) noexcept {
    if (mode > FFF3FPColorMode::MapToHdr || !std::isfinite(sdr) || sdr <= 0 ||
        !std::isfinite(hdr) || hdr < 0 || hdr > 10000 || !std::isfinite(paper) || paper <= 0)
        return FFFResult::InvalidArgument;
    Enqueue([this, mode, sdr, hdr, paper, forceHdrOutput] {
        // Preserve intent until stream classification is available; the renderer
        // decides whether HDR/wide-gamut presentation is achievable.
        snapshot_.requestedColorMode = mode;
        const auto previous = snapshot_.actualColorMode;
        const auto result = videoRenderer_.SetColorMode(
            mode, sdr, hdr, paper, forceHdrOutput);
        if (result != FFFResult::Success) {
            if (result == FFFResult::DeviceFailure &&
                videoRenderer_.RequestRecoveryIfDeviceLost()) return;
            Fail(result, "The color output configuration is invalid.", "color-mode");
            return;
        }
        const auto redrawResult = videoRenderer_.Redraw();
        if (redrawResult != FFFResult::Success) {
            if (redrawResult == FFFResult::DeviceFailure &&
                videoRenderer_.RequestRecoveryIfDeviceLost()) return;
            Fail(FFFResult::DeviceFailure, videoRenderer_.LastError(), "redraw"); return;
        }
        snapshot_.actualColorMode = videoRenderer_.ActualColorMode();
        PublishSnapshot();
        const auto reason = videoRenderer_.FallbackReason();
        std::ostringstream json;
        json << "{\"requested\":" << static_cast<unsigned>(mode)
            << ",\"actual\":" << static_cast<unsigned>(snapshot_.actualColorMode)
            << ",\"reason\":\"" << EscapeJson(reason) << "\"}";
        if (previous != snapshot_.actualColorMode || mode != snapshot_.actualColorMode)
            Emit(FFF3FPEvent::ColorModeChanged, json.str());
    });
    return FFFResult::Success;
}
FFFResult PlayerSession::SetOutputWindow(void* window) noexcept {
    if (window != nullptr && !IsWindow(static_cast<HWND>(window))) return FFFResult::InvalidArgument;
    Enqueue([this, window] {
        const auto hadOutputWindow = videoRenderer_.HasOutputWindow();
        const auto result = videoRenderer_.SetWindow(static_cast<HWND>(window));
        if (result != FFFResult::Success) {
            Fail(result, "The playback window handle is invalid.", "output-window");
            return;
        }
        // Audio media is opened before the controller binds its final HWND.
        // Headless Render intentionally owns no GPU cache, so submit the retained
        // attached picture once when a real target first becomes available.
        const auto newlyVisibleVideo = !hadOutputWindow && window != nullptr &&
            videoStream_ >= 0 && state_.load() == FFF3FPState::Playing;
        if (window == nullptr) ReleaseAudioWithoutVideo();
        if (newlyVisibleVideo) {
            // A temporary headless play can occur while a WinForms host is
            // rebuilding its HWND. Bind the audio boundary to the first frame
            // of the newly visible target instead of leaking audio into black.
            const auto position = ClockPosition();
            ArmAudioUntilVideoFrame();
            ResetClock(position);
            ApplyAudioPlaybackPause(true);
        }
        // 候选会话无窗口时只保留解码帧；绑定窗口后必须先上传静态图片，才能重绘。
        // 普通视频在没有缓存帧时不能只靠 Redraw()：headless 打开期间解出的帧被
        // 刻意丢弃（Renderer 不替无窗会话保管 GPU 缓存），Redraw 此时必然空转，
        // 于是一个暂停/就绪态的新会话永远等不到首帧——换解码器、切文件后黑屏
        // 就是这么来的。改用 PresentAfterBind() 把交换链建起来并呈交一帧。
        const bool presentAfterBind =
            window != nullptr && videoStream_ >= 0 && !videoRenderer_.HasCachedVideo();
        const auto redrawResult = staticImage_ && stillImageFrame_ != nullptr && window != nullptr
            ? videoRenderer_.Render(stillImageFrame_, snapshot_.frameIndex, true, false, false, true)
            : coverArtFrame_ != nullptr && videoStream_ < 0 && window != nullptr
                ? videoRenderer_.Render(coverArtFrame_, HdrProcessor::kUnknownFrameIndex, true, true)
                : presentAfterBind
                    ? videoRenderer_.PresentAfterBind()
                    : videoRenderer_.Redraw();
        if (redrawResult == FFFResult::DeviceFailure &&
            videoRenderer_.RequestRecoveryIfDeviceLost()) return;
        if (redrawResult != FFFResult::Success) {
            // PresentAfterBind 是尽力而为的补呈，不是解码管线的一环：它替代的
            // Redraw() 在无缓存帧时本可"空转成功"。设备未丢（真丢失上面已经
            // 走恢复分支）时的失败是窗口/DXGI 瞬时不可用——典型如旧 flip chain
            // 尚未 retire 完时 CreateSwapChainForHwnd 被拒。这种失败不能把整个
            // 暂停/就绪会话升级成 Failed：宿主的重绑重试与下一次布局变更都会
            // 再走到这里，链一旦能建起来画面就补上了。
            if (presentAfterBind) return;
            Fail(FFFResult::DeviceFailure, videoRenderer_.LastError(), "redraw");
            return;
        }
        if (newlyVisibleVideo && videoRenderer_.SubmittedVideoGeneration() != 0) {
            audioUnblockVideoGeneration_ = videoRenderer_.SubmittedVideoGeneration();
            if (!PresentAudioBoundary()) return;
        }
    });
    return FFFResult::Success;
}

FFFResult PlayerSession::SetInteractiveMove(const bool enabled) noexcept {
    interactiveMove_.store(enabled, std::memory_order_release);
    videoRenderer_.SetInteractiveMove(enabled);
    return FFFResult::Success;
}

FFFResult PlayerSession::SetViewTransform(const float zoom, const float panX,
    const float panY) noexcept {
    if (!std::isfinite(zoom) || zoom <= 0.0f || !std::isfinite(panX) || !std::isfinite(panY))
        return FFFResult::InvalidArgument;
    // Atomic view updates bypass decode work and wake the presenter directly.
    // Disc playback owns a separate view path.
    if (discOpened_.load(std::memory_order_acquire)) return FFFResult::Success;
    const auto result = videoRenderer_.SetViewTransform(zoom, panX, panY);
    if (result != FFFResult::Success) return result;
    const auto redrawResult = videoRenderer_.Redraw();
    if (redrawResult != FFFResult::Success &&
        redrawResult != FFFResult::InvalidState &&
        videoRenderer_.RequestRecoveryIfDeviceLost()) return redrawResult;
    return FFFResult::Success;
}
FFFResult PlayerSession::ZoomViewAt(const float factor,
    const float anchorX, const float anchorY, float* const resultingZoom) noexcept {
    if (!std::isfinite(factor) || factor <= 0.0f ||
        !std::isfinite(anchorX) || !std::isfinite(anchorY))
        return FFFResult::InvalidArgument;
    if (discOpened_.load(std::memory_order_acquire)) return FFFResult::Success;
    const auto result = videoRenderer_.ZoomViewAt(factor, anchorX, anchorY, resultingZoom);
    if (result != FFFResult::Success) return result;
    // Redraw immediately for the same reason SetViewTransform does: a wheel step that
    // waits on the decode queue feels laggy.
    const auto redrawResult = videoRenderer_.Redraw();
    if (redrawResult != FFFResult::Success &&
        redrawResult != FFFResult::InvalidState &&
        videoRenderer_.RequestRecoveryIfDeviceLost()) return redrawResult;
    return FFFResult::Success;
}

FFFResult PlayerSession::PanView(const float deltaX, const float deltaY) noexcept {
    if (!std::isfinite(deltaX) || !std::isfinite(deltaY)) return FFFResult::InvalidArgument;
    if (discOpened_.load(std::memory_order_acquire)) return FFFResult::Success;
    const auto result = videoRenderer_.PanView(deltaX, deltaY);
    if (result != FFFResult::Success) return result;
    const auto redrawResult = videoRenderer_.Redraw();
    if (redrawResult != FFFResult::Success && redrawResult != FFFResult::InvalidState &&
        videoRenderer_.RequestRecoveryIfDeviceLost()) return redrawResult;
    return FFFResult::Success;
}

FFFResult PlayerSession::ImageZoom(float& zoom, float& minimum, float& maximum) const noexcept {
    return videoRenderer_.ImageZoom(zoom, minimum, maximum);
}

void PlayerSession::ViewTransform(float& zoom, float& panX, float& panY) const noexcept {
    videoRenderer_.ViewTransform(zoom, panX, panY);
}

FFFResult PlayerSession::SetViewRotation(
    const std::uint32_t quarterTurnsClockwise) noexcept {
    if (quarterTurnsClockwise > 3) return FFFResult::InvalidArgument;
    // Same rationale as SetViewTransform above: the rotation is a single atomic
    // inside the renderer, and queuing it behind decode would make the key
    // repeat feel unresponsive. Disc playback has its own geometry path.
    if (discOpened_.load(std::memory_order_acquire)) return FFFResult::Success;
    const auto result = videoRenderer_.SetViewRotation(quarterTurnsClockwise);
    if (result != FFFResult::Success) return result;
    // Present again now: while paused there is no incoming frame to pick the new
    // orientation up, and the whole point of rotating a still image is that it
    // must turn immediately.
    const auto redrawResult = videoRenderer_.Redraw();
    if (redrawResult != FFFResult::Success &&
        redrawResult != FFFResult::InvalidState &&
        videoRenderer_.RequestRecoveryIfDeviceLost()) return redrawResult;
    return FFFResult::Success;
}

std::uint32_t PlayerSession::ViewRotation() const noexcept {
    return videoRenderer_.ViewRotation();
}

FFFResult PlayerSession::SetFitLimitToNative(const bool enable) noexcept {
    // Disc playback owns its own geometry (see SetViewTransform above), so refuse
    // rather than report a Success that changes nothing.
    if (discOpened_.load(std::memory_order_acquire)) return FFFResult::NotSupported;
    const auto result = videoRenderer_.SetFitLimitToNative(enable);
    if (result != FFFResult::Success) return result;
    // Present again now: while paused there is no incoming frame to pick the new
    // geometry up, and the App reads back Dest* right after this call.
    const auto redrawResult = videoRenderer_.Redraw();
    if (redrawResult != FFFResult::Success &&
        redrawResult != FFFResult::InvalidState &&
        videoRenderer_.RequestRecoveryIfDeviceLost()) return redrawResult;
    return FFFResult::Success;
}
FFFResult PlayerSession::Set360View(const bool enabled, const float yaw,
    const float pitch, const float fovY) noexcept {
    if (enabled && DiscStatus() != "{}") return FFFResult::NotSupported;
    if (!std::isfinite(yaw) || !std::isfinite(pitch) ||
        !std::isfinite(fovY) || fovY <= 0.0f)
        return FFFResult::InvalidArgument;
    // Camera motion is high-frequency input. Publish it directly to the
    // renderer's atomic view state; queuing one command per mouse/timer sample
    // causes visible latency when the playback worker is busy decoding.
    return videoRenderer_.Set360View(enabled, yaw, pitch, fovY);
}
FFFResult PlayerSession::RecreateAudioRenderer(const std::wstring& endpointId,
    const bool exclusive, const bool paused, std::string& error) noexcept {
    try {
        audioRenderer_.reset();
        auto replacement = std::make_unique<PlayerWasapiRenderer>(endpointId, exclusive,
            &audioRuntimeState_, [this] { NotifyAudioRestart(); });
        // The policy outlives the renderer (a device switch must not silently undo
        // the user's choice), so every successor is told before it opens its device.
        replacement->SetBinauralPolicy(binauralPolicy_.load(std::memory_order_relaxed));
        const auto result = replacement->Start();
        if (result != FFFResult::Success) {
            audioFailures_.fetch_add(1, std::memory_order_relaxed);
            error = replacement->LastError();
            return result;
        }
        replacement->SetVolume(volume_, muted_);
        replacement->SetLoudness(loudnessEnabled_, loudnessTargetLufs_, loudnessRangeLu_);
        replacement->SetMonoAudio(monoAudio_);
        replacement->SetPaused(paused ||
            (state_.load() == FFF3FPState::Playing && videoStream_ >= 0));
        {
            // The installed plug outlives the renderer it was installed into: a
            // device switch, an exclusive-mode fallback or a suspend/resume all
            // rebuild the renderer, and the bed owner must not silently vanish with
            // it. The context is borrowed, never owned here.
            std::lock_guard lock(audioPlugMutex_);
            if (audioPlugInstalled_) replacement->SetAudioRenderPlug(&audioPlug_);
            // Mirror onto the shared state inside the same lock that guards the flag,
            // so the status read-back answers for this renderer as soon as the swap is
            // done instead of waiting for the next bed frame.
            audioRuntimeState_.plugInstalled.store(
                audioPlugInstalled_ ? 1u : 0u, std::memory_order_release);
        }
        // Source PCM observation belongs to the session, not this replaceable
        // device sink. Rebuilding the renderer must not reinstall a second tap.
        audioRenderer_ = std::move(replacement);
        // Floor latch: the pool may never target less than the buffer WASAPI
        // actually granted (a smaller target could not fill it). On a fresh
        // open the member was just reset to the default, so this is the whole
        // latch; on a mid-round device switch a risen target survives.
        audioTargetBuffer100ns_ = std::max(audioTargetBuffer100ns_,
            audioRenderer_->DeviceBufferDuration100ns());
        // A licensed track selected before Play waited for this exact
        // negotiation. Now the module can be opened at the endpoint's real
        // rate/channel count instead of a guessed stereo pair.
        OpenPendingLicensedSpatialAudioDecoder();
        return FFFResult::Success;
    } catch (...) {
        error = "Could not allocate a replacement WASAPI renderer.";
        return FFFResult::NativeFailure;
    }
}

void PlayerSession::SuspendAudioRenderer(const bool releaseExclusive) noexcept {
    if (!audioRenderer_) return;
    audioRenderer_->SetPaused(true);
    if (releaseExclusive && audioExclusive_) {
        // The burst lane's format decision lives in the renderer object. Dropping
        // it while the lane is still engaged would leave the next packet writing
        // IEC 61937 into a PCM renderer. Keep the bitstream renderer paused until
        // the host explicitly disables passthrough or closes the track.
        if (PassthroughOwnsTrack()) return;
        audioRenderer_->Stop();
        audioRenderer_.reset();
        audioRuntimeState_.ClearValues();
    }
}

FFFResult PlayerSession::ResumeAudioRenderer() noexcept {
    if (audioRenderer_ != nullptr || !HasAudioOutputSource()) return FFFResult::Success;
    const auto position = std::max<std::int64_t>(0, snapshot_.position100ns);
    std::string error;
    auto result = RecreateAudioRenderer(audioEndpointId_, audioExclusive_, true, error);
    auto exclusiveError = std::string{};
    bool fellBackToShared = false;
    if (result != FFFResult::Success && audioExclusive_) {
        exclusiveError = std::move(error);
        result = RecreateAudioRenderer(audioEndpointId_, false, true, error);
        if (result == FFFResult::Success) {
            audioExclusive_ = false;
            fellBackToShared = true;
        }
    }
    if (result != FFFResult::Success) {
        // A system-level exclusive owner also blocks shared Initialize. Keep
        // the media session playable on its video/QPC clock and remember the
        // user's effective mode as shared instead of failing the whole file.
        audioExclusive_ = false;
        const auto reason = error.empty()
            ? std::string("The Windows audio output device is currently unavailable.")
            : std::move(error);
        RebuildMediaInfo();
        Emit(FFF3FPEvent::DeviceChanged,
            "{\"type\":\"audio\",\"exclusive\":false,\"audioUnavailable\":true,\"reason\":\"" +
            EscapeJson(reason + " The media continued in shared mode without audio output.") + "\"}");
        return FFFResult::Success;
    }
    // The renderer was rebuilt, so the endpoint capability answer may differ:
    // re-arm an engaged lane and let the next packet re-describe and re-open the
    // bitstream route (or fall back cleanly), instead of trusting the old
    // decision against a device this session never probed.
    if (ptLane_.Engaged()) {
        ptLane_.RearmForReopen();
        ptArmedCodec_ = ptArmedCodec_ != 0 ? ptArmedCodec_ : ptLane_.EngagedCodec();
    }
    if (fellBackToShared && PassthroughOwnsTrack()) {
        // A shared endpoint cannot carry IEC 61937; restore the authorized PCM
        // route instead of re-entering exclusive mode on the next packet.
        ptLane_.Disarm();
        ptArmedCodec_ = 0;
        ReleasePassthroughParserState();
        snapshot_.audioPassthroughActive = 0;
        snapshot_.audioPassthroughMode = 0;
        snapshot_.audioPassthroughCodec = 0;
        ptMutexHintEmitted_ = false;
        OpenPendingLicensedSpatialAudioDecoder();
    }
    DoSeek(position);
    RebuildMediaInfo();
    if (fellBackToShared) {
        const auto reason = exclusiveError.empty()
            ? std::string("The audio endpoint is already in use or rejected exclusive mode.")
            : std::move(exclusiveError);
        Emit(FFF3FPEvent::DeviceChanged,
            "{\"type\":\"audio\",\"exclusive\":false,\"exclusiveFallback\":true,\"reason\":\"" +
            EscapeJson(reason + " Playback continued in shared mode.") + "\"}");
    }
    return FFFResult::Success;
}

bool PlayerSession::HasAudioOutputSource() const noexcept {
    return audioDecoder_ != nullptr || externalAudioDecoder_ != nullptr ||
        iamfDecoder_ != nullptr || licensedSpatialPending_ ||
        (spatialInput_ != nullptr && spatialInput_->HasStream()) ||
        (licensedSpatial_ != nullptr && licensedSpatial_->HasStream()) ||
        PassthroughOwnsTrack();
}

bool PlayerSession::RecoverAudioDevice() noexcept {
    if (!audioRenderer_ || !audioRenderer_->RestartRequested()) return false;
    const auto paused = snapshot_.state != FFF3FPState::Playing;
    const auto position = std::max<std::int64_t>(0, ClockPosition());
    auto reason = audioRenderer_->LastError();
    std::string error;
    auto result = RecreateAudioRenderer(audioEndpointId_, audioExclusive_, paused, error);
    auto exclusiveError = std::string{};
    bool fellBackToShared = false;
    if (result != FFFResult::Success && audioExclusive_) {
        exclusiveError = std::move(error);
        result = RecreateAudioRenderer(audioEndpointId_, false, paused, error);
        if (result == FFFResult::Success) {
            audioExclusive_ = false;
            fellBackToShared = true;
        }
    }
    if (result != FFFResult::Success) {
        Fail(result, error.empty() ? "Could not reopen the Windows audio output device." :
            std::move(error), "audio-device-recovery");
        return true;
    }
    snapshot_.position100ns = position;
    // Device hot switch: the new endpoint's format support is
    // unknown, so an engaged lane re-walks the whole TryOpen path on the next
    // packet instead of assuming the old decision still holds.
    if (ptLane_.Engaged()) ptLane_.RearmForReopen();
    if (fellBackToShared && PassthroughOwnsTrack()) {
        // The endpoint no longer accepted the burst format. Do not let the
        // re-armed lane seize exclusive mode again on the next packet; restore
        // the authorized PCM route on the shared renderer instead.
        ptLane_.Disarm();
        ptArmedCodec_ = 0;
        ReleasePassthroughParserState();
        snapshot_.audioPassthroughActive = 0;
        snapshot_.audioPassthroughMode = 0;
        snapshot_.audioPassthroughCodec = 0;
        ptMutexHintEmitted_ = false;
        OpenPendingLicensedSpatialAudioDecoder();
    }
    DoSeek(position);
    RebuildMediaInfo();
    Emit(FFF3FPEvent::DeviceChanged,
        "{\"type\":\"audio\",\"recovered\":true,\"exclusive\":" +
        std::string(audioExclusive_ ? "true" : "false") + ",\"reason\":\"" +
        EscapeJson(reason.empty() ? "The Windows audio output device changed." : reason) + "\"}");
    if (fellBackToShared) {
        ReportError(FFFResult::DeviceFailure,
            exclusiveError.empty() ?
                "The new audio device does not support the active exclusive format; playback continued in shared mode." :
                exclusiveError + " Playback continued in shared mode.",
            "audio-device-recovery");
    }
    return true;
}

bool PlayerSession::RecoverVideoDevice() noexcept {
    if (!videoRenderer_.DeviceRecoveryRequested()) return false;
    // A driver stuck in a TDR storm re-loses the device as fast as it is rebuilt;
    // the loops above (and the render that follows) would otherwise rebuild the
    // device forever. Cap the streak within a window and surface a failure
    // instead of hammering the GPU.
    constexpr std::uint32_t kMaxVideoRecoveryStreak = 5;
    constexpr std::uint64_t kRecoveryStreakWindowMs = 20000;
    const auto nowMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    if (videoRecoveryLastSteadyMs_.load() != 0 &&
        nowMs - videoRecoveryLastSteadyMs_.load() > kRecoveryStreakWindowMs)
        videoRecoveryStreakCount_.store(0);
    videoRecoveryLastSteadyMs_.store(nowMs);
    if (videoRecoveryStreakCount_.fetch_add(1) >= kMaxVideoRecoveryStreak) {
        videoRenderer_.ClearDeviceRecoveryRequest();
        Fail(FFFResult::DeviceFailure,
            "The graphics device kept failing after repeated recovery attempts; playback stopped. "
            "Close and reopen the file to try again.",
            "video-device-recovery");
        return true;
    }
    StopSoftwareVideoDecode();

    const auto previousState = state_.load();
    const auto wasPlaying = previousState == FFF3FPState::Playing;
    const auto resumePosition = std::max<std::int64_t>(0,
        wasPlaying ? ClockPosition() : snapshot_.position100ns);
    auto redrawPosition = resumePosition;
    if (previousState == FFF3FPState::Ended && format_ != nullptr && videoStream_ >= 0 &&
        snapshot_.framePts != AV_NOPTS_VALUE) {
        redrawPosition = std::max<std::int64_t>(0,
            StreamTimestampPosition100ns(format_, videoStream_, snapshot_.framePts));
    }
    const auto reason = videoRenderer_.LastError();
    SuspendAudioRenderer(false);

    ClearVideoQueue();
    if (videoDecodeFrame_ != nullptr) av_frame_unref(videoDecodeFrame_);
    if (videoTransferFrame_ != nullptr) av_frame_unref(videoTransferFrame_);
    if (videoDecoder_ != nullptr) FreeDecoderContext(&videoDecoder_);

    FFFResult result = FFFResult::DeviceFailure;
    {
        // SetTimedTextLayer can run outside the session queue. Keep it from
        // restarting the presenter while the old device is being dismantled.
        std::unique_lock contentLock(timedTextContentMutex_);
        constexpr int MaximumRecreateAttempts = 20;
        for (int attempt = 0; attempt < MaximumRecreateAttempts && !terminate_; ++attempt) {
            result = videoRenderer_.RecreateDeviceResources();
            if (result == FFFResult::Success) break;
            Sleep(attempt == 0 ? 50 : 200);
        }
    }
    if (terminate_) return true;
    if (result != FFFResult::Success) {
        Fail(result, videoRenderer_.LastError().empty()
            ? "Could not recreate the D3D11 playback device." : videoRenderer_.LastError(),
            "video-device-recovery");
        return true;
    }

    bool hardwareFallback = false;
    std::string hardwareFailureReason;
    if (format_ != nullptr && videoStream_ >= 0) {
        // The device is new, so a stream the GPU refused before is worth asking about
        // again -- unless the refusal was about the stream rather than the device, in
        // which case it is remembered and the attempt is skipped here too. The still
        // JPEG CPU policy from the open path applies here as well: device recovery
        // must not re-open the hardware session the policy already declined for a
        // picture that decodes on the CPU just fine.
        const bool stillJpegCpuPolicy = staticImage_ && !StillJpegHardwareEnabled() &&
            IsJpegCodec(format_->streams[videoStream_]->codecpar->codec_id);
        const auto tryHardware = decodeMode_ == FFF3FPDecodeMode::D3D11 &&
            !HardwareRouteKnownUnsupported(format_->streams[videoStream_]) && !stillJpegCpuPolicy;
        if (tryHardware) {
            result = OpenHardwareVideoDecoder(format_, videoStream_, &videoDecoder_,
                &hardwareFailureReason);
            if (result != FFFResult::Success) {
                result = OpenDecoder(format_, videoStream_, true, &videoDecoder_,
                    -1, nullptr, false);
                hardwareFallback = result == FFFResult::Success;
            }
        } else {
            result = OpenDecoder(format_, videoStream_, true, &videoDecoder_,
                -1, nullptr, false);
            if (result == FFFResult::Success && decodeMode_ == FFF3FPDecodeMode::D3D11) {
                hardwareFallback = true;
                hardwareFailureReason = stillJpegCpuPolicy
                    ? "The still-image CPU decode policy applies to this stream; playback is using CPU decoding."
                    : "The GPU decoder was rejected for this stream earlier in this session; playback is using CPU decoding.";
            }
        }
        if (result != FFFResult::Success) {
            Fail(result, "Could not reopen the video decoder after rebuilding the graphics device.",
                "video-device-recovery");
            return true;
        }
        snapshot_.decodeMode = decodeMode_ == FFF3FPDecodeMode::D3D11 && !hardwareFallback
            ? FFF3FPDecodeMode::Gpu : FFF3FPDecodeMode::Cpu;
        if (staticImage_ && stillImageFrame_ != nullptr && IsHardwareFrame(stillImageFrame_)) {
            // The retained still names surfaces owned by the device that was just lost,
            // so it cannot be redrawn. Drop it and decode the picture again below.
            av_frame_unref(stillImageFrame_);
        }
        if (staticImage_ && stillImageFrame_ == nullptr) {
            const auto* stream = format_->streams[videoStream_];
            const auto start = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
            if (av_seek_frame(format_, videoStream_, start, AVSEEK_FLAG_BACKWARD) >= 0)
                avcodec_flush_buffers(videoDecoder_);
            const auto decodeResult = DecodeInitialFrame();
            if (decodeResult != FFFResult::Success) {
                Fail(decodeResult, "Could not re-decode the still image after rebuilding the graphics device.",
                    "video-device-recovery");
                return true;
            }
        } else if (staticImage_ && stillImageFrame_ != nullptr) {
            // imageMode selects the still-image scaling policy: enlarge by pixel
            // blocks, which keeps a picture's own pixel grid crisp, instead of the
            // smooth interpolation video wants.
            const auto renderResult = videoRenderer_.Render(stillImageFrame_,
                HdrProcessor::kUnknownFrameIndex, true, false, false, true);
            if (renderResult != FFFResult::Success) {
                if (renderResult == FFFResult::DeviceFailure &&
                    videoRenderer_.RequestRecoveryIfDeviceLost()) return true;
                Fail(renderResult, videoRenderer_.LastError(), "video-device-recovery");
                return true;
            }
        } else {
            DoSeek(redrawPosition);
            DecodeUntilSeekTarget();
        }
        if (videoRenderer_.DeviceRecoveryRequested() || state_.load() == FFF3FPState::Failed)
            return true;
    } else if (coverArtFrame_ != nullptr) {
        const auto renderResult = videoRenderer_.Render(coverArtFrame_, HdrProcessor::kUnknownFrameIndex, true, true);
        if (renderResult != FFFResult::Success) {
            if (renderResult == FFFResult::DeviceFailure &&
                videoRenderer_.RequestRecoveryIfDeviceLost()) return true;
            Fail(renderResult, videoRenderer_.LastError(), "video-device-recovery");
            return true;
        }
    }

    if (previousState == FFF3FPState::Ended) {
        snapshot_.position100ns = resumePosition;
        ResetClock(resumePosition);
    }
    ApplyAudioPlaybackPause(wasPlaying);
    RebuildMediaInfo();
    PublishSnapshot();
    std::ostringstream json;
    json << "{\"type\":\"video\",\"recovered\":true,\"decodeMode\":"
         << static_cast<unsigned>(snapshot_.decodeMode)
         << ",\"hardwareFallback\":" << (hardwareFallback ? "true" : "false")
         << ",\"reason\":\"" << EscapeJson(hardwareFallback && !hardwareFailureReason.empty()
            ? hardwareFailureReason
            : (reason.empty() ? "The Windows graphics device changed." : reason)) << "\"}";
    Emit(FFF3FPEvent::DeviceChanged, json.str());
    return true;
}

FFFResult PlayerSession::SetAudioEndpoint(const char* endpoint) noexcept {
    // A burst renderer owns the exclusive endpoint and its module state is
    // tied to that device. Recreating a PCM renderer underneath it would leave
    // the lane engaged with nowhere to write bursts; require an explicit
    // passthrough exit before moving the endpoint.
    if (PassthroughOwnsTrack()) {
        EmitPassthroughMutexHint("SetAudioEndpoint");
        return FFFResult::InvalidState;
    }
    const auto value = endpoint == nullptr ? std::wstring{} : FromUtf8(endpoint);
    Enqueue([this, value] {
        if (!audioRenderer_) {
            audioEndpointId_ = value;
            return;
        }
        const auto previousEndpoint = audioEndpointId_;
        const auto paused = snapshot_.state != FFF3FPState::Playing;
        const auto position = std::max<std::int64_t>(0, ClockPosition());
        std::string error;
        const auto result = RecreateAudioRenderer(value, audioExclusive_, paused, error);
        if (result != FFFResult::Success) {
            std::string restoreError;
            if (RecreateAudioRenderer(previousEndpoint, audioExclusive_, paused, restoreError) ==
                FFFResult::Success) {
                DoSeek(position);
                RebuildMediaInfo();
                ReportError(result, error.empty() ? "Could not open the selected audio endpoint." :
                    std::move(error), "audio-endpoint");
            } else {
                Fail(result, restoreError.empty() ? "Could not restore the previous audio endpoint." :
                    std::move(restoreError), "audio-endpoint");
            }
            return;
        }
        audioEndpointId_ = value;
        snapshot_.position100ns = position;
        DoSeek(position);
        RebuildMediaInfo();
        Emit(FFF3FPEvent::DeviceChanged,
            std::string("{\"type\":\"audio\",\"default\":") +
            (audioEndpointId_.empty() ? "true}" : "false}"));
    });
    return FFFResult::Success;
}
FFFResult PlayerSession::SetAudioExclusiveMode(const bool exclusive) noexcept {
    const auto state = state_.load();
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused && state != FFF3FPState::Ended) return FFFResult::InvalidState;
    // Leaving exclusive while a burst lane owns the track would make the
    // renderer PCM underneath an engaged module. The host must disable
    // passthrough first; AUTO mode cannot silently downgrade the transport.
    if (!exclusive && PassthroughOwnsTrack() && ptLane_.Mode() != FFF3FP_PT_MODE_OFF) {
        EmitPassthroughMutexHint("SetAudioExclusiveMode");
        return FFFResult::InvalidState;
    }
    Enqueue([this, exclusive] {
        if (audioExclusive_ == exclusive) {
            if (exclusive && snapshot_.state != FFF3FPState::Playing)
                SuspendAudioRenderer(true);
            if (exclusive) ArmPassthroughForCurrentTrack();
            Emit(FFF3FPEvent::DeviceChanged, std::string("{\"type\":\"audio\",\"exclusive\":") +
                (exclusive ? "true}" : "false}"));
            return;
        }
        if (exclusive && snapshot_.state != FFF3FPState::Playing) {
            // Exclusive mode is a preference while paused. Do not reserve the
            // endpoint until playback actually starts.
            audioExclusive_ = true;
            SuspendAudioRenderer(true);
            ArmPassthroughForCurrentTrack();
            Emit(FFF3FPEvent::DeviceChanged,
                "{\"type\":\"audio\",\"exclusive\":true,\"releasedWhilePaused\":true}");
            return;
        }
        if (!audioRenderer_) {
            audioExclusive_ = exclusive;
            if (exclusive) ArmPassthroughForCurrentTrack();
            Emit(FFF3FPEvent::DeviceChanged, std::string("{\"type\":\"audio\",\"exclusive\":") +
                (exclusive ? "true}" : "false}"));
            return;
        }
        const auto paused = snapshot_.state != FFF3FPState::Playing;
        const auto position = std::max<std::int64_t>(0, ClockPosition());
        snapshot_.position100ns = position;
        std::string message;
        const auto result = RecreateAudioRenderer(audioEndpointId_, exclusive, paused, message);
        if (result != FFFResult::Success) {
            // Restore the previous renderer so an unsupported exclusive format
            // cannot turn a working session into a silent session.
            std::string restoreError;
            if (RecreateAudioRenderer(audioEndpointId_, audioExclusive_, paused, restoreError) ==
                FFFResult::Success) {
                DoSeek(position);
                RebuildMediaInfo();
            } else {
                Fail(result, restoreError.empty() ? "Could not restore shared-mode audio playback." :
                    std::move(restoreError), "audio-exclusive-mode");
                return;
            }
            if (exclusive) {
                const auto reason = message.empty()
                    ? std::string("The selected endpoint rejected exclusive mode.")
                    : std::move(message);
                Emit(FFF3FPEvent::DeviceChanged,
                    "{\"type\":\"audio\",\"exclusive\":false,\"exclusiveFallback\":true,\"reason\":\"" +
                    EscapeJson(reason + " Playback continued in shared mode.") + "\"}");
            } else {
                Emit(FFF3FPEvent::DeviceChanged, std::string("{\"type\":\"audio\",\"exclusive\":") +
                    (audioExclusive_ ? "true}" : "false}"));
                ReportError(result, message.empty() ? "The selected endpoint rejected shared mode." : message,
                    "audio-exclusive-mode");
            }
            return;
        }
        audioExclusive_ = exclusive;
        DoSeek(position);
        if (exclusive) ArmPassthroughForCurrentTrack();
        RebuildMediaInfo();
        Emit(FFF3FPEvent::DeviceChanged, std::string("{\"type\":\"audio\",\"exclusive\":") +
            (exclusive ? "true}" : "false}"));
    });
    return FFFResult::Success;
}
FFFResult PlayerSession::SetPlaybackRate(const double rate) noexcept {
    if (!std::isfinite(rate) || rate < 0.1 || rate > 5.0) return FFFResult::InvalidArgument;
    // Mutual exclusion with the bitstream route: bursts are
    // opaque carrier bytes -- there is no PCM to time-stretch, and a seek-driven
    // re-anchor of the tempo graph would corrupt the burst clock. Chosen over
    // "queue until fallback" because a queued rate change would silently apply
    // at an unpredictable moment after an uncontrolled fallback; a refusal is
    // deterministic and the host UI disables the control while engaged.
    if (PassthroughBlocksPcmControls()) {
        EmitPassthroughMutexHint("SetPlaybackRate");
        return FFFResult::InvalidState;
    }
    Enqueue([this, rate] {
        if (rate == playbackRate_.load()) return;
        const auto state = state_.load();
        const auto position = state == FFF3FPState::Playing ? ClockPosition() : snapshot_.position100ns;
        const auto previous = playbackRate_.load();
        playbackRate_ = rate;
        // A paused audio-only pipeline has no video frame to re-present and no
        // queued audio to re-time; seeking here only re-enters the demuxer after
        // the paused seek's input pump has already raced the short WAV to EOF,
        // which surfaced a spurious "reader was rolled back" error. The new rate
        // takes effect when playback resumes.
        const bool pausedAudioOnly = state != FFF3FPState::Playing && videoStream_ < 0;
        if (format_ && !staticImage_ && !pausedAudioOnly && !snapshot_.waitingForInput &&
            DoSeek(position) != FFFResult::Success) playbackRate_ = previous;
        if (format_) RebuildMediaInfo();
        PublishSnapshot();
    });
    return FFFResult::Success;
}
FFFResult PlayerSession::SetMonoAudio(const bool enabled) noexcept {
    // Mutual exclusion with the bitstream route: folding bursts to mono is
    // stream decoding, which the neutral kernel deliberately cannot do (and the
    // renderer's bitstream path bypasses ApplyGain entirely). Direct refusal for
    // the same deterministic-visibility reason as SetPlaybackRate above.
    if (enabled && PassthroughBlocksPcmControls()) {
        EmitPassthroughMutexHint("SetMonoAudio");
        return FFFResult::InvalidState;
    }
    Enqueue([this, enabled] {
        monoAudio_ = enabled;
        if (audioRenderer_) audioRenderer_->SetMonoAudio(enabled);
    });
    return FFFResult::Success;
}

FFFResult PlayerSession::SetAudioBinauralPolicy(const std::uint32_t policy) noexcept {
    // Three values only. Anything else is refused before it moves, so a bad call
    // cannot leave the session and the renderer disagreeing about the route.
    if (policy > 2u) return FFFResult::InvalidArgument;
    // A bitstream endpoint has no decoded bed to fold binaurally. Refuse the
    // live change; the host re-applies the policy after leaving passthrough.
    if (PassthroughBlocksPcmControls()) {
        EmitPassthroughMutexHint("SetAudioBinauralPolicy");
        return FFFResult::InvalidState;
    }
    // Stored on the API thread: the read-back must see the new policy even when the
    // worker is blocked, and the renderer rebuild path reads this member rather than
    // whatever the dying renderer happened to hold.
    binauralPolicy_.store(policy, std::memory_order_release);
    Enqueue([this, policy] {
        if (audioRenderer_) audioRenderer_->SetBinauralPolicy(policy);
    });
    return FFFResult::Success;
}

void PlayerSession::GetAudioBinauralStatus(std::uint32_t& policy,
    std::uint32_t& formFactor, std::uint32_t& wanted,
    std::uint32_t& available) const noexcept {
    policy = binauralPolicy_.load(std::memory_order_acquire);
    formFactor = audioRuntimeState_.endpointFormFactor.load(std::memory_order_relaxed);
    // One rule, shared with the renderer's per-frame decision: the two must agree or
    // the badge would describe a route the audio thread is not taking. Since the
    // 2026-11-12 product decision the automatic policy keys on the endpoint's mix
    // channel count (2 => binaural default), not the form factor.
    wanted = PlayerWasapiRenderer::BinauralWantedFor(policy,
        audioRuntimeState_.endpointChannels.load(std::memory_order_relaxed)) ? 1u : 0u;
    // Whether the seam can act at all right now: a plug is installed and the device
    // is a stereo endpoint. Both come from published state, never from the renderer.
    available = (audioRuntimeState_.plugInstalled.load(std::memory_order_relaxed) != 0u &&
        audioRuntimeState_.endpointChannels.load(std::memory_order_relaxed) == 2u) ? 1u : 0u;
}

void PlayerSession::ResetTempo(const std::int64_t position) noexcept {
    if (tempoGraph_) avfilter_graph_free(&tempoGraph_);
    tempoInput_ = nullptr;
    tempoOutput_ = nullptr;
    tempoSamples_ = 0;
    tempoOrigin_.store(position, std::memory_order_relaxed);
    tempoOutputPending_ = false;
    tempoEofSent_ = false;
    tempoDrained_ = false;
    audioDecoderDrained_ = false;
    externalAudioDrained_ = false;
    audioClockFinished_ = false;
    audioSourceDrained_ = false;
    audioDecoderFlushSent_ = false;
    audioOutputFinalizationStarted_ = false;
    moduleAudioOutputPending_ = false;
    moduleAudioDrainSent_ = false;
    externalAudioSourceDrained_ = false;
    externalAudioInputEnded_ = false;
    externalAudioDecoderFlushSent_ = false;
    audioDecoderOutputPending_ = false;
    externalAudioDecoderOutputPending_ = false;
}

bool PlayerSession::PumpTempoOutput() noexcept {
    if (!tempoGraph_ || !tempoOutput_) {
        tempoOutputPending_ = false;
        if (tempoEofSent_) tempoDrained_ = true;
        return false;
    }
    if (!AudioNeedsData()) return false;
    auto* output = av_frame_alloc();
    if (output == nullptr) {
        Fail(FFFResult::NativeFailure, "Could not allocate a tempo output frame.", "audio-tempo");
        return true;
    }
    const auto result = av_buffersink_get_frame(tempoOutput_, output);
    if (result >= 0) {
        const auto origin = tempoOrigin_.load(std::memory_order_relaxed);
        const auto outputPosition = SaturatingAddInt64(origin,
            av_rescale(tempoSamples_, TicksPerSecond, output->sample_rate));
        const auto queued = audioRenderer_->Enqueue(output, outputPosition, 0);
        tempoSamples_ = SaturatingAddInt64(tempoSamples_, output->nb_samples);
        tempoOutputPending_ = true; // resume the graph before accepting another input frame
        av_frame_free(&output);
        if (queued != FFFResult::Success) {
            Fail(queued, audioRenderer_->LastError(), "audio-tempo");
        }
        return true;
    }
    av_frame_free(&output);
    if (result == AVERROR(EAGAIN)) {
        tempoOutputPending_ = false;
        return false;
    }
    if (result == AVERROR_EOF) {
        tempoOutputPending_ = false;
        tempoDrained_ = true;
        return true;
    }
    tempoOutputPending_ = false;
    Fail(FFFResult::FfmpegFailure,
        "The tempo output could not be read: " + FfmpegError(result), "audio-tempo");
    return true;
}
bool PlayerSession::EnsureSpatialAudioBridge(std::string& error) noexcept {
    if (audioRenderer_ == nullptr) return false;
    const auto channels = static_cast<std::uint32_t>(audioRenderer_->OutputChannels());
    const auto sampleRate = static_cast<std::uint32_t>(audioRenderer_->OutputSampleRate());
    if (channels == 0 || sampleRate == 0) return false;
    if (spatialAudioBridge_ == nullptr) {
        try {
            spatialAudioBridge_ = std::make_unique<FFFPlayer::Spatial::SpatialAudioBridge>();
        } catch (...) {
            error = "Could not allocate the spatial audio bridge.";
            return false;
        }
    }
    auto& monitor = audioRuntimeState_.monitor;
    const auto segment = monitor.Segment();
    if (monitorSegment_ != segment) {
        spatialAudioBridge_->ResetProgramme();
        monitorSegment_ = segment;
    }
    spatialAudioBridge_->SetProgrammeEnabled(monitor.Subscribed());
    spatialAudioBridge_->SetElementLoudnessEnabled(monitor.Subscribed());
    const auto config = spatialAudioBridge_->Config();
    const auto target = monitor.Target();
    const auto form = audioRuntimeState_.endpointFormFactor.load();
    const auto policy = binauralPolicy_.load();
    const bool headphone = channels == 2 && (target == 2 || (target == 0 &&
        (policy == 1 || (policy == 0 && (form == 3 || form == 5)))));
    if (config.sampleRate == sampleRate && config.outputChannels == channels && config.headphone == headphone) {
        // A bridge that already matches may have been built before the IAMF
        // loudness was known; keep its normalisation trim in sync.
        float gainDb = 0.0f;
        {
            std::lock_guard lock(spatialIamfMutex_);
            gainDb = spatialIamfInfo_.normalizationGainDb;
        }
        spatialAudioBridge_->SetNormalizationGainDb(gainDb);
        SyncMonitorControls();
        return true;
    }
    if (!spatialAudioBridge_->Configure(sampleRate, channels, error, headphone)) return false;
    // The host may have tuned bass/limiter/HRTF before an endpoint existed; the
    // first spatial frame must already use those values instead of the defaults.
    FFFPlayer::Spatial::SpatialRenderConfig tuning;
    {
        std::lock_guard lock(spatialRenderMutex_);
        tuning = spatialRenderTuning_;
    }
    if (!spatialAudioBridge_->ApplyTuning(tuning, error)) return false;
    {
        std::lock_guard lock(spatialSpeakerCalibrationMutex_);
        for (const auto& calibration : spatialSpeakerCalibration_)
            spatialAudioBridge_->SetSpeakerCalibration(calibration);
    }
    {
        float gainDb = 0.0f;
        {
            std::lock_guard lock(spatialIamfMutex_);
            gainDb = spatialIamfInfo_.normalizationGainDb;
        }
        spatialAudioBridge_->SetNormalizationGainDb(gainDb);
    }
    const auto applied = spatialAudioBridge_->Config();
    {
        std::lock_guard lock(spatialRenderMutex_);
        spatialRenderHeadphone_ = applied.headphone;
        spatialRenderEndpointReady_ = true;
        spatialRenderSampleRate_ = sampleRate;
        spatialRenderOutputChannels_ = channels;
    }
    SyncMonitorControls();
    return true;
}

void PlayerSession::ReleaseSpatialAudioBridge() noexcept {
    {
        std::lock_guard lock(spatialRenderMutex_);
        spatialRenderEndpointReady_ = false;
        spatialRenderHeadphone_ = false;
        spatialRenderSampleRate_ = 0;
        spatialRenderOutputChannels_ = 0;
    }
    {
        std::lock_guard lock(spatialMeterMutex_);
        spatialMeter_ = {};
    }
    {
        std::lock_guard lock(spatialElementMeterMutex_);
        spatialElementMetersCache_.clear();
    }
    {
        std::lock_guard lock(spatialElementLoudnessMutex_);
        spatialElementLoudnessCache_.clear();
    }
    {
        std::lock_guard lock(spatialLoudnessMutex_);
        spatialLoudness_ = {};
    }
    if (spatialAudioBridge_ == nullptr) return;
    RevokeMonitorControls();
    spatialAudioBridge_->Reset();
    spatialAudioBridge_.reset();
}

void PlayerSession::ClearFallbackSpatialScene() noexcept {
    if (spatialAudioBridge_) spatialAudioBridge_->ClearSpatialScene();
    std::scoped_lock lock(spatialElementMutex_, spatialMeterMutex_,
        spatialElementMeterMutex_, spatialElementLoudnessMutex_);
    spatialElementsCache_.clear();
    spatialMeter_ = {};
    spatialElementMetersCache_.clear();
    spatialElementLoudnessCache_.clear();
}

void PlayerSession::PublishSpatialMeter() noexcept {
    if (spatialAudioBridge_ == nullptr) return;
    const auto meter = spatialAudioBridge_->Meters();
    const auto elements = spatialAudioBridge_->ElementMeters();
    const auto elementLoudness = spatialAudioBridge_->ElementLoudness();
    const auto loudness = spatialAudioBridge_->LoudnessMeters();
    {
        std::lock_guard lock(spatialMeterMutex_);
        spatialMeter_ = meter;
    }
    {
        std::lock_guard lock(spatialElementMeterMutex_);
        spatialElementMetersCache_ = elements;
    }
    {
        std::lock_guard lock(spatialElementLoudnessMutex_);
        spatialElementLoudnessCache_ = elementLoudness;
    }
    {
        std::lock_guard lock(spatialLoudnessMutex_);
        spatialLoudness_ = loudness;
    }
}

FFFResult PlayerSession::TempoAudio(AVFrame* frame, const std::int64_t position,
    const std::int64_t timestampResolution) noexcept {
    return TempoAudio(frame, position, timestampResolution, position);
}

FFFResult PlayerSession::TempoAudio(AVFrame* frame, const std::int64_t position,
    const std::int64_t timestampResolution, const std::int64_t tapPosition) noexcept {
    if (tempoOutputPending_ && frame != nullptr) {
        // A caller must resume sink output before feeding another source frame;
        // otherwise a long atempo burst would migrate into the filter graph.
        return FFFResult::InvalidState;
    }
    if (frame == nullptr && tempoGraph_ == nullptr) {
        tempoDrained_ = true;
        return FFFResult::Success;
    }
    // Native multichannel PCM enters the one 3FP spatial engine before tempo and
    // bed routing. Stereo sources and pre-spatialized module frames stay on the
    // legacy path; a stereo endpoint is the automatic binaural target.
    const auto handoff = FFFPlayer::AudioPipeline::PreparePcm(frame,
        [this, tapPosition](const AVFrame* source) noexcept {
            if (asrTapWorker_) asrTapWorker_->Produce(source, tapPosition);
        },
        [this, position](AVFrame* source) noexcept -> AVFrame* {
            std::string spatialError;
            if (EnsureSpatialAudioBridge(spatialError)) {
                // Measure the original source, never its rendered replacement.
                if (audioRuntimeState_.monitor.Subscribed())
                    spatialAudioBridge_->MeasurePcm(source, position, programmeObserver_);
                if (spatialAudioBridge_->ShouldProcess(source)) {
                    auto* rendered = spatialAudioBridge_->Process(source, position, spatialError);
                    PublishSpatialMeter();
                    return rendered;
                }
            }
            return nullptr;
        });
    frame = handoff.frame;
    auto freeSpatialFrame = [](AVFrame* value) noexcept {
        if (value != nullptr) av_frame_free(&value);
    };
    std::unique_ptr<AVFrame, decltype(freeSpatialFrame)> spatialGuard(handoff.replacement, freeSpatialFrame);

    const double rate = playbackRate_.load();
    if (rate == 1.0 && frame != nullptr)
        return audioRenderer_->Enqueue(frame, position, timestampResolution);
    auto origin = tempoOrigin_.load(std::memory_order_relaxed);
    if (!tempoGraph_) {
        if (!frame) { tempoDrained_ = true; return FFFResult::Success; }
        if (position != AV_NOPTS_VALUE) {
            origin = std::max(origin, position);
            tempoOrigin_.store(origin, std::memory_order_relaxed);
        }
        // Publish only a fully configured graph; failed construction must remain retryable.
        AVFilterGraph* graph = avfilter_graph_alloc();
        if (!graph) return FFFResult::NativeFailure;
        const auto abandon = [&graph]() noexcept { avfilter_graph_free(&graph); return FFFResult::FfmpegFailure; };
        AVFilterContext* graphInput = nullptr;
        AVFilterContext* graphSink = nullptr;
        char layout[128]{};
        AVChannelLayout channels{};
        auto layoutResult = 0;
        if (frame->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC)
            av_channel_layout_default(&channels, frame->ch_layout.nb_channels);
        else
            layoutResult = av_channel_layout_copy(&channels, &frame->ch_layout);
        if (layoutResult >= 0) layoutResult = av_channel_layout_describe(&channels, layout, sizeof(layout));
        av_channel_layout_uninit(&channels);
        if (layoutResult < 0) return abandon();
        std::ostringstream args;
        args << "time_base=1/" << frame->sample_rate << ":sample_rate=" << frame->sample_rate
             << ":sample_fmt=" << av_get_sample_fmt_name(static_cast<AVSampleFormat>(frame->format)) << ":channel_layout=" << layout;
        if (avfilter_graph_create_filter(&graphInput, avfilter_get_by_name("abuffer"), "input", args.str().c_str(), nullptr, graph) < 0 ||
            avfilter_graph_create_filter(&graphSink, avfilter_get_by_name("abuffersink"), "output", nullptr, nullptr, graph) < 0) return abandon();
        AVFilterContext* previous = graphInput;
        double remainder = rate;
        int index = 0;
        do {
            const auto factor = std::clamp(remainder, 0.5, 2.0);
            AVFilterContext* filter = nullptr;
            const auto name = "tempo" + std::to_string(index++);
            const auto factorText = std::to_string(factor);
            if (avfilter_graph_create_filter(&filter, avfilter_get_by_name("atempo"), name.c_str(), factorText.c_str(), nullptr, graph) < 0 ||
                avfilter_link(previous, 0, filter, 0) < 0) return abandon();
            previous = filter;
            remainder /= factor;
        } while (std::abs(remainder - 1.0) > 0.00001);
        if (avfilter_link(previous, 0, graphSink, 0) < 0 || avfilter_graph_config(graph, nullptr) < 0) return abandon();
        tempoGraph_ = graph;
        tempoInput_ = graphInput;
        tempoOutput_ = graphSink;
    }
    if (frame == nullptr) {
        if (tempoEofSent_) return FFFResult::Success;
        const auto sent = av_buffersrc_add_frame_flags(tempoInput_, nullptr, 0);
        if (sent < 0 && sent != AVERROR_EOF) return FFFResult::FfmpegFailure;
        tempoEofSent_ = true;
        tempoOutputPending_ = true;
        return FFFResult::Success;
    }
    AVFrame* input = av_frame_clone(frame);
    if (frame && !input) return FFFResult::NativeFailure;
    if (input) {
        if (input->ch_layout.order == AV_CHANNEL_ORDER_UNSPEC) {
            const auto count = input->ch_layout.nb_channels;
            av_channel_layout_uninit(&input->ch_layout);
            av_channel_layout_default(&input->ch_layout, count);
        }
        const auto trimSamples = position != AV_NOPTS_VALUE && position < origin
            ? av_rescale_rnd(SaturatingSubInt64(origin, position), input->sample_rate, 10000000, AV_ROUND_UP) : 0;
        if (trimSamples < 0) { av_frame_free(&input); return FFFResult::FfmpegFailure; }
        const auto skipped = std::min<std::int64_t>(input->nb_samples, trimSamples);
        if (skipped >= input->nb_samples) { av_frame_free(&input); return FFFResult::Success; }
        if (skipped) {
            const auto format = static_cast<AVSampleFormat>(input->format);
            const auto planar = av_sample_fmt_is_planar(format);
            const auto planes = planar ? input->ch_layout.nb_channels : 1;
            const auto offset = skipped * av_get_bytes_per_sample(format) * (planar ? 1 : input->ch_layout.nb_channels);
            for (int plane = 0; plane < planes; ++plane) {
                input->extended_data[plane] += offset;
                if (plane < AV_NUM_DATA_POINTERS) input->data[plane] = input->extended_data[plane];
            }
            input->nb_samples -= static_cast<int>(skipped);
        }
        const auto relativePts = position == AV_NOPTS_VALUE ? AV_NOPTS_VALUE :
            av_rescale_q(SaturatingSubInt64(position, origin), AVRational{1, 10000000}, AVRational{1, frame->sample_rate});
        input->pts = relativePts == AV_NOPTS_VALUE ? AV_NOPTS_VALUE : SaturatingAddInt64(relativePts, skipped);
    }
    const auto sent = av_buffersrc_add_frame_flags(tempoInput_, input, AV_BUFFERSRC_FLAG_KEEP_REF);
    av_frame_free(&input);
    if (sent < 0) return FFFResult::FfmpegFailure;
    tempoOutputPending_ = true;
    return PumpTempoOutput() ? (state_.load() == FFF3FPState::Failed
        ? FFFResult::FfmpegFailure : FFFResult::Success) : FFFResult::Success;
}

FFFResult PlayerSession::SetAudioLoudness(const bool enabled, const int targetLufs, const int rangeLu) noexcept {
    if (targetLufs < -24 || targetLufs > -12 || rangeLu < 1 || rangeLu > 10) return FFFResult::InvalidArgument;
    if (PassthroughBlocksPcmControls()) {
        EmitPassthroughMutexHint("SetAudioLoudness");
        return FFFResult::InvalidState;
    }
    Enqueue([this, enabled, targetLufs, rangeLu] {
        loudnessEnabled_ = enabled;
        loudnessTargetLufs_ = targetLufs;
        loudnessRangeLu_ = rangeLu;
        if (audioRenderer_) audioRenderer_->SetLoudness(enabled, targetLufs, rangeLu);
    });
    return FFFResult::Success;
}

FFFResult PlayerSession::SetVolume(const float volume, const bool muted) noexcept {
    if (!std::isfinite(volume) || volume < 0 || volume > 1) return FFFResult::InvalidArgument;
    // The burst path bypasses the renderer's gain/mute stage: pretending the
    // change applies would make the UI lie about a control that cannot reach
    // the bitstream.
    if (PassthroughBlocksPcmControls()) {
        EmitPassthroughMutexHint("SetVolume");
        return FFFResult::InvalidState;
    }
    Enqueue([this, volume, muted] { volume_ = volume; muted_ = muted; if (audioRenderer_) audioRenderer_->SetVolume(volume_, muted_); });
    return FFFResult::Success;
}

FFFResult PlayerSession::SetAudioRenderPlug(const FFF3FPAudioRenderPlug* const plug) noexcept {
    // Validate on the caller's thread, before anything moves: a struct that is not
    // this ABI's size/version, or a table with a missing entry, is refused and the
    // installed plug stays exactly as it was. Same "a bad call cannot half-apply"
    // rule the metadata injection entry points already follow.
    //
    // `context` is part of that rule: the contract requires every pointer except
    // destroy to be non-null, and a null context used to pass validation only to be
    // filtered later by SelectBedRoute's `plug_.context != nullptr` guard -- the bed
    // then fell back forever and every frame was counted as a decline, which reads
    // exactly like a plug that refuses. A malformed plug must fail at install.
    if (plug != nullptr && (plug->size != sizeof(FFF3FPAudioRenderPlug) ||
        plug->version != FFF3FP_AUDIO_PLUG_VERSION || plug->supports == nullptr ||
        plug->render == nullptr || plug->reset == nullptr || plug->context == nullptr))
        return FFFResult::InvalidArgument;
    // Mutual exclusion with the bitstream route: a bed renderer consumes decoded
    // PCM frames, and while the lane owns the track no decoded frame exists. The
    // install itself would only take effect after the fallback re-opens the
    // decoder; refusing now keeps "what did my plug install do" answerable.
    if (plug != nullptr && PassthroughBlocksPcmControls()) {
        EmitPassthroughMutexHint("SetAudioRenderPlug");
        return FFFResult::InvalidState;
    }
    {
        std::lock_guard lock(audioPlugMutex_);
        if (audioPlugInstalled_) {
            // Parked, not released: a worker pass frees it, so the release can never
            // land on top of a render() call that is already in flight.
            audioPlugRetired_.push_back(audioPlug_);
        }
        // The struct is copied, so the caller may free its own right after this
        // returns; the context it carries becomes the kernel's until the next
        // install, a clear, or the session's destruction.
        audioPlug_ = plug != nullptr ? *plug : FFF3FPAudioRenderPlug{};
        audioPlugName_ = plug != nullptr && plug->name != nullptr ? plug->name : std::string{};
        audioPlugInstalled_ = plug != nullptr;
        // Same lock, so the read-back never reports a seam the renderer has not been
        // handed yet (or one it has already lost).
        audioRuntimeState_.plugInstalled.store(
            audioPlugInstalled_ ? 1u : 0u, std::memory_order_release);
    }
    // Swapping the seam is a worker-thread operation for the same reason a volume
    // change is: the renderer reads its plug view while it converts a frame, and the
    // two are serialized here. Releasing the previous context belongs in the same
    // command, so it can never be freed under a render() call already in flight.
    // A clear costs no device rebuild and no discontinuity count: the route changes
    // at the next frame boundary and the fold-down takes the bed back.
    Enqueue([this] {
        if (audioRenderer_ != nullptr) {
            std::lock_guard lock(audioPlugMutex_);
            audioRenderer_->SetAudioRenderPlug(audioPlugInstalled_ ? &audioPlug_ : nullptr);
        }
        std::vector<FFF3FPAudioRenderPlug> retired;
        { std::lock_guard lock(audioPlugMutex_); retired.swap(audioPlugRetired_); }
        for (const auto& plug : retired)
            if (plug.destroy != nullptr && plug.context != nullptr)
                plug.destroy(plug.context);
    });
    return FFFResult::Success;
}

void PlayerSession::GetAudioRenderPlugState(std::uint32_t& active, std::string& name,
    std::uint64_t& framesRendered, std::uint64_t& framesDeclined) const noexcept {
    {
        std::lock_guard lock(audioPlugMutex_);
        active = audioPlugInstalled_ ? 1u : 0u;
        name = audioPlugName_;
    }
    // Published by the renderer (PlayerAudioRuntimeState) rather than read off it:
    // a device switch may replace the renderer between one call and the next, and
    // the API thread must not dereference it. Per renderer instance, like the other
    // seam numbers; a seek deliberately does not clear them.
    framesRendered = audioRuntimeState_.plugFramesRendered.load(std::memory_order_relaxed);
    framesDeclined = audioRuntimeState_.plugFramesDeclined.load(std::memory_order_relaxed);
}

void PlayerSession::NoteTapGeneration() noexcept {
    std::shared_ptr<AsrAudioTap> tap;
    { std::lock_guard lock(asrTapMutex_); tap = asrTap_; }
    if (tap != nullptr) tap->NoteGeneration(snapshot_.timelineGeneration);
}

FFFResult PlayerSession::EnableAudioTap(const FFF3FPAudioTapConfig* const config) noexcept {
    // Validate on the caller's thread, before anything moves: a struct that is
    // not this ABI's size/version is refused and any installed tap stays put --
    // the same "a bad call cannot half-apply" rule the plug install follows.
    if (config != nullptr && (config->size != sizeof(FFF3FPAudioTapConfig) ||
        config->version != FFF3FP_AUDIO_TAP_VERSION))
        return FFFResult::InvalidArgument;
    auto capacity = config != nullptr && config->ringCapacityBytes != 0
        ? config->ringCapacityBytes : FFF3FP_AUDIO_TAP_DEFAULT_RING_BYTES;
    capacity = std::min(std::max(capacity, FFF3FP_AUDIO_TAP_MIN_RING_BYTES),
        FFF3FP_AUDIO_TAP_MAX_RING_BYTES);
    std::shared_ptr<AsrAudioTap> tap;
    std::shared_ptr<AsrAudioReadAhead> ahead;
    try {
        tap = std::make_shared<AsrAudioTap>(capacity);
        if (config != nullptr && config->flags >= 1500 && config->flags <= 24000)
            ahead = std::make_shared<AsrAudioReadAhead>(config->flags * 10'000ll, tap);
    } catch (...) {
        return FFFResult::NativeFailure;   // no memory for the ring
    }
    {
        std::lock_guard lock(asrTapMutex_);
        if (asrAhead_) asrAhead_->Cancel();
        asrTap_ = std::move(tap);
        asrAhead_ = std::move(ahead);
    }
    // Install on the worker thread: source PCM and shadow decode are observed
    // there, so the swap must happen there. The command holds its own reference
    // for its lifetime, so a Disable racing this call cannot leave a producer
    // with a dangling tap -- worst case the install finds the member replaced
    // and installs null.
    // Stamp the new tap with the session's current timeline generation before
    // it goes live: a fresh AsrAudioTap starts at generation 0, and a host that
    // re-installs the tap on every media open (which is exactly what the AI
    // subtitle controller does) would otherwise leave the tap at 0 while the
    // snapshot keeps reporting the post-seek generation -- every block would
    // then be discarded by the host's generation guard and subtitles would go
    // permanently silent after a file switch. DoOpen/DoSeek re-stamp the tap
    // they find; this closes the gap for the tap installed after them.
    Enqueue([this] {
        std::shared_ptr<AsrAudioTap> installed;
        {
            std::lock_guard lock(asrTapMutex_);
            installed = asrTap_;
            asrAheadWorker_ = asrAhead_;
        }
        if (installed != nullptr) installed->NoteGeneration(snapshot_.timelineGeneration);
        // The worker owns its view independently of API-thread replacements and
        // of renderer reconstruction when switching to bitstream output.
        asrTapWorker_ = installed;
        asrShadowErrors_ = 0;
        asrShadowDisabled_ = false;
        UpdateAsrReadAhead();
    });
    return FFFResult::Success;
}

void PlayerSession::DisableAudioTap() noexcept {
    std::shared_ptr<AsrAudioTap> tap;
    {
        std::lock_guard lock(asrTapMutex_);
        tap.swap(asrTap_);
        if (asrAhead_) asrAhead_->Cancel();
        asrAhead_.reset();
    }
    // Uninstall on the worker thread first: Produce runs there, and the tap must
    // be unreachable from the source seam before the last reference can release
    // it. That last reference is this capture, dropped when the command runs --
    // the earliest safe point. A host ReadAudioTap call in flight holds its own
    // copy and finishes safely either way.
    Enqueue([this, tap] {
        asrAheadWorker_.reset();
        asrTapWorker_.reset();
        asrShadowErrors_ = 0;
        asrShadowDisabled_ = false;
    });
}

void PlayerSession::FeedAsrShadow(const std::uint8_t* const data, const std::size_t size,
    const std::int64_t position100ns, const std::int64_t tapPosition100ns) noexcept {
    // Passthrough has no normal PCM handoff through TempoAudio.
    // While a tap is installed and the bitstream lane is engaged, run the SAME
    // parsed access unit through the playback decoder and hand the frames to the
    // tap only -- they must never reach the bitstream renderer, which owns the
    // endpoint for the whole track.
    if (asrTapWorker_ == nullptr || asrShadowDisabled_ || asrTapWorker_->Suspended()) return;
    if (audioDecoder_ == nullptr || data == nullptr || size == 0) return;
    if (size > 0x7fffffffu) return;   // AVPacket::size is int
    AVPacket packet{};
    packet.data = const_cast<std::uint8_t*>(data);
    packet.size = static_cast<int>(size);
    // The decoder wants the stream time base (the normal decode path feeds it
    // that way). Use the source axis for the shadow decoder, keeping renderer
    // delay out of the timestamps that the AI tap observes.
    const auto sourcePosition100ns = tapPosition100ns != AV_NOPTS_VALUE
        ? tapPosition100ns : position100ns;
    auto packetPts = AV_NOPTS_VALUE;
    if (sourcePosition100ns != AV_NOPTS_VALUE && format_ != nullptr && audioStream_ >= 0 &&
        audioStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
        packetPts = av_rescale_q(sourcePosition100ns,
            AVRational{1, static_cast<int>(TicksPerSecond)},
            format_->streams[audioStream_]->time_base);
    }
    packet.pts = packetPts;
    packet.dts = packetPts;
    // avcodec_send_packet copies a packet without AVBufferRef, so the parser /
    // demuxer buffer can be reused by the caller as soon as this returns.
    const auto sent = avcodec_send_packet(audioDecoder_, &packet);
    if (sent < 0 && sent != AVERROR(EAGAIN)) {
        // A resume opens TrueHD/DTS-HD before the first major sync; every AU
        // errors until sync arrives. The threshold is wide on purpose, and any
        // decoded frame resets it.
        if (++asrShadowErrors_ > 200) asrShadowDisabled_ = true;
        return;
    }
    if (audioDecodeFrame_ == nullptr) {
        audioDecodeFrame_ = av_frame_alloc();
        if (audioDecodeFrame_ == nullptr) {
            asrShadowDisabled_ = true;
            return;
        }
    }
    auto nextPosition100ns = sourcePosition100ns;
    while (true) {
        const auto received = avcodec_receive_frame(audioDecoder_, audioDecodeFrame_);
        if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) break;
        if (received < 0) {
            if (++asrShadowErrors_ > 200) asrShadowDisabled_ = true;
            break;
        }
        asrShadowErrors_ = 0;
        auto framePosition100ns = nextPosition100ns;
        if (audioDecodeFrame_->best_effort_timestamp != AV_NOPTS_VALUE) {
            const auto decodedPosition = StreamTimestampPosition100ns(format_, audioStream_,
                audioDecodeFrame_->best_effort_timestamp);
            if (decodedPosition != AV_NOPTS_VALUE) framePosition100ns = decodedPosition;
        }
        if (framePosition100ns == AV_NOPTS_VALUE) framePosition100ns = position100ns;
        // Same call the PCM route makes: raw decoded bed, before any bed route /
        // fold-down / resample, on source media time. Decoders may emit several
        // frames for one access unit or emit it after look-ahead; advance by the
        // decoded frame's own timestamp/sample count instead of reusing packet PTS.
        asrTapWorker_->Produce(audioDecodeFrame_, framePosition100ns);
        if (framePosition100ns != AV_NOPTS_VALUE && audioDecodeFrame_->sample_rate > 0) {
            nextPosition100ns = SaturatingAddInt64(framePosition100ns,
                av_rescale_q(audioDecodeFrame_->nb_samples,
                    AVRational{1, audioDecodeFrame_->sample_rate},
                    AVRational{1, static_cast<int>(TicksPerSecond)}));
        }
    }
}

FFFResult PlayerSession::ReadAudioTap(void* const dst, const std::uint32_t capacity,
    FFF3FPAudioTapBlock* const block) const noexcept {
    if (block == nullptr) return FFFResult::InvalidArgument;
    std::shared_ptr<AsrAudioTap> tap;
    std::shared_ptr<AsrAudioReadAhead> ahead;
    {
        std::lock_guard lock(asrTapMutex_);
        tap = asrTap_;
        ahead = asrAhead_;
    }
    *block = {};
    block->size = sizeof(FFF3FPAudioTapBlock);
    block->version = FFF3FP_AUDIO_TAP_VERSION;
    if (tap == nullptr) {
        // Feature off: an empty read rather than an error, so a pump loop that
        // is still draining after a Disable exits quietly.
        block->bytesWritten = 0;
        block->requiredBytes = 0;
        return FFFResult::Success;
    }
    if (dst == nullptr && capacity > 0) return FFFResult::InvalidArgument;
    if (ahead) {
        auto result = FFFResult::Success;
        if (ahead->Read(dst, capacity, *block, result)) return result;
    }
    switch (tap->Consume(dst, capacity, *block)) {
    case AsrAudioTap::ConsumeResult::Ok:
        return FFFResult::Success;
    case AsrAudioTap::ConsumeResult::Empty:
        block->bytesWritten = 0;
        block->requiredBytes = 0;
        return FFFResult::Success;
    case AsrAudioTap::ConsumeResult::BufferTooSmall:
        return FFFResult::BufferTooSmall;
    }
    return FFFResult::NativeFailure;
}

bool PlayerSession::IsAudioTapReadingAhead() const noexcept {
    std::lock_guard lock(asrTapMutex_);
    return asrTap_ && asrTap_->Suspended();
}

FFFResult PlayerSession::GetAudioTapStats(FFF3FPAudioTapStats* const stats) const noexcept {
    if (stats == nullptr) return FFFResult::InvalidArgument;
    stats->size = sizeof(FFF3FPAudioTapStats);
    stats->version = FFF3FP_AUDIO_TAP_VERSION;
    std::shared_ptr<AsrAudioTap> tap;
    { std::lock_guard lock(asrTapMutex_); tap = asrTap_; }
    stats->blocksProduced = tap != nullptr ? tap->BlocksProduced() : 0;
    stats->blocksDropped = tap != nullptr ? tap->BlocksDropped() : 0;
    stats->bufferedBytes = tap != nullptr ? tap->BufferedBytes() : 0;
    return FFFResult::Success;
}

FFFResult PlayerSession::SetTimedTextLayer(const FFF3FPTimedTextLayer& input) noexcept {
    constexpr auto legacyLayerSize = offsetof(FFF3FPTimedTextLayer, targetFrameRate);
    constexpr auto frameRateLayerSize = offsetof(FFF3FPTimedTextLayer,
        coverBackdropBlurRadius);
    constexpr auto legacyLyricsLayerSize = offsetof(FFF3FPTimedTextLayer,
        coverRightPaddingPercentage);
    const auto targetFrameRate = input.size >= frameRateLayerSize
        ? input.targetFrameRate : 60.0f;
    if (input.size < legacyLayerSize || input.version != 20 ||
        input.canvasWidth == 0 || input.canvasHeight == 0 || input.commandCount > 4096 ||
        input.layerSlot > static_cast<std::uint32_t>(TimedTextLayerSlot::Lyrics) ||
        !std::isfinite(targetFrameRate) || targetFrameRate < 1.0f || targetFrameRate > 240.0f ||
        (input.commandCount != 0 && input.commands == nullptr)) return FFFResult::InvalidArgument;
    try {
        std::lock_guard contentLock(timedTextContentMutex_);
        const auto state = state_.load();
        if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
            state != FFF3FPState::Paused && state != FFF3FPState::Ended)
            return FFFResult::InvalidState;
        TimedTextRenderLayer layer;
        layer.canvasWidth = input.canvasWidth;
        layer.canvasHeight = input.canvasHeight;
        layer.sequence = input.sequence;
        layer.targetFrameRate = targetFrameRate;
        if (input.layerSlot == static_cast<std::uint32_t>(TimedTextLayerSlot::Lyrics) &&
            input.size >= legacyLyricsLayerSize) {
            const auto coverRightPaddingPercentage =
                input.size >= sizeof(FFF3FPTimedTextLayer)
                ? input.coverRightPaddingPercentage
                : input.coverHorizontalPaddingPercentage;
            if (!std::isfinite(input.coverBackdropBlurRadius) ||
                input.coverBackdropBlurRadius < 1.0f || input.coverBackdropBlurRadius > 96.0f ||
                input.coverBackdropBlurPasses > 5 ||
                input.coverBackdropDownsampleFactor < 1 ||
                input.coverBackdropDownsampleFactor > 16 ||
                !std::isfinite(input.coverRegionWidthPercentage) ||
                !std::isfinite(input.lyricsRegionWidthPercentage) ||
                input.coverRegionWidthPercentage <= 0.0f ||
                input.lyricsRegionWidthPercentage <= 0.0f ||
                !std::isfinite(input.coverHorizontalPaddingPercentage) ||
                !std::isfinite(coverRightPaddingPercentage) ||
                !std::isfinite(input.coverVerticalPaddingPercentage) ||
                input.coverHorizontalPaddingPercentage < 0.0f ||
                input.coverHorizontalPaddingPercentage >= 50.0f ||
                coverRightPaddingPercentage < 0.0f ||
                coverRightPaddingPercentage >= 50.0f ||
                input.coverVerticalPaddingPercentage < 0.0f ||
                input.coverVerticalPaddingPercentage >= 50.0f)
                return FFFResult::InvalidArgument;
            layer.coverBackdropBlurRadius = input.coverBackdropBlurRadius;
            layer.coverBackdropBlurPasses = input.coverBackdropBlurPasses;
            layer.coverBackdropDownsampleFactor = input.coverBackdropDownsampleFactor;
            layer.coverBackdropTintArgb = input.coverBackdropTintArgb;
            layer.coverRegionWidthPercentage = input.coverRegionWidthPercentage;
            layer.lyricsRegionWidthPercentage = input.lyricsRegionWidthPercentage;
            layer.coverLeftPaddingPercentage =
                input.coverHorizontalPaddingPercentage;
            layer.coverRightPaddingPercentage = coverRightPaddingPercentage;
            layer.coverVerticalPaddingPercentage = input.coverVerticalPaddingPercentage;
        }
        layer.commands.reserve(input.commandCount);
        for (std::uint32_t index = 0; index < input.commandCount; ++index) {
            const auto& source = input.commands[index];
            constexpr auto legacyCommandSize = offsetof(FFF3FPTimedTextCommand, shadowArgb);
            if (source.size < legacyCommandSize || source.version != 20 ||
                source.type < FFF3FPTimedTextCommandType::Text || source.type > FFF3FPTimedTextCommandType::Bitmap ||
                !std::isfinite(source.x) || !std::isfinite(source.y) || !std::isfinite(source.width) ||
                !std::isfinite(source.height) || source.width <= 0 || source.height <= 0)
                return FFFResult::InvalidArgument;
            TimedTextRenderCommand command;
            command.type = source.type; command.flags = source.flags;
            command.x = source.x; command.y = source.y; command.width = source.width; command.height = source.height;
            command.foregroundArgb = source.foregroundArgb; command.outlineArgb = source.outlineArgb;
            command.fontSize = source.fontSize; command.outlineWidth = source.outlineWidth;
            if (source.size >= sizeof(FFF3FPTimedTextCommand)) {
                command.shadowArgb = source.shadowArgb;
                command.shadowOffsetX = source.shadowOffsetX;
                command.shadowOffsetY = source.shadowOffsetY;
            }
            command.horizontalAlignment = source.horizontalAlignment;
            command.verticalAlignment = source.verticalAlignment;
            command.contentId = source.contentId;
            if (source.type == FFF3FPTimedTextCommandType::Text) {
                if (source.textUtf8 == nullptr || !std::isfinite(source.fontSize) || source.fontSize <= 0 ||
                    !std::isfinite(source.outlineWidth) || source.outlineWidth < 0 ||
                    !std::isfinite(command.shadowOffsetX) || !std::isfinite(command.shadowOffsetY) ||
                    source.horizontalAlignment > FFF3FPTimedTextAlignment::Far ||
                    source.verticalAlignment > FFF3FPTimedTextAlignment::Far ||
                    source.fontFamilyUtf8 == nullptr) return FFFResult::InvalidArgument;
                const auto key = source.contentId == 0 ? 0 :
                    TimedTextContentKey(source.contentId, source.textUtf8, source.fontFamilyUtf8);
                if (key != 0) {
                    const auto cached = timedTextContentCache_.find(key);
                    if (cached != timedTextContentCache_.end()) command.content = cached->second;
                }
                if (!command.content) {
                    auto content = std::make_shared<TimedTextRenderCommand::TextContent>();
                    content->identity = TimedTextContentKey(source.contentId,
                        source.textUtf8, source.fontFamilyUtf8);
                    if (!TryFromUtf8(source.textUtf8, content->text) || content->text.empty() ||
                        !TryFromUtf8(source.fontFamilyUtf8, content->fontFamily)) return FFFResult::InvalidArgument;
                    if (content->fontFamily.empty()) content->fontFamily = L"Segoe UI";
                    command.content = content;
                    if (key != 0) {
                        constexpr std::size_t MaximumTimedTextContents = 512;
                        if (timedTextContentCache_.size() >= MaximumTimedTextContents)
                            timedTextContentCache_.clear();
                        timedTextContentCache_[key] = std::move(content);
                    }
                }
            } else {
                const auto required = static_cast<std::uint64_t>(source.bitmapStride) * source.bitmapHeight;
                if (source.bitmapBgra == nullptr || source.bitmapWidth == 0 || source.bitmapHeight == 0 ||
                    static_cast<std::uint64_t>(source.bitmapStride) <
                        static_cast<std::uint64_t>(source.bitmapWidth) * 4u || required > source.bitmapBytes ||
                    required > 256ull * 1024 * 1024) return FFFResult::InvalidArgument;
                command.bitmapWidth = source.bitmapWidth; command.bitmapHeight = source.bitmapHeight;
                command.bitmapStride = source.bitmapStride;
                const auto* bytes = static_cast<const std::uint8_t*>(source.bitmapBgra);
                command.bitmap.assign(bytes, bytes + static_cast<std::size_t>(required));
            }
            layer.commands.push_back(std::move(command));
        }
        // Timed text has its own high-precision 60 Hz producer. Routing it through
        // the decode command queue coalesced frames whenever video work was busy.
        const auto result = videoRenderer_.SetTimedTextLayer(std::move(layer),
            static_cast<TimedTextLayerSlot>(input.layerSlot));
        if (result != FFFResult::Success) {
            ReportError(result, videoRenderer_.LastError(), "timed-text");
            return result;
        }
        return FFFResult::Success;
    } catch (...) { return FFFResult::NativeFailure; }
}

FFFResult PlayerSession::SetVideoSuperResolution(
    const FFF3FPVideoSuperResolution mode) noexcept {
    // The renderer owns the device-facing decision, but the session refuses to
    // switch VSR on while a comparison-style mode is active. VSR runs an AI
    // model, so frames stop being a reproducible function of the decoded
    // image; a host that compares pictures pixel-for-pixel must not have that.
    // Turning it Off is always allowed.
    if (mode != FFF3FPVideoSuperResolution::Off &&
        mode != FFF3FPVideoSuperResolution::Auto)
        return FFFResult::InvalidArgument;
    if (mode == FFF3FPVideoSuperResolution::Auto &&
        comparisonModeActive_.load(std::memory_order_acquire))
        return FFFResult::InvalidState;
    const auto result = videoRenderer_.SetVideoSuperResolution(mode);
    if (result != FFFResult::Success)
        ReportError(result, videoRenderer_.LastError(), "video-super-resolution");
    return result;
}

FFFResult PlayerSession::SetComparisonMode(const bool active) noexcept {
    comparisonModeActive_.store(active, std::memory_order_release);
    videoRenderer_.SetComparisonModeActive(active);
    // Entering comparison mode forces VSR off rather than merely blocking the
    // next enable: a host that flips the flag mid-playback would otherwise keep
    // presenting AI-altered frames into a diff view. Automatic HDR gets the
    // same treatment for the same reason (generated pixels are not a
    // reproducible function of the decoded frame).
    if (active && videoRenderer_.RequestedVideoSuperResolution() !=
            FFF3FPVideoSuperResolution::Off) {
        const auto result = videoRenderer_.SetVideoSuperResolution(
            FFF3FPVideoSuperResolution::Off);
        if (result != FFFResult::Success) return result;
        // Declared locally for the same reason as in ReportError below: the
        // sink lives in PlayerApi.cpp and is not part of any public header.
    }
    if (active) {
        const auto result = videoRenderer_.SetVideoAutoHdr(FFF3FPVideoAutoHdr::Off);
        if (result != FFFResult::Success) return result;
    }
    return FFFResult::Success;
}

FFFResult PlayerSession::GetVideoSuperResolutionStatus(
    FFF3FPVideoSuperResolutionStatus& status) const noexcept {
    if (status.size < sizeof(FFF3FPVideoSuperResolutionStatus) || status.version != 20)
        return FFFResult::InvalidArgument;
    videoRenderer_.FillVideoSuperResolutionStatus(status);
    return FFFResult::Success;
}

FFFResult PlayerSession::SetVideoAutoHdr(const FFF3FPVideoAutoHdr mode) noexcept {
    // Same comparison-mode contract as VSR, and for a stronger reason: the
    // generated HDR pixels depend on the driver's model, so a frame-exact
    // comparison surface must never see them. Off is always allowed.
    if (mode != FFF3FPVideoAutoHdr::Off && mode != FFF3FPVideoAutoHdr::Auto)
        return FFFResult::InvalidArgument;
    if (mode == FFF3FPVideoAutoHdr::Auto &&
        comparisonModeActive_.load(std::memory_order_acquire))
        return FFFResult::InvalidState;
    const auto result = videoRenderer_.SetVideoAutoHdr(mode);
    if (result != FFFResult::Success)
        ReportError(result, videoRenderer_.LastError(), "video-auto-hdr");
    return result;
}

FFF3FPVideoAutoHdr PlayerSession::RequestedVideoAutoHdr() const noexcept {
    return videoRenderer_.RequestedVideoAutoHdr();
}

FFFResult PlayerSession::GetVideoAutoHdrStatus(
    FFF3FPVideoAutoHdrStatus& status) const noexcept {
    if (status.size < sizeof(FFF3FPVideoAutoHdrStatus) || status.version != 20)
        return FFFResult::InvalidArgument;
    videoRenderer_.FillVideoAutoHdrStatus(status);
    return FFFResult::Success;
}

FFFResult PlayerSession::GetTimedTextStatus(FFF3FPTimedTextStatus& status) noexcept {
    return videoRenderer_.GetTimedTextStatus(status, TimedTextLayerSlot::Subtitle);
}

FFFResult PlayerSession::GetDanmakuStatus(FFF3FPTimedTextStatus& status) noexcept {
    return videoRenderer_.GetTimedTextStatus(status, TimedTextLayerSlot::Danmaku);
}

FFFResult PlayerSession::GetLyricsStatus(FFF3FPTimedTextStatus& status) noexcept {
    return videoRenderer_.GetTimedTextStatus(status, TimedTextLayerSlot::Lyrics);
}

// Forward to the renderer (lock-free published geometry).
FFFResult PlayerSession::GetRenderTargetInfo(FFF3FPRenderTargetInfo& info) noexcept {
    // Declared version 20 makes origins signed; size alone cannot distinguish the older
    // v1 layout. Same contract as GetSnapshot: the caller declares the size and version of
    // the struct it passes, so we never write past a smaller caller-side layout.
    // A v1 caller would read a negative origin as a huge unsigned value
    // (silently wrong content), and v1/v2 share the same field widths so
    // `size` cannot distinguish them -> the only honest gate is the version.
    if (info.size < sizeof(FFF3FPRenderTargetInfo) || info.version != 20)
        return FFFResult::InvalidArgument;
    info.size = sizeof(info);
    info.version = 20;
    PlayerVideoRenderer::RenderTargetInfo rtInfo{};
    const auto result = videoRenderer_.GetRenderTargetInfo(rtInfo);
    if (result != FFFResult::Success) return result;
    info.swapWidth = rtInfo.swapWidth;
    info.swapHeight = rtInfo.swapHeight;
    info.clientWidth = rtInfo.clientWidth;
    info.clientHeight = rtInfo.clientHeight;
    info.destX = rtInfo.destX;
    info.destY = rtInfo.destY;
    info.destWidth = rtInfo.destWidth;
    info.destHeight = rtInfo.destHeight;
    info.outputBitDepth = rtInfo.outputBitDepth;
    info.hdr = rtInfo.hdr ? 1 : 0;
    return FFFResult::Success;
}

// Re-present the last cached frame on the presenter thread.
FFFResult PlayerSession::Redraw() noexcept {
    const auto result = videoRenderer_.Redraw();
    if (result == FFFResult::DeviceFailure)
        videoRenderer_.RequestRecoveryIfDeviceLost();
    return result;
}

AVFrame* PlayerSession::BuildGainMapPresentationFrame(const std::vector<float>* buffer,
    const int width, const int height, const std::int64_t pts,
    const std::int64_t bestEffortPts) noexcept {
    if (buffer == nullptr || buffer->empty() || width <= 0 || height <= 0) return nullptr;
    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) return nullptr;
    // RGBAF32: float gain-map values are >1.0 and the renderer's layout-3
    // path has an explicit R32 texture branch (VideoRenderer.cpp:5858).
    frame->format = AV_PIX_FMT_RGBAF32LE;
    frame->width = width;
    frame->height = height;
    frame->color_primaries = AVCOL_PRI_BT709;
    frame->color_trc = AVCOL_TRC_LINEAR;
    frame->colorspace = AVCOL_SPC_RGB;
    frame->color_range = AVCOL_RANGE_JPEG;
    frame->pts = pts;
    frame->best_effort_timestamp = bestEffortPts;
    if (av_frame_get_buffer(frame, 0) < 0) {
        av_frame_free(&frame);
        return nullptr;
    }
    const std::size_t rowElements = static_cast<std::size_t>(width) * 4;
    const std::size_t requiredElements = rowElements * static_cast<std::size_t>(height);
    const std::size_t rowBytes = rowElements * sizeof(float);
    if (buffer->size() < requiredElements) {
        av_frame_free(&frame);
        return nullptr;
    }
    for (int y = 0; y < height; ++y) {
        std::memcpy(
            frame->data[0] + static_cast<std::ptrdiff_t>(y) * frame->linesize[0],
            buffer->data() + static_cast<std::size_t>(y) * rowElements,
            rowBytes);
    }
    return frame;
}

FFFResult PlayerSession::ApplyGainMapEnabledOnWorker(const bool enabled) noexcept {
    // Gate, in order: this only means something for a still image whose probe
    // really applied the gainmap. Video, animated images and every
    // not-applied verdict (decoded_not_applied / fail_closed_* / not_gainmap,
    // e.g. a plain JPEG) are rejected, and the flag stays exactly what it was.
    if (!staticImage_) return FFFResult::NotSupported;
    if (!gainmapInfo_.present || !gainmapInfo_.applyOk ||
        gainmapInfo_.appliedRgba.empty() || gainmapInfo_.outW <= 0 || gainmapInfo_.outH <= 0)
        return FFFResult::InvalidState;
    // Toggle-off only makes sense when the base picture was actually retained;
    // otherwise there is nothing to switch to.
    if (!enabled && gainmapInfo_.baseRgba.empty()) return FFFResult::InvalidState;

    const std::vector<float>* buffer = enabled ? &gainmapInfo_.appliedRgba : &gainmapInfo_.baseRgba;
    const std::int64_t pts = stillImageFrame_ != nullptr ? stillImageFrame_->pts : AV_NOPTS_VALUE;
    const std::int64_t bestEffortPts =
        stillImageFrame_ != nullptr ? stillImageFrame_->best_effort_timestamp : AV_NOPTS_VALUE;
    AVFrame* frame = BuildGainMapPresentationFrame(buffer, gainmapInfo_.outW,
        gainmapInfo_.outH, pts, bestEffortPts);
    if (frame == nullptr) return FFFResult::NativeFailure;

    // Present first, flip the bookkeeping only after the screen actually changed:
    // the frame index stays the same (this is the SetOutputWindow rebind redraw
    // entry, not a new decoded frame), the queue is untouched, playback state is
    // untouched, and exactly one extra present happens.
    const auto renderResult = videoRenderer_.Render(frame, snapshot_.frameIndex,
        /*limitToNativeSize=*/true, /*coverArt=*/false, /*prepareOnly=*/false,
        /*imageMode=*/true);
    if (renderResult != FFFResult::Success) {
        av_frame_free(&frame);
        return renderResult;
    }
    // The renderer's cache now holds the new buffer; make the recovery truth
    // (stillImageFrame_) match it, so a later Redraw / device rebind repaints
    // the same picture rather than the old one.
    if (stillImageFrame_ != nullptr) {
        av_frame_unref(stillImageFrame_);
        if (av_frame_ref(stillImageFrame_, frame) < 0) {
            av_frame_unref(stillImageFrame_);
        }
    }
    av_frame_free(&frame);
    gainMapEnabled_ = enabled;
    gainMapBaseFallbackNoted_ = false;
    // The button state must be readable back from the native side: refresh the
    // media-info JSON now so FFF3FP_GetMediaInfo hands the host the fresh
    // gainmap.enabled without a new export or a version bump.
    RebuildMediaInfo();
    return FFFResult::Success;
}

FFFResult PlayerSession::SetGainMapEnabled(const bool enabled) noexcept {
    // staticImage_ / gainmapInfo_ / stillImageFrame_ are worker-owned, so the
    // validation and the redraw both run on the worker through the same blocking
    // complete-command pattern as DiscardAudioOutput: the caller gets the verdict
    // synchronously, and on failure gainMapEnabled_ has not moved one bit.
    struct Completion final {
        std::mutex mutex;
        std::condition_variable condition;
        bool finished = false;
        FFFResult result = FFFResult::NativeFailure;
    };
    auto completion = std::make_shared<Completion>();
    try {
        const auto generation = gainMapToggleGeneration_.load(std::memory_order_acquire);
        {
            std::lock_guard lock(mutex_);
            if (terminate_) return FFFResult::InvalidState;
            commands_.push_back([this, completion, enabled, generation] {
                auto result = FFFResult::Success;
                try {
                    if (generation != gainMapToggleGeneration_.load(std::memory_order_acquire)) {
                        // The caller already timed out and returned. Do not
                        // change the screen or gainMapEnabled_ behind its back.
                        result = FFFResult::NativeFailure;
                    } else {
                        result = ApplyGainMapEnabledOnWorker(enabled);
                    }
                } catch (...) {
                    result = FFFResult::NativeFailure;
                }
                {
                    std::lock_guard done(completion->mutex);
                    completion->result = result;
                    completion->finished = true;
                }
                completion->condition.notify_one();
            });
        }
        commandCondition_.notify_one();
        std::unique_lock<std::mutex> done(completion->mutex);
        if (!completion->condition.wait_for(done, std::chrono::seconds(5),
                [&completion] { return completion->finished; })) {
            gainMapToggleGeneration_.fetch_add(1, std::memory_order_release);
            return FFFResult::NativeFailure;
        }
        return completion->result;
    } catch (...) {
        return FFFResult::NativeFailure;
    }
}

FFFResult PlayerSession::SetInjectedHdrMetadata(
    const FFF3FPHdrDynamicMetadataEntry* entries, const std::uint32_t count) noexcept {
    const auto result = videoRenderer_.SetInjectedHdrMetadata(entries, count);
    // `snapshot_` belongs to the worker thread (the frame path writes it through
    // mutex_ already released), so refreshing the ST 2094 diagnostics goes through
    // Enqueue like SetColorMode does. The renderer call itself stays synchronous: the API
    // promises an immediate InvalidArgument for a malformed table, and
    // FFF3FP_GetHdrMetadataSource reads the processor, not the snapshot.
    if (result == FFFResult::Success)
        Enqueue([this] {
            ApplyHdrState(snapshot_, videoRenderer_.StreamHdrState(), videoRenderer_.HdrState());
            PublishSnapshot();
        });
    return result;
}

FFFResult PlayerSession::ClearInjectedHdrMetadata() noexcept {
    videoRenderer_.ClearInjectedHdrMetadata();
    Enqueue([this] {
        ApplyHdrState(snapshot_, videoRenderer_.StreamHdrState(), videoRenderer_.HdrState());
        PublishSnapshot();
    });
    return FFFResult::Success;
}

std::uint32_t PlayerSession::HdrMetadataSource() const noexcept {
    return videoRenderer_.HdrMetadataSource();
}

FFFResult PlayerSession::SetDynamicMetadata(
    const FFF3FPDynamicMetadataPacket* packets, const std::uint32_t count) noexcept {
    const auto result = videoRenderer_.SetDynamicMetadata(packets, count);
    // Same synchronous-validate / async-snapshot split as the ST 2094-40
    // entry point: the call thread gets the immediate verdict, the snapshot's
    // ST 2094 diagnostics refresh on the session thread.
    if (result == FFFResult::Success)
        Enqueue([this] {
            ApplyHdrState(snapshot_, videoRenderer_.StreamHdrState(), videoRenderer_.HdrState());
            PublishSnapshot();
        });
    return result;
}

FFFResult PlayerSession::ClearDynamicMetadata(const std::uint32_t kind) noexcept {
    videoRenderer_.ClearDynamicMetadata(kind);
    Enqueue([this] {
        ApplyHdrState(snapshot_, videoRenderer_.StreamHdrState(), videoRenderer_.HdrState());
        PublishSnapshot();
    });
    return FFFResult::Success;
}

FFFResult PlayerSession::GetHdrSignalDiagnostics(
    FFF3FPHdrSignalDiagnostics& output) const noexcept {
    if (output.size < sizeof(FFF3FPHdrSignalDiagnostics) || output.version != 20)
        return FFFResult::InvalidArgument;
    output = videoRenderer_.HdrSignalDiagnostics();
    return FFFResult::Success;
}

FFFResult PlayerSession::GetCpuPlacementSnapshot(
    FFF3FPCpuPlacementSnapshot& snapshot) const noexcept {
    // Zero fill first: the ABI struct is pure POD, reserved[] must read as zero, and the
    // two thread-id fields default to "not running" (0). size/version describe the
    // caller's buffer and are set here; the export validates the caller's copy first.
    std::memset(&snapshot, 0, sizeof(snapshot));
    snapshot.size = sizeof(FFF3FPCpuPlacementSnapshot);
    snapshot.version = FFF3FP_CPUPLACEMENT_SNAPSHOT_VERSION;
    placement_.FillDiagnosticSnapshot(snapshot);
    // Session-level fields. decoderThreads_ is worker-owned (the thread ladder writes it
    // on the session worker thread); this is a diagnostic read taken without mutex_,
    // exactly like the trace line -- a stale rung is acceptable and cannot affect
    // playback.
    snapshot.decoderThreadCount = decoderThreads_;
    snapshot.presentThreadId = videoRenderer_.TimedTextThreadId();
    // 0 while the presenter is not running; a failed OpenThread reports the sentinel
    // instead, so "not running" and "cannot measure" do not collapse into one value.
    snapshot.presentSelectedSetCount =
        PlacementPolicy::QueryThreadSelectedCpuSetCount(snapshot.presentThreadId);
    return FFFResult::Success;
}

FFFResult PlayerSession::GetDecodeAdapterInfo(FFF3FPDecodeAdapterInfo& info) const noexcept {
    // Same shape as the CPU-placement snapshot: zero fill, then describe the caller's
    // buffer. The export validates the incoming size/version before this runs.
    std::memset(&info, 0, sizeof(info));
    info.size = sizeof(FFF3FPDecodeAdapterInfo);
    info.version = FFF3FP_DECODE_ADAPTER_VERSION;
    // Contract: -1 means unknown, including the software route. The zero fill above
    // would otherwise leak 0 (a valid DXGI index) to a host that reads the field
    // without first checking `hardware`.
    info.adapterIndex = -1;
    // "Hardware in use" is the route the published snapshot reports, never the host's
    // request: a GPU-mode session that fell back to the software decoder must answer
    // hardware = 0 instead of naming a GPU it is not decoding on. The index itself is
    // worker-owned and read through its atomic, so no session lock is taken.
    FFF3FPDecodeMode published = FFF3FPDecodeMode::Cpu;
    {
        std::lock_guard lock(snapshotMutex_);
        published = publishedSnapshot_.decodeMode;
    }
    if (published != FFF3FPDecodeMode::Cpu && published != FFF3FPDecodeMode::Unspecified) {
        info.hardware = 1;
        info.adapterIndex = decodeAdapterActive_.load(std::memory_order_acquire);
    }
    return FFFResult::Success;
}

std::uint64_t PlayerSession::PresentationCounter() const noexcept {
    return videoRenderer_.SwapChainPresents();
}

FFFResult PlayerSession::GetSnapshot(void* destination) const noexcept {
    // v21 consumers may provide only the original prefix, so read just the
    // common header before treating the buffer as the current structure.
    std::uint32_t header[2];
    std::memcpy(header, destination, sizeof(header));
    const auto [capacity, version] = header;
    const bool prefixRead = version == SnapshotPrefixVersion;
    const bool v23Read = version == SnapshotV23Version;
    const bool previousRead = version == SnapshotPreviousVersion;
    if (prefixRead ? capacity < SnapshotPrefixSize
                   : v23Read ? capacity < SnapshotV23Size
                   : previousRead ? capacity < SnapshotPreviousSize
                    : (version != SnapshotVersion || capacity < sizeof(FFF3FPSnapshot)))
        return FFFResult::InvalidArgument;

    FFF3FPSnapshot full;
    auto& output = (prefixRead || v23Read || previousRead)
        ? full : *static_cast<FFF3FPSnapshot*>(destination);
    { std::lock_guard lock(snapshotMutex_); output = publishedSnapshot_; }
    // Presentation completes asynchronously on the dedicated swap-chain owner;
    // expose its live counters even if no later decode-frame snapshot was needed.
    output.presentedVideoFrames = videoRenderer_.PresentedVideoFrames();
    output.coalescedVideoFrames = videoRenderer_.CoalescedVideoFrames();
    output.swapChainPresents = videoRenderer_.SwapChainPresents();
    output.presentWait100ns = videoRenderer_.PresentWait100ns();
    output.deviceLockWait100ns = videoRenderer_.DeviceLockWait100ns();
    // Which stage owned the last bed frame is a live mirror too. The snapshot is
    // published from the video-present path, and an audio-only file never walks
    // that path, so the published copy would freeze at whatever the last publish
    // happened to see -- the same reason 缓冲区/欠载 go stale for pure audio.
    // audioRuntimeState_ belongs to the session rather than to the renderer, so it
    // stays valid across a device swap and is safe to read here.
    output.audioBinaural =
        audioRuntimeState_.plugBedActive.load(std::memory_order_relaxed);
    output.softwareConvert100ns = videoRenderer_.SoftwareConvert100ns();
    output.videoUpload100ns = videoRenderer_.Upload100ns();
    output.uploadMapWait100ns = videoRenderer_.UploadMapWait100ns();
    output.uploadCopy100ns = videoRenderer_.UploadCopy100ns();
    output.downscaleResample100ns = videoRenderer_.DownscaleResample100ns();
    output.scalePassCount = videoRenderer_.ScalePassCount();
    output.uploadCount = videoRenderer_.UploadCount();
    output.uploadCopyBytes = videoRenderer_.UploadCopyBytes();
    output.uploadPath = videoRenderer_.UploadPath();
    // Session-owned stage timers: the decode/demux accumulators live on the
    // session (not the renderer), mirrored live like presentWait100ns above so
    // an audio-only or idle session still reports fresh numbers.
    output.videoDecode100ns = videoDecode100ns_.load(std::memory_order_relaxed);
    output.demuxRead100ns = demuxRead100ns_.load(std::memory_order_relaxed);
    output.trueHdrBlit100ns = videoRenderer_.TrueHdrBlit100ns();
    output.vsrBlit100ns = videoRenderer_.VsrBlit100ns();
    output.mainDraw100ns = videoRenderer_.MainDraw100ns();
    output.scalePass100ns = videoRenderer_.ScalePass100ns();
    output.videoOutputBitDepth = videoRenderer_.OutputBitDepth();
    output.videoScalingMode = videoRenderer_.ActualVideoScalingMode();
    output.playbackRate = playbackRate_.load();
    output.audioFailures = audioFailures_.load(std::memory_order_relaxed);
    if (output.state == FFF3FPState::Playing) {
        std::uint64_t firstSequence = 0;
        std::uint64_t secondSequence = 0;
        std::int64_t sampledPosition = 0;
        std::int64_t sampledQpc = 0;
        std::int64_t limit = 0;
        std::int64_t identityUntil = 0;
        double rate = 1.0;
        do {
            firstSequence = playbackClockSequence_.load(std::memory_order_acquire);
            if ((firstSequence & 1u) != 0) continue;
            sampledPosition = playbackPosition100ns_.load(std::memory_order_relaxed);
            sampledQpc = playbackClockSampleQpc_.load(std::memory_order_relaxed);
            limit = playbackClockLimit100ns_.load(std::memory_order_relaxed);
            rate = playbackClockRate_.load(std::memory_order_relaxed);
            identityUntil = playbackClockIdentityUntil_.load(std::memory_order_relaxed);
            secondSequence = playbackClockSequence_.load(std::memory_order_acquire);
        } while (firstSequence != secondSequence || (secondSequence & 1u) != 0);
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const auto elapsed = sampledQpc > 0 && now.QuadPart > sampledQpc && qpcFrequency_ > 0
            ? (now.QuadPart - sampledQpc) * TicksPerSecond / qpcFrequency_ : 0;
        const auto identitySpan = std::min(elapsed, std::max<std::int64_t>(0, identityUntil - sampledPosition));
        const auto advance = identitySpan + static_cast<std::int64_t>((elapsed - identitySpan) * rate);
        output.position100ns = sampledPosition + std::min(advance,
            std::max<std::int64_t>(0, limit - sampledPosition));
        if (output.duration100ns > 0) output.position100ns = std::min(output.position100ns, output.duration100ns);
    }
    output.bufferedAudio100ns = audioRuntimeState_.buffered100ns.load(std::memory_order_relaxed);
    output.audioUnderruns = audioRuntimeState_.underruns.load(std::memory_order_relaxed);
    output.audioRejectedFrames = audioRuntimeState_.pcmPoolCompactedFrames.load(std::memory_order_relaxed);
    output.audioTimestampJitterFrames = audioRuntimeState_.timestampJitterFrames.load(std::memory_order_relaxed);
    output.audioDiscontinuities = audioRuntimeState_.discontinuities.load(std::memory_order_relaxed);
    output.audioInsertedSilenceFrames = audioRuntimeState_.insertedSilenceFrames.load(std::memory_order_relaxed);
    output.audioDroppedOverlapFrames = audioRuntimeState_.droppedOverlapFrames.load(std::memory_order_relaxed);
    if (output.selectedAudioStream >= 0 || output.isExternalAudio != 0)
        output.audioPosition100ns = output.position100ns;
    if (prefixRead) {
        output.size = SnapshotPrefixSize;
        output.version = SnapshotPrefixVersion;
        std::memcpy(destination, &output, SnapshotPrefixSize);
    } else if (v23Read) {
        // The v23 layout ends after the passthrough fields, with four bytes of
        // alignment padding. Do not expose the newer decode-skip field in it.
        output.decodeSkipRung = 0;
        output.size = SnapshotV23Size;
        output.version = SnapshotV23Version;
        std::memcpy(destination, &output, SnapshotV23Size);
    } else if (previousRead) {
        // A v24 consumer's buffer is exactly 616 bytes; the licensed-audio gate
        // lives past its end, so it receives the frozen prefix and its own version.
        output.audioNeedsModule = 0; // v24 tail padding, not part of its contract.
        output.size = SnapshotPreviousSize;
        output.version = SnapshotPreviousVersion;
        std::memcpy(destination, &output, SnapshotPreviousSize);
    }
    return FFFResult::Success;
}

FFFResult PlayerSession::ReadVideoPixel(FFF3FPVideoPixelProbe& probe) noexcept {
    const auto result = videoRenderer_.ReadPixel(probe);
    if (result == FFFResult::DeviceFailure)
        videoRenderer_.RequestRecoveryIfDeviceLost();
    return result;
}

FFFResult PlayerSession::ReadVideoPixelRegion(const std::uint32_t x, const std::uint32_t y,
    const std::uint32_t width, const std::uint32_t height, float* dst,
    const std::uint32_t dstFloatCount, std::uint32_t* outputBitDepth) noexcept {
    const auto result = videoRenderer_.ReadPixelRegion(
        x, y, width, height, dst, dstFloatCount, outputBitDepth);
    if (result == FFFResult::DeviceFailure)
        videoRenderer_.RequestRecoveryIfDeviceLost();
    return result;
}

FFFResult PlayerSession::GetAudioPeakLevels(FFF3FPAudioPeakLevels& output) const noexcept {
    if (output.size < sizeof(FFF3FPAudioPeakLevels) || output.version != 20)
        return FFFResult::InvalidArgument;
    output.channelCount = 0;
    output.inputChannelCount = 0;
    std::fill(std::begin(output.values), std::end(output.values), 0.0f);
    output.channelCount = audioRuntimeState_.Copy(output.values,
        static_cast<std::uint32_t>(std::size(output.values)));
    if (output.version >= 2) {
        output.inputChannelCount = std::min<std::uint32_t>(
            audioRuntimeState_.inputChannelCount.load(std::memory_order_acquire),
            static_cast<std::uint32_t>(std::size(output.inputValues)));
        for (std::size_t index = 0; index < std::size(output.inputValues); ++index)
            output.inputValues[index] = audioRuntimeState_.inputValues[index].load(std::memory_order_relaxed);
    }
    return FFFResult::Success;
}
std::string PlayerSession::MediaInfo() const { std::lock_guard lock(mutex_); return mediaInfoJson_; }
std::string PlayerSession::LastError() const { std::lock_guard lock(errorMutex_); return lastError_; }
std::string PlayerSession::IccProfileJson() const {
    std::lock_guard lock(snapshotMutex_);
    if (!hasPublishedIcc_) return R"({"status":"absent"})";
    return publishedIccJson_.empty() ? std::string(R"({"status":"absent"})") : publishedIccJson_;
}

void PlayerSession::Worker() noexcept {
    FFFThreadNaming::SetCurrentThreadName("FFF.Player.SessionWorker");
    workerThreadId_ = GetCurrentThreadId();
    for (;;) {
        Command command;
        {
            std::unique_lock lock(mutex_);
            if (commands_.empty() && state_.load() != FFF3FPState::Playing)
                commandCondition_.wait(lock, [this] {
                    return terminate_ || !commands_.empty() ||
                        state_.load() == FFF3FPState::Playing ||
                        videoRenderer_.DeviceRecoveryRequested() ||
                        (audioRenderer_ && audioRenderer_->RestartRequested());
                });
            if (terminate_) break;
            if (!commands_.empty()) { command = std::move(commands_.front()); commands_.pop_front(); }
        }
        if (command) { try { command(); } catch (...) { Fail(FFFResult::NativeFailure, "An unhandled player command exception occurred."); } }
        else if (!RecoverVideoDevice() && !RecoverAudioDevice() &&
            state_.load() == FFF3FPState::Playing) PumpPlayback();
    }
    StopInputPump();
    DoClose(FFF3FPState::Closed);
}

bool PlayerSession::ThreadedInputEnabled() const noexcept {
    if (format_ == nullptr || staticImage_ || disc_) return false;
    wchar_t value[8] = {};
    const auto length = GetEnvironmentVariableW(L"FFF_IO_THREAD", value, 8);
    // The switch is an explicit kill switch; absent or any value other than a
    // leading '0' keeps the input thread enabled.
    if (length > 0 && value[0] == L'0') return false;
    // P0: HTTP/HLS/DASH are now safe to move off the session worker because
    // child opens are routed through SharedFileInput's abortable nested AVIO.
    // FFF_IO_NETTHREAD=0 keeps the pre-P0 direct path for a single-session
    // compatibility fallback; it is not a correctness requirement.
    wchar_t networkValue[8] = {};
    const auto networkLength = GetEnvironmentVariableW(L"FFF_IO_NETTHREAD", networkValue, 8);
    if (networkLength > 0 && networkValue[0] == L'0') return false;
    // The DASH demuxer owns a tree of child AVIO contexts and retries child reads
    // after AVERROR_EXIT; moving it off the worker makes StopInputPump wait for a
    // retry loop that cannot be cancelled from outside. Keep DASH on the direct
    // path until its child-open loop has an explicit cancellation contract.
    if (format_->iformat != nullptr && format_->iformat->name != nullptr &&
        std::string_view(format_->iformat->name).find("dash") != std::string_view::npos)
        return false;
    return true;
}

bool PlayerSession::StartInputPump() noexcept {
    if (inputPump_) {
        // A pump that reached EOF has already banked everything it read. Starting
        // a fresh pump here would destroy that queue and re-read from the demuxer's
        // current (EOF) position, which is exactly the post-cache-seek jump: the
        // replay lands at the target, then playback skips from the cached tail
        // straight to the end of the file. Keep the retired pump until its queue
        // has been drained; a real seek stops and replaces it explicitly.
        if (inputPump_->Running() || inputPump_->EndOfStream() ||
            inputPump_->QueuedPackets() > 0)
            return true;
    }
    if (!ThreadedInputEnabled()) return false;
    if (formatIo_) formatIo_->ClearAbort();
    SharedFileInput::ClearNestedAbortIo(this);
    networkSegmented_ = false;
    if (format_ != nullptr && format_->iformat != nullptr && format_->iformat->name != nullptr) {
        const std::string_view name(format_->iformat->name);
        networkSegmented_ = name.find("hls") != std::string_view::npos ||
            name.find("dash") != std::string_view::npos;
    }
    RefreshVbrBudget(true);
    try { inputPump_ = std::make_unique<FFFPlayer::Io::InputPacketPump>(); }
    catch (...) { inputPump_.reset(); return false; }
    const auto queueBytes = vbrBudget_.packetForwardBytes != 0
        ? static_cast<std::size_t>(vbrBudget_.packetForwardBytes)
        : 12ull * 1024ull * 1024ull;
    if (!inputPump_->Start(format_, queueBytes,
            [this] { return ProbeInterrupt(this); },
            networkInput_ || (formatIo_ && formatIo_->IsHttp()))) {
        inputPump_.reset();
        return false;
    }
    if (packetCache_.Generation() != snapshot_.timelineGeneration)
        packetCache_.Reset(snapshot_.timelineGeneration);
    packetCache_.SetCapacity(vbrBudget_.packetCacheBytes);
    inputPumpFaultReported_ = false;
    return true;
}

void PlayerSession::RefreshVbrBudget(const bool force) noexcept {
    const auto now = GetTickCount64();
    if (!force && now < nextVbrUpdateTickMs_) return;
    nextVbrUpdateTickMs_ = now + 1000;
    FFFPlayer::Io::VbrInputs in{};
    if (format_ != nullptr) {
        in.declaredAverageBps = format_->bit_rate > 0
            ? static_cast<std::uint64_t>(format_->bit_rate) : 0;
        in.declaredPeakBps = in.declaredAverageBps;
        for (unsigned i = 0; i < format_->nb_streams; ++i) {
            const auto* stream = format_->streams[i];
            if (stream == nullptr || stream->codecpar == nullptr) continue;
            const auto bps = stream->codecpar->bit_rate > 0
                ? static_cast<std::uint64_t>(stream->codecpar->bit_rate) : 0;
            in.declaredAverageBps = (std::max)(in.declaredAverageBps, bps);
            in.declaredPeakBps = (std::max)(in.declaredPeakBps, bps);
        }
    }
    if (inputPump_) {
        in.measuredAverageBps = inputPump_->MeasuredBps();
        in.measuredP95Bps = inputPump_->PeakBps();
    }
    in.goodputBps = formatIo_ ? formatIo_->NetworkGoodputBps() : 0;
    in.rttMs = formatIo_ ? formatIo_->NetworkRttMs() : 0;
    in.segmentDurationMs = networkSegmented_ ? 2000u : 0u;
    in.gopDurationMs = 2000u;
    in.segmented = networkSegmented_;
    in.lookAheadMs = static_cast<std::uint32_t>(
        (std::min)(vbrBudget_.cacheBytes == 0 ? 6000ull : 12000ull, 12000ull));
    auto next = FFFPlayer::Io::ComputeVbrBudget(in);
    if (routeLease_.Active() && next.routeBytes != vbrBudget_.routeBytes &&
        !routeLease_.Resize(next.routeBytes)) {
        // The route pool cannot hold this stream at its measured peak. Keep the
        // old lease and expose the shortfall; never clamp the formula to a
        // number that would look safe but under-buffer the stream.
        next.routeBudgetInsufficient = true;
        next.routeBytes = routeLease_.Bytes();
    }
    const bool changed = next.routeBytes != vbrBudget_.routeBytes ||
        next.packetForwardBytes != vbrBudget_.packetForwardBytes ||
        next.packetCacheBytes != vbrBudget_.packetCacheBytes;
    vbrBudget_ = next;
    if (inputPump_) {
        inputPump_->SetMaxBytes(static_cast<std::size_t>(vbrBudget_.packetForwardBytes));
        packetCache_.SetCapacity(vbrBudget_.packetCacheBytes);
    }
    if ((changed || force || vbrBudget_.levelViolation || vbrBudget_.manifestMismatch) &&
        GetEnvironmentVariableW(L"FFF_BUDGET_TRACE", nullptr, 0)) {
        std::fwprintf(stderr,
            L"[budget] vbr declared=%llu peak=%llu measuredAvg=%llu measuredP95=%llu "
            L"admit=%llu steady=%llu burst=%llu cache=%llu pump=%llu pktCache=%llu route=%llu "
            L"parallel=%u mismatch=%d level=%d insufficient=%d rtt=%u goodput=%llu\n",
            static_cast<unsigned long long>(in.declaredAverageBps),
            static_cast<unsigned long long>(in.declaredPeakBps),
            static_cast<unsigned long long>(in.measuredAverageBps),
            static_cast<unsigned long long>(in.measuredP95Bps),
            static_cast<unsigned long long>(vbrBudget_.admissionPeakBps),
            static_cast<unsigned long long>(vbrBudget_.steadyPeakBps),
            static_cast<unsigned long long>(vbrBudget_.burstBytes),
            static_cast<unsigned long long>(vbrBudget_.cacheBytes),
            static_cast<unsigned long long>(vbrBudget_.packetForwardBytes),
            static_cast<unsigned long long>(vbrBudget_.packetCacheBytes),
            static_cast<unsigned long long>(vbrBudget_.routeBytes),
            vbrBudget_.requiredParallel,
            vbrBudget_.manifestMismatch ? 1 : 0,
            vbrBudget_.levelViolation ? 1 : 0,
            vbrBudget_.routeBudgetInsufficient ? 1 : 0,
            in.rttMs,
            static_cast<unsigned long long>(in.goodputBps));
    }
}

void PlayerSession::StopInputPump() noexcept {
    // Abort the custom HTTP reader first: WinHTTP's blocking read does not
    // observe the AVIO interrupt callback until it returns, while closing the
    // request unblocks it immediately. The interrupt callback remains the
    // fallback for local/file AVIO. This must run even when the pump was already
    // stopped by a seek: the retained formatIo_ reader can still have an
    // in-flight blocked read that only a later teardown would otherwise cancel.
    if (formatIo_) formatIo_->Abort();
    SharedFileInput::AbortNestedIo(this);
    if (!inputPump_) return;
    inputPump_->Stop();
    inputPump_.reset();
}

bool PlayerSession::PopInputPumpPacket(AVPacket* packet, int& readResult) noexcept {
    if (!inputPump_) return false;
    // Drain the queue even after the reader has reached EOF: the last packets
    // must reach the decoder before the session publishes its end boundary.
    if (inputPump_->TryPop(*packet)) {
        readResult = 0;
        return true;
    }
    if (inputPump_->EndOfStream()) {
        readResult = inputPump_->ErrorCode() != 0 ? inputPump_->ErrorCode() : AVERROR_EOF;
        return true;
    }
    if (!inputPump_->Running()) return false;
    readResult = AVERROR(EAGAIN);
    return true;
}

FFFResult PlayerSession::OpenFormat(const std::string& path, AVFormatContext** output,
    std::unique_ptr<SharedFileInput>& io, std::string& error,
    std::int32_t* mergedExtents, AvifItemInfo* avifInfo) noexcept {
    if (mergedExtents != nullptr) *mergedExtents = 0;
    if (avifInfo != nullptr) *avifInfo = AvifItemInfo{};
    const AVIOInterruptCB inputInterrupt{&PlayerSession::ProbeInterrupt, this};
    if (ProbeInterrupt(this)) {
        error = "Media input open was cancelled or its deadline expired.";
        return FFFResult::NativeFailure;
    }
    // RAW is a deliberate front branch, not a fallback: FFmpeg's bundled build
    // recognizes CR2/NEF/ARW/DNG as TIFF containers and reports a successful
    // open that decodes nothing (or only the embedded preview), so letting it
    // try first would turn "unsupported" into a convincing empty picture.
    bool rawFallback = false;
    if (!networkInput_ && RawStillSource::LooksLikeRawPath(path)) {
        auto candidate = std::make_unique<RawStillSource>();
        if (!candidate->Open(path, rawOptions_, error)) {
            if (!IsAmbiguousRawFallbackName(path)) {
                error = "RAW decode failed: " + error;
                return FFFResult::NotSupported;
            }
            error.clear();
            rawFallback = true;
        } else {
            AVFormatContext* rawContext = candidate->CreateFormatContext(error);
            if (rawContext == nullptr) {
                error = "RAW decode failed: " + error;
                return FFFResult::NativeFailure;
            }
            *output = rawContext;
            io.reset();
            rawStill_ = std::move(candidate);
            return FFFResult::Success;
        }
    }
    // P0-2: one manifest fetch feeds both the top-level HLS open and FFmpeg's
    // immediate nested playlist reload. The reload was a third serial RTT on a
    // high-latency link (manifest -> first segment -> reload). Best effort:
    // a failed prefetch falls back to the ordinary streaming open.
    if (networkInput_ && IsHlsManifestUrl(path)) {
        std::string prefetchError;
        SharedFileInput::PrefetchHttpManifest(path.c_str(), prefetchError,
            !ioOptionsConfigured_ || ioOptions_.allowReconnect);
    }
    const auto openResult = OpenLocalDemuxer(path, output, io, error, false, mergedExtents, avifInfo);
    if (openResult != FFFResult::Success) return openResult;
    const auto result = avformat_find_stream_info(*output, nullptr);
    if (GetEnvironmentVariableW(L"FFF_OPEN_TRACE", nullptr, 0))
        std::fprintf(stderr, "[open] find_stream_info result=%d pos=%lld probesize=%lld max_analyze=%lld\n",
            result, static_cast<long long>(avio_tell((*output)->pb)),
            static_cast<long long>((*output)->probesize),
            static_cast<long long>((*output)->max_analyze_duration));
    if (result < 0) { CloseFormat(output, io); error = "Could not read media streams: " + FfmpegError(result); return FFFResult::FfmpegFailure; }
    if (rawFallback && (IsStaticImageDemuxer((*output)->iformat) || HasOnlyStillImageStreams(*output))) {
        CloseFormat(output, io);
        error = "Ambiguous .raw was not a LibRaw file and FFmpeg found only a still image.";
        return FFFResult::NotSupported;
    }
    return FFFResult::Success;
}

// Playback and trial decode share the same local input and demuxer policy.
// Trial decode opens only the container header and shares the input deadline.
FFFResult PlayerSession::OpenLocalDemuxer(const std::string& path, AVFormatContext** output,
    std::unique_ptr<SharedFileInput>& io, std::string& error, bool trial,
    std::int32_t* mergedExtents, AvifItemInfo* avifInfo) noexcept {
    const AVIOInterruptCB inputInterrupt{&PlayerSession::ProbeInterrupt, this};
    // P0: make every child open of a virtual demuxer use the same abortable
    // source. `opaque` is inherited by FFmpeg's nested AVFormatContexts, so a
    // segment blocked in WinHTTP can be aborted by StopInputPump immediately.
    const auto installNestedIo = [this](AVFormatContext* context) noexcept {
        if (context == nullptr) return;
        context->opaque = this;
        context->io_open = &PlayerSession::NestedIoOpen;
        context->io_close2 = &PlayerSession::NestedIoClose;
    };

    if (ProbeInterrupt(this)) {
        error = "Media input open was cancelled or its deadline expired.";
        return FFFResult::NativeFailure;
    }
    // P5 realtime adapters: RTSP/RTP, RTMP and FTP are FFmpeg protocol inputs,
    // not byte-range sources. Keeping them on the native demuxer path avoids
    // pretending a live socket has a seekable byte window. RTSP is forced to
    // TCP interleaving first; UDP remains available only if the server rejects
    // it and the caller explicitly permits degradation. No custom AVIO is
    // installed, so formatIo_ stays null and seek/reopen paths must not assume
    // byte access.
    if (IsRealtimeMediaUrlUtf8(path)) {
        auto* context = avformat_alloc_context();
        if (context == nullptr) {
            error = "Could not allocate the realtime demuxer context.";
            return FFFResult::NativeFailure;
        }
        context->interrupt_callback = inputInterrupt;
        AVDictionary* options = nullptr;
        av_dict_set(&options, "protocol_whitelist",
            "rtsp,rtsps,rtp,srtp,rtmp,rtmps,ftp,ftps,tcp,tls,udp,http,https", 0);
        av_dict_set(&options, "stimeout", "15000000", 0);
        // RTSP starts on TCP interleaving. A server that rejects TCP can still
        // be reached over UDP, but only when the caller marked the session as
        // degradation-tolerant; the fallback is explicit, never silent.
        const bool rtspUrl = path.rfind("rtsp://", 0) == 0 ||
            path.rfind("rtsps://", 0) == 0;
        const auto openRealtime = [&](const char* transport, AVFormatContext*& out,
            std::string& openError) -> int {
            av_dict_set(&options, "rtsp_transport", transport, 0);
            auto* candidate = avformat_alloc_context();
            if (candidate == nullptr) {
                openError = "Could not allocate the realtime demuxer context.";
                return AVERROR(ENOMEM);
            }
            candidate->interrupt_callback = inputInterrupt;
            const auto openResult = avformat_open_input(&candidate, path.c_str(),
                nullptr, &options);
            if (openResult < 0) {
                if (candidate != nullptr) avformat_free_context(candidate);
                openError = FfmpegError(openResult);
                return openResult;
            }
            out = candidate;
            return 0;
        };
        std::string openError;
        int result = openRealtime("tcp", context, openError);
        bool usedUdp = false;
        if (result < 0 && rtspUrl && ioOptions_.allowRealtimeUdpFallback) {
            context = nullptr;
            result = openRealtime("udp", context, openError);
            usedUdp = result == 0;
        }
        av_dict_free(&options);
        if (result < 0) {
            if (context != nullptr) avformat_free_context(context);
            *output = nullptr;
            io.reset();
            error = std::move(openError);
            if (!trial) error.insert(0, "Could not open realtime media: ");
            return FFFResult::FfmpegFailure;
        }
        realtimeUdp_ = usedUdp;
        if (usedUdp) {
            Emit(FFF3FPEvent::OperationCompleted,
                "{\"operation\":\"realtime-udp-fallback\",\"transport\":\"udp\"}");
        }
        *output = context;
        io.reset();
        const auto* demuxer = context->iformat;
        const std::string_view demuxerName = demuxer != nullptr && demuxer->name != nullptr
            ? demuxer->name : "";
        if (demuxer == nullptr || demuxerName.find("hls") != std::string_view::npos ||
            demuxerName.find("dash") != std::string_view::npos) {
            CloseFormat(output, io);
            error = "Virtual-device demuxers are disabled for realtime URLs.";
            return FFFResult::NotSupported;
        }
        if (!ApplyLoopingOptions(*output, demuxerName)) {
            CloseFormat(output, io);
            error = "The realtime demuxer could not be configured.";
            return FFFResult::FfmpegFailure;
        }
        return FFFResult::Success;
    }
    if (IsDashManifestUrl(path)) {
        // P4: the FFmpeg dash demuxer owns its manifest AVIO, so a custom pb
        // cannot feed it. Keep the same admission and timeout contract but let
        // the native protocol open the MPD and its child segments.
        auto* context = avformat_alloc_context();
        if (context == nullptr) {
            error = "Could not allocate the DASH demuxer context.";
            return FFFResult::NativeFailure;
        }
        context->interrupt_callback = inputInterrupt;
        AVDictionary* options = nullptr;
        // A local .mpd may only reference local child files; only an HTTP MPD
        // gets the network protocols. This keeps OpenLocal's policy intact.
        const bool remoteDash = IsHttpMediaUrl(FromUtf8(path.c_str()));
        av_dict_set(&options, "protocol_whitelist",
            remoteDash ? "file,crypto,data,http,https,tcp,tls" : "file,crypto,data", 0);
        av_dict_set(&options, "protocol_blacklist",
            remoteDash ? "udp,rtp,rtsp,srt,rist,ftp,ssh"
                       : "http,https,tcp,tls,udp,rtp,rtsp,srt,rist,ftp,ssh", 0);
        // DASH stays on FFmpeg's native child-open path. Its demuxer retries child
        // reads after AVERROR_EXIT, so a custom io_open can turn a stop request into
        // a retry loop; the session keeps DASH on the direct input path instead.
        const auto result = avformat_open_input(&context, path.c_str(), nullptr, &options);
        av_dict_free(&options);
        if (result < 0) {
            if (context != nullptr) avformat_free_context(context);
            *output = nullptr;
            io.reset();
            error = FfmpegError(result);
            if (!trial) error.insert(0, "Could not open DASH media: ");
            return FFFResult::FfmpegFailure;
        }
        *output = context;
        io.reset();
        const auto* demuxer = context->iformat;
        const std::string_view demuxerName = demuxer != nullptr && demuxer->name != nullptr
            ? demuxer->name : "";
        if (demuxer == nullptr || demuxerName.find("dash") == std::string_view::npos) {
            CloseFormat(output, io);
            error = "The DASH URL was not recognized as a DASH manifest.";
            return FFFResult::NotSupported;
        }
        if (!ApplyLoopingOptions(*output, demuxerName)) {
            CloseFormat(output, io);
            error = "The DASH demuxer could not be configured.";
            return FFFResult::FfmpegFailure;
        }
        return FFFResult::Success;
    }
    if (IsHttpMediaUrl(FromUtf8(path.c_str())) && !IoV2Enabled()) {
        // P1 fallback: FFF_IO_V2=0 restores FFmpeg's native HTTP protocol,
        // including native HLS/DASH child opens. No custom AVIO is installed.
        auto* context = avformat_alloc_context();
        if (context == nullptr) {
            error = "Could not allocate the native HTTP demuxer context.";
            return FFFResult::NativeFailure;
        }
        context->interrupt_callback = inputInterrupt;
        AVDictionary* options = nullptr;
        av_dict_set(&options, "protocol_whitelist",
            "file,crypto,data,http,https,tcp,tls", 0);
        av_dict_set(&options, "protocol_blacklist",
            "udp,rtp,rtsp,srt,rist,ftp,ssh", 0);
        const auto result = avformat_open_input(&context, path.c_str(), nullptr, &options);
        av_dict_free(&options);
        if (result < 0) {
            if (context != nullptr) avformat_free_context(context);
            *output = nullptr;
            io.reset();
            error = FfmpegError(result);
            if (!trial) error.insert(0, "Could not open native HTTP media: ");
            return FFFResult::FfmpegFailure;
        }        *output = context;
        io.reset();
        const auto* demuxer = context->iformat;
        const std::string_view demuxerName = demuxer != nullptr && demuxer->name != nullptr
            ? demuxer->name : "";
        if (demuxer == nullptr) {
            CloseFormat(output, io);
            error = "The native HTTP media demuxer was not recognized.";
            return FFFResult::NotSupported;
        }
        if (!ApplyLoopingOptions(*output, demuxerName)) {
            CloseFormat(output, io);
            error = "The native HTTP demuxer could not be configured.";
            return FFFResult::FfmpegFailure;
        }
        return FFFResult::Success;
    }
    // A layered ("progressive") AVIF stores its primary item as several extents,
    // and the mov demuxer refuses those before any decoder runs. Repairing the box
    // means editing the bytes, so such a file is read and repaired here and handed
    // to the demuxer from memory; every other media keeps its file-backed input.
    // The gate is a container name check so nothing else pays for the read.
    std::vector<std::uint8_t> repairedBytes;
    std::string repairDetail;
    std::int32_t repairedExtents = 0;
    const bool stillContainer = IsStillImageContainerName(path);
    // The extent count is a storage layout; the primary item's a1lx/lsel/layer
    // properties are the standard signal. Probe before the repair so a single-
    // extent layered file (which ReadAndRepair returns false for) is still seen.
    if (stillContainer && avifInfo != nullptr) {
        AvifItemProbe::Read(path.c_str(), MaxAvifProbeBytes, *avifInfo, repairDetail,
            inputDeadlineTick_.load(), &inputInterrupt);
    }
    // A single file-offset extent is already legal for the mov demuxer: there is
    // nothing for the shim to merge. Only skip the whole-file read when the probe
    // positively identified that safe shape; any unknown iloc still takes the
    // repair path so a malformed/unsupported item cannot be misclassified.
    const bool singleExtent = avifInfo != nullptr && avifInfo->valid && avifInfo->hasIloc &&
        avifInfo->extentCount == 1 && avifInfo->constructionMethod == 0 &&
        avifInfo->dataReferenceIndex == 0;
    const bool repaired = stillContainer && !singleExtent &&
        AvifIlocShim::ReadAndRepair(path.c_str(), MaxRepairedStillImageBytes,
            repairedBytes, repairDetail, &repairedExtents,
            inputDeadlineTick_.load(), &inputInterrupt);
    // A merged item is by definition multi-extent, which is how a layered image is
    // stored. Report the count but do not write the session member here: this
    // helper also opens external audio and seek-probe formats, and those must not
    // overwrite the main file's layered signal.
    if (mergedExtents != nullptr)
        *mergedExtents = repaired ? repairedExtents : 0;
    io = repaired ? SharedFileInput::OpenMemory(repairedBytes.data(), repairedBytes.size(), error)
                  : SharedFileInput::Open(path.c_str(), error, inputDeadlineTick_.load(),
                      trial, &inputInterrupt,
                      !ioOptionsConfigured_ || ioOptions_.allowReconnect);
    if (io == nullptr) return FFFResult::NativeFailure;
    if (ioOptionsConfigured_) {
        io->SetHttpTimeouts(ioOptions_.readIdleTimeoutMs, ioOptions_.seekDeadlineMs);
    }
    auto* context = avformat_alloc_context();
    if (context == nullptr) {
        io.reset();
        error = trial ? "Could not allocate the trial demuxer context." : "Could not allocate the FFmpeg input context.";
        return FFFResult::NativeFailure;
    }
    context->pb = io->Context();
    context->interrupt_callback = inputInterrupt;
    io->SetInterrupt(inputInterrupt);
    context->flags |= AVFMT_FLAG_CUSTOM_IO;
    *output = context;
    // P0-b: with a decoded still already cached for this exact file, cap
    // the demuxer's probe window. find_stream_info still runs, format_ is
    // still a real AVFormatContext, and every downstream consumer keeps its
    // identity object. Caps mirror PrefetchService.cpp's side-lane decoder
    // and the shape of DiscInput.cpp:100-101. Gated on the P0-a hit arm so
    // FFF3FP_PREFETCH_HIT=0 restores byte-for-byte baseline behaviour.
    if (!trial && PrefetchFastFormatEnabled() && PrefetchHitEnabled() &&
        FFFPrefetch::PrefetchService::Instance().HasStillEntry(path)) {
        context->probesize = 8 * 1024 * 1024;
        context->max_analyze_duration = 2 * 1000 * 1000;
    }
    AVDictionary* options = nullptr;
    const bool httpInput = io->IsHttp();
    if (httpInput) {
        av_dict_set(&options, "protocol_whitelist",
            "file,crypto,data,http,https,tcp,tls", 0);
        av_dict_set(&options, "protocol_blacklist",
            "udp,rtp,rtsp,srt,rist,ftp,ssh", 0);
        if (!trial) installNestedIo(context);
        // Diagnostic/prototype cap for HTTP open. Default 0 keeps the demuxer's
        // normal probe window; a positive value lets the keyframe-preview work
        // measure how much startup traffic is analysis rather than media.
        wchar_t probeEnv[32] = {};
        const auto probeEnvLength = GetEnvironmentVariableW(
            L"FFF_HTTP_PROBE_BYTES", probeEnv, static_cast<DWORD>(std::size(probeEnv)));
        if (probeEnvLength > 0) {
            const auto probeBytes = wcstoull(probeEnv, nullptr, 10);
            if (probeBytes > 0) {
                context->probesize = static_cast<int64_t>(std::min<unsigned long long>(
                    probeBytes, 64ull * 1024ull * 1024ull));
                context->max_analyze_duration = 500000;
            }
        }
        // HLS passes the parent's probe window down to the child segment
        // (FFmpeg hls.c: child probesize = parent probesize or 4 KiB). The
        // default 5 MiB therefore downloaded most of a 2 s 4K segment just to
        // learn its codec. 1 MiB covers the TS/PMT/SPS/PPS prefix and 0.5 s
        // bounds the startup analysis; the demuxer still reads as many child
        // packets as it needs for stream parameters.
        if (IsHlsManifestUrl(path)) {
            context->probesize = 1 * 1024 * 1024;
            context->max_analyze_duration = 500000;
        }
    } else {
        av_dict_set(&options, "protocol_whitelist", "file,crypto,data", 0);
        av_dict_set(&options, "protocol_blacklist",
            "http,https,tcp,tls,udp,rtp,rtsp,srt,rist,ftp,ssh", 0);
    }
    if (GetEnvironmentVariableW(L"FFF_OPEN_TRACE", nullptr, 0))
        std::fprintf(stderr, "[open] avformat_open_input begin pos=%lld probesize=%lld format_probesize=%d trial=%d\n",
            static_cast<long long>(avio_tell(context->pb)),
            static_cast<long long>(context->probesize),
            context->format_probesize, trial ? 1 : 0);
    const auto result = avformat_open_input(output, path.c_str(), nullptr, &options);
    if (GetEnvironmentVariableW(L"FFF_OPEN_TRACE", nullptr, 0))
        std::fprintf(stderr, "[open] avformat_open_input result=%d pos=%lld probesize=%lld trial=%d\n",
            result, *output != nullptr ? static_cast<long long>(avio_tell((*output)->pb)) : -1,
            *output != nullptr ? static_cast<long long>((*output)->probesize) : -1,
            trial ? 1 : 0);
    av_dict_free(&options);
    if (result < 0) {
        if (*output != nullptr) avformat_free_context(*output);
        *output = nullptr;
        io.reset();
        error = FfmpegError(result);
        if (!trial) error.insert(0, "Could not open local media: ");
        return FFFResult::FfmpegFailure;
    }
    const auto* demuxer = (*output)->iformat;
    // avformat_open_input initializes/replaces the analyze fields, so the
    // pre-open assignment above is not enough: set them again on the live
    // context before the caller runs avformat_find_stream_info.
    if (httpInput && IsHlsManifestUrl(path)) {
        (*output)->probesize = 1 * 1024 * 1024;
        (*output)->max_analyze_duration = 500000;
    }
    if (httpInput) {
        wchar_t probeEnv[32] = {};
        const auto probeEnvLength = GetEnvironmentVariableW(
            L"FFF_HTTP_PROBE_BYTES", probeEnv, static_cast<DWORD>(std::size(probeEnv)));
        if (probeEnvLength > 0) {
            const auto probeBytes = wcstoull(probeEnv, nullptr, 10);
            if (probeBytes > 0) {
                (*output)->probesize = static_cast<int64_t>(std::min<unsigned long long>(
                    probeBytes, 64ull * 1024ull * 1024ull));
                (*output)->max_analyze_duration = 500000;
            }
        }
    }
    const std::string_view demuxerName = demuxer != nullptr && demuxer->name != nullptr ? demuxer->name : "";
    // HTTP media can itself be an HLS/DASH manifest. FFmpeg's virtual demuxers
    // read the manifest through the custom AVIO above and open child segment
    // URLs through the protocol whitelist; the local-only path must keep them
    // rejected so a local .m3u8 cannot silently fetch network content.
    const bool virtualDemuxer = demuxerName.find("hls") != std::string_view::npos ||
        demuxerName.find("dash") != std::string_view::npos;
    if (demuxer == nullptr || (virtualDemuxer && !httpInput)) {
        CloseFormat(output, io);
        error = httpInput ? "The HTTP media demuxer was not recognized."
                          : "Network and virtual-device demuxers are disabled.";
        return FFFResult::NotSupported;
    }
    if (!trial && demuxerName.find("matroska") != std::string_view::npos &&
        (IsIncompleteDownloadName(path) || io->HasWriter())) io->DetectUnwrittenData(true);
    // Set image-loop options before the first packet on every OpenFormat path.
    if (!ApplyLoopingOptions(*output, demuxerName)) {
        CloseFormat(output, io);
        error = "The image demuxer could not be configured.";
        return FFFResult::FfmpegFailure;
    }
    seekSupported_.store(!(io && io->IsHttp() && !io->HttpSeekable()),
        std::memory_order_release);
    return FFFResult::Success;
}

void PlayerSession::CloseFormat(AVFormatContext** format,
    std::unique_ptr<SharedFileInput>& io) noexcept {
    if (format != nullptr && *format != nullptr) {
        if (IsSyntheticRawFormat(*format)) {
            // RawStillSource::CreateFormatContext hands us a context with
            // AVFMT_NOFILE and pb == nullptr. There is no AVIO or demuxer
            // private allocation to close; avformat_close_input would run the
            // demuxer teardown against that synthetic format and crash.
            avformat_free_context(*format);
            *format = nullptr;
        } else {
            avformat_close_input(format);
        }
    }
    // A DASH demuxer has no top-level AVIO (formatIo_ is null), but its child
    // segment opens are registered in the nested table. Clear those before a
    // reopen so the new demuxer cannot inherit the old abort latch. Formats that
    // own a top-level SharedFileInput keep their nested entries until DoClose.
    if (io == nullptr) SharedFileInput::CloseAllNestedIo(this);
    io.reset();
}

int PlayerSession::ProbeInterrupt(void* opaque) noexcept {
    const auto* self = static_cast<const PlayerSession*>(opaque);
    if (self == nullptr) return 0;
    const auto deadline = self->inputDeadlineTick_.load(std::memory_order_acquire);
    const bool interrupted = self->terminate_.load(std::memory_order_acquire) ||
        self->inputCancelGeneration_.load(std::memory_order_acquire) !=
            self->activeInputGeneration_.load(std::memory_order_acquire) ||
        (deadline != 0 && GetTickCount64() >= deadline);
    if (interrupted && GetEnvironmentVariableW(L"FFF_HTTP_TRACE", nullptr, 0))
        std::fwprintf(stderr, L"[http] interrupt terminate=%d cancel=%llu active=%llu deadline=%llu now=%llu\n",
            self->terminate_.load(std::memory_order_acquire) ? 1 : 0,
            static_cast<unsigned long long>(self->inputCancelGeneration_.load(std::memory_order_acquire)),
            static_cast<unsigned long long>(self->activeInputGeneration_.load(std::memory_order_acquire)),
            static_cast<unsigned long long>(deadline),
            static_cast<unsigned long long>(GetTickCount64()));
    return interrupted ? 1 : 0;
}

int PlayerSession::NestedIoOpen(AVFormatContext* format, AVIOContext** context,
    const char* url, int flags, AVDictionary** options) noexcept {
    (void)options;
    if (context == nullptr) return AVERROR(EINVAL);
    *context = nullptr;
    if (format == nullptr || format->opaque == nullptr || url == nullptr) return AVERROR(EINVAL);
    if ((flags & AVIO_FLAG_WRITE) != 0) return AVERROR(EINVAL);
    auto* self = static_cast<PlayerSession*>(format->opaque);
    std::string error;
    auto* nested = SharedFileInput::OpenNestedIo(self, url, format->interrupt_callback, error,
        !self->ioOptionsConfigured_ || self->ioOptions_.allowReconnect);
    if (nested == nullptr) {
        if (GetEnvironmentVariableW(L"FFF_IO_TRACE", nullptr, 0))
            std::fprintf(stderr, "[nested-io] open failed url=%s error=%s\n",
                url, error.c_str());
        return AVERROR(ENOENT);
    }
    *context = nested;
    if (GetEnvironmentVariableW(L"FFF_IO_TRACE", nullptr, 0))
        std::fprintf(stderr, "[nested-io] open url=%s pb=%p\n", url,
            static_cast<void*>(nested));
    return 0;
}

int PlayerSession::NestedIoClose(AVFormatContext* format, AVIOContext* context) noexcept {
    (void)format;
    SharedFileInput::CloseNestedIo(context);
    return 0;
}

// Reads how many clockwise quarter turns the source asks to be displayed with.
//
// Two independent mechanisms carry this, and real files use either one:
//
//   1) Container metadata `rotate` (Matroska ProjectionPoseRoll, and the tag
//      ffmpeg's own muxer writes). It never becomes a display matrix, so a
//      reader that only looks for AV_FRAME_DATA_DISPLAYMATRIX misses it --
//      measured with a `-metadata:s:v rotate=90` MKV.
//   2) A display matrix (MP4 tkhd / MOV, or frame side data). ffmpeg converts
//      the matrix form into AV_FRAME_DATA_DISPLAYMATRIX on decoded frames.
//
// The metadata tag is CCW-positive in ffmpeg's own convention (`rotate=90`
// means "rotate 90 degrees counter-clockwise to display"), while this renderer
// counts clockwise quarter turns, hence the 4 - n inversion. The matrix path
// already yields a clockwise angle via av_display_rotation_get's sign, so it is
// used as-is.
//
// Returns 0 when nothing usable is present. Never throws: a malformed matrix
// must degrade to "no rotation" rather than fail the open.
std::uint32_t SourceRotationQuarterTurns(AVFormatContext* format,
    const std::int32_t streamIndex) noexcept {
    if (format == nullptr || streamIndex < 0 ||
        streamIndex >= static_cast<std::int32_t>(format->nb_streams))
        return 0;

    // 1) Container metadata tag. av_dict_get is case-insensitive-ish in practice
    //    for these keys, but check both spellings that real muxers emit.
    const auto* stream = format->streams[streamIndex];
    for (const char* key : { "rotate", "ROTATE" }) {
        const auto* entry = av_dict_get(stream->metadata, key, nullptr, 0);
        if (entry == nullptr || entry->value == nullptr) continue;
        const auto degrees = std::atof(entry->value);
        if (!std::isfinite(degrees)) continue;
        auto turns = static_cast<long>(std::lround(degrees / 90.0)) % 4;
        if (turns < 0) turns += 4;
        // Metadata is CCW-positive; the renderer counts clockwise.
        return static_cast<std::uint32_t>((4 - turns) % 4);
    }

    // 2) Display matrix on the stream's coded side data (decoders copy this to
    //    each frame, but at open time no frame exists yet, so read it here).
    const auto* matrix = av_packet_side_data_get(stream->codecpar->coded_side_data,
        stream->codecpar->nb_coded_side_data, AV_PKT_DATA_DISPLAYMATRIX);
    if (matrix == nullptr || matrix->size < 9 * sizeof(std::int32_t)) return 0;
    const auto angle = av_display_rotation_get(
        reinterpret_cast<const std::int32_t*>(matrix->data));
    if (angle != angle) return 0; // NaN: no usable matrix
    auto normalized = angle;
    while (normalized < 0.0) normalized += 360.0;
    while (normalized >= 360.0) normalized -= 360.0;
    return static_cast<std::uint32_t>(normalized / 90.0 + 0.5) % 4u;
}

FFFResult PlayerSession::OpenDecoder(AVFormatContext* owner, const std::int32_t index, const bool video,    AVCodecContext** output, const std::int32_t hardwareDeviceType,
    std::int32_t* hardwarePixelFormat, const bool useConfiguredHardware,
    const AVCodec* codecOverride, std::string* failureReason,
    const std::int32_t decodeAdapterIndex) noexcept {
    const auto setFailure = [failureReason](std::string message) {
        if (failureReason != nullptr) *failureReason = std::move(message);
    };
    if (owner == nullptr || index < 0 || index >= static_cast<std::int32_t>(owner->nb_streams)) {
        setFailure("The requested stream index is invalid.");
        return FFFResult::InvalidArgument;
    }
    auto* stream = owner->streams[index];
    if (stream->codecpar->codec_type != (video ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO)) {
        setFailure("The requested stream has the wrong media type.");
        return FFFResult::InvalidArgument;
    }
    const bool isLicensedFallbackOwner = owner == format_ && index == audioStream_ &&
        licensedNativeFallbackActive_.load(std::memory_order_acquire);
    if (!video && !isLicensedFallbackOwner &&
        FFFPlayer::Spatial::IsLicensedCodec(stream->codecpar->codec_id)) {
        // Defense in depth: an accidental caller still cannot open a Dolby/DTS
        // decoder. The only legitimate native call is the basic path in
        // TryOpenNativeLicensedDecode, which sets the flag just before this.
        setFailure("This audio codec is authorization-gated; the kernel does not open a decoder for it.");
        return FFFResult::NotSupported;
    }
    AVPixelFormat selectedHardwareFormat = AV_PIX_FMT_NONE;
    const auto deviceType = static_cast<AVHWDeviceType>(hardwareDeviceType);
    const auto hardwareRequested = video && useConfiguredHardware && decodeMode_ == FFF3FPDecodeMode::D3D11;
    const AVCodec* codec = hardwareRequested
        ? codecOverride
        : video && stream->codecpar->codec_id == AV_CODEC_ID_AV1
            ? avcodec_find_decoder_by_name("libdav1d") : nullptr;
    if (hardwareRequested) selectedHardwareFormat = FindHardwareFormat(codec, deviceType);
    if (codec == nullptr && !hardwareRequested)
        codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (codec == nullptr || (hardwareRequested && selectedHardwareFormat == AV_PIX_FMT_NONE)) {
        setFailure("No compatible FFmpeg decoder exposes the requested hardware pixel format.");
        return FFFResult::NotSupported;
    }
    std::fprintf(stderr, "[d3d12] decoder codec=%s id=%d hwRequested=%d selected=%d\n",
        codec->name != nullptr ? codec->name : "?", static_cast<int>(codec->id),
        hardwareRequested ? 1 : 0, static_cast<int>(selectedHardwareFormat));
    auto* context = avcodec_alloc_context3(codec);
    if (context == nullptr) {
        setFailure("FFmpeg could not allocate the decoder context.");
        return FFFResult::NativeFailure;
    }
    auto result = avcodec_parameters_to_context(context, stream->codecpar);
    context->pkt_timebase = stream->time_base;
    if (result >= 0 && video && !hardwareRequested) {
        // Widen the preferred CPU set to the decode budget before anything reads it as
        // the ladder's boundary: on parts where the fastest class alone seats fewer
        // threads than the budget (8P+16E and friends), a boundary pinned to that
        // class would cap the ladder early or over-subscribe the class on the way back
        // down. Idempotent, and a no-op on uniform or undiscovered topologies.
        placement_.EnsurePreferredCapacity(DecoderThreadBudget());
        // Worker count comes from the fixed resolution tier, or from the load-driven
        // ladder when the host opted in; both respect the shared thread budget. See
        // SelectSoftwareDecoderThreads.
        context->thread_count = static_cast<int>(SelectSoftwareDecoderThreads(
            static_cast<std::uint32_t>(stream->codecpar->width),
            static_cast<std::uint32_t>(stream->codecpar->height)));
        context->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        // The two heavy AV1 classes the dav1d policy below enumerates. Hoisted so
        // the byte-keyed frame-delay block can yield to it instead of setting the
        // same option twice with a different bound.
        const auto heavy444 = std::strcmp(codec->name, "libdav1d") == 0 &&
            stream->codecpar->format == AV_PIX_FMT_YUV444P12LE &&
            stream->codecpar->width >= 3840 && stream->codecpar->height >= 2160;
        const auto large420 = std::strcmp(codec->name, "libdav1d") == 0 &&
            stream->codecpar->format == AV_PIX_FMT_YUV420P10LE &&
            stream->codecpar->width >= 7680 && stream->codecpar->height >= 4320;
        if (std::strcmp(codec->name, "libdav1d") == 0) {
            // dav1d's automatic delay opens only ceil(sqrt(workers)) frame
            // contexts. Single-tile AV1 needs frame parallelism as well as workers.
            const auto logical = std::max(1u, std::thread::hardware_concurrency());
            // A layered still image only becomes presentable in two steps when
            // dav1d hands back every spatial layer: the base layer arrives first,
            // the finished image after it. With the default (highest layer only)
            // there is a single picture and nothing to show early. The static
            // gate keeps a multi-extent primary item in an animated AVIF from
            // changing the animation decoder's output.
            if (staticImage_ && layeredStillImage_)
                av_opt_set_int(context->priv_data, "alllayers", 1, 0);
            if (staticImage_ && layeredStillImage_ && layeredOpIndex_ >= 0)
                av_opt_set_int(context->priv_data, "oppoint", layeredOpIndex_, 0);
            // Eight workers leave bandwidth and CPU time for upload, audio and subtitles.
            // 7940HX fullscreen: ~40 fps with 8/8 versus ~34 fps with 16/16.
            auto workers = heavy444 ? (std::min)(logical * 2, 32u) :
                (std::min)(logical, 8u);
            if (heavy444 || large420) {
                if (adaptiveThreadsEnabled_) {
                    const auto ceiling = (std::min)({logical, threadLadderMax_, 64u});
                    const auto floor = (std::min)(threadLadderMin_, ceiling);
                    workers = std::clamp(decoderThreads_ == 0 ? workers : decoderThreads_,
                        std::max(1u, floor), std::max(1u, ceiling));
                }
                context->thread_count = static_cast<int>(workers);
                result = av_opt_set_int(context->priv_data, "max_frame_delay", workers, 0);
            }
        }
        // One per-frame byte estimate drives both the pool's opening rung and the
        // decoder's frame parallelism: keying on the byte cost covers every
        // large-frame class (4:4:4 and 4:2:0 at 10/12-bit, 5K/6K/8K) without
        // enumerating pixel formats, and it is the same figure the queue budgets
        // already divide by.
        std::size_t bytesPerFrame = 0;
        if (stream->codecpar->width > 0 && stream->codecpar->height > 0) {
            const auto estimatedBytes = av_image_get_buffer_size(
                static_cast<AVPixelFormat>(stream->codecpar->format),
                stream->codecpar->width, stream->codecpar->height, 1);
            if (estimatedBytes > 0)
                bytesPerFrame = static_cast<std::size_t>(estimatedBytes);
        }
        // Pick the pool's opening rung by frame size. The load ladder owns everything
        // above it, but the opening must still offer the look-ahead depth the fixed
        // pool used to provide: the saturation gate closes one frame below the limit,
        // so opening with only two or three queued frames of ~100 MB (8K 4:2:0) keeps
        // the demux feed gated while the pipeline is still filling. Require room for
        // MinimumPoolLookAheadFrames frames plus one frame of accounting slack;
        // smaller-frame classes still open at the floor rung.
        if (bytesPerFrame > 0) {
            const auto minimumFloor = (LowMemoryPoolEnabled()
                ? LowMemoryPoolFrames() : (MinimumPoolLookAheadFrames + 1)) * bytesPerFrame;
            const auto dynamicFloor = static_cast<std::size_t>(VideoLookAheadFrames()) * bytesPerFrame;
            const auto floorBytes = (std::max)(minimumFloor, dynamicFloor);
            std::size_t opening = 0;
            while (opening + 1 < SoftwarePoolRungCount &&
                   SoftwarePoolBudgets[opening] < floorBytes)
                ++opening;
            if (opening > softwarePoolRung_) {
                softwarePoolRung_ = static_cast<std::uint8_t>(opening);
            }
        }
        // libdav1d's automatic frame delay opens only ceil(sqrt(workers)) frame
        // contexts, which under-serves any large frame: the worker count stays with
        // the shared budget and the load ladder, and the frame delay follows it. Both
        // tiers key on the byte estimate above (no pixel-format enumeration): at or
        // above HeavyDecoderFrameBytes the delay equals the worker count; at or above
        // CappedDecoderFrameBytes it is bounded at MaximumDecoderFrameDelay so the
        // resident pipeline stays finite on the largest frames (an 8K context is
        // ~100 MB). Smaller frames keep dav1d's automatic value; the two classes the
        // dav1d policy above already tuned are left to it.
        if (std::strcmp(codec->name, "libdav1d") == 0 && bytesPerFrame > 0 &&
            bytesPerFrame >= HeavyDecoderFrameBytes && !(heavy444 || large420)) {
            const auto capped = bytesPerFrame >= CappedDecoderFrameBytes;
            const auto frameDelay = capped
                ? (std::min)(context->thread_count, MaximumDecoderFrameDelay)
                : context->thread_count;
            const auto setResult =
                av_opt_set_int(context->priv_data, "max_frame_delay", frameDelay, 0);
        }
        // Σfloor step-2 degrade (docs/108 M-17): fold the precheck cap onto whatever the
        // ladder / dav1d policy picked -- this chokepoint runs after BOTH the
        // SelectSoftwareDecoderThreads assignment above and the dav1d heavy-tier worker
        // rewrite, so the value FFmpeg finally opens with is bounded. Written into
        // thread_count before avcodec_open2, so the resident decode surfaces match the
        // 4-worker floor the arbiter charged. Hardware/MPEG2 paths below set their own
        // (small) counts and are untouched.
        if (precheckDecoderThreadCap_ != 0) {
            const auto picked = static_cast<std::uint32_t>(std::max(0, context->thread_count));
            const auto capped = (std::min)(picked, precheckDecoderThreadCap_);
            if (capped != picked) {
                context->thread_count = static_cast<int>(capped);
                // dav1d's max_frame_delay was derived from the UN-capped worker count (==
                // workers on the heavy tier, or min(workers, MaximumDecoderFrameDelay)). The
                // DPB those frame contexts occupy is resident memory the Σfloor ledger priced
                // at the capped worker count, so re-derive the delay against the same cap --
                // otherwise 4 workers would still pin an 8/32-worker DPB. Floor at 1 because
                // dav1d rejects a 0 delay. Non-dav1d has no max_frame_delay; leave it alone.
                std::uint32_t oldDelay = 0;
                std::uint32_t newDelay = capped;
                const bool isDav1d = std::strcmp(codec->name, "libdav1d") == 0;
                if (isDav1d) {
                    std::int64_t delay = 0;
                    av_opt_get_int(context->priv_data, "max_frame_delay", 0, &delay);
                    oldDelay = static_cast<std::uint32_t>(
                        (std::max)(static_cast<std::int64_t>(0), delay));
                    newDelay = (std::max)(1u, (std::min)(oldDelay, capped));
                    av_opt_set_int(context->priv_data, "max_frame_delay",
                        static_cast<std::int64_t>(newDelay), 0);
                }
            }
        }
    }
    if (disc_ && disc_->Menu() && video &&
        stream->codecpar->codec_id == AV_CODEC_ID_MPEG2VIDEO) {
        context->flags |= AV_CODEC_FLAG_LOW_DELAY;
        context->thread_count = 1;
        context->thread_type = FF_THREAD_SLICE;
    }
    AVBufferRef* customFramesRef = nullptr;
    // External-texture frames get one ref for the codec context and one
    // caller-owned ref that must outlive the lazy get_format callback.
    // Texture-array frames are owned only by the codec context; the selection
    // takes an extra ref in that case.
    bool customFramesOwnedSeparately = false;
    AVBufferRef* selectionFramesForLog = nullptr;
    void* const previousDecoderOpaque = context->opaque;
    if (result >= 0 && hardwareRequested) {
        // The decode part of hardware decoding is exactly one thread: FFmpeg drives the
        // hwaccel from the calling thread and runs no worker pool. FFmpeg sets this
        // itself; setting it explicitly keeps the thread accounting honest (see the
        // budget in DecoderThreadBudget).
        context->thread_count = static_cast<int>(HardwareDecoderThreads);
        // Reserve only what the presentation queue plus in-flight copies actually need.
        //
        // This was MaxQueuedVideoFrames + 2 = 10, a fixed count that ignores the cost of
        // a surface: each one is a full decoded frame in VRAM. Measured on 8K HEVC that
        // reservation is what dominates GPU memory -- 3201 MB at 10, 2626 MB at 4 and
        // 2435 MB at 2 -- because a single 8K P010 surface is 99.6 MB, so eight surplus
        // surfaces cost ~800 MB. The queue itself is memory-bounded and needs only two
        // or three frames at 8K, so the surplus bought nothing: playback measured 714
        // frames with zero drops at 10, 4 and 2 alike.
        //
        // Three covers the bounded queue (2 at 8K, 5 at 4K, capped at 8) plus a copy in
        // flight, without the large fixed surplus. A decoder that needs more will still
        // request it: extra_hw_frames is a request on top of the codec's own DPB, and
        // FFmpeg raises it if the DPB requirement exceeds what was asked for.
        //
        // On the tested H.264 4K30 and HEVC 4K10 streams the DPB alone is already
        // 20 surfaces while the presentation queue is capped at 2-4. A single
        // surplus surface used to buy nothing; the decoder still needs one
        // surface for the copy in flight and one for the next receive, and 10-bit
        // HEVC additionally benefits from a deeper reorder window. The policy
        // below is deliberately small: 1 for 4K H.264, 2 for 4K HEVC 8-bit and
        // 8K, 3 for 4K HEVC 10-bit, still keeping the old three-frame cushion for
        // smaller frames. FFF3FP_HWDEC_EXTRA_FRAMES overrides it for A/B runs.
        const bool testedLargeSurface =
            (context->width >= 3840 || context->height >= 2160) &&
            (context->codec_id == AV_CODEC_ID_H264 || context->codec_id == AV_CODEC_ID_HEVC);
        const bool eightKSurface = context->width >= 7680 || context->height >= 4320;
        int extraHwFrames = 3;
        if (testedLargeSurface) {
            if (context->codec_id == AV_CODEC_ID_HEVC) {
                const auto sourceDepth = std::max(
                    static_cast<int>(stream->codecpar->bits_per_raw_sample),
                    PixelFormatBitDepth(static_cast<AVPixelFormat>(stream->codecpar->format)));
                extraHwFrames = eightKSurface ? 2 : (sourceDepth > 8 ? 3 : 2);
            } else {
                extraHwFrames = 1;
            }
        }
        wchar_t extraEnv[16]{};
        const auto extraLength = GetEnvironmentVariableW(L"FFF3FP_HWDEC_EXTRA_FRAMES", extraEnv, 16);
        if (extraLength > 0 && extraLength < 16) {
            extraHwFrames = std::clamp(_wtoi(extraEnv), 0, 8);
        }
        context->extra_hw_frames = std::max(context->extra_hw_frames, extraHwFrames);
        // The auxiliary track is a SECOND hardware decoder in the same session, and
        // its frames are parked in the pairing queue instead of being presented: every
        // queued frame pins one surface for as long as it waits for its base partner.
        // Ask for a pool that covers the queue plus the pair in flight, otherwise a
        // full queue is what stalls avcodec_receive_frame. A 1080p P010 surface is
        // ~3 MB, so this is a few tens of MB of VRAM traded for removing the software
        // decode of the layer entirely.
        if (video && auxStream_ >= 0 && index == auxStream_)
            context->extra_hw_frames = std::max(context->extra_hw_frames,
                static_cast<int>(MaximumAuxiliaryHardwareQueuedFrames) + 2);
        AVBufferRef* hardwareDevice = nullptr;
        // One creation path for every backend, so the host's manual adapter or the
        // ordered fallback reaches D3D11VA and CUDA alike. adapter < 0 keeps the
        // historical devices: the renderer's own D3D11 device for zero-copy
        // presentation, and FFmpeg's default CUDA device.
        result = CreateDecodeHardwareDevice(&hardwareDevice, hardwareDeviceType,
            decodeAdapterIndex, videoRenderer_);
        if (result < 0) {
            const auto detail = deviceType == AV_HWDEVICE_TYPE_D3D11VA
                ? videoRenderer_.LastError() : std::string();
            setFailure(!detail.empty() ? detail
                : "FFmpeg could not create the hardware device: " + FfmpegError(result));
        }
        if (result >= 0) {
            context->hw_device_ctx = av_buffer_ref(hardwareDevice);
            context->opaque = reinterpret_cast<void*>(static_cast<std::intptr_t>(selectedHardwareFormat));
            context->get_format = SelectHardwareFormat;
        }
        av_buffer_unref(&hardwareDevice);

        // Experimental route for the VP direct-input contract: let FFmpeg own
        // one NV12/P010 texture array and hand its slices to the decoder. This
        // removes the per-frame decodedTexture_ copy only if the decoder writes
        // the per-frame subresource the VP later reads. It is opt-in because the
        // normal D3D12VA frame pool is one texture per frame.
        //
        // Probe result: current FFmpeg D3D12VA decode does not actually drive a
        // texture-array output. ff_d3d12va_common_end_frame() hardcodes
        // OutputSubresource = 0 and clears ref_subresources, and
        // ff_d3d12va_get_surface_index() keys references by texture pointer only.
        // A decoder-side patch is required before this path can be used.
        // New experiment for the decoder -> VP contract: 3FP owns the output
        // textures and FFmpeg's D3D12VA get_buffer() wraps them. The decoder
        // writes each frame into an ordinary single-slice NV12/P010 resource,
        // so no texture-array subresource bookkeeping is involved and the VP
        // receives the exact layout it already consumes in the copy path.
        wchar_t externalTexture[8]{};
        const auto externalTextureLength = GetEnvironmentVariableW(
            L"FFF3FP_D3D12_DECODER_EXTERNAL_TEXTURE", externalTexture, 8);
        if (result >= 0 && context->hw_device_ctx != nullptr &&
            hardwareDeviceType == AV_HWDEVICE_TYPE_D3D12VA &&
            externalTextureLength > 0 && externalTextureLength < 8 &&
            externalTexture[0] == L'1') {
            auto* framesRef = av_hwframe_ctx_alloc(context->hw_device_ctx);
            if (framesRef == nullptr) {
                result = AVERROR(ENOMEM);
            } else {
                auto swFormat = context->sw_pix_fmt;
                if (swFormat != AV_PIX_FMT_NV12 && swFormat != AV_PIX_FMT_P010) {
                    const auto depth = std::max(
                        static_cast<int>(stream->codecpar->bits_per_raw_sample),
                        PixelFormatBitDepth(static_cast<AVPixelFormat>(stream->codecpar->format)));
                    swFormat = depth > 8 ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
                }
                const auto width = context->coded_width > 0
                    ? context->coded_width : context->width;
                const auto height = context->coded_height > 0
                    ? context->coded_height : context->height;
                // Preallocate only the decoder's minimum working set. The
                // AVBufferPool grows on demand when the DPB or the presenter
                // holds more frames, so this bounds idle VRAM without capping
                // concurrency. A 32-texture preallocation costs ~44 MB at
                // 720p and ~100 MB at 1080p before the first frame is shown.
                int poolSize = 4;
                wchar_t poolEnv[16]{};
                const auto poolLength = GetEnvironmentVariableW(
                    L"FFF3FP_D3D12_DECODER_EXTERNAL_POOL", poolEnv, 16);
                if (poolLength > 0 && poolLength < 16)
                    poolSize = std::clamp(_wtoi(poolEnv), 4, 64);
                if (!ConfigureExternalDecodeFrames(framesRef, context->hw_device_ctx,
                        swFormat, width, height, poolSize)) {
                    std::fprintf(stderr,
                        "[d3d12] external decoder texture pool setup failed\n");
                    av_buffer_unref(&framesRef);
                    result = AVERROR(ENOMEM);
                } else {
                    const auto initResult = av_hwframe_ctx_init(framesRef);
                    if (initResult < 0) {
                        std::fprintf(stderr,
                            "[d3d12] external decoder texture frames init failed: %d (%s)\n",
                            initResult, FfmpegError(initResult).c_str());
                        av_buffer_unref(&framesRef);
                        result = initResult;
                    } else {
                        // Attach the custom pool before open so the h264
                        // decoder does not replace it with its own frames
                        // context, but keep pix_fmt NONE so get_format still
                        // runs and selects the D3D12VA pixel format.
                        context->pix_fmt = AV_PIX_FMT_NONE;
                        context->hw_frames_ctx = av_buffer_ref(framesRef);
                        customFramesRef = framesRef;
                        customFramesOwnedSeparately = true;
                        std::fprintf(stderr,
                            "[d3d12] external decoder textures enabled: %s %dx%d pool=%d\n",
                            swFormat == AV_PIX_FMT_P010 ? "P010" : "NV12",
                            width, height, poolSize);
                    }
                }
            }
        }

        wchar_t textureArray[8]{};
        const auto textureArrayLength = GetEnvironmentVariableW(
            L"FFF3FP_D3D12_DECODER_TEXTURE_ARRAY", textureArray, 8);
        if (result >= 0 && context->hw_device_ctx != nullptr &&
            textureArrayLength > 0 && textureArrayLength < 8 && textureArray[0] == L'1' &&
            !(externalTextureLength > 0 && externalTextureLength < 8 &&
                externalTexture[0] == L'1')) {
            auto* framesRef = av_hwframe_ctx_alloc(context->hw_device_ctx);
            if (framesRef == nullptr) {
                result = AVERROR(ENOMEM);
            } else {
                auto* frames = reinterpret_cast<AVHWFramesContext*>(framesRef->data);
                auto swFormat = context->sw_pix_fmt;
                if (swFormat != AV_PIX_FMT_NV12 && swFormat != AV_PIX_FMT_P010) {
                    const auto depth = std::max(
                        static_cast<int>(stream->codecpar->bits_per_raw_sample),
                        PixelFormatBitDepth(static_cast<AVPixelFormat>(stream->codecpar->format)));
                    swFormat = depth > 8 ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
                }
                frames->format = AV_PIX_FMT_D3D12;
                frames->sw_format = swFormat;
                frames->width = context->coded_width > 0 ? context->coded_width : context->width;
                frames->height = context->coded_height > 0 ? context->coded_height : context->height;
                // The decoder owns the DPB and the presentation queue pins a
                // few surfaces; 32 is well above the 16-reference H.264/HEVC
                // maximum and keeps the test independent of extra_hw_frames.
                frames->initial_pool_size = 32;
                auto* framesHw = reinterpret_cast<AVD3D12VAFramesContext*>(frames->hwctx);
                framesHw->format = swFormat == AV_PIX_FMT_P010
                    ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
                framesHw->flags = AV_D3D12VA_FRAME_FLAG_TEXTURE_ARRAY;
                const auto initResult = av_hwframe_ctx_init(framesRef);
                if (initResult < 0) {
                    std::fprintf(stderr,
                        "[d3d12] decoder texture-array frames init failed: %d (%s)\n",
                        initResult, FfmpegError(initResult).c_str());
                    av_buffer_unref(&framesRef);
                    result = initResult;
                } else {
                    context->hw_frames_ctx = framesRef;
                    customFramesRef = framesRef;
                    const auto arrayDesc = framesHw->texture_array != nullptr
                        ? framesHw->texture_array->GetDesc()
                        : D3D12_RESOURCE_DESC{};
                    std::fprintf(stderr,
                        "[d3d12] decoder texture-array enabled: %s %dx%d pool=%d arrayDepth=%u flags=0x%x\n",
                        swFormat == AV_PIX_FMT_P010 ? "P010" : "NV12",
                        frames->width, frames->height, frames->initial_pool_size,
                        arrayDesc.DepthOrArraySize, static_cast<unsigned>(framesHw->flags));
                }
            }
        }
        AVBufferRef* selectionFrames = nullptr;
        if (customFramesRef != nullptr) {
            // External frames are caller-owned and not aliased by
            // hw_frames_ctx, so the selection can take that ref directly.
            // Texture-array frames are the codec context's ref, so the
            // selection needs its own reference.
            selectionFrames = customFramesOwnedSeparately
                ? customFramesRef : av_buffer_ref(customFramesRef);
            selectionFramesForLog = selectionFrames;
        }
        // The selection must outlive OpenDecoder(): FFmpeg calls get_format
        // again lazily when the first slice is parsed. Register before open so
        // both the eager and lazy callbacks resolve to this context only.
        if (!RegisterHardwareFormatSelection(context, selectedHardwareFormat, selectionFrames)) {
            if (selectionFrames != nullptr) av_buffer_unref(&selectionFrames);
            selectionFramesForLog = nullptr;
            customFramesRef = nullptr;
            result = AVERROR(ENOMEM);
        } else {
            if (customFramesOwnedSeparately) customFramesRef = nullptr;
            std::fprintf(stderr,
                "[d3d12] decoder open pre: selected=%d custom=%p hw_frames=%p opaque=%p pix_fmt=%d get_format=%p\n",
                static_cast<int>(selectedHardwareFormat), static_cast<void*>(selectionFrames),
                static_cast<void*>(context->hw_frames_ctx), static_cast<void*>(context->opaque),
                static_cast<int>(context->pix_fmt), reinterpret_cast<void*>(context->get_format));
        }
    } else {
        context->opaque = previousDecoderOpaque;
    }
    if (result >= 0) result = avcodec_open2(context, codec, nullptr);
    if (result >= 0 && hardwareRequested && selectionFramesForLog != nullptr) {
        const bool kept = context->hw_frames_ctx != nullptr &&
            context->hw_frames_ctx->data == selectionFramesForLog->data;
        const auto* customFrames = reinterpret_cast<const AVHWFramesContext*>(
            selectionFramesForLog->data);
        const auto* customHw = reinterpret_cast<const AVD3D12VAFramesContext*>(customFrames->hwctx);
        std::fprintf(stderr,
            "[d3d12] custom decoder frames context %s pool=%d flags=0x%x array=%p pix_fmt=%d\n",
            kept ? "kept" : "replaced by FFmpeg", customFrames->initial_pool_size,
            static_cast<unsigned>(customHw->flags), static_cast<void*>(customHw->texture_array),
            static_cast<int>(context->pix_fmt));
        // A replaced pool is still retained by the selection until the context
        // closes; the lazy callback may need to reattach it.
    }
    if (result < 0) {
        if (failureReason != nullptr && failureReason->empty())
            setFailure("FFmpeg could not open decoder " + std::string(codec->name == nullptr ? "unknown" : codec->name) +
                ": " + FfmpegError(result));
        FreeDecoderContext(&context);
        return hardwareRequested ? FFFResult::NotSupported : FFFResult::FfmpegFailure;
    }
    *output = context;
    if (hardwarePixelFormat != nullptr) *hardwarePixelFormat = selectedHardwareFormat;
    return FFFResult::Success;
}

FFFResult PlayerSession::LoadCoverArt() noexcept {
    if (format_ == nullptr || coverArtStream_ < 0 ||
        coverArtStream_ >= static_cast<std::int32_t>(format_->nb_streams)) return FFFResult::InvalidState;
    auto* stream = format_->streams[coverArtStream_];
    if (stream->attached_pic.size <= 0) return FFFResult::NotSupported;
    AVCodecContext* decoder = nullptr;
    auto result = OpenDecoder(format_, coverArtStream_, true, &decoder, -1, nullptr, false);
    if (result != FFFResult::Success) return result;
    AVFrame* frame = av_frame_alloc();
    if (frame == nullptr) { FreeDecoderContext(&decoder); return FFFResult::NativeFailure; }
    auto decodeResult = avcodec_send_packet(decoder, &stream->attached_pic);
    if (decodeResult >= 0) decodeResult = avcodec_receive_frame(decoder, frame);
    if (decodeResult == AVERROR(EAGAIN)) {
        avcodec_send_packet(decoder, nullptr);
        decodeResult = avcodec_receive_frame(decoder, frame);
    }
    if (decodeResult < 0) result = FFFResult::FfmpegFailure;
    else {
        if (coverArtFrame_ != nullptr) av_frame_free(&coverArtFrame_);
        coverArtFrame_ = av_frame_clone(frame);
        if (coverArtFrame_ == nullptr) result = FFFResult::NativeFailure;
        else result = videoRenderer_.Render(coverArtFrame_, HdrProcessor::kUnknownFrameIndex, true, true);
    }
    av_frame_free(&frame);
    FreeDecoderContext(&decoder);
    return result;
}

FFFResult PlayerSession::OpenHardwareVideoDecoder(AVFormatContext* owner, const std::int32_t index,
    AVCodecContext** output, std::string* failureReason) noexcept {
    if (owner == nullptr || index < 0 || index >= static_cast<std::int32_t>(owner->nb_streams))
        return FFFResult::InvalidArgument;
    // There is exactly one gate and it is a measurement, not a prediction: each
    // backend's decoder is opened and then asked to produce a frame from the
    // stream's own first packets (HardwareDecoderProducesFrame).
    //
    // Nothing here decides by pixel format, codec, resolution or device. Every such
    // rule has to be maintained per hwaccel and per GPU generation, and a rule that
    // is wrong in the "unsupported" direction silently disables a path that works:
    // NVDEC decodes HEVC 4:4:4 from Turing onwards, H.264 4:4:4 on Turing and again
    // from Blackwell, and HEVC 4:2:2 from Blackwell, while DXVA has no 4:2:2 or
    // 4:4:4 decoder surface at all. The same stream is therefore supported and
    // unsupported depending on the backend, and only asking tells them apart.
    //
    // Doing it here -- inside the open, before the presentation queue, the media
    // info and the seek path exist -- is what makes it cheap. The same failure
    // discovered later during playback costs DoSeek + ClearVideoQueue +
    // RebuildMediaInfo; discovered here it costs one avio seek back to where the
    // reader already was.
    // Use the renderer's own decoder first only when a D3D12 session needs its
    // adapter for D3D12VA and the RTX video processor. With the features off, the
    // host's manual decode-GPU choice still leads. D3D11 sessions keep the legacy
    // D3D11VA/CUDA order, and stills retain their software normalization path.
    const AVHWDeviceType Backends[] = {
        AV_HWDEVICE_TYPE_D3D12VA, AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_CUDA,
    };
    const std::size_t backendCount =
        (staticImage_ && !StillCudaFallbackEnabled()) ? 2u : std::size(Backends);
    const std::size_t firstBackend = videoRenderer_.WantsD3D12() && !staticImage_ ? 0u : 1u;
    std::string lastFailure = "No compatible hardware decoder was found.";
    // What this refusal says, told apart for the memory written at the end: only an
    // answer the GPU itself gave is worth remembering (see the comment on
    // HardwareRouteKnownUnsupported). A decoder that never opened says nothing.
    std::size_t hardwareCandidates = 0;
    std::size_t decoderOpenFailures = 0;
    std::size_t trialRefusals = 0;
    const auto multiAdapter = MultiAdapterDecodeFallbackEnabled();
    // This is an open-time decision. The host must register saved VSR/HDR
    // preferences on the fresh session before Open; replaying them from the
    // media-opened event is too late because the decoder backend is already fixed.
    const auto featureRequested =
        videoRenderer_.RequestedVideoSuperResolution() != FFF3FPVideoSuperResolution::Off ||
        videoRenderer_.RequestedVideoAutoHdr() != FFF3FPVideoAutoHdr::Off;
    const auto preferRendererAdapter =
        videoRenderer_.WantsD3D12() && !staticImage_ && featureRequested;
    const auto adapterPlan = BuildDecodeAdapterPlan(decodeAdapterIndex_, videoRenderer_,
        multiAdapter, preferRendererAdapter);
    // Adapter-major is right for the legacy paths, but not when D3D12VA owns the
    // renderer adapter: in that case the renderer gets the D3D12VA attempt, then the
    // manual GPU gets its D3D11VA/CUDA attempt, then the renderer's non-D3D12VA
    // backends. This preserves the manual choice as the first fallback instead of
    // letting the default CUDA device on -1 preempt it.
    struct DecodeAttempt {
        std::int32_t adapter;
        std::size_t backendIndex;
    };
    std::array<DecodeAttempt, DecodeAdapterPlan::Capacity * 3> attempts{};
    std::size_t attemptCount = 0;
    const auto addAttempt = [&](const std::int32_t adapter,
        const std::size_t backendIndex) noexcept {
        if (attemptCount < attempts.size()) attempts[attemptCount++] = { adapter, backendIndex };
    };
    const auto addAdapter = [&](const std::int32_t adapter,
        const std::size_t fromBackend) noexcept {
        for (std::size_t backendIndex = fromBackend; backendIndex < backendCount; ++backendIndex)
            addAttempt(adapter, backendIndex);
    };
    if (preferRendererAdapter) {
        if (firstBackend == 0) addAttempt(-1, 0);
        if (adapterPlan.manualIndex >= 0 &&
            adapterPlan.manualIndex != adapterPlan.rendererIndex)
            addAdapter(adapterPlan.manualIndex, 1);
        addAdapter(-1, 1);
        for (std::size_t position = 0; position < adapterPlan.count; ++position) {
            const auto adapter = adapterPlan.indices[position];
            if (adapter == -1 || adapter == adapterPlan.manualIndex ||
                adapter == adapterPlan.rendererIndex) continue;
            addAdapter(adapter, 1);
        }
    } else {
        for (std::size_t position = 0; position < adapterPlan.count; ++position)
            addAdapter(adapterPlan.indices[position], firstBackend);
    }
    // The playback GPU leads: same-device DXVA surfaces avoid the CPU round
    // trip. Only after every backend and codec there has refused the stream do the
    // remaining hardware adapters get their turn, and only after all of them fail
    // does the caller fall back to the software decoder.
    const auto tryBackend = [&](const std::int32_t adapter,
        const AVHWDeviceType backend) -> bool {
        // QueryD3D11DecodeSupport asks the playback device. On another adapter it
        // would answer for the wrong GPU, so only the trial decode judges those.
        const auto usesPlaybackDevice = adapter < 0 || adapter == adapterPlan.rendererIndex;
        if (backend == AV_HWDEVICE_TYPE_D3D12VA && !usesPlaybackDevice) return false;
        // A backend can expose both a dedicated wrapper and the native FFmpeg
        // decoder. Try both: profiles accepted by one parser are not always
        // accepted by the other, notably 4:2:2/4:4:4 and some AV1 streams.
        for (int dedicatedPass = 0; dedicatedPass < 2; ++dedicatedPass) {
            void* iterator = nullptr;
            while (const auto* codec = av_codec_iterate(&iterator)) {
                const auto* parameters = owner->streams[index]->codecpar;
                if (codec->id != parameters->codec_id || !av_codec_is_decoder(codec) ||
                    (IsDedicatedCudaDecoder(codec) ? 0 : 1) != dedicatedPass ||
                    FindHardwareFormat(codec, backend) == AV_PIX_FMT_NONE) continue;
                // 2026-10-21: ask the driver before building the decoder. The old path
                // trusted the pixel format the codec merely *declares* and only learned
                // that the driver disagrees on the first real packet, which costs a
                // DoSeek + ClearVideoQueue + RebuildMediaInfo round trip (measured
                // -15%..-30% fps on a 4:4:4 source). The question asked here is purely
                // "does a decoder configuration exist" -- never "is it fast enough",
                // because throughput has no standard API and single-stream decoding is
                // assumed to fit.
                if (backend == AV_HWDEVICE_TYPE_D3D11VA && usesPlaybackDevice &&
                    HardwareCapabilityProbeEnabled()) {
                    const auto* probe = owner->streams[index]->codecpar;
                    const auto support = videoRenderer_.QueryD3D11DecodeSupport(
                        static_cast<std::int32_t>(probe->codec_id), probe->profile,
                        static_cast<std::int32_t>(probe->format), probe->width, probe->height);
                    if (support == PlayerVideoRenderer::D3D11DecodeSupport::Unsupported) {
                        lastFailure = "The D3D11 driver exposes no decoder configuration for this stream.";
                        continue;
                    }
                }
                ++hardwareCandidates;
                AVCodecContext* candidate = nullptr;
                std::int32_t hardwareFormat = AV_PIX_FMT_NONE;
                std::string candidateFailure;
                if (OpenDecoder(owner, index, true, &candidate, backend, &hardwareFormat,
                    true, codec, &candidateFailure, adapter) != FFFResult::Success) {
                    ++decoderOpenFailures;
                    if (!candidateFailure.empty()) lastFailure = std::move(candidateFailure);
                    continue;
                }
                // The gate. This backend has just proved it can open a decoder for
                // this codec, which says nothing about whether it can decode this
                // stream, so it now has to produce a frame from the stream's own
                // first packets before it is accepted.
                if (HardwareTrialDecodeEnabledFor(owner->url) &&
                    !HardwareDecoderProducesFrame(owner, index, candidate, &candidateFailure)) {
                    ++trialRefusals;
                    if (candidateFailure.empty())
                        candidateFailure = "The GPU decoder produced no frame from this stream.";
                    lastFailure = std::move(candidateFailure);
                    FreeDecoderContext(&candidate);
                    continue;
                }
                *output = candidate;
                // Record the adapter this decoder really opened on. A negative plan
                // entry means "use the playback device", so resolve the renderer's
                // own DXGI index here -- the device exists by the time a decoder
                // opens, and -1 still degrades to "unknown", never to a wrong card.
                decodeAdapterActive_.store(
                    adapter >= 0 ? adapter : videoRenderer_.DeviceAdapterIndex(),
                    std::memory_order_release);
                return true;
            }
        }
        return false;
    };
    for (std::size_t attempt = 0; attempt < attemptCount; ++attempt) {
        if (tryBackend(attempts[attempt].adapter, Backends[attempts[attempt].backendIndex]))
            return FFFResult::Success;
    }
    // Two answers are worth keeping. No hardware candidate at all means this codec has
    // no hardware decoder here, and a trial refusal means the driver was asked and said
    // no. Anything that involved a decoder failing to open is left out on purpose: it
    // may have run out of concurrent decode sessions rather than capability.
    const auto refusedByCapability = hardwareCandidates == 0 || trialRefusals > 0;
    if (HardwareRouteMemoryEnabled() && refusedByCapability && decoderOpenFailures == 0) {
        RememberUnsupportedHardwareRoute(owner->streams[index]);
    }
    if (failureReason != nullptr) *failureReason = std::move(lastFailure);
    return FFFResult::NotSupported;
}

bool PlayerSession::HardwareRouteKnownUnsupported(const AVStream* stream) const noexcept {
    if (stream == nullptr || stream->codecpar == nullptr) return false;
    const auto key = HardwareRouteKey(stream->codecpar, videoRenderer_.WantsD3D12());
    for (const auto remembered : unsupportedHardwareRoutes_)
        if (remembered == key) return true;
    return false;
}

bool PlayerSession::HardwareDecodableForCurrentStream() const noexcept {
    // Theoretical capability only: walk the same backend list the decoder opener
    // would use (including the still-image restriction) and check the hw_config
    // tables. No device is created and no decoder is opened.
    if (format_ == nullptr || videoStream_ < 0 ||
        videoStream_ >= static_cast<std::int32_t>(format_->nb_streams)) return false;
    const auto* parameters = format_->streams[videoStream_]->codecpar;
    if (parameters == nullptr) return false;
    const auto* codec = avcodec_find_decoder(parameters->codec_id);
    if (codec == nullptr) return false;
    if (videoRenderer_.WantsD3D12() && !staticImage_ && FindHardwareFormat(codec, AV_HWDEVICE_TYPE_D3D12VA) != AV_PIX_FMT_NONE)
        return true;
    // Same elements and still-image restriction as the local Backends array in
    // OpenHardwareVideoDecoder.
    const AVHWDeviceType Backends[] = { AV_HWDEVICE_TYPE_D3D11VA, AV_HWDEVICE_TYPE_CUDA };
    const std::size_t backendCount =
        (staticImage_ && !StillCudaFallbackEnabled()) ? 1u : std::size(Backends);
    for (std::size_t index = 0; index < backendCount; ++index)
        if (FindHardwareFormat(codec, Backends[index]) != AV_PIX_FMT_NONE) return true;
    return false;
}

void PlayerSession::RememberUnsupportedHardwareRoute(const AVStream* stream) noexcept {
    if (stream == nullptr || stream->codecpar == nullptr) return;
    const auto key = HardwareRouteKey(stream->codecpar, videoRenderer_.WantsD3D12());
    // P1-a write side: ConfigurePlaybackPerformance() clears the in-session
    // vector, and a later re-open would otherwise pay for the same trial
    // demux again. Persist the refusal keyed by the current media path; the
    // service re-checks the file fingerprint when it is read back.
    if (PrefetchRouteEnabled() && !mediaPath_.empty())
        FFFPrefetch::PrefetchService::Instance().NoteUnsupportedRoute(mediaPath_, key);
    for (const auto remembered : unsupportedHardwareRoutes_)
        if (remembered == key) return;
    try { unsupportedHardwareRoutes_.push_back(key); } catch (...) {}
}

bool PlayerSession::HardwareDecoderProducesFrame(AVFormatContext* owner, const std::int32_t index,
    AVCodecContext* decoder, std::string* failureReason) noexcept {
    if (owner == nullptr || decoder == nullptr) return false;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    auto finish = [&](const bool accept, std::string detail) noexcept {
        av_frame_free(&frame);
        av_packet_free(&packet);
        // Leave the decoder empty: whatever it buffered during the trial is not part
        // of playback, which starts from the beginning of the stream.
        avcodec_flush_buffers(decoder);
        if (!accept && failureReason != nullptr)
            *failureReason = detail.empty()
                ? "The GPU decoder produced no frame from this stream; playback continued with CPU decoding."
                : "The GPU decoder rejected this stream (" + detail + "); playback continued with CPU decoding.";
        return accept;
    };
    if (packet == nullptr || frame == nullptr) return finish(true, "out of memory");
    // Read the trial packets from a context of our own. Rewinding the caller's
    // context instead -- avio_seek back plus avformat_flush -- restores the byte
    // position but not the demuxer's own read state, and measured worse than not
    // checking at all: a 3 s HEVC stream decoded 0 of 90 frames and playback ended
    // immediately. Playback's context is therefore never touched here.
    //
    // That second context goes through OpenLocalDemuxer, so it carries the session's
    // own IO policy and an interrupt callback tied to terminate_; the bare url this
    // used to open skipped the protocol lists, the repaired-memory input and the
    // demuxer gate, and could not be cancelled at all.
    //
    // A trial that cannot be run accepts the decoder: missing information is not a
    // verdict, and the pre-existing fallback in DecodePacket still covers a decoder
    // that fails later. A cancelled trial is in the same class.
    if (owner->url == nullptr || owner->url[0] == '\0') return finish(true, "no url");
    AVFormatContext* probe = nullptr;
    std::unique_ptr<SharedFileInput> probeIo;
    std::string probeError;
    if (OpenLocalDemuxer(owner->url, &probe, probeIo, probeError, true) != FFFResult::Success ||
        probe == nullptr)
        return finish(true, "reopen failed: " + probeError);
    const auto streamCountMatches = probe->nb_streams == owner->nb_streams;
    bool produced = false;
    bool cancelled = false;
    std::string detail;
    // 试解的中间量。`err=` 为空时旧 trace 只说"没解出帧"，分不清是没读到包、包没落到
    // 这条流、还是解码器真拒了 —— 而这三者的修法方向相反，所以必须把计数打出来。
    int readCount = 0;
    int matchedCount = 0;
    int eagainCount = 0;
    int seenMask = 0;
    std::string stopDetail;
    if (streamCountMatches) {
        // First frame only, and that is the intended scope. A frame coming out of the
        // decoder answers the question this gate asks -- this backend can decode this
        // stream -- because the decoder configuration has already been negotiated and
        // the first frame is the one that exercises it. A decoder that fails on a later
        // frame is a different failure (a damaged slice, a mid-stream format change)
        // and it is handled where it happens, by the pre-existing fallback in
        // DecodePacket, which rewinds and rebuilds once instead of guessing per frame.
        // Decoding N frames here would add demux and decode work to every open without
        // answering a second question, so N stays 1.
        // Enough packets to cover a decoder with output delay plus a reopened GOP;
        // stop as soon as a frame arrives, which for nearly every stream is the first
        // packet of the stream.
        //
        // The 32 budget belongs to *this* stream. Counting every packet instead let an
        // audio-dense prefix eat the whole budget before a single video packet arrived:
        // measured on an AV1/Opus WebM (ffprobe: 0=av1 video, 1=opus audio) the trial
        // read 32 packets, matched 0, saw no error, and then rejected hardware decode
        // with an empty reason -- and remembered the route as unsupported for the
        // session. The same elementary stream remuxed into MP4 passed on packet 1, so
        // the defect was the budget, not the decoder, the codec, the bit depth or the
        // encoder. `reads` bounds the work so a stream that never carries this index
        // cannot spin the loop.
        for (int reads = 0, fed = 0; reads < 512 && fed < 32 && !produced; ++reads) {
            // Shutdown must not wait out the whole budget on a slow source; the
            // destructor joins this thread without a timeout.
            if (terminate_.load(std::memory_order_acquire)) {
                cancelled = true;
                detail = "cancelled";
                stopDetail = "cancelled";
                break;
            }
            const auto readResult = av_read_frame(probe, packet);
            if (readResult < 0) {
                if (readResult == AVERROR_EXIT) cancelled = true;
                if (cancelled) detail = "cancelled";
                stopDetail = cancelled ? "cancelled" : FfmpegError(readResult);
                break;
            }
            ++readCount;
            seenMask |= (packet->stream_index >= 0 && packet->stream_index < 31)
                ? (1 << packet->stream_index) : 0;
            if (packet->stream_index != index) { av_packet_unref(packet); continue; }
            ++fed;
            ++matchedCount;
            const auto sendResult = avcodec_send_packet(decoder, packet);
            av_packet_unref(packet);
            if (sendResult < 0) { detail = FfmpegError(sendResult); stopDetail = detail; break; }
            const auto receiveResult = avcodec_receive_frame(decoder, frame);
            if (receiveResult == 0) produced = true;
            else if (receiveResult == AVERROR(EAGAIN)) ++eagainCount;
            else if (receiveResult != AVERROR_EOF) {
                detail = FfmpegError(receiveResult); stopDetail = detail; break;
            }
        }
        // A decoder with output delay answers EAGAIN until it is drained, and draining
        // is safe here: the decoder is flushed on the way out either way. A cancelled
        // trial does not drain -- there is nothing left to learn from it.
        if (!produced && !cancelled && detail.empty() &&
            avcodec_send_packet(decoder, nullptr) == 0 &&
            avcodec_receive_frame(decoder, frame) == 0) produced = true;
    } else detail = "stream count differs";
    CloseFormat(&probe, probeIo);
    return finish(produced || !streamCountMatches || cancelled, detail);
}

bool PlayerSession::AbortOpenIfInterrupted() noexcept {
    if (!ProbeInterrupt(this)) return false;
    if (terminate_.load(std::memory_order_acquire) ||
        inputCancelGeneration_.load(std::memory_order_acquire) !=
            activeInputGeneration_.load(std::memory_order_acquire)) {
        DoClose();
    } else {
        Fail(FFFResult::NativeFailure, "Media open timed out before initialization completed.", "open");
    }
    return true;
}

void PlayerSession::StartDevicePrewarm(const std::string& path) noexcept {
    // GPU creation is the dominant open-time cost on this machine: a fresh
    // D3D11CreateDevice spends 200-330 ms in the driver before the first
    // hardware-frame bind. It does not need the demuxer or the selected stream,
    // so run it while OpenFormat/probe and stream classification are working.
    // The render path and CreateD3D11HardwareDeviceContext take the same
    // deviceMutex_, so a late hardware open simply waits for the device instead
    // of creating a second one.
    if (decodeMode_ != FFF3FPDecodeMode::D3D11 || devicePrewarm_.valid()) return;
    // Audio-only playback never binds a video frame; don't create a GPU device
    // for it. A video/container/image name (or any network URL without enough
    // suffix information) still prewarms, because that is the common hot path.
    if (!networkInput_ && HasExtension(path,
        {"mp3", "mp2", "flac", "wav", "aac", "m4a", "mka", "ogg", "opus",
         "wma", "ape", "alac", "aiff", "aif", "caf", "ac3", "eac3", "dts", "truehd"}))
        return;
    try {
        devicePrewarm_ = std::async(std::launch::async, [this] {
            (void)videoRenderer_.PrewarmDevice();
        });
    } catch (...) {
        // A failed thread launch is not an open failure: the hardware path still
        // creates the device synchronously when it reaches the bind.
    }
}

void PlayerSession::DoOpen(std::string path, const bool networkInput,
    const std::uint64_t inputGeneration) noexcept {
    activeInputGeneration_.store(inputGeneration != 0 ? inputGeneration :
        inputCancelGeneration_.load(std::memory_order_acquire), std::memory_order_release);
    if (AbortOpenIfInterrupted()) return;
    const AVIOInterruptCB inputInterrupt{&PlayerSession::ProbeInterrupt, this};
    networkInput_ = networkInput;
    realtimeInput_ = IsRealtimeMediaUrlUtf8(path);
    realtimeUdp_ = false;
    std::optional<ScopedInputDeadline> openDeadline;
    if (networkInput_) {
        const auto openBudgetMs = ioOptionsConfigured_ && ioOptions_.openDeadlineMs != 0
            ? ioOptions_.openDeadlineMs : NetworkOpenDeadlineMs;
        openDeadline.emplace(inputDeadlineTick_, openBudgetMs);
    }
    // A new file is a new timeline: whatever the tap buffered from the previous
    // one must not survive into it -- and neither may what the ASR worker has
    // accumulated. The worker's only re-anchor mechanism is a generation change
    // (it drops its sample buffer and position clock when the meta generation
    // moves), so re-stamping the *same* value is not enough: the generation has
    // to advance here, exactly as a seek advances it. Stamping then clears the
    // kernel-side ring. 2026-10-25 实机：只换文件不换解码器时代次不变，worker
    // 端着旧文件的尾音继续按旧时钟报位置，宿主侧代次守卫又对不上，字幕整段沉默。
    // The stamp must precede DoClose, not follow it: the host's pump does not
    // stop for a file switch, and DoClose tears the demuxer/decoder down for
    // tens of milliseconds during which the pump can still drain old-file tail
    // blocks stamped with the old generation -- the worker's per-block guard
    // reads those as "current" and transcribes them. Stamping at the entry
    // empties the ring first, so the DoClose window cannot leak the previous
    // file's tail into the new timeline.
    ++snapshot_.timelineGeneration;
    NoteTapGeneration();
    // Keep the flip-model chain for a same-HWND media switch. DXGI can reject
    // an immediate replacement while the previous chain is still retiring.
    // Snapshot before DoClose clears the flag: the previous file being a still
    // image is what makes the close keep the cached picture on screen.
    const bool keepStillImage = staticImage_;
    DoClose(FFF3FPState::Opening, true, keepStillImage);
    // A sidecar belongs to one media identity. Clear it before the new open so
    // a failed or sidecar-less file cannot inherit the previous file's packet
    // offsets.
    ResetKeyframeSidecar();
    StartDevicePrewarm(path);
    progressWatchdog_.Reset(NowMs());
    // The layered-still signal belongs to the file being opened: OpenFormat
    // returns the iloc extent count, and DoOpen decides once staticImage_ is
    // known. A failed repair or a non-container file must not inherit the
    // previous file's answer.
    layeredStillImage_ = false;
    layeredLayerCount_ = 0;
    layeredLsel_ = false;
    layeredLayerId_ = -1;
    layeredOpIndex_ = -1;
    layeredPresentOrdinal_ = 0;
    layeredPresentDone_ = false;
    stillDisplayWidth_ = 0;
    stillDisplayHeight_ = 0;
    // A new file is a new audio-pool round: back to the default target.
    audioTargetBuffer100ns_ = performance_.AudioInitial100ns();
    seenAudioUnderruns_ = 0;
    seenAudioJitterFrames_ = 0;
    seenAudioDiscontinuities_ = 0;
    seenAudioInsertedSilence_ = 0;
    seenAudioDroppedOverlap_ = 0;
    std::string openError;
    std::int32_t mergedExtents = 0;
    AvifItemInfo avifInfo{};
    auto openResult = FFFResult::Success;
    if (!networkInput_ && DiscInput::IsDiscPath(path)) {
        try {
            disc_ = std::make_unique<DiscInput>(discCancel_);
            bool opened = disc_->Open(path) && disc_->OpenDemux(&format_, disc_->StartedAtTopMenu());
            if (!opened && disc_->StartedAtTopMenu() && !discCancel_.load()) {
                disc_->CloseDemux(&format_);
                disc_ = std::make_unique<DiscInput>(discCancel_);
                opened = disc_->Open(path, false) && disc_->OpenDemux(&format_);
            }
            if (!opened) {
                openResult = FFFResult::NotSupported; openError = disc_->Error();
            } else discOpened_.store(true, std::memory_order_release);
        } catch (...) { openResult = FFFResult::NativeFailure; openError = "Could not open the disc."; }
    } else openResult = OpenFormat(path, &format_, formatIo_, openError, &mergedExtents, &avifInfo);
    if (openResult != FFFResult::Success) { Fail(openResult, std::move(openError), "open"); return; }
    // Remembered so the IAMF decoder can re-open the file and drive the raw OBU stream.
    mediaPath_ = path;
    UpdateNetworkReadHint();
    // fragmented MP4（fMP4）判定（R1.1，C-FMP4-DETECT@1）：独立旁路只读句柄扫顶层
    // box 头，判定失败/非 fragmented 都不影响打开成功（R1.2/R1.3）。此处 staticImage_
    // 尚未定值（下文 IsStillImage 才赋值），但 DoClose 已把它清零，且静图容器
    // （AVIF/HEIC）不含 mvex，DetectFragmented 自身就会返回 false，双保险。
    fragmentedMp4_ = !disc_ && !staticImage_ &&
        Fmp4FragmentScanner::DetectFragmented(path.c_str(), inputDeadlineTick_.load(),
            &inputInterrupt);
    videoStream_ = FindDefaultOrFirstStream(format_, AVMEDIA_TYPE_VIDEO);
    animatedImage_ = IsLoopAwareImageDemuxer(format_ != nullptr ? format_->iformat : nullptr);
    // An AVIF/HEIC image sequence keeps its animation on a later track than the
    // primary still item, so switch to that track before anything reads the
    // frame count - otherwise the file is mistaken for a one-frame picture.
    if (const auto animationStream = FindAnimatedImageStream(format_); animationStream >= 0) {
        videoStream_ = animationStream;
        animatedImage_ = true;
    }
    // The optional keyframe sidecar is loaded lazily by TryDirectKeyframePreview
    // so a sidecar can never affect normal playback or exact seeks.
    // The video stream is final for this open: capture its stream-level side
    // data (container records the demuxer declares once at binding time) so
    // the host can read them through FFF3FP_CopyStreamSideData. The guard
    // covers the audio-only / cover-art-less case, where there is no stream
    // to bind. Clear first so a capture failure cannot leave stale records
    // from a previous media.
    ClearStreamSideData();
    if (videoStream_ >= 0) CacheStreamSideDataFromStream(format_->streams[videoStream_]);
    // Select session rewind only after stream classification is available.
    sessionWrapLoop_ = IsAnimatedImageSequence(format_);
    staticImage_ = IsStillImage(format_, videoStream_);
    // P1-a read side: restore a hardware-trial refusal remembered for THIS
    // file before OpenDecoder reaches HardwareRouteKnownUnsupported(). The
    // main AVFormatContext is untouched; only the decision is replayed. A
    // fingerprint or route-key mismatch is a miss, never a wrong picture.
    // Use the DoOpen argument rather than mediaPath_: both hold the same
    // path here, but the argument is the one the plan/cache is keyed by.
    if (PrefetchRouteEnabled() && videoStream_ >= 0 && format_ != nullptr &&
        videoStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
        const AVStream* routeStream = format_->streams[videoStream_];
        if (routeStream != nullptr && routeStream->codecpar != nullptr) {
            const auto routeKey = HardwareRouteKey(routeStream->codecpar, videoRenderer_.WantsD3D12());
            if (FFFPrefetch::PrefetchService::Instance().TakeUnsupportedRoute(path, routeKey)) {
                bool alreadyKnown = false;
                for (const auto remembered : unsupportedHardwareRoutes_)
                    if (remembered == routeKey) { alreadyKnown = true; break; }
                if (!alreadyKnown) {
                    try { unsupportedHardwareRoutes_.push_back(routeKey); } catch (...) {}
                }
            }
        }
    }
    // A still image kept alive across the close is now switching to a video:
    // release the retained frame here (the video path never overwrites it).
    // The renderer keeps showing the cached texture until the video's first
    // frame renders over it -- an acceptable transition, and the video
    // decode/present pipeline is untouched.
    if (!staticImage_ && stillImageFrame_) av_frame_free(&stillImageFrame_);
    // A tiled still image is one stream per tile, so the stream picked above is only
    // the first tile. Recognize such a file from its tile grid group and read every
    // tile's packets now, while the demuxer is still at the start of the file: the
    // canvas is assembled from them, and a still image has no timeline to rewind.
    ResetTileGrid();
    if (staticImage_ && rawStill_ == nullptr &&
        AvifTileGridComposer::Describe(format_, tileGridWidth_, tileGridHeight_,
            tileGridTiles_, tileGridBackground_)) {
        tileGrid_ = true;
        ReadTileGridPackets();
    }
    // Multi-extent is the available signal, not proof of spatial layering (a
    // grid tile can be split, and an auxiliary item can be multi-extent). Keep
    // the field AV1-only: HEIC has no alllayers equivalent, so claiming a
    // layered still there would promise a progressive path that does not exist.
    // The extent count is how libavif happens to store one layer per extent, not
    // a standard layer signal. Prefer the primary item's a1lx/lsel properties;
    // only a file whose meta box could not be probed keeps the old heuristic.
    const bool av1Still = videoStream_ >= 0 && format_->streams[videoStream_] != nullptr &&
        format_->streams[videoStream_]->codecpar->codec_id == AV_CODEC_ID_AV1;
    const bool standardLayeredSignal = avifInfo.valid &&
        (avifInfo.lselPresent || avifInfo.layerCount > 1);
    const bool legacyLayeredSignal = !avifInfo.valid && mergedExtents >= 2;
    layeredStillImage_ = staticImage_ && !tileGrid_ && av1Still &&
        (standardLayeredSignal || legacyLayeredSignal);
    layeredLayerCount_ = avifInfo.valid ? avifInfo.layerCount : 0;
    layeredLsel_ = avifInfo.valid && avifInfo.lselPresent;
    layeredLayerId_ = layeredLsel_ ? avifInfo.layerId : -1;
    layeredOpIndex_ = avifInfo.valid ? avifInfo.opIndex : -1;
    if (layeredStillImage_ && avifInfo.valid && avifInfo.ispeWidth > 0 &&
        avifInfo.ispeHeight > 0) {
        // A coarse layer is smaller than the final picture. Keep the final
        // presentation box while the low-resolution texture is on screen.
        stillDisplayWidth_ = avifInfo.ispeWidth;
        stillDisplayHeight_ = avifInfo.ispeHeight;
    }
    // JPEG 2000's lowres first pass is a smaller texture of the same final
    // picture; its presentation box is the full codestream size.
    if (staticImage_ && !tileGrid_ && videoStream_ >= 0 &&
        format_->streams[videoStream_] != nullptr &&
        format_->streams[videoStream_]->codecpar->codec_id == AV_CODEC_ID_JPEG2000) {
        stillDisplayWidth_ = format_->streams[videoStream_]->codecpar->width;
        stillDisplayHeight_ = format_->streams[videoStream_]->codecpar->height;
    }
    // Rotation is a *view* property, so it is applied through the same renderer
    // path the image mode and the host's manual R key use. Decoding stays
    // untouched: the frame keeps its native orientation and only the sampling
    // coordinate (plus the fit box) turns. That keeps the display matrix out of
    // the pixel pipeline, where it would otherwise have to be re-applied after
    // every hardware-transfer / colour step.
    sourceRotation_ = SourceRotationQuarterTurns(format_, videoStream_);
    (void)videoRenderer_.SetViewRotation(sourceRotation_);
    // Still images are uploaded as one texture, so an oversized source can only
    // fail later inside the renderer ("open-image" with an opaque reason).
    // Reject it here with the real limit instead. Video is not checked here and
    // keeps its existing behaviour.
    if (staticImage_) {
        // A tiled still is checked against the canvas it assembles into, not against
        // the single tile the stream points at.
        const auto imageWidth = tileGrid_ ? tileGridWidth_
            : format_->streams[videoStream_]->codecpar->width;
        const auto imageHeight = tileGrid_ ? tileGridHeight_
            : format_->streams[videoStream_]->codecpar->height;
        if (imageWidth > MaxStillImageDimension ||
            imageHeight > MaxStillImageDimension) {
            Fail(FFFResult::NotSupported,
                "The still image is too large to display: " +
                std::to_string(imageWidth) + "x" +
                std::to_string(imageHeight) +
                " exceeds the limit of " + std::to_string(MaxStillImageDimension) +
                " pixels per side.", "open-image-size");
            return;
        }
    }
    // Private gainmap detection (still images only). We run the full probe:
    // container + metadata + gainmap decode + per-pixel application are all
    // performed, so the applied RGBA buffer can replace the decoded AVFrame
    // before presentation. Fail-closed: a malformed gainmap carrier is logged
    // but never promotes SDR to HDR or changes the existing still-image path.
    gainmapInfo_ = GainMapProbeResult{};
    gainMapEnabled_ = true;
    gainMapBaseFallbackNoted_ = false;
    if (staticImage_ && IsGainMapContainerName(path)) {
        try {
            // Full probe: decode base + gainmap and apply the math. The applied
            // RGBA buffer is later used to replace the decoded AVFrame before
            // presentation (single source of truth: same math as the CLI probe).
            gainmapInfo_ = GainMapProbe::Probe(path, /*baseOnly=*/false);
        } catch (...) {
            gainmapInfo_ = GainMapProbeResult{};
        }
    }
    coverArtStream_ = FindCoverArtStream(format_);
    audioStream_ = FindDefaultOrFirstStream(format_, AVMEDIA_TYPE_AUDIO);
    if (videoStream_ < 0 && audioStream_ < 0) { Fail(FFFResult::NotSupported, "The file contains no playable video or audio stream.", "open"); return; }
    snapshot_.decodeMode = decodeMode_;
    // Open() above only says what the host asked for; the decoder is opened further
    // down. Drop the previous file's adapter now so the read-back window between the
    // two cannot name a GPU this media was never decoded on. Every open path below
    // (hardware or software) settles the value again before playback starts.
    decodeAdapterActive_.store(-1, std::memory_order_release);
    // LibRaw develops on the CPU; there is no GPU decoder for a synthetic raw
    // stream. Report the route that actually runs so the snapshot does not
    // claim a D3D11 path that was never opened.
    if (rawStill_ != nullptr) snapshot_.decodeMode = FFF3FPDecodeMode::Cpu;
    bool hardwareFallback = false;
    std::string hardwareFailureReason;
    if (PrecheckMemoryBudget() == FFFResult::ResourceExhausted) return;
    if (videoStream_ >= 0 && rawStill_ == nullptr) {
        // Still images are included here on purpose, except JPEG: the hardware decoder
        // is tried first for every media type and the retry below takes the CPU decoder
        // when the GPU refuses. Formats with no hardware path (PNG, WebP, TIFF, JPEG XL,
        // JXR) are refused inside the hardware open before any device is created, so
        // probing them costs nothing. JPEG stills are the measured exception and skip
        // the attempt outright (see StillJpegHardwareEnabled).
        // A tiled still is assembled on the CPU, so a hardware decoder would only
        // add a device per tile and a download per tile: ask for the CPU decoder
        // outright and say so in the snapshot, which reports the route actually used.
        // A stream the GPU already refused in this session is not asked again: the
        // attempt costs a decoder open plus a reopened demux for the trial packets,
        // and the answer cannot have changed.
        const bool stillJpegCpuPolicy = staticImage_ && !StillJpegHardwareEnabled() &&
            IsJpegCodec(format_->streams[videoStream_]->codecpar->codec_id);
        // A layered still needs libdav1d with every spatial layer asked for to
        // present the base layer first; hardware decoders hand back the finished
        // top layer and have nothing to refine, so layered files take the CPU
        // route outright, the way JPEG stills do.
        const bool layeredAvifCpuPolicy = staticImage_ && layeredStillImage_ &&
            format_->streams[videoStream_]->codecpar->codec_id == AV_CODEC_ID_AV1;
        const auto tryHardware = decodeMode_ == FFF3FPDecodeMode::D3D11 &&
            !HardwareRouteKnownUnsupported(format_->streams[videoStream_]) &&
            !stillJpegCpuPolicy && !layeredAvifCpuPolicy;
        auto result = tileGrid_ || !tryHardware
            ? OpenDecoder(format_, videoStream_, true, &videoDecoder_, -1, nullptr, false)
            : OpenHardwareVideoDecoder(format_, videoStream_, &videoDecoder_, &hardwareFailureReason);
        if (result == FFFResult::Success && tileGrid_) snapshot_.decodeMode = FFF3FPDecodeMode::Cpu;
        if (result == FFFResult::Success && stillJpegCpuPolicy)
            snapshot_.decodeMode = FFF3FPDecodeMode::Cpu;
        if (result == FFFResult::Success && layeredAvifCpuPolicy)
            snapshot_.decodeMode = FFF3FPDecodeMode::Cpu;
        if (result == FFFResult::Success && !tileGrid_ && !tryHardware && !stillJpegCpuPolicy &&
            !layeredAvifCpuPolicy && decodeMode_ == FFF3FPDecodeMode::D3D11) {
            // Took the CPU route from memory. Report the route actually used, and say
            // why, so a host that surfaces the fallback can explain it.
            snapshot_.decodeMode = FFF3FPDecodeMode::Cpu;
            hardwareFallback = true;
            hardwareFailureReason = "The GPU decoder was rejected for this stream earlier in this session; playback is using CPU decoding.";
        }
        if (result != FFFResult::Success && decodeMode_ == FFF3FPDecodeMode::D3D11 && !tileGrid_) {
            // OpenDecoder's default consults decodeMode_, so the retry has to ask for
            // the software decoder explicitly or it fails the same way.
            result = OpenDecoder(format_, videoStream_, true, &videoDecoder_, -1, nullptr, false);
            if (result == FFFResult::Success) {
                snapshot_.decodeMode = FFF3FPDecodeMode::Cpu;
                hardwareFallback = true;
            }
        }
        if (result != FFFResult::Success) { Fail(result, "Could not open a hardware or software video decoder.", "open"); return; }
    }
    // A previous track may have left the renderer in the burst-only mode. PCM
    // and IEC 61937 cannot share one endpoint object; rebuild a PCM renderer
    // before any module negotiates its target rate/channels against it.
    if (audioRenderer_ && audioRenderer_->BitstreamActive()) audioRenderer_.reset();
    if (audioStream_ >= 0) {
        // Codec policy comes before every decoder attempt. Authorization-gated
        // carriers are first offered to the licensed module. When that route is
        // missing, refuses the codec, or fails to open, the kernel opens its own
        // FFmpeg decoder as the basic path; the track stops only when FFmpeg
        // cannot decode it either.
        const auto codecDecision = FFFPlayer::Spatial::ClassifyCodec(
            format_->streams[audioStream_]->codecpar->codec_id);
        if (codecDecision.route == FFFPlayer::Spatial::CodecRoute::Licensed) {
            // Open the module only after the endpoint exists: the host negotiates
            // the module's target rate/channel count from the real WASAPI format,
            // not from a guessed stereo pair. Until then no decoder is opened.
            audioDecoder_ = nullptr;
            if (ShouldPreferPassthroughForCurrentTrack()) {
                // Passthrough is already legal (exclusive + module + mode). Do
                // not open a PCM module stream in parallel: the burst lane owns
                // the track until it faults, then fallback opens v2/v1 PCM.
                licensedSpatialPending_ = false;
                ClearAudioNeedsModule();
                ArmPassthroughForTrack(format_->streams[audioStream_]);
            } else {
                // Presence/authorization does not depend on the endpoint, so fail
                // the gate before playback can silently swallow packets. A loaded
                // and authorized module stays resident; only its stream waits for
                // the renderer's negotiated target.
                std::string moduleError;
                auto moduleReason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE;
                const auto moduleCodecId = static_cast<std::int32_t>(
                    format_->streams[audioStream_]->codecpar->codec_id);
                licensedNativeFallbackActive_ = false;
                if (EnsureLicensedSpatialModule(moduleCodecId, false, moduleError, moduleReason)) {
                    licensedSpatialPending_ = true;
                } else {
                    licensedSpatialPending_ = false;
                    // The authorized module is the enhanced route; the basic FF
                    // path must still play the carrier. The track stops only
                    // when FFmpeg cannot decode it either.
                    std::string nativeError;
                    if (!TryOpenNativeLicensedDecode(nativeError, moduleReason)) {
                        BlockLicensedAudioTrack(moduleReason, moduleError.empty()
                            ? "The authorized spatial module is unavailable and FFmpeg cannot decode this carrier: " + nativeError
                            : moduleError + " FFmpeg could not decode this carrier either: " + nativeError);
                    }
                }
            }
        } else if (TryOpenIamfAudioDecoder()) {
            audioDecoder_ = nullptr;
            ClearAudioNeedsModule();
        } else if (OpenDecoder(format_, audioStream_, false, &audioDecoder_) != FFFResult::Success) {
            audioStream_ = -1;
            ClearAudioNeedsModule();
        } else {
            // Passthrough arm: guards live in the lane (module
            // table installed, mode != OFF, codec accepted). The FFmpeg decoder
            // STAYS open for the whole track: it is the ASR shadow decode source
            // when a tap is installed, and keeping it warm makes
            // FallBackFromPassthrough seamless. With no tap it is simply idle.
            ClearAudioNeedsModule();
            ArmPassthroughForTrack(format_->streams[audioStream_]);
        }
    } else {
        ClearAudioNeedsModule();
    }
    videoRenderer_.ConfigureHdrStream(videoStream_ >= 0 ?
        format_->streams[videoStream_]->codecpar : nullptr);
    if (audioStream_ >= 0 && !audioExclusive_) {
        std::string audioError;
        const auto result = RecreateAudioRenderer(audioEndpointId_, audioExclusive_, true, audioError);
        if (result != FFFResult::Success) {
            // The endpoint may currently be held in system-level exclusive
            // mode. Opening the media must still succeed; Play retries the
            // shared renderer and publishes a user-facing availability notice.
            audioRenderer_.reset();
        }
    }
    if (licensedSpatialPending_ && audioRenderer_ != nullptr) {
        OpenPendingLicensedSpatialAudioDecoder();
    }
    // 后台 moof 扫描启动（R1.4）：流选择与解码器打开完成后参考流的 time_base 与
    // track id 已定，此处挂载。启动失败不影响打开成功（R1.2）：fragmentedMp4_
    // 保持 true，F3 预滚退化为以 target 为判停点继续可用，R2.1 的字节估算禁用
    // 与 B2 重开还原照常生效。
    StartFragmentScanIfNeeded(mediaPath_, inputDeadlineTick_.load());
    if (videoStream_ < 0 && coverArtStream_ >= 0) {
        const auto result = LoadCoverArt();
        if (result != FFFResult::Success) { Fail(result, "Could not decode or render the attached cover art.", "cover-art"); return; }
    }
    bool forcedSdrOutput = false;
    // Source bit depth of the video stream, for the scRGB-path gate below.
    // Computed from codec parameters the same way the open event's media
    // details do, because the decoder-level value is not populated yet at
    // this point in DoOpen.
    std::uint32_t sourceBitDepth = 0;
    if (videoStream_ >= 0) {
        const auto* parameters = format_->streams[videoStream_]->codecpar;
        sourceBitDepth = static_cast<std::uint32_t>(std::max(
            parameters->bits_per_raw_sample,
            PixelFormatBitDepth(static_cast<AVPixelFormat>(parameters->format))));
    }
    const bool matroska = format_->iformat && format_->iformat->name &&
        std::string_view(format_->iformat->name).find("matroska") != std::string_view::npos;
    const bool hasGrowingWriter = matroska &&
        (IsIncompleteDownloadName(mediaPath_) || (formatIo_ && formatIo_->HasWriter()));
    if (AbortOpenIfInterrupted()) return;
    {
        std::lock_guard lock(mutex_);
        bool declaredDuration = false;
        if (disc_ && disc_->Duration() > 0) {
            snapshot_.duration100ns = disc_->Duration();
            declaredDuration = true;
        } else {
            snapshot_.duration100ns = IsLoopAwareImageDemuxer(format_->iformat)
                ? 0 : EstimateDuration100ns(format_, &declaredDuration);
        }
        // The refill accumulator is per-media state like the duration it feeds;
        // restart it here so the next media grows from its own packets
        // (C-DURATION-REFILL@1 §3).
        demuxedExtent100ns_ = 0;
        snapshot_.durationKnown = declaredDuration ? 1u : 0u;
        lastPacketDts_.assign(format_->nb_streams, AV_NOPTS_VALUE);
        growingInput_ = hasGrowingWriter;
        if (growingInput_ && !snapshot_.durationKnown) snapshot_.duration100ns = 0;
        if (formatIo_ && growingInput_) formatIo_->DetectUnwrittenData(true);
        snapshot_.position100ns = 0; snapshot_.frameIndex = -1; snapshot_.framePts = AV_NOPTS_VALUE;
        snapshot_.selectedVideoStream = videoStream_; snapshot_.selectedAudioStream = audioStream_;
        snapshot_.videoWidth = snapshot_.videoHeight = 0; snapshot_.isHdrSource = 0;
        // A tiled still image is presented as its canvas, so that is what the host
        // has to see: the decoder belongs to one tile and would report a fraction.
        if (videoStream_ >= 0 && rawStill_ != nullptr) {
            snapshot_.videoWidth = rawStill_->OutputWidth();
            snapshot_.videoHeight = rawStill_->OutputHeight();
            ApplyHdrState(snapshot_, videoRenderer_.StreamHdrState(), videoRenderer_.HdrState());
        }
        else if (videoStream_ >= 0) {
            snapshot_.videoWidth = tileGrid_ ? tileGridWidth_ : videoDecoder_->width;
            snapshot_.videoHeight = tileGrid_ ? tileGridHeight_ : videoDecoder_->height;
            ApplyHdrState(snapshot_, videoRenderer_.StreamHdrState(), videoRenderer_.HdrState());
        }
        else if (coverArtFrame_ != nullptr) { snapshot_.videoWidth = coverArtFrame_->width; snapshot_.videoHeight = coverArtFrame_->height; snapshot_.isHdrSource = 0; }
        // Downgrade only if HDR/wide-gamut output is unachievable; EnsureSwapChain
        // rechecks this gate before selecting the actual format. The scRGB
        // presentation path is not exclusive to HDR sources -- Auto SDR admits
        // a >8-bit SDR source onto it -- so WantsScRgbPresentationPath must be
        // part of the gate. Without it, a 10-bit SDR file requested on the HDR
        // mode is downgraded here even though the renderer would have kept the
        // scRGB chain, and the ColorModeChanged event then contradicts the
        // renderer's own decision.
        if (snapshot_.isHdrSource == 0 && !videoRenderer_.IsWideGamutSource() &&
            !videoRenderer_.WantsScRgbPresentationPath(sourceBitDepth) &&
            snapshot_.requestedColorMode == FFF3FPColorMode::MapToHdr) {
            snapshot_.requestedColorMode = FFF3FPColorMode::MapToSdr;
            forcedSdrOutput = true;
        }
    }
    if (forcedSdrOutput) {
        const auto resetResult = videoRenderer_.ForceSdrOutputForSdrSource();
        if (resetResult != FFFResult::Success) {
            Fail(resetResult, videoRenderer_.LastError(), "sdr-output-reset");
            return;
        }
        snapshot_.actualColorMode = videoRenderer_.ActualColorMode();
    }
    framePtsIndex_.clear(); framePtsIndexBase_ = 0; rebuildingFrameIndex_ = false;
    seekIndexKeyframePts_ = AV_NOPTS_VALUE; rebuildPacketIndex_ = false;
    seekTarget100ns_ = -1; seekTargetFrame_ = -1; keyframeSeekPending_ = false;
    lastVideoFrameDuration100ns_ = 0; nextUntimedVideoPosition100ns_ = 0; draining_ = false; ResetCadenceSpread();
    // A media change restarts every adaptive response: the pacer's floor lives in the
    // renderer, so it has to be released here or the next file inherits this file's
    // deficit cadence.
    if (paceEngaged_) ReleasePresentationPace("media-change");
    // Fresh media identity: panel-only until the ceiling is (re)published below.
    // DoOpen's leading DoClose already cleared it, this makes the line self-evident.
    videoRenderer_.SetMediaFrameRateCeilingHz(0.0);
    ArmAudioUntilVideoFrame();
    if (keepStillImage) {
        // The retained still image carries the previous zoom/pan; ResetMedia was
        // skipped, so zero the view here -- the renderer-level call redraws
        // nothing (the session-level wrapper is the one that asks for a redraw),
        // and the new image is then rendered already fitted to the window.
        videoRenderer_.SetViewTransform(1.0f, 0.0f, 0.0f);
    }
    // Ready sessions do not pump playback, so present the first image frame here.
    if (staticImage_ || animatedImage_) {
        std::string decodeDetail;
        // Layered AVIF, grid tiles and J2K lowres present more than one canvas
        // while opening. Off-vblank is opt-in: on a fixed-refresh chain DWM
        // still composites on a vblank and queued frames can make the open
        // slower, so the default remains Present(1,0). The flag is lowered as
        // soon as the open-time decode returns, before playback can inherit it.
        const bool progressiveStillOpen = staticImage_ && !animatedImage_ &&
            GetEnvironmentVariableW(L"FFF_PROGRESSIVE_OFF_VBLANK", nullptr, 0) != 0;
        videoRenderer_.SetProgressiveStillPresentation(progressiveStillOpen);
        const auto imageResult = DecodeInitialFrame(&decodeDetail);
        videoRenderer_.SetProgressiveStillPresentation(false);
        if (imageResult != FFFResult::Success) {
            const char* generic = animatedImage_
                ? "Could not decode or render the first frame of the animation during open."
                : "Could not decode or render the still image during open.";
            Fail(imageResult,
                decodeDetail.empty() ? generic : decodeDetail,
                animatedImage_ ? "open-animation" : "open-image");
            return;
        }
    }
    if (AbortOpenIfInterrupted()) return;
    // P2: once the file is open and its streams are bound, the input thread owns
    // av_read_frame. If it cannot start, the pump falls back to the bounded
    // direct read path in PumpPlayback rather than failing the media.
    (void)StartInputPump();
    RebuildMediaInfo(); progressWatchdog_.Begin(NowMs()); SetState(FFF3FPState::Ready, "open");
    // A freshly opened file resets the device-recovery storm streak.
    videoRecoveryStreakCount_.store(0);
    videoRecoveryLastSteadyMs_.store(0);
    // Publish the image details once, from the worker thread while the decoded
    // frames (and their side data) are still owned by this one - GetImageInfo
    // hands out this copy under snapshotMutex_ instead of touching them.
    if (staticImage_ || animatedImage_) {
        BuildImageInfo(publishedImageInfo_);
        { std::lock_guard lock(snapshotMutex_);
          hasPublishedImageInfo_ = true;
          hasPublishedIcc_ = true;
          if (rawStill_ != nullptr) {
              publishedRawInfo_ = rawStill_->Info();
              hasPublishedRawInfo_ = true;
          } else {
              hasPublishedRawInfo_ = false;
          }
        }
    }
    PublishDisc();
    // docs/108 M-11: the ledger is attached once per session, here, so the first
    // audio enqueue and the first decoded frame already see a budget.
    AttachMemoryBudgetLedger();
    if (AbortOpenIfInterrupted()) return;
    Emit(FFF3FPEvent::OpenCompleted, "{\"success\":true,\"generation\":" +
        std::to_string(activeInputGeneration_.load(std::memory_order_acquire)) + "}");
    if (hardwareFallback)
        Emit(FFF3FPEvent::DeviceChanged,
            "{\"type\":\"video\",\"decodeMode\":1,\"fallback\":true,\"reason\":\"" +
            EscapeJson(hardwareFailureReason.empty()
                ? "The GPU rejected the video stream; playback is using CPU decoding."
                : hardwareFailureReason) + "\"}");
    if (forcedSdrOutput)
        // "requested" is the host's original ask (MapToHdr == 2 -- the
        // downgrade only fires in that case) and "actual" is read from the
        // renderer after ForceSdrOutputForSdrSource. The old text emitted
        // requested:0 next to a reason explaining a MapToHdr refusal, which
        // contradicted itself and made hosts show "no change" for a change.
        Emit(FFF3FPEvent::ColorModeChanged,
            "{\"requested\":2,\"actual\":" +
            std::to_string(static_cast<unsigned>(snapshot_.actualColorMode)) +
            ",\"reason\":\"" +
            EscapeJson(videoRenderer_.FallbackReason().empty()
                ? std::string("True HDR output is only available for HDR or wide-gamut sources.")
                : videoRenderer_.FallbackReason()) + "\"}");
    else if (snapshot_.requestedColorMode == FFF3FPColorMode::MapToHdr) {
        // Same rule as the branch above: compare and report the renderer's
        // actual mode from the same read, so a host never sees a claimed change
        // the renderer did not make. The per-frame path re-emits with the
        // settled value once the first frame has been presented.
        const auto actualMode = videoRenderer_.ActualColorMode();
        if (actualMode != snapshot_.requestedColorMode)
            Emit(FFF3FPEvent::ColorModeChanged,
                "{\"requested\":2,\"actual\":" +
                std::to_string(static_cast<unsigned>(actualMode)) +
                ",\"reason\":\"" + EscapeJson(videoRenderer_.FallbackReason()) + "\"}");
    }
}

void PlayerSession::ResetTileGrid() noexcept {
    tileGrid_ = false;
    tileGridWidth_ = 0;
    tileGridHeight_ = 0;
    for (auto& byte : tileGridBackground_) byte = 0;
    tileGridTiles_.clear();
    AvifTileGridComposer::ReleaseSources(tileGridSources_);
}

void PlayerSession::ReadTileGridPackets() noexcept {
    if (format_ == nullptr || !tileGrid_) return;
    // One bucket per tile stream. The whole file is walked once: a grid still is a
    // handful of packets and there is no timeline to come back for them later.
    tileGridSources_.clear();
    for (const auto& tile : tileGridTiles_) {
        auto& source = tileGridSources_.emplace_back();
        source.streamIndex = tile.streamIndex;
    }
    auto* packet = av_packet_alloc();
    if (packet == nullptr) { ResetTileGrid(); return; }
    while (av_read_frame(format_, packet) >= 0) {
        for (auto& source : tileGridSources_) {
            if (source.streamIndex != packet->stream_index) continue;
            auto* copy = av_packet_alloc();
            if (copy == nullptr || av_packet_ref(copy, packet) < 0) {
                av_packet_free(&copy);
                av_packet_unref(packet);
                av_packet_free(&packet);
                ResetTileGrid();
                return;
            }
            source.packets.push_back(copy);
            break;
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    for (const auto& source : tileGridSources_) {
        if (source.packets.empty()) { ResetTileGrid(); return; }
    }
}

FFFResult PlayerSession::ComposeTileGridFrame() noexcept {
    if (format_ == nullptr) return FFFResult::InvalidState;
    if (tileGridTiles_.empty()) return FFFResult::FfmpegFailure;
    // Hold the previous resident still aside: a tile that fails mid-assembly must
    // put it back, or the half-drawn canvas would linger as the resident image
    // for a device redraw while the open itself reports failure.
    AVFrame* previous = av_frame_alloc();
    if (previous == nullptr) return FFFResult::NativeFailure;
    const bool hadPrevious = stillImageFrame_ != nullptr && stillImageFrame_->data[0] != nullptr;
    if (hadPrevious && av_frame_ref(previous, stillImageFrame_) < 0) {
        av_frame_free(&previous);
        return FFFResult::NativeFailure;
    }
    const auto restore = [&]() noexcept {
        if (!hadPrevious) {
            // No earlier picture to put back: drop the half-drawn canvas rather
            // than leave it as the resident image for a device redraw.
            if (stillImageFrame_ != nullptr) av_frame_unref(stillImageFrame_);
            return;
        }
        // av_frame_ref() requires a dst that is empty or freshly allocated; the
        // resident frame still holds the canvas being assembled. Unref first so
        // the rollback cannot leak or touch an already-referenced destination.
        av_frame_unref(stillImageFrame_);
        (void)av_frame_ref(stillImageFrame_, previous);
        PresentVideoFrame(previous, format_);
    };
    const auto findSource = [&](const std::size_t index) noexcept
        -> const AvifTileGridComposer::TileSource* {
        const auto streamIndex = tileGridTiles_[index].streamIndex;
        for (const auto& candidate : tileGridSources_)
            if (candidate.streamIndex == streamIndex) return &candidate;
        return nullptr;
    };
    const auto* firstSource = findSource(0);
    if (firstSource == nullptr) {
        av_frame_free(&previous);
        return FFFResult::FfmpegFailure;
    }
    // BeginCanvas decodes the first tile before allocating: the canvas format and
    // black level come from the decoded frame, not from codecpar. That keeps a
    // file without pixi (or with alpha/bit-depth drift) from failing or writing
    // the wrong plane layout.
    auto* canvas = AvifTileGridComposer::BeginCanvas(format_, *firstSource,
        tileGridTiles_.front(), tileGridWidth_, tileGridHeight_, tileGridBackground_);
    if (canvas == nullptr) {
        av_frame_free(&previous);
        return FFFResult::FfmpegFailure;
    }
    NormalizeVideoFrameTimestamp(canvas);
    const auto before = videoRenderer_.PresentedVideoFrames();
    // A full-canvas upload + vblank per tile is not free, and on a fixed-refresh
    // chain it is the dominant cost of the grid path. Keep the progressive
    // character but cap the intermediate canvases at three (first, middle,
    // final); the final tile still gets its own present, so the resident frame
    // and a device redraw always see the finished canvas.
    const std::size_t tileCount = tileGridTiles_.size();
    const std::size_t middleTile = tileCount > 2 ? tileCount / 2 : tileCount;
    bool failed = false;
    PresentVideoFrame(canvas, format_);
    if (state_.load() == FFF3FPState::Failed) failed = true;
    if (!failed) {
        for (std::size_t index = 1; index < tileCount; ++index) {
            const auto& tile = tileGridTiles_[index];
            const auto* source = findSource(index);
            if (source == nullptr ||
                !AvifTileGridComposer::ComposeTileOnto(format_, *source, tile, canvas)) {
                failed = true;
                break;
            }
            const bool finalTile = index + 1 == tileCount;
            const bool middlePresent = index == middleTile;
            if (!finalTile && !middlePresent) continue;
            PresentVideoFrame(canvas, format_);
            // PresentVideoFrame() reports a render failure through Fail(), which
            // only sets state_; it does not return a status. Without this check a
            // failed tile followed by a successful one would return Success and
            // let DoOpen turn a Failed session back into Ready.
            if (state_.load() == FFF3FPState::Failed) { failed = true; break; }
        }
    }
    av_frame_free(&canvas);
    // A presentation that did not happen is a failed open rather than a silently
    // empty one, and a tile failure leaves the previous picture on screen.
    if (failed || state_.load() == FFF3FPState::Failed ||
        videoRenderer_.PresentedVideoFrames() == before) {
        restore();
        av_frame_free(&previous);
        return FFFResult::FfmpegFailure;
    }
    av_frame_free(&previous);
    return FFFResult::Success;
}

FFFResult PlayerSession::DecodeInitialFrame(std::string* detailOut) noexcept {
    // RAW never reaches OpenDecoder: the synthetic stream has codecpar only,
    // and LibRaw is the decoder. Develop synchronously in M1; the preview-first
    // and background full-size paths are M2.
    if (rawStill_ != nullptr) {
        if (format_ == nullptr || videoStream_ < 0) return FFFResult::InvalidState;
        AVFrame* rawFrame = nullptr;
        std::string rawError;
        if (!rawStill_->Decode(&rawFrame, rawError) || rawFrame == nullptr) {
            if (detailOut != nullptr) {
                detailOut->assign("RAW decode failed: ").append(rawError);
            }
            return FFFResult::FfmpegFailure;
        }
        const auto before = videoRenderer_.PresentedVideoFrames();
        PresentVideoFrame(rawFrame, format_);
        av_frame_free(&rawFrame);
        if (state_.load() == FFF3FPState::Failed) return FFFResult::DeviceFailure;
        if (videoRenderer_.PresentedVideoFrames() <= before) return FFFResult::FfmpegFailure;
        return FFFResult::Success;
    }
    if (format_ == nullptr || videoDecoder_ == nullptr || videoStream_ < 0)
        return FFFResult::InvalidState;
    if (!staticImage_ && !animatedImage_) return FFFResult::InvalidState;
    // A tiled still image has nothing to read: its packets were taken at open and
    // the picture is the canvas assembled from them.
    if (tileGrid_) {
        const auto composeResult = ComposeTileGridFrame();
        if (composeResult != FFFResult::Success) return composeResult;
        if (state_.load() == FFF3FPState::Failed) return FFFResult::DeviceFailure;
        return FFFResult::Success;
    }
    const bool jpeg2000Still = staticImage_ && !animatedImage_ && !tileGrid_ &&
        format_ != nullptr && videoStream_ >= 0 &&
        format_->streams[videoStream_] != nullptr &&
        format_->streams[videoStream_]->codecpar->codec_id == AV_CODEC_ID_JPEG2000;
    // A prefetch hit would hand over the finished frame and skip the lowres
    // first pass entirely. Progressive presentation has to win over the cache:
    // J2K keeps its own two-stage path below.
    if (staticImage_ && !animatedImage_ && !layeredStillImage_ && !jpeg2000Still &&
        videoDecoder_->hw_device_ctx == nullptr && PrefetchHitEnabled()) {
        AVFrame* cached = nullptr;
        if (FFFPrefetch::PrefetchService::Instance().TakeStill(mediaPath_, &cached) &&
            cached != nullptr) {
            auto* stream = format_->streams[videoStream_];
            // RebuildMediaInfo prints the EFFECTIVE colour description -- the
            // container value when stated, otherwise the decoder's parsed value.
            // Parity must use that same basis, or a hit frame could be tagged
            // differently from what the HUD / media info reports.
            const auto effectivePrimaries = stream->codecpar->color_primaries !=
                AVCOL_PRI_UNSPECIFIED ? stream->codecpar->color_primaries :
                videoDecoder_->color_primaries;
            const auto effectiveTransfer = stream->codecpar->color_trc !=
                AVCOL_TRC_UNSPECIFIED ? stream->codecpar->color_trc :
                videoDecoder_->color_trc;
            const auto effectiveSpace = stream->codecpar->color_space !=
                AVCOL_SPC_UNSPECIFIED ? stream->codecpar->color_space :
                videoDecoder_->colorspace;
            const auto effectiveRange = stream->codecpar->color_range !=
                AVCOL_RANGE_UNSPECIFIED ? stream->codecpar->color_range :
                videoDecoder_->color_range;
            const bool geometryMatches = stream != nullptr && stream->codecpar != nullptr &&
                (stream->codecpar->width <= 0 || cached->width == stream->codecpar->width) &&
                (stream->codecpar->height <= 0 || cached->height == stream->codecpar->height) &&
                cached->format != AV_PIX_FMT_NONE && cached->data[0] != nullptr &&
                // A hardware route would have produced GPU planes. The cache
                // holds CPU planes, so a mismatch means the two paths would
                // render different pixel formats -- fall back instead.
                (videoDecoder_->pix_fmt == AV_PIX_FMT_NONE ||
                    (videoDecoder_->pix_fmt == cached->format &&
                        cached->hw_frames_ctx == nullptr)) &&
                // A side-lane frame whose tags disagree with the effective
                // description would render a different picture while the HUD
                // still prints the same four colour labels.
                (effectivePrimaries == AVCOL_PRI_UNSPECIFIED ||
                    cached->color_primaries == effectivePrimaries) &&
                (effectiveTransfer == AVCOL_TRC_UNSPECIFIED ||
                    cached->color_trc == effectiveTransfer) &&
                (effectiveSpace == AVCOL_SPC_UNSPECIFIED ||
                    cached->colorspace == effectiveSpace) &&
                (effectiveRange == AVCOL_RANGE_UNSPECIFIED ||
                    cached->color_range == effectiveRange);
            const auto before = videoRenderer_.PresentedVideoFrames();
            if (geometryMatches) {
                // The cached frame was decoded through a separate
                // avformat_open_input. Re-anchor its timestamps to THIS
                // open's stream start so the presentation clock and the
                // media-info position cannot drift across time bases.
                const std::int64_t startPts =
                    stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
                cached->pts = startPts;
                cached->best_effort_timestamp = startPts;
                cached->duration = 0;
                NormalizeVideoFrameTimestamp(cached);
                PresentVideoFrame(cached, format_);
            }
            av_frame_free(&cached);
            if (geometryMatches && videoRenderer_.PresentedVideoFrames() > before &&
                state_.load() != FFF3FPState::Failed) {
                const auto start = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
                if (av_seek_frame(format_, videoStream_, start, AVSEEK_FLAG_BACKWARD) >= 0)
                    avcodec_flush_buffers(videoDecoder_);
                // 解码器此刻虽未被喂过包，flush 仍无条件做：让成功/失败两条路径
                // 的解码器状态对称，不留下「回卷失败=状态未知」的疑问面。
                avcodec_flush_buffers(videoDecoder_);
                ApplyRotationFromDecodedFrame();
                return FFFResult::Success;
            }
            // A cache frame that did not present is not an open failure. Rewind the
            // demuxer first, then run the authoritative decode path.
            if (geometryMatches && stream != nullptr) {
                const auto start = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
                avcodec_flush_buffers(videoDecoder_);
            }
        }
    }
    if (playbackPacket_ == nullptr) playbackPacket_ = av_packet_alloc();
    if (playbackPacket_ == nullptr) return FFFResult::NativeFailure;
    if (stillImagePacket_ == nullptr) stillImagePacket_ = av_packet_alloc();
    if (stillImagePacket_ == nullptr) return FFFResult::NativeFailure;
    av_packet_unref(stillImagePacket_);
    const auto before = videoRenderer_.PresentedVideoFrames();
    // JPEG 2000 has no layered-extent story in FFmpeg, but its decoder does
    // expose lowres: a reduction factor that yields a smaller picture from the
    // same codestream. Use it for the first presentation, then decode the same packet at full
    // resolution through the normal decoder. This is a 3FP-side two-stage
    // presentation, not a second decode path: no fork, no extra library, and
    // the final pixels come from the same packet as before.
    bool j2kFirstPacketHandled = false;
    if (jpeg2000Still) {
        int readResult = 0;
        while ((readResult = av_read_frame(format_, playbackPacket_)) >= 0) {
            if (playbackPacket_->stream_index != videoStream_) {
                av_packet_unref(playbackPacket_);
                continue;
            }
            av_packet_unref(stillImagePacket_);
            if (av_packet_ref(stillImagePacket_, playbackPacket_) < 0) return FFFResult::NativeFailure;
            av_packet_unref(playbackPacket_);
            const auto* stream = format_->streams[videoStream_];
            const auto* codec = avcodec_find_decoder(stream->codecpar->codec_id);
            if (codec != nullptr) {
                auto* low = avcodec_alloc_context3(codec);
                if (low != nullptr) {
                    if (avcodec_parameters_to_context(low, stream->codecpar) >= 0) {
                        low->lowres = 1;
                        low->thread_count = 1;
                        if (avcodec_open2(low, codec, nullptr) >= 0) {
                            AVFrame* lowFrame = av_frame_alloc();
                            if (lowFrame != nullptr) {
                                if (avcodec_send_packet(low, stillImagePacket_) >= 0 &&
                                    avcodec_receive_frame(low, lowFrame) >= 0) {
                                    NormalizeVideoFrameTimestamp(lowFrame);
                                    PresentVideoFrame(lowFrame, format_);
                                }
                                av_frame_free(&lowFrame);
                            }
                        }
                    }
                    FreeDecoderContext(&low);
                }
            }
            // The first packet is consumed; feed it to the real decoder here so
            // the normal read loop starts at the second packet.
            const auto decodeResult = DecodePacket(videoDecoder_, stillImagePacket_, true, format_);
            if (decodeResult != FFFResult::Success) return decodeResult;
            j2kFirstPacketHandled = true;
            break;
        }
        if (readResult < 0 && !j2kFirstPacketHandled) {
            // No packet reached the decoder; the normal path reports the error.
        }
    }
    // A layered still hands back more than one picture for the same frame: the
    // base layer first, the finished image after it. The first presentation must
    // not end the loop, or the refinement would never be decoded; read to EOF and
    // drain, so every layer arrives and the resident frame ends up finished.
    const bool layeredAvifStill = staticImage_ && layeredStillImage_ &&
        format_ != nullptr && videoStream_ >= 0 &&
        format_->streams[videoStream_]->codecpar->codec_id == AV_CODEC_ID_AV1;
    // lsel can name one layer, not "all layers". alllayers=1 is still used so the
    // selected layer is produced, but once layeredPresentDone_ records that the
    // selected picture has been shown there is nothing left to decode. Keeping
    // the read loop open would decode the final layer and drop it in
    // PresentVideoFrame, which is the cost this early stop removes.
    const bool layeredEarlyStop = layeredAvifStill && layeredLsel_ &&
        layeredLayerId_ >= 0 && layeredLayerId_ != 0xFFFF;
    auto layeredNeedsMore = [&]() {
        return layeredAvifStill && !(layeredEarlyStop && layeredPresentDone_);
    };
    int readResult = 0;
    while ((layeredNeedsMore() || jpeg2000Still ||
        videoRenderer_.PresentedVideoFrames() == before) &&
        (readResult = av_read_frame(format_, playbackPacket_)) >= 0) {
        if (playbackPacket_->stream_index == videoStream_) {
            if (staticImage_) {
                av_packet_unref(stillImagePacket_);
                if (av_packet_ref(stillImagePacket_, playbackPacket_) < 0) return FFFResult::NativeFailure;
            }
            const auto decodeResult = DecodePacket(videoDecoder_, playbackPacket_, true, format_);
            av_packet_unref(playbackPacket_);
            if (decodeResult != FFFResult::Success) return decodeResult;
        } else {
            av_packet_unref(playbackPacket_);
        }
    }
    if (layeredNeedsMore() || jpeg2000Still ||
        videoRenderer_.PresentedVideoFrames() == before) {
        const auto drainResult = DecodePacket(videoDecoder_, nullptr, true, format_);
        if (drainResult != FFFResult::Success) return drainResult;
    }
    // Still-image retry after the GPU refused the packet: FallbackToSoftwareVideoDecoder
    // has already swapped in the CPU decoder, but image2 and the *_pipe demuxers have no
    // timeline to seek back to, so the packet cannot be re-read from the demuxer. Submit
    // the retained copy instead of failing the open.
    if (staticImage_ && videoRenderer_.PresentedVideoFrames() == before &&
        stillImagePacket_->size > 0 && snapshot_.decodeMode == FFF3FPDecodeMode::Cpu) {
        // The CPU decoder swapped in by the fallback has already been drained with an
        // EOF packet above, so it refuses this one unless its buffers are reset first.
        avcodec_flush_buffers(videoDecoder_);
        const auto retryResult = DecodePacket(videoDecoder_, stillImagePacket_, true, format_);
        av_packet_unref(stillImagePacket_);
        if (retryResult != FFFResult::Success) return retryResult;
        const auto retryDrain = DecodePacket(videoDecoder_, nullptr, true, format_);
        if (retryDrain != FFFResult::Success) return retryDrain;
    }
    const auto* stream = format_->streams[videoStream_];
    const auto start = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
    if (av_seek_frame(format_, videoStream_, start, AVSEEK_FLAG_BACKWARD) >= 0)
    {
        avcodec_flush_buffers(videoDecoder_);
    }
    if (state_.load() == FFF3FPState::Failed) return FFFResult::DeviceFailure;
    if (videoRenderer_.PresentedVideoFrames() <= before) return FFFResult::FfmpegFailure;
    // Still images carry their EXIF orientation as FRAME side data, which only
    // exists after the first decode -- the open-time stream probe cannot see it
    // (measured: a stream-level lookup on the Orientation=6 JPEG finds nothing,
    // while the decoded frame reports rotation=3). Apply it now so an image is
    // presented already upright, with no visible first-frame flip.
    ApplyRotationFromDecodedFrame();
    return FFFResult::Success;
}

// Re-reads the rotation from the most recently decoded frame and applies it when
// it differs from what the stream reported at open time. Frame side data wins:
// for still images it is the only source, and for video a per-frame matrix is
// more specific than the container tag.
void PlayerSession::ApplyRotationFromDecodedFrame() noexcept {
    const auto* frame = stillImageFrame_ != nullptr ? stillImageFrame_ : videoDecodeFrame_;
    if (frame == nullptr) return;
    const auto* matrix = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);
    if (matrix == nullptr || matrix->size < 9 * sizeof(std::int32_t)) return;
    const auto angle = av_display_rotation_get(
        reinterpret_cast<const std::int32_t*>(matrix->data));
    if (angle != angle) return; // NaN: no usable matrix
    auto normalized = angle;
    while (normalized < 0.0) normalized += 360.0;
    while (normalized >= 360.0) normalized -= 360.0;
    const auto turns = static_cast<std::uint32_t>(normalized / 90.0 + 0.5) % 4u;
    if (turns == sourceRotation_) return;
    sourceRotation_ = turns;
    (void)videoRenderer_.SetViewRotation(turns);
}

std::uint32_t PlayerSession::DecoderThreadBudget() const noexcept {
    // Total player threads stay below the CPU count: decoder workers + worker + audio
    // renderer + present thread + one core of scheduler headroom.
    const auto hardwareThreads = std::max(1u, std::thread::hardware_concurrency());
    constexpr std::uint32_t Reserved = ReservedPlaybackThreads + SchedulerHeadroomThreads;
    return hardwareThreads > Reserved ? hardwareThreads - Reserved : 1u;
}

std::uint32_t PlayerSession::SelectSoftwareDecoderThreads(const std::uint32_t width,
    const std::uint32_t height) const noexcept {
    const auto budget = DecoderThreadBudget();
    if (!adaptiveThreadsEnabled_) {
        // Fixed policy shape, now also capped by the thread budget: on a small machine
        // the decoder plus the player's own threads used to reach the CPU count (eight
        // workers on an eight-thread box), which the budget exists to prevent. The
        // large-frame caps are memory-driven: 16 frame-threaded workers on 4K10 pin
        // ~16×25 MB of DPB (400 MB) whether or not the CPU can use them. Eight
        // workers keep 4K realtime while halving that residency; 8K gets four.
        const bool eightKFrame = width >= 7680 && height >= 4320;
        const bool largeFrame = width >= 3840 && height >= 2160;
        const auto limit = eightKFrame ? 4u
            : largeFrame ? 8u : MaximumSoftwareDecoderThreads;
        const auto picked = (std::min)(limit, budget);
        // Σfloor precheck cap (docs/108 M-17): a step-2 open is pinned to the degraded
        // worker count, so the ladder never opens above what the arbiter's floor priced.
        return precheckDecoderThreadCap_ == 0 ? picked
            : (std::min)(picked, precheckDecoderThreadCap_);
    }

    // Load-driven, not resolution-driven. Resolution says nothing about whether this
    // machine can decode this codec: an 8K file that starves a 4-core laptop is
    // comfortable on a 20-thread desktop, and the reverse holds for heavy 4K AV1. The
    // rung is therefore decided by measured load (EvaluateDecoderLoad).
    //
    // Start at the floor -- 4 workers by default -- and only ever climb. An earlier
    // revision started at 16 because a measured 4K AV1 sample peaked there; that
    // permanently overshot bandwidth-bound sources (upstream measured 6 workers best
    // on 8K HEVC, 2.14x slower at 32) and on a 20-thread machine it consumed the whole
    // budget, leaving the ladder nothing to climb. The climb keeps that measurement's
    // caution: one rung per starving window, and no step jumps past the preferred
    // domain boundary in one go (see EvaluateDecoderLoad). Below roughly eight threads
    // the budget wins over the floor: four workers plus three player threads would
    // already reach the CPU count.
    const auto ceiling = (std::min)({ threadLadderMax_, 64u, budget });
    const auto floor = (std::min)(threadLadderMin_, ceiling);
    const auto wanted = decoderThreads_ == 0 ? floor : decoderThreads_;
    const auto picked = std::clamp(wanted, std::max(floor, 1u), std::max(ceiling, 1u));
    // Same precheck cap as the fixed path: the opening rung cannot start above the
    // degraded worker count the Σfloor verdict assumed.
    return precheckDecoderThreadCap_ == 0 ? picked
        : (std::min)(picked, precheckDecoderThreadCap_);
}

void PlayerSession::EvaluateDecoderLoad() noexcept {
    // CPU placement runs even when the host opted out of the thread ladder: they share
    // the trigger below but they are separate mechanisms.
    if (format_ == nullptr || videoStream_ < 0) return;
    if (snapshot_.decodeMode != FFF3FPDecodeMode::Cpu) return;
    if (videoDecoder_ == nullptr) return;

    // The one situation placement cannot improve: the decoder is at its thread budget,
    // so the software stack (workers + worker + audio + present + the scheduler
    // headroom) has claimed every logical processor the budget hands out. No affinity
    // move can add a core from here, so the process holds HIGH priority -- the rule is
    // "software threads == CPU threads, then priority is the lever". Prioritize, not
    // Boost: priority alone is the lever the rule asks for, and it leaves the CPU-set
    // tiers where the load path put them instead of freeing the decoder workers onto
    // the slower cores just to raise the class.
    const auto threadClaimExhausted =
        static_cast<std::uint32_t>(std::max(0, videoDecoder_->thread_count)) >=
        DecoderThreadBudget();
    if (threadClaimExhausted) placement_.Prioritize();

    const auto now = CurrentSteadyTicks();
    // A rung costs a reopen and a seek, so do not judge the new rung until its own
    // seek fallout has aged out. The deadline is wall-clock: the pump loop calls this
    // evaluator thousands of times per second, so a guard measured in loop iterations
    // (the earlier design) expired in milliseconds instead of covering the re-prime.
    if (ladderSettlingUntil100ns_ != 0) {
        if (now < ladderSettlingUntil100ns_) return;
        ladderSettlingUntil100ns_ = 0;
    }

    constexpr std::int64_t Window100ns = 20'000'000;   // 2 seconds
    if (ladderWindowStart100ns_ == 0) {
        // (Re)arm the window and capture the counter baselines here, at the moment the
        // window actually starts. Zeroing them at a rung change instead made the first
        // window after the reopen subtract from zero -- i.e. from everything since the
        // session started -- which always read as a burst of surplus frames and hence
        // as a healthy window.
        ladderWindowStart100ns_ = now;
        ladderWindowDecoded_ = snapshot_.decodedVideoFrames;
        ladderWindowPresented_ = snapshot_.presentedVideoFrames;
        pumpIterations_ = 0;
        pumpSaturatedIterations_ = 0;
        pumpQueueBoundIterations_ = 0;
        pumpStarvedIterations_ = 0;
        ladderWindowUpload100ns_ = snapshot_.videoUpload100ns;
        ladderWindowConvert100ns_ = snapshot_.softwareConvert100ns;
        ladderWindowDropped_ = snapshot_.droppedVideoFrames;
        return;
    }
    const auto elapsed = now - ladderWindowStart100ns_;
    if (elapsed < Window100ns) return;

    const auto decoded = snapshot_.decodedVideoFrames;
    const auto presented = snapshot_.presentedVideoFrames;
    const auto decodedDelta = decoded - ladderWindowDecoded_;
    const auto presentedDelta = presented - ladderWindowPresented_;
    ladderWindowDecoded_ = decoded;
    ladderWindowPresented_ = presented;
    ladderWindowStart100ns_ = now;
    const auto windowPumpIters = pumpIterations_;
    const auto windowSaturatedIters = pumpSaturatedIterations_;
    const auto windowBoundIters = pumpQueueBoundIterations_;
    const auto windowStarvedIters = pumpStarvedIterations_;
    pumpIterations_ = 0;
    pumpSaturatedIterations_ = 0;
    pumpQueueBoundIterations_ = 0;
    pumpStarvedIterations_ = 0;
    const auto windowUpload100ns = snapshot_.videoUpload100ns - ladderWindowUpload100ns_;
    const auto windowConvert100ns = snapshot_.softwareConvert100ns - ladderWindowConvert100ns_;
    const auto droppedDelta = snapshot_.droppedVideoFrames - ladderWindowDropped_;
    ladderWindowUpload100ns_ = snapshot_.videoUpload100ns;
    ladderWindowConvert100ns_ = snapshot_.softwareConvert100ns;
    ladderWindowDropped_ = snapshot_.droppedVideoFrames;
    // Re-pick the preferred cache domain once per window (no-op on hybrid machines).
    placement_.Tick();
    if (presentedDelta == 0 && decodedDelta == 0) return;

    // Is the source keeping up at all? Compare against the stream's own frame rate.
    const auto sourceFps = SourceVideoFrameRate(format_, videoStream_);
    const auto seconds = static_cast<double>(elapsed) / 10'000'000.0;
    const auto presentedFps = static_cast<double>(presentedDelta) / seconds;
    static const bool perfTrace = [] {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_PERF_TRACE", value,
            ARRAYSIZE(value));
        return written > 0 && value[0] == L'1';
    }();
    if (perfTrace) {
        FFF3FPVideoRenderDiagnostics diag{};
        videoRenderer_.GetVideoRenderDiagnostics(diag);
        const auto perFrameMs = [&](const std::uint64_t value) {
            return diag.bridgeFrames != 0
                ? static_cast<double>(value) / static_cast<double>(diag.bridgeFrames) / 10000.0
                : 0.0;
        };
        std::fprintf(stderr,
            "[perf] presented=%.2ffps decodedDelta=%llu presentedDelta=%llu droppedDelta=%llu "
            "bridgeFrames=%llu process=%.2fms sourceWait=%.2fms consumedWait=%.2fms "
            "blt=%.2fms signal=%.2fms flush=%.2fms ringWaits=%llu\n",
            presentedFps, static_cast<unsigned long long>(decodedDelta),
            static_cast<unsigned long long>(presentedDelta),
            static_cast<unsigned long long>(droppedDelta),
            static_cast<unsigned long long>(diag.bridgeFrames),
            perFrameMs(diag.bridgeProcess100ns), perFrameMs(diag.bridgeSourceWait100ns),
            perFrameMs(diag.bridgeConsumedWait100ns), perFrameMs(diag.bridgeBltCall100ns),
            perFrameMs(diag.bridgeReadySignal100ns), perFrameMs(diag.bridgeFlush100ns),
            static_cast<unsigned long long>(diag.bridgeRingWaits));
    }

    // Two conditions must hold before spending a reopen:
    //  1. Playback is actually missing the source rate.
    //  2. Decoding has no spare capacity, OR presentation has stalled completely while
    //     decode still produces. The no-spare test is the part that separates a decode
    //     bottleneck from an upload one: at 8K the decoder produces frames far faster
    //     than they can be uploaded, and adding workers there changes nothing (measured
    //     across 4..32 rungs: 3.3-4.7 fps, all within noise); without it, the ladder
    //     would climb on every dropped frame and waste reopens on a bottleneck that
    //     more threads cannot fix. The stall clause matters because a badly starved
    //     decoder can itself look like an upload bottleneck: decode keeps emitting
    //     frames (measured ~48 fps at 4 workers on 8K) while nothing reaches the
    //     screen, which satisfies "has spare capacity" even though more workers is
    //     precisely the fix. Genuine upload saturation looks different -- frames are
    //     decoded and presented at a steady low rate, so presentedDelta stays non-zero.
    const auto missingSourceRate = sourceFps > 0.0 && presentedFps < sourceFps * 0.9;
    const auto decoderHasNoSpare = decodedDelta <= presentedDelta * 3 / 2;
    const auto presentationStalled = presentedDelta == 0 && decodedDelta > 0;

    // Both bounds belong in one ceiling: the hardware count keeps the ladder honest
    // about the machine, and the shared budget reserves the player's own threads plus
    // one core of scheduler headroom so the decoder can never oversubscribe the CPU.
    // Read from the live context, once: a dav1d-capable open may have rewritten the
    // worker count after the budget picked it, so only the context is the truth.
    const auto current = static_cast<std::uint32_t>(videoDecoder_->thread_count);
    auto ceiling = (std::min)({ std::max(1u, std::thread::hardware_concurrency()),
        threadLadderMax_, 64u, DecoderThreadBudget() });
    // Σfloor precheck cap (docs/108 M-17): when the open landed on step 2, the runtime
    // ladder must never climb back above the 4-worker floor the arbiter granted -- the
    // resident decode surfaces are priced at 4, so a runtime climb to 8 would blow the
    // Σfloor the precheck promised. Folded into the same ceiling the climb self-guards
    // on (current >= ceiling -> boost, no reopen).
    if (precheckDecoderThreadCap_ != 0)
        ceiling = (std::min)(ceiling, precheckDecoderThreadCap_);
    // The look-ahead pool climbs only when the pool itself starved the pipeline. A
    // window that misses the source rate is equally produced by a decode-limited or a
    // presentation-limited stream, and a deeper cushion helps neither of those -- the
    // thread ladder and the placement path already cover them. The verdict reads the
    // evidence this window collected:
    //   pool    -- the queue sat at its admission bound, the decoder was not starved,
    //              the upload path had room to spare, and frames were actually
    //              dropped: the cushion was too thin to absorb a burst.
    //   decode  -- the decoder ran starved; the admission bound was never the active
    //              constraint, so a deeper queue stays empty.
    //   present -- the upload path ate the frame period; deeper frames cannot leave.
    //   stalled -- nothing reached the screen; the thread ladder's stall clause owns it.
    //   hold    -- anything else, including the gray band between the upload shares.
    // The dropped-frames requirement doubles as the guard against a container that
    // over-reports its frame rate (VFR with an index): a comfortable stream never
    // drops, whatever the guessed rate says.
    const double boundRatio = windowPumpIters != 0
        ? static_cast<double>(windowBoundIters) / static_cast<double>(windowPumpIters) : 0.0;
    const double starvedRatio = windowPumpIters != 0
        ? static_cast<double>(windowStarvedIters) / static_cast<double>(windowPumpIters) : 0.0;
    // Pre-climb (docs/110): the queue sat pinned at the admission bound the whole window
    // but has not dropped a frame yet -- the drop is imminent, not overdue. Earning the
    // next rung on that symptom (rather than on a real drop) is safe because the pool
    // climb itself costs nothing (no seek/reopen, no settling) and is capped at
    // PoolPreClimbMaxRung below. Sampling is untouched; only the verdict changes.
    const bool preClimbEarned = droppedDelta == 0 && boundRatio >= PoolPreClimbBoundRatio;
    const auto framePeriod100ns = sourceFps > 0.0
        ? static_cast<std::int64_t>(10'000'000.0 / sourceFps) : 0;
    const std::int64_t uploadCost100ns = presentedDelta != 0
        ? static_cast<std::int64_t>((windowUpload100ns + windowConvert100ns) / presentedDelta) : 0;
    enum class PoolVerdict { Climb, Decode, Present, Stalled, Hold };
    const auto poolVerdict = [&]() noexcept {
        if (presentedDelta == 0) return PoolVerdict::Stalled;
        if (missingSourceRate && starvedRatio > PoolStarvedRatioCeiling)
            return PoolVerdict::Decode;
        if (framePeriod100ns > 0 && boundRatio >= PoolBoundRatioFloor &&
            uploadCost100ns >= static_cast<std::int64_t>(framePeriod100ns * PoolUploadSaturateShare))
            return PoolVerdict::Present;
        if (missingSourceRate && (droppedDelta > 0 || preClimbEarned) &&
            boundRatio >= PoolBoundRatioFloor && starvedRatio <= PoolStarvedRatioCeiling &&
            (framePeriod100ns == 0 ||
                uploadCost100ns < static_cast<std::int64_t>(framePeriod100ns * PoolUploadHeadroomShare)))
            return PoolVerdict::Climb;
        return PoolVerdict::Hold;
    }();
    const char* poolVerdictName = "hold";
    switch (poolVerdict) {
        case PoolVerdict::Climb: poolVerdictName = "pool"; break;
        case PoolVerdict::Decode: poolVerdictName = "decode"; break;
        case PoolVerdict::Present: poolVerdictName = "present"; break;
        case PoolVerdict::Stalled: poolVerdictName = "stalled"; break;
        case PoolVerdict::Hold: break;
    }
    if (poolVerdict == PoolVerdict::Climb && softwarePoolRung_ + 1 < SoftwarePoolRungCount) {
        // Pre-climb ceiling (docs/110): a symptom-only advance -- earned on a pinned bound
        // with no real dropped frame -- may only deepen to PoolPreClimbMaxRung, the 384 MiB
        // rung. Past rung 2 a real dropped frame is still required, so the pool cannot be
        // opened up on a 4 GiB box on a hunch; the arbiter's Overcommitted() check still
        // governs the actual grant on top of this.
        const bool preClimbBlocked =
            preClimbEarned && softwarePoolRung_ >= PoolPreClimbMaxRung;
        if (!preClimbBlocked) {
        const auto bytesPerFrame = videoFrameQueue_.empty()
            ? std::size_t{0} : EstimateDecodedFrameBytes(videoFrameQueue_.back());
        // Skip rungs that would not deepen the queue for this frame size: a budget
        // whose frame cap already binds declares more memory without admitting one
        // more frame, and the ladder only gets one move per window.
        auto target = softwarePoolRung_;
        do {
            ++target;
        } while (target + 1 < SoftwarePoolRungCount &&
                 SoftwarePoolRungDepth(target, bytesPerFrame) <=
                     SoftwarePoolRungDepth(softwarePoolRung_, bytesPerFrame));
        softwarePoolRung_ = static_cast<std::uint8_t>(target);
        poolSettlingUntil100ns_ = now + PoolSettling100ns;
        }
        softwarePoolHealthyWindows_ = 0;
    }
    const bool healthyWindow = !missingSourceRate || (!decoderHasNoSpare && !presentationStalled);
    if (poolVerdict == PoolVerdict::Climb || !healthyWindow) {
        softwarePoolHealthyWindows_ = 0;
    } else if (healthyWindow && droppedDelta == 0 && boundRatio < 0.50 &&
               starvedRatio < 0.10) {
        // Three consecutive calm windows let the admission bound fall one rung.
        // Unlike the worker ladder this is admission-only: no seek, no decoder
        // reopen, and a later pressure window can climb it back immediately. The
        // drop/bound/starve guards keep a transient calm from shrinking the queue.
        if (++softwarePoolHealthyWindows_ >= 3 && softwarePoolRung_ > 0) {
            softwarePoolHealthyWindows_ = 0;
            --softwarePoolRung_;
            poolSettlingUntil100ns_ = now + PoolSettling100ns;
        }
    } else {
        softwarePoolHealthyWindows_ = 0;
    }

    if (GetEnvironmentVariableW(L"FFF_POOL_TRACE", nullptr, 0) != 0) {
        const auto& traceArbiter = FFFPlayer::MemoryBudgetArbiter::Instance();
        const auto traceGrant = traceArbiter.Active() && memoryBudgetAttached_
            ? traceArbiter.Granted(FFFPlayer::MemConsumer::VideoFrameQueue) : 0ull;
        const auto traceBytes = videoFrameQueue_.empty()
            ? std::size_t{0} : EstimateDecodedFrameBytes(videoFrameQueue_.back());
        const auto traceLimit = VideoQueueLimit();
        std::fprintf(stderr,
            "[pool] session=%p rung=%u cap=%zu limit=%zu queued=%zu frame=%zu "
            "grant=%.1fMiB fps=%.2f bound=%.2f starved=%.2f dropped=%llu "
            "verdict=%s healthy=%u\n",
            static_cast<void*>(this), static_cast<unsigned>(softwarePoolRung_),
            VideoLookAheadFrames(), traceLimit, videoFrameQueue_.size(), traceBytes,
            static_cast<double>(traceGrant) / (1024.0 * 1024.0), sourceFps,
            boundRatio, starvedRatio,
            static_cast<unsigned long long>(droppedDelta), poolVerdictName,
            static_cast<unsigned>(softwarePoolHealthyWindows_));
    }
    if (healthyWindow) {
        // Healthy window. Walk one placement tier back after three in a row, so a single
        // lucky two-second sample cannot undo an escalation that was earned. The
        // priority overlay (Prioritize) is not a tier and survives this walk-back.
        if (++placementGoodWindows_ >= 3) {
            placementGoodWindows_ = 0;
            // The ladder never descends, so the worker count can sit above what the
            // preferred set seats; pulling the process default back then would
            // over-subscribe the preferred group and oscillate with the next spill.
            // Stay spilled until the workers fit the preferred set again.
            if (decoderThreads_ <= placement_.PreferredDomainThreads())
                placement_.Recover();
        }
        return;
    }
    placementGoodWindows_ = 0;

    // Cheapest action first: lifting the preferred-domain restriction is one call and
    // costs no decoder reopen, while a rung costs a seek. Only when the extra domain is
    // already in use does the ladder get to spend its reopen, and only when both are
    // exhausted does the process priority move.
    if (placement_.Spill()) return;

    if (!adaptiveThreadsEnabled_) { placement_.Boost(); return; }

    // The ladder maximum and the shared budget both cap the next rung; exhausting
    // them hands over to the priority boost. The climb below self-guards as well
    // (no rung qualifies once the ceiling is reached).
    if (current >= ceiling) { placement_.Boost(); return; }

    // Coarse ladder, up only. Descending was implemented earlier and removed: giving
    // workers back costs another reopen and seek, and the drops each seek produces were
    // read as fresh pressure, which oscillated (observed 19 -> 20 -> 19) and left 4K
    // AV1 at 40 fps against 56 for a single fixed choice.
    constexpr std::uint32_t Ladder[] = {4, 8, 16, 24, 32};
    std::uint32_t next = ceiling;
    for (const auto rung : Ladder) {
        if (rung > current && rung <= ceiling) { next = rung; break; }
    }
    if (next <= current) return;

    // Do not cross a physical boundary in one step: on a hybrid part the first rung
    // above the performance class puts workers on the efficiency class, and on a
    // multi-CCD part it pushes them onto the second L3 domain. Climb to the boundary
    // itself first (12 on a 6P+8E machine, where the 16 rung would already spill), and
    // only continue past it when a window at the boundary is still starving. The
    // boundary is 0 on uniform machines, where there is nothing to cross.
    const auto boundary = placement_.PreferredDomainThreads();
    const auto cappedAtBoundary = boundary > current && next > boundary;
    if (cappedAtBoundary) next = boundary;

    AVCodecContext* replacement = nullptr;
    const auto previous = decoderThreads_;
    decoderThreads_ = next;
    if (OpenDecoder(format_, videoStream_, true, &replacement, -1, nullptr, false)
            != FFFResult::Success) {
        decoderThreads_ = previous;   // keep the working decoder and rung
        return;
    }
    const auto resume = std::max<std::int64_t>(0, snapshot_.position100ns);
    StopSoftwareVideoDecode();
    FreeDecoderContext(&videoDecoder_);
    videoDecoder_ = replacement;
    if (videoDecodeFrame_ != nullptr) av_frame_unref(videoDecodeFrame_);
    if (videoTransferFrame_ != nullptr) av_frame_unref(videoTransferFrame_);
    ClearVideoQueue();
    DoSeek(resume);
    // Ignore the frames this seek itself drops; they are the rung's cost, not evidence
    // that the rung is too small. The deadline is wall-clock because the pump loop can
    // spin thousands of times per second; the window that follows arms its own counter
    // baselines (see the start-of-function block), so it measures true deltas.
    ladderSettlingUntil100ns_ = CurrentSteadyTicks() + 10'000'000;   // 1 s of re-prime
    ladderWindowStart100ns_ = 0;
}

void PlayerSession::EvaluateVideoSkipRung() noexcept {
    if (format_ == nullptr || videoStream_ < 0 || videoDecoder_ == nullptr) return;
    // Only a playing session has a decode demand. The idle path drops the rung back to
    // full decoding: a rung left over from 16x playback would make frame stepping and
    // paused previews keyframe-only.
    if (state_.load() != FFF3FPState::Playing || staticImage_ || animatedImage_ || disc_ ||
        seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 || keyframeSeekPending_) {
        // The ladder never descends: the rung survives pauses, seeks and rate changes,
        // and only a new media re-arms it. A paused or single-step decode still has to
        // be handed every frame the decoder produces, so the context is temporarily put
        // back to DEFAULT for those decodes; appliedSkipRung_ != videoSkipRung_ makes
        // the next playing tick re-apply the rung.
        if (videoSkipRung_ != 0 && appliedSkipRung_ != 0) {
            {
                std::lock_guard lock(softwareVideoCodecMutex_);
                videoDecoder_->skip_frame = AVDISCARD_DEFAULT;
            }
            appliedSkipRung_ = 0;
        }
        // The effective decoder state is "decode all" while paused/stepping, even
        // though videoSkipRung_ remembers the playing policy for the resume tick.
        snapshot_.decodeSkipRung = 0;
        snapshot_.decodeSkipReason = 0;
        skipWindowStart100ns_ = 0;
        skipWindowMaxEmpty100ns_ = 0;
        skipEmptySince100ns_ = 0;
        skipDeficitWindows_ = 0;
        skipHealthyWindows_ = 0;
        return;
    }
    // A ladder reopen or a software fallback installs a new context; skip_frame is a
    // context property, so the new one starts at DEFAULT and has to be written again.
    if (appliedSkipDecoder_ != videoDecoder_ || appliedSkipRung_ != videoSkipRung_) {
        ApplyVideoSkipRung();
    }
    const auto now = CurrentSteadyTicks();
    // Opt-in ladder diagnosis. Only rung changes print, so this stays quiet during
    // normal playback but answers "why did it skip when the machine had headroom?"
    // with the exact counters that moved.
    static const bool ladderTrace = [] {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF_LADDER_TRACE", value,
            ARRAYSIZE(value));
        return written > 0 && value[0] == L'1';
    }();
    // The pool is the first response to load. A pool rung move arms this deadline;
    // until it expires the skip ladder keeps the current rung and starts a fresh
    // window, so pool depth and skip policy never change in the same evaluation.
    if (poolSettlingUntil100ns_ != 0) {
        if (now < poolSettlingUntil100ns_) {
            skipWindowStart100ns_ = 0;
            skipWindowMaxEmpty100ns_ = 0;
            skipEmptySince100ns_ = 0;
            skipWindowStarvedIterations_ = 0;
            skipDeficitWindows_ = 0;
            skipHealthyWindows_ = 0;
            return;
        }
        poolSettlingUntil100ns_ = 0;
    }
    if (skipWindowStart100ns_ == 0) {
        skipWindowStart100ns_ = now;
        skipWindowDecoded_ = snapshot_.decodedVideoFrames;
        skipWindowPresented_ = snapshot_.presentedVideoFrames;
        skipWindowDropped_ = snapshot_.droppedVideoFrames;
        skipWindowPipelineLate_ = pipelineLateDiscardedFrames_.load(std::memory_order_relaxed);
        skipWindowDecode100ns_ = videoDecode100ns_.load(std::memory_order_relaxed);
        skipWindowIterations_ = 0;
        skipWindowStarvedIterations_ = 0;
        return;
    }
    if (now - skipWindowStart100ns_ < SkipWindow100ns) return;

    const auto decodedDelta = snapshot_.decodedVideoFrames - skipWindowDecoded_;
    const auto presentedDelta = snapshot_.presentedVideoFrames - skipWindowPresented_;
    const auto droppedDelta = snapshot_.droppedVideoFrames - skipWindowDropped_;
    const auto pipelineLateDelta = pipelineLateDiscardedFrames_.load(std::memory_order_relaxed) -
        skipWindowPipelineLate_;
    const auto decodeDelta100ns = videoDecode100ns_.load(std::memory_order_relaxed) -
        skipWindowDecode100ns_;
    const auto window100ns = now - skipWindowStart100ns_;
    auto maxEmpty100ns = skipWindowMaxEmpty100ns_;
    if (skipEmptySince100ns_ != 0)
        maxEmpty100ns = (std::max)(maxEmpty100ns, now - skipEmptySince100ns_);
    skipWindowStart100ns_ = now;
    skipWindowDecoded_ = snapshot_.decodedVideoFrames;
    skipWindowPresented_ = snapshot_.presentedVideoFrames;
    skipWindowDropped_ = snapshot_.droppedVideoFrames;
    skipWindowPipelineLate_ = pipelineLateDiscardedFrames_.load(std::memory_order_relaxed);
    skipWindowDecode100ns_ = videoDecode100ns_.load(std::memory_order_relaxed);
    skipWindowIterations_ = 0;
    skipWindowStarvedIterations_ = 0;
    skipWindowMaxEmpty100ns_ = 0;
    if (decodedDelta == 0) {
        // No decode output is not evidence of a decode or presentation bottleneck:
        // the decoder may be stopped, the input may be starving, or the window may
        // simply cover a pause boundary. Leave the rung alone and start clean.
        skipDeficitWindows_ = 0;
        skipHealthyWindows_ = 0;
        return;
    }
    // Rung 2 is only meaningful at high playback rates. If the rate has dropped, give
    // the excess rung back before judging the window; otherwise a 16x -> 1x switch
    // would leave NONKEY in force and turn normal playback into a slideshow.
    const auto maxRung = playbackRate_.load() >= SkipKeyframeRateFloor ? SkipMaxRung : 1u;
    if (videoSkipRung_ > maxRung) {
        videoSkipRung_ = maxRung;
        if (videoSkipRung_ == 0) videoSkipReason_ = 0;
        skipHealthyWindows_ = 0;
        ApplyVideoSkipRung();
    }
    // A skip rung is only allowed when the window contains evidence of a real decode
    // or presentation bottleneck. Queue holes alone are not enough: the input lane can
    // starve (network/disk), and the software pool can be re-priming after its own rung
    // change. Both look like an empty video queue while the decoder is healthy.
    const bool inputStarved =
        snapshot_.waitingForInput != 0 || inputStarvedSinceMs_ != 0;
    const auto playbackRate = playbackRate_.load();
    const auto sourceFps = SourceVideoFrameRate(format_, videoStream_);
    const auto decodeBudget100ns = sourceFps > 0.0 && playbackRate > 0.0
        ? 10'000'000.0 / (sourceFps * playbackRate) : 0.0;
    const auto decodeTime100ns =
        static_cast<double>(decodeDelta100ns) / static_cast<double>(decodedDelta);
    const auto decodedFps = window100ns > 0
        ? static_cast<double>(decodedDelta) * 10'000'000.0 /
            static_cast<double>(window100ns) : 0.0;
    const auto demandFps = sourceFps * playbackRate;
    const bool decodeSupplyDeficit = demandFps > 0.0 &&
        decodedFps < demandFps * SkipDecodeSupplyShare;
    // A software decoder's own timing is the resource proof: a queue hole while it
    // still spends most of the frame budget decoding means it is the constraint; a
    // queue hole with plenty of decode headroom is scheduling/input/pool noise and
    // must not move the rung. Hardware decode has no CPU-side decode cost to read,
    // so its supply deficit is the evidence instead.
    const bool softwareDecode = snapshot_.decodeMode == FFF3FPDecodeMode::Cpu;
    const bool decodeSaturated = !softwareDecode || (decodeBudget100ns > 0.0 &&
        decodeTime100ns >= decodeBudget100ns * SkipDecodeSaturationShare);
    // Decode bottleneck: full decode is active, the input is feeding, the queue still
    // runs dry for the full grace interval, and the decoder actually delivers less
    // than the demand. A queue hole alone is not enough: a decoder with headroom can
    // leave the queue empty between pictures and still hit the source rate.
    const bool decodeConfirmed = videoSkipRung_ == 0 && !inputStarved &&
        maxEmpty100ns >= SkipStarvationGrace100ns && decodeSupplyDeficit && decodeSaturated;
    // Presentation bottleneck: only classic pipeline-late drops count. Deliberate
    // high-rate/panel-rate discards and the pacer's own handbacks are separate
    // buckets, so this is not the expected waste of 2x playback or a cadence policy.
    const auto minPresentationDrops = (std::max)(SkipPresentationDropMin,
        decodedDelta / SkipPresentationDropDivisor);
    // At rung 0 a presentation drop only justifies skipping when the decoder is
    // also failing to deliver the demand. If the decoder is already ahead of the
    // source rate, the drop is a render/cadence problem that fewer decoded frames
    // will not fix, and acting on it is exactly the false positive this ladder must
    // avoid. Once a skip rung is already active, its reference-only output cannot
    // be compared with the full-frame demand, so the presentation path is allowed
    // to decide the 1 -> 2 step there.
    const bool presentationConfirmed = pipelineLateDelta >= minPresentationDrops &&
        (videoSkipRung_ > 0 || decodeSupplyDeficit);
    const bool deficit = decodeConfirmed || presentationConfirmed;
    if (!deficit) {
        skipDeficitWindows_ = 0;
        if (videoSkipRung_ > 0) {
            // A transient escalation must be recoverable. Three consecutive healthy
            // windows (6 s) earn one rung back; if full decode really cannot keep up,
            // the confirmed starvation test above re-escalates with the same hysteresis.
            if (++skipHealthyWindows_ >= SkipRecoverWindows) {
                const auto from = videoSkipRung_;
                --videoSkipRung_;
                if (videoSkipRung_ == 0) videoSkipReason_ = 0;
                skipHealthyWindows_ = 0;
                if (ladderTrace) {
                    std::fprintf(stderr,
                        "[skip] rung %u->%u recovery decoded=%llu presented=%llu "
                        "dropped=%llu pipelineLate=%llu decodeMs=%.3f budgetMs=%.3f "
                        "fps=%.2f/%.2f emptyMs=%.1f inputStarved=%d poolRung=%u "
                        "queue=%zu rate=%.2f\n",
                        from, videoSkipRung_,
                        static_cast<unsigned long long>(decodedDelta),
                        static_cast<unsigned long long>(presentedDelta),
                        static_cast<unsigned long long>(droppedDelta),
                        static_cast<unsigned long long>(pipelineLateDelta),
                        decodeTime100ns / 10'000.0, decodeBudget100ns / 10'000.0,
                        decodedFps, demandFps,
                        static_cast<double>(maxEmpty100ns) / 10'000.0,
                        inputStarved ? 1 : 0, static_cast<unsigned>(softwarePoolRung_),
                        videoFrameQueue_.size(), playbackRate);
                }
                ApplyVideoSkipRung();
            }
        } else {
            skipHealthyWindows_ = 0;
        }
        return;
    }
    skipHealthyWindows_ = 0;
    if (++skipDeficitWindows_ < SkipEscalateWindows) return;
    skipDeficitWindows_ = 0;
    // Rung 2 decodes keyframes only, which reads as a slideshow -- correct at 4x and
    // above where nothing else is watchable, wrong at 1-2x where it would trade smooth
    // playback for a decode saving the user never asked for. Rung 1 (NONREF) leaves
    // every reference frame in the chain and is safe at any rate.
    if (videoSkipRung_ >= maxRung) return;
    const auto previousRung = videoSkipRung_;
    ++videoSkipRung_;
    videoSkipReason_ = (decodeConfirmed ? SkipReasonDecode : 0u) |
                       (presentationConfirmed ? SkipReasonPresentation : 0u);
    if (ladderTrace) {
        std::fprintf(stderr,
            "[skip] rung %u->%u reason=%u decoded=%llu presented=%llu dropped=%llu "
            "pipelineLate=%llu decodeMs=%.3f budgetMs=%.3f fps=%.2f/%.2f "
            "emptyMs=%.1f inputStarved=%d poolRung=%u queue=%zu rate=%.2f\n",
            previousRung, videoSkipRung_, videoSkipReason_,
            static_cast<unsigned long long>(decodedDelta),
            static_cast<unsigned long long>(presentedDelta),
            static_cast<unsigned long long>(droppedDelta),
            static_cast<unsigned long long>(pipelineLateDelta),
            decodeTime100ns / 10'000.0, decodeBudget100ns / 10'000.0,
            decodedFps, demandFps,
            static_cast<double>(maxEmpty100ns) / 10'000.0,
            inputStarved ? 1 : 0, static_cast<unsigned>(softwarePoolRung_),
            videoFrameQueue_.size(), playbackRate);
    }
    ApplyVideoSkipRung();
}

void PlayerSession::ApplyVideoSkipRung() noexcept {
    if (videoDecoder_ == nullptr) return;
    // 0/1/2 -> AVDISCARD_DEFAULT / NONREF / NONKEY. NONREF by definition leaves every
    // reference frame in the chain, and NONKEY starts a fresh chain at each keyframe,
    // so neither can corrupt the frames that are actually shown. A rung is always
    // needed: at 2x half of a 48 fps decode is thrown away at presentation, and at 16x
    // no decoder can decode every frame of 4K content fast enough.
    const auto discard = videoSkipRung_ == 0 ? AVDISCARD_DEFAULT :
        (videoSkipRung_ == 1 ? AVDISCARD_NONREF : AVDISCARD_NONKEY);
    {
        // The software-decode offload thread submits packets to this same context under
        // this mutex; a skip_frame write outside it would race the next send.
        std::lock_guard lock(softwareVideoCodecMutex_);
        videoDecoder_->skip_frame = discard;
    }
    appliedSkipRung_ = videoSkipRung_;
    appliedSkipDecoder_ = videoDecoder_;
    // Mirror the effective state, not the remembered policy: pause/seek temporarily
    // applies DEFAULT, and the information layer must not claim a skip then.
    snapshot_.decodeSkipRung = appliedSkipRung_;
    snapshot_.decodeSkipReason = appliedSkipRung_ != 0 ? videoSkipReason_ : 0;
}

void PlayerSession::RestoreSeekSkipRung() noexcept {
    if (videoDecoder_ == nullptr) return;
    // DecodeUntilSeekTarget borrows skip_frame for the duration of the direct
    // seek pass. The ladder itself may have been re-applied to a replacement
    // decoder during a GPU fallback, so restore from appliedSkipRung_ rather
    // than from the pre-seek value.
    const auto discard = appliedSkipRung_ == 0 ? AVDISCARD_DEFAULT :
        (appliedSkipRung_ == 1 ? AVDISCARD_NONREF : AVDISCARD_NONKEY);
    std::lock_guard lock(softwareVideoCodecMutex_);
    videoDecoder_->skip_frame = discard;
}

FFFResult PlayerSession::HandleVideoPacketError(AVCodecContext* decoder,
    AVPacket* packet, int error, const char* stage) noexcept {
    if (decoder == nullptr || decoder != videoDecoder_ ||
        videoStream_ < 0 || format_ == nullptr) return FFFResult::FfmpegFailure;
    if (error != AVERROR_EXTERNAL && error != AVERROR_INVALIDDATA)
        return FFFResult::FfmpegFailure;
    const auto now = static_cast<std::uint64_t>(GetTickCount64());
    if (hardwarePacketErrorWindowStartMs_ == 0)
        hardwarePacketErrorWindowStartMs_ = now;
    ++hardwarePacketErrorStreak_;
    const bool keyPacket = packet != nullptr &&
        (packet->flags & AV_PKT_FLAG_KEY) != 0;
    if (snapshot_.decodeMode == FFF3FPDecodeMode::Cpu) {
        // A single damaged access unit after a network seek must not fail the whole
        // session either. CPU decoding can resume at the next packet; only a run of
        // consecutive rejects means the bitstream/read position is unusable.
        if (videoDecodeFrame_ != nullptr) av_frame_unref(videoDecodeFrame_);
        if (videoTransferFrame_ != nullptr) av_frame_unref(videoTransferFrame_);
        avcodec_flush_buffers(decoder);
        hardwareKeyframeGate_ = false;
        // AV1 decoder flush drops all DPB references: feed it only a verified
        // KEY_FRAME next instead of the remaining mid-GOP packets (or SEE packets).
        if (decoder->codec_id == AV_CODEC_ID_AV1) {
            av1SeekKeyframeGate_ = true;
            av1SeekKeyframeGatePackets_ = 0;
        }
        if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0)) {
            std::fwprintf(stderr,
                L"[decode] cpu packet error stage=%hs err=%d key=%d streak=%u pos=%.3f\n",
                stage == nullptr ? "?" : stage, error, keyPacket ? 1 : 0,
                hardwarePacketErrorStreak_,
                static_cast<double>(snapshot_.position100ns) / 10'000.0);
        }
        return hardwarePacketErrorStreak_ <= 5 ? FFFResult::Success : FFFResult::FfmpegFailure;
    }
    if (snapshot_.decodeMode != FFF3FPDecodeMode::Gpu)
        return FFFResult::FfmpegFailure;
    // A seek frequently lands on an open-GOP boundary, and a network reader can
    // surface one discontinuous access unit. NVDEC reports both as
    // AVERROR_EXTERNAL ("Generic error in an external library"); treating that as
    // "the GPU route is dead" is what used to turn one bad packet into a permanent
    // CPU session. Rebuild the reference chain instead.
    if (videoDecodeFrame_ != nullptr) av_frame_unref(videoDecodeFrame_);
    if (videoTransferFrame_ != nullptr) av_frame_unref(videoTransferFrame_);
    avcodec_flush_buffers(decoder);
    // Drop the rest of this GOP. The next keyframe starts a fresh reference chain;
    // queued frames from before the rejection remain valid and are deliberately kept
    // so a transient packet error does not also blank the picture.
    hardwareKeyframeGate_ = true;
    hardwareKeyframeGatePackets_ = 0;
    if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0)) {
        std::fwprintf(stderr,
            L"[decode] gpu packet error stage=%hs err=%d key=%d streak=%u attempts=%u pos=%.3f keygate=1\n",
            stage == nullptr ? "?" : stage, error, keyPacket ? 1 : 0,
            hardwarePacketErrorStreak_, hardwareDecoderRecoveryAttempts_,
            static_cast<double>(snapshot_.position100ns) / 10'000.0);
    }
    // One bad packet is transient; repeated keyframe rejections without any
    // successful keyframe in between are not. Try exactly one rebuild before
    // giving the caller the CPU fallback.
    if (hardwarePacketErrorStreak_ >= 2) {
        if (hardwareDecoderRecoveryAttempts_ == 0) {
            ++hardwareDecoderRecoveryAttempts_;
            if (ReopenHardwareVideoDecoderForRecovery()) return FFFResult::Success;
        }
        return FFFResult::FfmpegFailure;
    }
    return FFFResult::Success;
}

bool PlayerSession::ReopenHardwareVideoDecoderForRecovery() noexcept {
    if (format_ == nullptr || videoStream_ < 0 || staticImage_ ||
        videoStream_ >= static_cast<std::int32_t>(format_->nb_streams))
        return false;
    // Seek state snapshot, mirroring the guard in FallbackToSoftwareVideoDecoder.
    // The seek pass (DecodeUntilSeekTarget) owns the demuxer read position and the
    // pending target; a rebuild triggered by a transient packet error mid-seek must
    // neither drop that target nor re-enter DoSeek from inside the seek loop.
    const bool wasSeeking = inSeekDecode_ || seekTarget100ns_ >= 0 ||
        seekTargetFrame_ >= 0 || keyframeSeekPending_;
    const auto savedTarget100ns = seekTarget100ns_;
    const auto savedTargetFrame = seekTargetFrame_;
    AVCodecContext* replacement = nullptr;
    std::string reason;
    const auto openResult = OpenHardwareVideoDecoder(format_, videoStream_, &replacement, &reason);
    if (openResult != FFFResult::Success || replacement == nullptr) {
        if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0)) {
            std::fwprintf(stderr, L"[decode] gpu rebuild failed: %hs\n",
                reason.empty() ? "no hardware decoder" : reason.c_str());
        }
        return false;
    }
    StopSoftwareVideoDecode();
    ClearVideoQueue();
    if (videoDecodeFrame_ != nullptr) av_frame_unref(videoDecodeFrame_);
    if (videoTransferFrame_ != nullptr) av_frame_unref(videoTransferFrame_);
    if (videoDecoder_ != nullptr) FreeDecoderContext(&videoDecoder_);
    videoDecoder_ = replacement;
    // The new context has its own skip_frame; re-apply the ladder on the next tick.
    appliedSkipDecoder_ = nullptr;
    snapshot_.decodeMode = FFF3FPDecodeMode::Gpu;
    hardwareKeyframeGate_ = true;
    hardwareKeyframeGatePackets_ = 0;
    hardwarePacketErrorStreak_ = 0;
    hardwarePacketErrorWindowStartMs_ = 0;
    if (wasSeeking) {
        // Keep the pending seek target attached across the rebuild; ClearVideoQueue
        // does not clear these fields, but the write-back is defensive against a
        // future teardown step wiping them. DoSeek is NOT called here: re-entering
        // the seek from inside the seek pass would stop the input pump, the same
        // constraint that makes the fallback path flush-only while a seek is active.
        seekTarget100ns_ = savedTarget100ns;
        seekTargetFrame_ = savedTargetFrame;
        // The replacement context starts with an empty DPB. Do not restore the old
        // keyframe-seek state: force a fresh keyframe alignment so the outer pass
        // cannot accept a dependent picture from the rebuilt decoder before a KEY
        // frame lands. This is the same gate DoSeek arms for non-exact/open seeks;
        // it clears itself on the first usable frame at the acceptance check
        // (PresentVideoFrame). hardwareKeyframeGate_ above drops non-key packets on
        // the GPU side; this flag gates frame acceptance on the seek side. The
        // open-time trial decode reads from its own demux context (see
        // HardwareDecoderProducesFrame), so the playback demuxer position is not
        // moved by this rebuild.
        keyframeSeekPending_ = true;
        if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
            std::fwprintf(stderr,
                L"[decode] recovery during seek: realign to next keyframe "
                L"target=%.3fs frame=%lld\n",
                static_cast<double>(savedTarget100ns) / 10'000.0,
                static_cast<long long>(savedTargetFrame));
    }
    if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
        std::fwprintf(stderr, L"[decode] gpu decoder rebuilt; waiting for keyframe\n");
    return true;
}

FFFResult PlayerSession::FallbackToSoftwareVideoDecoder(const char* reason) noexcept {
    StopSoftwareVideoDecode();
    if (format_ == nullptr || videoStream_ < 0 || snapshot_.decodeMode != FFF3FPDecodeMode::Gpu)
        return FFFResult::FfmpegFailure;
    AVCodecContext* softwareDecoder = nullptr;
    const auto openResult = OpenDecoder(format_, videoStream_, true, &softwareDecoder,
        -1, nullptr, false);
    if (openResult != FFFResult::Success) return openResult;
    const auto resumePosition = std::max<std::int64_t>(0, snapshot_.position100ns);
    FreeDecoderContext(&videoDecoder_);
    videoDecoder_ = softwareDecoder;
    if (videoDecodeFrame_ != nullptr) av_frame_unref(videoDecodeFrame_);
    if (videoTransferFrame_ != nullptr) av_frame_unref(videoTransferFrame_);
    ClearVideoQueue();
    snapshot_.decodeMode = FFF3FPDecodeMode::Cpu;
    hardwareKeyframeGate_ = false;
    hardwareKeyframeGatePackets_ = 0;
    hardwarePacketErrorStreak_ = 0;
    hardwareDecoderRecoveryAttempts_ = 0;
    appliedSkipDecoder_ = nullptr;
    if (staticImage_) {
        // DoSeek is a deliberate no-op for a still image, and its single packet was
        // already consumed by the failed hardware attempt, so rewind here or the CPU
        // decoder is handed nothing and the open fails. Same seek as DecodeInitialFrame.
        const auto* stream = format_->streams[videoStream_];
        const auto start = stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time;
        if (av_seek_frame(format_, videoStream_, start, AVSEEK_FLAG_BACKWARD) >= 0)
            avcodec_flush_buffers(videoDecoder_);
    } else if (inSeekDecode_ || seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 ||
               keyframeSeekPending_) {
        // The seek loop owns the read position and the target flags. Re-entering
        // DoSeek here would stop the input pump and seek from inside the seek that
        // is already decoding. Flush and let the outer target pass continue; the
        // CPU decoder recovers at the next keyframe.
        avcodec_flush_buffers(videoDecoder_);
    } else {
        DoSeek(resumePosition);
    }
    RebuildMediaInfo();
    Emit(FFF3FPEvent::DeviceChanged,
        "{\"type\":\"video\",\"decodeMode\":1,\"fallback\":true,\"reason\":\"" + EscapeJson(reason == nullptr ?
            "The hardware decoder failed." : reason) + "\"}");
    return FFFResult::Success;
}

void PlayerSession::PumpPlayback() noexcept {
    progressWatchdog_.Tick(NowMs());
    // docs/108 §9 S2: the pump is the guaranteed sampling point. It rides an
    // existing loop, so the ledger needs no thread and no timer of its own, and it
    // keeps working when the prefetch guard's event line is dead.
    RefreshMemoryBudgetLedger();
    RefreshVbrBudget(false);
    ReconcileAudioHeadroomBorrow();   // docs/111 D-04: hand the borrow back on expiry/drain
    MaybeLowerAudioWatermark();
    if (snapshot_.waitingForInput) {
        PublishPlaybackClock(inputResumePosition100ns_, inputResumePosition100ns_);
        if (static_cast<std::int64_t>(GetTickCount64()) >= inputRetryTick_) {
            inputRetryTick_ = GetTickCount64() + 1000;
            // The downloader may fill an existing allocation without changing file size.
            (void)DoSeek(std::max(inputResumePosition100ns_, demuxedExtent100ns_));
        }
        Sleep(2);
        return;
    }
    const auto movingWindow = interactiveMove_.load(std::memory_order_acquire);
    if (movingWindow) {
        // 移动窗口前主动增加解码储备；本轮保留已增加的水位，避免连续拖动反复欠载。
        audioTargetBuffer100ns_ = std::max(audioTargetBuffer100ns_,
            performance_.AudioMoveFloor100ns());
    }
    if (format_ == nullptr) { SetState(FFF3FPState::Failed); return; }
    // P2: normal playback is fed by the input thread. A real seek leaves the
    // pump stopped because DecodeUntilSeekTarget reads the demuxer directly; a
    // cache-backed seek deliberately keeps the live queue, so the pump is only
    // restarted once a real seek has cleared its target.
    if ((seekTarget100ns_ < 0 && seekTargetFrame_ < 0 && !keyframeSeekPending_) &&
        (!inputPump_ || (!inputPump_->Running() && !inputPump_->EndOfStream())) && !demuxEnded_) {
        (void)StartInputPump();
    }
    // Either a composition request or a metadata-only request opens the
    // second video stream on this worker, once, before the next demux. The
    // metadata request has to be able to open it on its own: on a dual-layer
    // source the colour metadata lives on that stream, so a reader cannot
    // derive the composition parameters it would otherwise need to ask for
    // first. A file without such a stream simply never gets one; the base
    // path is untouched.
    if ((auxLayerRequested_.load(std::memory_order_acquire) ||
            auxMetadataRequested_.load(std::memory_order_acquire)) &&
        !auxOpenAttempted_ && videoStream_ >= 0 && !staticImage_ &&
        !animatedImage_ && !tileGrid_) {
        auxOpenAttempted_ = true;
        (void)OpenAuxiliaryDecoder();
    }
    if (!CollectSoftwareVideoFrame()) return;
    // 播放态的 seek 在主泵里是「每 tick 推进一个包」：61 帧的 GOP 前缀就是 61 个 tick。
    // 目标达成前画面本来就不变（中间帧全被 PresentVideoFrame 的 seek 判定丢掉），逐
    // tick 推进只延长黑屏，不产生任何可见收益。实测 4K 硬解跳 2 秒：逐 tick 341 ms，
    // 一次解到位 170 ms，两边的解码包数相同（区别在 61 次 tick 的开销与呈现调度）。
    // 门控只读一次：seek 期间 tick 屈指可数，非 seek 的 tick 不进这个分支。
    if (seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 || keyframeSeekPending_) {
        wchar_t seekBatchEnv[4] = {};
        const auto seekBatchEnvLength = GetEnvironmentVariableW(L"FFF_SEEK_BATCH", seekBatchEnv, 4);
        // 以 '0' 开头一律视为关闭（含 "0"、"0000" 与被 4 字符缓冲截断的值）——
        // 此前要求 length<4，恰好 4 字符的 "0000" 会被当成开启，与意图相反。
        const bool seekBatchAllowed =
            !(seekBatchEnvLength > 0 && seekBatchEnv[0] == L'0');
        if (seekBatchAllowed) {
            // A cache-backed seek must keep the live input queue: it begins
            // exactly after the cached tail. Stopping the pump here was the
            // cause of the post-replay jump to the demuxer's read-ahead head.
            if (!cacheSeekActive_) StopInputPump();
            if (formatIo_) formatIo_->ClearAbort();
            SharedFileInput::ClearNestedAbortIo(this);
            DecodeUntilSeekTarget(true);
            if (state_.load() == FFF3FPState::Failed) return;
        }
    }
    // Window evidence for EvaluateDecoderLoad: how many playback ticks ran and how
    // many of them found the decode pipeline at its bound. Diagnostics only --
    // consumed and reported when an evaluation window closes.
    ++pumpIterations_;
    if (SoftwareVideoInputFull() || VideoQueueSaturated()) ++pumpSaturatedIterations_;
    // The pool gate needs the two causes apart: input-full is packets banked in front
    // of the decoder (a decode fingerprint), queue-bound is the admission limit doing
    // the gating (a pool or presentation fingerprint).
    if (VideoQueueSaturated()) ++pumpQueueBoundIterations_;
    if (videoFrameQueue_.size() < MinimumQueueFrames()) ++pumpStarvedIterations_;
    // The same per-tick evidence feeds the decode-skip ladder, in its own counters.
    // A short queue is normal (hardware decode feeds one picture at a time), so the
    // ladder measures how long the queue stayed empty, not how often it was below
    // MinimumQueuedVideoFrames. The old share test saw a 1-frame queue as 100%
    // starved on every 1 ms tick and escalated a healthy 24 fps stream to NONREF.
    ++skipWindowIterations_;
    if (videoFrameQueue_.empty()) {
        const auto queueTickNow = CurrentSteadyTicks();
        if (skipEmptySince100ns_ == 0) skipEmptySince100ns_ = queueTickNow;
        const auto emptyFor = queueTickNow - skipEmptySince100ns_;
        if (emptyFor > skipWindowMaxEmpty100ns_) skipWindowMaxEmpty100ns_ = emptyFor;
        if (emptyFor >= SkipStarvationGrace100ns) ++skipWindowStarvedIterations_;
    } else {
        skipEmptySince100ns_ = 0;
    }
    if (disc_) {
        disc_->TickMenu();
        if (disc_->Failed()) { Fail(FFFResult::FfmpegFailure, disc_->Error(), "disc-navigation"); return; }
        PublishDisc();
        if (disc_->RestartRequired() && !disc_->Held()) {
            if (!ReopenDiscDemux()) return;
        }
        if (discDrained_) { HoldDisc(); return; }
    }
    TryReleaseAudioAfterVideoPresentation();
    ResolveAudioPrerollPressure();
    if ((tempoOutputPending_ || (tempoEofSent_ && !tempoDrained_)) && AudioNeedsData()) {
        if (PumpTempoOutput()) return;
    }
    if (moduleAudioOutputPending_ && AudioNeedsData()) {
        if (PumpLicensedSpatialOutput()) return;
    }
    DrainInternalAudio();
    if (state_.load() == FFF3FPState::Failed) return;
    TryCompletePlaybackPreroll();
    if (state_.load() == FFF3FPState::Failed) return;
    UpdateDrainedAudioClock();
    UpdateBitRateForPosition(ClockPosition());
    // Judge decoder load on the playback tick. This is where the peak frame-rate
    // counters are already fresh, and it runs on the worker thread that owns the
    // decoder, so a rung change cannot race a decode in progress.
    EvaluateDecoderLoad();
    EvaluateVideoSkipRung();
    if (cadenceModeRefreshPending_ || surfaceFormatRefreshPending_) {
        surfaceFormatRefreshPending_ = false;
        cadenceModeRefreshPending_ = false;
        RebuildMediaInfo();
        publishedFrameRateMode_ = MeasuredFrameRateMode();   // 记下真正发布了哪一版
    }
    if (videoStream_ < 0 && audioStream_ >= 0 && !audioRenderer_) {
        // Windows can block both shared and exclusive initialization while a
        // different process owns the endpoint. Keep audio-only media on its
        // normal wall clock instead of draining the entire file immediately.
        snapshot_.position100ns = std::min(ClockPosition(), snapshot_.duration100ns);
        PublishSnapshot();
        if (snapshot_.duration100ns > 0 && snapshot_.position100ns >= snapshot_.duration100ns)
            FlushAtEnd();
        else
            Sleep(10);
        return;
    }
    // Rise-only pool: any newly observed warning batch (any counter growth since
    // the last pump) buys one step of target headroom, capped at the maximum.
    // Underruns are the hard signal; timestamp jitter and discontinuity-family
    // counters mean the decoded timeline itself is unsteady, and the pool must
    // open for them too -- a stream that warns while the queue stays shallow is
    // exactly the case the fixed default cannot absorb. A seek rewinds the
    // renderer's counters below what we have seen -- that is a counter reset,
    // not a drop, so it only re-baselines the comparison.
    if (audioRenderer_) {
        auto grew = false;
        const auto track = [&grew](const std::uint64_t now, std::uint64_t& seen) {
            if (now < seen) { seen = now; return; }   // counter reset (seek): re-baseline
            if (now > seen) { seen = now; grew = true; }
        };
        const auto underruns = audioRenderer_->UnderrunCount();
        const auto jitter = audioRenderer_->TimestampJitterCount();
        const auto discontinuities = audioRenderer_->DiscontinuityCount();
        track(underruns, seenAudioUnderruns_);
        track(jitter, seenAudioJitterFrames_);
        track(discontinuities, seenAudioDiscontinuities_);
        track(audioRenderer_->InsertedSilenceFrames(), seenAudioInsertedSilence_);
        track(audioRenderer_->DroppedOverlapFrames(), seenAudioDroppedOverlap_);
        if (grew) {
            const auto previousTarget = audioTargetBuffer100ns_;
            const auto deviceFloor = audioRenderer_->DeviceBufferDuration100ns();
            audioTargetBuffer100ns_ = std::max(deviceFloor, std::min(performance_.AudioMaximum100ns(),
                audioTargetBuffer100ns_ + kAudioTargetBufferStep100ns));
        }
        // The target just moved; the byte cap the renderer enforces is derived from
        // it plus the grant, so refresh it on this tick rather than waiting for the
        // next grant change.
        ApplyAudioMemoryCap();
    }
    const auto videoSaturated = [this] { return SoftwareVideoInputFull() || VideoQueueSaturated(); };
    if (PumpPendingAudioOutput()) return;
    if (!pendingAudioPackets_.empty() && AudioNeedsData()) {
        DecodePendingPacket(false);
        return;
    }
    // IAMF is pushed from its own streaming decoder rather than the demuxer's
    // packet queue, but it honours the same buffer target and the same
    // device pause rule. Prebuffering itself never drops a decoded frame.
    if (iamfDecoder_ != nullptr && AudioNeedsData()) {
        PumpIamfAudio();
        if (state_.load() == FFF3FPState::Failed) return;
    }
    // Feed already-demuxed audio before doing a due frame's enhancement/render
    // work. Otherwise a costly frame can starve a short WASAPI buffer.
    if (PumpVideoPresentation()) return;
    if (!pendingVideoPackets_.empty() && !videoSaturated()) {
        DecodePendingPacket(true);
        return;
    }
    if (videoStream_ < 0 && audioRenderer_ && !AudioNeedsData()) { Sleep(2); return; }
    if (externalFormat_ != nullptr && audioRenderer_ && AudioNeedsData()) PumpExternalAudio();
    if (demuxEnded_) {
        if (ptLane_.Engaged() && pendingAudioPackets_.empty() && !audioDecoderDrained_) {
            if (ptParser_ != nullptr && !ptParserDrained_ && DrainPassthroughParser()) return;
            if (audioRenderer_ != nullptr) {
                const auto finishResult = audioRenderer_->Finish();
                if (finishResult != FFFResult::Success) {
                    Fail(finishResult, audioRenderer_->LastError().empty()
                        ? "Could not finish the passthrough output." : audioRenderer_->LastError(),
                        "audio-passthrough");
                    return;
                }
            }
            audioDecoderDrained_ = true;
        }
        if (pendingVideoPackets_.empty()) FlushAtEnd();
        else Sleep(1);
        return;
    }
    const auto videoPacketsFull = pendingVideoPackets_.size() >= MaximumPendingVideoPackets ||
        pendingVideoPacketBytes_ >= MaximumPendingVideoPacketBytes;
    const auto audioPacketsFull = pendingAudioPackets_.size() >= MaximumPendingAudioPackets ||
        pendingAudioPacketBytes_ >= MaximumPendingAudioPacketBytes;
    // A presentation held for its paired EL frame leaves the base queue
    // intentionally stalled. Demuxing must continue or the auxiliary batch can
    // never arrive, so the ordinary queue back-pressure is suspended while the
    // pair wait is in progress (bounded by the wait's own timeout).
    const bool auxPairWaiting = auxStream_ >= 0 && auxPairWaitStartMs_ != 0 &&
        (auxLayerRequested_.load(std::memory_order_acquire) ||
         auxMetadataRequested_.load(std::memory_order_acquire));
    if (videoSaturated() && !auxPairWaiting &&
        ((!audioRenderer_ || !AudioNeedsData()) || videoPacketsFull)) {
        Sleep(1);
        return;
    }
    if (audioRenderer_ && !AudioNeedsData() && audioPacketsFull &&
        pendingVideoPackets_.empty()) {
        Sleep(1);
        return;
    }
    // Auxiliary catch-up: the base decoder is fed from a queue and can present
    // every tick, while the auxiliary decoder only advances when this worker
    // pops one of its packets. On an interleaved dual-layer file one packet per
    // tick splits the budget and the EL stream falls a fixed ~7 frames behind,
    // outside the one-frame pairing tolerance. While a layer/metadata request
    // is active, keep consuming following packets in the same tick as long as
    // they are auxiliary; a base/audio packet still ends the tick as before.
    bool auxPacketDispatched = false;
    const bool auxCatchUp = auxStream_ >= 0 &&
        !auxCatchUpSuspended_ &&
        (auxLayerRequested_.load(std::memory_order_acquire) ||
         auxMetadataRequested_.load(std::memory_order_acquire));
    const auto inputResumeWatermarkBytes = [this]() noexcept -> std::uint64_t {
        if (!inputPump_) return 0;
        auto bytes = inputPump_->MaxBytes() / 4;
        const auto measured = inputPump_->MeasuredBps() / 8;  // bytes per second
        if (measured > 0) bytes = std::min<std::uint64_t>(bytes, measured * 2);
        return std::clamp<std::uint64_t>(bytes, 256ull * 1024ull, 8ull * 1024ull * 1024ull);
    };
    const auto dispatchOnePacket = [&]() -> bool {
        if (playbackPacket_ == nullptr) playbackPacket_ = av_packet_alloc();
        if (playbackPacket_ == nullptr) { Fail(FFFResult::NativeFailure, "Could not allocate a playback packet."); return false; }
        // Resume hysteresis: one arriving packet used to unpause audio immediately,
        // which on a low-bandwidth link produced a 250 ms pause / 1 packet cycle.
        // Keep consuming only after the queue has rebuilt a bounded watermark.
        if (inputCachePaused_ && inputPump_ && cachedSeekPackets_.empty() &&
            !inputPump_->EndOfStream() && inputPump_->Running()) {
            const auto watermark = inputResumeWatermarkBytes();
            if (inputPump_->QueuedBytes() < watermark) {
                Sleep(1);
                return false;
            }
        }
        // Demux read cost only: the back-pressure Sleep(1)s above are queue
        // waiting, not demuxer work, and stay outside the timer. With the input
        // thread, av_read_frame already ran there; popping the queue is not demux.
        int result = 0;
        bool fromPump = false;
        bool fromCache = false;
        const auto demuxReadStart = std::chrono::steady_clock::now();
        if (cachedSeekPacketIndex_ < cachedSeekPackets_.size()) {
            av_packet_unref(playbackPacket_);
            const auto& cached = cachedSeekPackets_[cachedSeekPacketIndex_++];
            if (cached == nullptr || av_packet_ref(playbackPacket_, cached.get()) < 0) {
                Fail(FFFResult::NativeFailure, "Could not reference a cached seek packet.", "seek");
                return false;
            }
            fromCache = true;
            result = 0;
            if (cachedSeekPacketIndex_ >= cachedSeekPackets_.size()) {
                // The av_packet_ref above keeps the payload alive; dropping the
                // vector here releases the old history without waiting a tick.
                cachedSeekPackets_.clear();
                cachedSeekPacketIndex_ = 0;
            }
        } else if (!cachedSeekPackets_.empty()) {
            cachedSeekPackets_.clear();
            cachedSeekPacketIndex_ = 0;
        }
        if (!fromCache && inputPump_) {
            fromPump = PopInputPumpPacket(playbackPacket_, result);
            if (fromPump && result == AVERROR(EAGAIN)) {
                // Queue is empty but the reader is alive. Returning lets the worker
                // service commands and publish snapshots instead of blocking here.
                const auto now = GetTickCount64();
                if (inputStarvedSinceMs_ == 0) inputStarvedSinceMs_ = now;
                if (!inputCachePaused_ && state_.load() == FFF3FPState::Playing &&
                    now - inputStarvedSinceMs_ >= 250) {
                    inputCachePaused_ = true;
                    if (audioRenderer_) audioRenderer_->SetPaused(true);
                    Emit(FFF3FPEvent::OperationCompleted,
                        "{\"operation\":\"buffering\",\"active\":true}");
                }
                Sleep(1);
                return false;
            }
        }
        if ((fromPump || fromCache) && result >= 0 && inputCachePaused_) {
            const auto watermark = inputResumeWatermarkBytes();
            const auto queued = inputPump_ ? inputPump_->QueuedBytes() : 0;
            const auto packetBytes = playbackPacket_->size > 0
                ? static_cast<std::uint64_t>(playbackPacket_->size) : 0;
            // A packet-sized burst is not a refill. Only release audio after the
            // queue is above the watermark; EOF and a stopped pump must not wedge
            // the resume path.
            if (!fromCache && queued + packetBytes < watermark && inputPump_ &&
                !inputPump_->EndOfStream() && inputPump_->Running()) {
                inputStarvedSinceMs_ = GetTickCount64();
            } else {
                inputCachePaused_ = false;
                inputStarvedSinceMs_ = 0;
                if (state_.load() == FFF3FPState::Playing)
                    ApplyAudioPlaybackPause(true);
                Emit(FFF3FPEvent::OperationCompleted,
                    "{\"operation\":\"buffering\",\"active\":false}");
            }
        }
        if (!fromPump && !fromCache) result = av_read_frame(format_, playbackPacket_);
        const auto readCost = (fromPump || fromCache) ? 0ll
            : To100ns(std::chrono::steady_clock::now() - demuxReadStart);
        demuxRead100ns_.fetch_add(readCost, std::memory_order_relaxed);
        if (readCost > TicksPerSecond / 4) ++snapshot_.slowReads;
        // If the packet pump could not be restarted after a seek (or its
        // allocation failed), playback falls back to direct demux reads. That
        // path has no queue watermark to refill against, so the first valid
        // packet is the recovery boundary for a renderer paused by an earlier
        // pump underrun. Keep the normal video/preroll gate in charge of the
        // actual renderer pause state.
        ResumeInputAfterDirectRead(!fromPump && !fromCache, result);
        if (result < 0) {
            av_packet_unref(playbackPacket_);
            if (result == AVERROR_INVALIDDATA) ++snapshot_.corruptPackets;
            if (growingInput_ && (result == AVERROR_EOF || result == AVERROR_INVALIDDATA ||
                result == AVERROR(EAGAIN) || result == AVERROR(EIO))) {
                if (result != AVERROR_EOF) ++snapshot_.readErrors;
                ++snapshot_.incompleteReads;
                inputReadBlocked_ = true;
                demuxEnded_ = true;
                PublishSnapshot();
                return false;
            }
            if (result != AVERROR_EOF) {
                ++snapshot_.readErrors;
                if (disc_ && result == AVERROR_INVALIDDATA && !disc_->Failed() && ++discInvalidPackets_ <= 32) {
                    return false;
                }
                Fail(FFFResult::FfmpegFailure, "Could not read media packets: " + FfmpegError(result), "demux");
                return false;
            }
            if (disc_ && !disc_->Ended()) {
                discDrained_ = true;
                HoldDisc();
                return false;
            }
            demuxEnded_ = true;
            if (!pendingVideoPackets_.empty()) return false;
            FlushAtEnd(); return false;
        }
        TrackPacketBitRate(playbackPacket_, format_);
        inputStarvedSinceMs_ = 0;
        progressWatchdog_.OnProgress(NowMs(),
            static_cast<std::uint64_t>(std::max(playbackPacket_->size, 0)));
        if ((playbackPacket_->flags & AV_PKT_FLAG_CORRUPT) != 0) ++snapshot_.corruptPackets;
        const auto packetIndex = playbackPacket_->stream_index;
        if (packetIndex < 0 || packetIndex >= static_cast<int>(format_->nb_streams)) {
            ++snapshot_.corruptPackets;
            av_packet_unref(playbackPacket_);
            return false;
        }
        // P2 forward/GOP cache: cloned packets are retained for the history side
        // (keyframe lookup and cache-range tests) while the live packet continues to
        // the decoder. Capacity is bounded and reset with the timeline generation.
        static const bool packetCacheEnabled = [] {
            wchar_t value[8] = {};
            const auto length = GetEnvironmentVariableW(L"FFF_IO_CACHE", value, 8);
            return !(length > 0 && value[0] == L'0');
        }();
        if (packetCacheEnabled && !fromCache)
            (void)packetCache_.Push(*playbackPacket_, packetIndex, snapshot_.timelineGeneration);
        if (packetIndex >= 0 && packetIndex < static_cast<int>(lastPacketDts_.size())) {
            const auto* stream = format_->streams[packetIndex];
            if (stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO ||
                stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                const auto dts = playbackPacket_->dts;
                auto& previous = lastPacketDts_[packetIndex];
                if ((dts == AV_NOPTS_VALUE && playbackPacket_->pts == AV_NOPTS_VALUE) ||
                    (dts != AV_NOPTS_VALUE && previous != AV_NOPTS_VALUE && dts < previous))
                    ++snapshot_.timestampAnomalies;
                if (dts != AV_NOPTS_VALUE) previous = dts;
            }
        }
        // Track the observed extent without treating it as the container's final duration.
        {
            const auto packetStreamIndex = playbackPacket_->stream_index;
            if (packetStreamIndex >= 0 &&
                packetStreamIndex < static_cast<std::int32_t>(format_->nb_streams)) {
                auto packetTimestamp = playbackPacket_->dts;
                if (packetTimestamp == AV_NOPTS_VALUE) packetTimestamp = playbackPacket_->pts;
                if (packetTimestamp != AV_NOPTS_VALUE) {
                    const auto* packetStream = format_->streams[packetStreamIndex];
                    auto extent = StreamTimestampPosition100ns(format_, packetStreamIndex,
                        packetTimestamp);
                    if (extent != AV_NOPTS_VALUE) {
                        if (playbackPacket_->duration > 0 && packetStream != nullptr) {
                            // 病态 duration 极值下 av_rescale_q 可能返回不可表示值，
                            // 饱和化避免有符号溢出（G.INT.OVERFLOW.001）。
                            extent = SaturatingAddInt64(extent, av_rescale_q(
                                playbackPacket_->duration, packetStream->time_base,
                                AVRational{1, static_cast<int>(TicksPerSecond)}));
                        }
                        demuxedExtent100ns_ = std::max(demuxedExtent100ns_, extent);
                        snapshot_.availableDuration100ns = demuxedExtent100ns_;
                        if (demuxedExtent100ns_ > snapshot_.duration100ns) {
                            snapshot_.duration100ns = demuxedExtent100ns_;
                            PublishSnapshot();
                        }
                    }
                }
            }
        }
        discInvalidPackets_ = 0;
        if (playbackPacket_->stream_index == videoStream_) {
            // The decoder can free an input slot while av_read_frame runs. New
            // packets must still follow the compressed packets already held here.
            if (!pendingVideoPackets_.empty() || videoSaturated()) {
                auto* retained = av_packet_clone(playbackPacket_);
                if (retained == nullptr) {
                    av_packet_unref(playbackPacket_);
                    Fail(FFFResult::NativeFailure, "Could not retain a bounded compressed video packet.", "decode");
                    return false;
                }
                pendingVideoPacketBytes_ += static_cast<std::size_t>(std::max(retained->size, 0));
                pendingVideoPackets_.push_back(retained);
            } else {
                DecodePacket(videoDecoder_, playbackPacket_, true, format_);
            }
        }
        else if (playbackPacket_->stream_index == audioStream_ && externalFormat_ == nullptr) {
            // IAMF bypasses the FFmpeg decoder entirely: the reference decoder owns the
            // substream mixing FFmpeg does not implement. Queue buffering stays the
            // same either way, so a saturated audio queue is handled identically.
            const auto decodeAudioPacket = [this]() {
                // Passthrough (armed or engaged) owns the packet first. A v2
                // module stream may still be open behind it for fallback, but
                // it must not consume a carrier the burst lane is packing.
                if (HandlePassthroughPacket(playbackPacket_)) return;
                // Licensed spatial module next: it owns the carrier and its
                // element/binaural rendering. The kernel only queues the PCM.
                if (HandleLicensedSpatialPacket(playbackPacket_)) return;
                if (iamfDecoder_ != nullptr) {
                    // PumpFile and Decode share handle_, the pcm_ scratch buffer and the
                    // byte cursor, so feeding a demuxer packet into the same pass in which
                    // the file pump is running corrupts the pump's access-unit framing --
                    // libiamf rejects an audio-frame OBU for a substream it already holds.
                    // The pump is therefore the sole owner whenever it can run; the
                    // compressed packet is dropped instead (FallBackFromIamf clears
                    // iamfDecoder_ and re-opens FFmpeg if the pump gives up). A session
                    // with no audio renderer has no pump at all, so there the packet path
                    // stays the only feeder.
                    if (audioRenderer_ != nullptr) return;
                    (void)DecodeIamfPacket(playbackPacket_);
                    return;
                }
                DecodePacket(audioDecoder_, playbackPacket_, false, format_);
            };
            if (keyframeSeekPending_) {
                // Match DecodeUntilSeekTarget: audio packets scanned before the
                // authoritative keyframe anchor belong to seek preroll. The
                // first real audio feed starts after PresentVideoFrame resets it.
            } else if (iamfDecoder_ != nullptr && audioRenderer_ != nullptr) {
                // The independent IAMF file pump owns these samples. Do not bank
                // duplicate demux carriers behind a full PCM queue.
            } else if (audioRenderer_ && (!pendingAudioPackets_.empty() ||
                audioDecoderOutputPending_ || !AudioNeedsData())) {
                auto* retained = av_packet_clone(playbackPacket_);
                if (retained == nullptr) {
                    av_packet_unref(playbackPacket_);
                    Fail(FFFResult::NativeFailure, "Could not retain a bounded compressed audio packet.", "audio-decode");
                    return false;
                }
                pendingAudioPacketBytes_ += static_cast<std::size_t>(std::max(retained->size, 0));
                pendingAudioPackets_.push_back(retained);
            } else {
                decodeAudioPacket();
            }
        }
        else if (auxStream_ >= 0 && playbackPacket_->stream_index == auxStream_) {
            // The auxiliary track is decoded on this worker, synchronously, and its
            // frames go to their own bounded queue. It never enters the base-layer
            // packet budget, bitrate counters or snapshot counters.
            auxPacketDispatched = true;
            DecodeAuxiliaryPacket(playbackPacket_);
        }
        if (disc_) disc_->DecodeSubtitle(playbackPacket_, format_);
        av_packet_unref(playbackPacket_);
        return true;
    };
    const int packetLimit = auxCatchUp ? MaximumAuxiliaryPacketsPerTick : 1;
    for (int dispatched = 0; dispatched < packetLimit; ++dispatched) {
        auxPacketDispatched = false;
        if (!dispatchOnePacket()) return;
        if (!auxCatchUp || !auxPacketDispatched) break;
    }
}

FFFResult PlayerSession::CompleteHardwareFallback(const char* failureMessage) noexcept {
    hardwareFallbackPending_ = false;
    auto reason = pendingHardwareFallbackReason_.empty()
        ? std::string("The GPU frame could not be transferred for presentation; playback continued with CPU decoding.")
        : std::move(pendingHardwareFallbackReason_);
    pendingHardwareFallbackReason_.clear();
    const auto result = FallbackToSoftwareVideoDecoder(reason.c_str());
    if (result != FFFResult::Success) Fail(result, failureMessage);
    return result;
}

// True when the container is the raw IAMF demuxer.
static bool IsIamfFormat(const AVFormatContext* format) noexcept {
    return format != nullptr && format->iformat != nullptr &&
        format->iformat->name != nullptr &&
        std::string_view(format->iformat->name).find("iamf") != std::string_view::npos;
}

bool PlayerSession::TryOpenIamfAudioDecoder() noexcept {
    if (!IsIamfFormat(format_)) {
        // A non-IAMF track must not inherit the previous track's IAMF facts or
        // normalisation trim.
        ClearSpatialIamfInfo();
        return false;
    }
    if (audioStream_ < 0 || audioStream_ >= static_cast<std::int32_t>(format_->nb_streams))
        return false;
    if (!IamfAudioDecoder::Available()) return false;

    auto decoder = std::make_unique<IamfAudioDecoder>();
    std::string error;
    // IAMF cannot be decoded packet-by-packet the way the rest of the pipeline
    // does it: FFmpeg's demuxer hands out one packet per *substream*, while
    // libiamf needs whole access units (every substream's OBUs together) and
    // rejects per-substream feeds. The reference decoder therefore drives the raw
    // OBU stream from the file itself; frames are pulled lazily by
    // PumpIamfAudio so a 328 MB fixture does not decode up front.
    if (!decoder->OpenFile(mediaPath_, error)) {
        // Not fatal. libiamf has genuine gaps (FLAC carriage is unimplemented and
        // some HOA layouts will not configure), so the track falls back to FFmpeg
        // instead of failing: a file that plays in stereo beats one that does not
        // play at all. Announced like the video-decoder fallback, because playback
        // continues and the user should know why it sounds flat.
        Emit(FFF3FPEvent::DeviceChanged,
            "{\"type\":\"audio\",\"iamf\":true,\"fallback\":true,\"reason\":\"" +
            EscapeJson(error) + "\"}");
        return false;
    }
    iamfDecoder_ = std::move(decoder);
    // Report the layout the content actually has, so diagnostics stop presenting
    // one substream's stereo pair as if it were the whole track.
    snapshot_.iamfActive = true;
    snapshot_.iamfChannels = iamfDecoder_->Channels();
    // Content layout, not the render target; see FFF3FPSnapshot::iamfContentChannels.
    snapshot_.iamfContentChannels = static_cast<std::uint32_t>(
        std::max(0, iamfDecoder_->ContentChannels()));
    snapshot_.iamfSoundSystem = iamfDecoder_->SoundSystem();
    RefreshSpatialIamfPresentations();
    UpdateSpatialIamfInfo();
    return true;
}

void PlayerSession::RefreshSpatialIamfPresentations() noexcept {
    std::vector<FFF3FPSpatialIamfPresentation> presentations;
    std::uint32_t desired = 0;
    bool hasDesired = false;
    {
        std::lock_guard lock(spatialIamfPresentationMutex_);
        desired = spatialIamfDesiredPresentation_;
        hasDesired = spatialIamfDesiredPresentationValid_;
    }
    if (iamfDecoder_ != nullptr) {
        if (hasDesired && desired != iamfDecoder_->ActivePresentationId()) {
            (void)iamfDecoder_->SetPresentation(desired);
        }
        const auto count = iamfDecoder_->PresentationCount();
        presentations.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            IamfPresentationInfo source;
            if (!iamfDecoder_->GetPresentationInfo(index, source)) continue;
            FFF3FPSpatialIamfPresentation item{};
            item.size = sizeof(item);
            item.version = FFF3FP_SPATIAL_RENDER_API_VERSION;
            item.id = source.id;
            item.elementCount = source.elementCount;
            item.active = source.active ? 1u : 0u;
            presentations.push_back(item);
        }
    }
    std::lock_guard lock(spatialIamfPresentationMutex_);
    spatialIamfPresentations_ = std::move(presentations);
    if (spatialIamfDesiredPresentationValid_ && !spatialIamfPresentations_.empty()) {
        const auto found = std::find_if(spatialIamfPresentations_.begin(),
            spatialIamfPresentations_.end(), [this](const auto& item) {
                return item.id == spatialIamfDesiredPresentation_;
            });
        if (found == spatialIamfPresentations_.end()) {
            spatialIamfDesiredPresentation_ = 0;
            spatialIamfDesiredPresentationValid_ = false;
        }
    }
}

void PlayerSession::UpdateSpatialIamfInfo() noexcept {
    FFF3FPSpatialIamfInfo info{};
    info.size = sizeof(info);
    info.version = 1;
    float target = 0.0f;
    {
        std::lock_guard lock(spatialIamfMutex_);
        target = spatialIamfNormalizationTarget_;
    }
    float gainDb = 0.0f;
    if (iamfDecoder_ != nullptr) {
        const auto& loudness = iamfDecoder_->Loudness();
        info.active = 1;
        info.mixPresentationId = loudness.mixPresentationId;
        info.subMixIndex = loudness.subMixIndex;
        info.contentChannels = static_cast<std::uint32_t>(
            std::max(0, iamfDecoder_->ContentChannels()));
        info.declaredLoudness = loudness.declared ? 1u : 0u;
        info.hasTruePeak = loudness.hasTruePeak ? 1u : 0u;
        info.integratedLkfs = loudness.integratedLkfs;
        info.digitalPeakDbfs = loudness.digitalPeakDbfs;
        info.truePeakDbfs = loudness.truePeakDbfs;
        info.loudnessRange = loudness.loudnessRange;
        // Only declared metadata can drive normalisation, and only when it is
        // physically plausible. Some authored test streams carry a placeholder
        // 0/1 LKFS entry; trimming the mix by that would be worse than leaving
        // it alone, so those are reported as declared but not applied.
        const bool plausible = loudness.declared &&
            loudness.integratedLkfs <= 0.5f && loudness.integratedLkfs >= -70.0f;
        if (plausible && target != 0.0f) {
            gainDb = std::clamp(target - loudness.integratedLkfs, -60.0f, 24.0f);
        }
    }
    info.normalizationTargetLkfs = target;
    info.normalizationGainDb = gainDb;
    {
        std::lock_guard lock(spatialIamfMutex_);
        spatialIamfInfo_ = info;
    }
    if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->SetNormalizationGainDb(gainDb);
}

void PlayerSession::ClearSpatialIamfInfo() noexcept {
    float target = 0.0f;
    {
        std::lock_guard lock(spatialIamfMutex_);
        target = spatialIamfNormalizationTarget_;
        spatialIamfInfo_ = {};
        spatialIamfInfo_.size = sizeof(spatialIamfInfo_);
        spatialIamfInfo_.version = 1;
        spatialIamfInfo_.normalizationTargetLkfs = target;
    }
    {
        std::lock_guard lock(spatialIamfPresentationMutex_);
        spatialIamfPresentations_.clear();
    }
    if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->SetNormalizationGainDb(0.0f);
}

// Pulls decoded IAMF frames into the renderer until the audio buffer is satisfied.
// Called from the same worker that feeds every other codec, so ordering against
// video and the playback clock is unchanged.
void PlayerSession::PumpIamfAudio() noexcept {
    if (iamfDecoder_ == nullptr) return;
    if (audioSourceDrained_ || audioDecoderDrained_) return;
    if (audioRenderer_ == nullptr) return;
    if (!AudioNeedsData()) return;
    // Respect the same buffer target the ordinary path uses; over-filling would
    // push audio ahead of the clock just as it would for any other codec.
    constexpr int MaxFramesPerPump = 1;
    std::vector<std::pair<AVFrame*, std::int64_t>> frames;
    // Per-element IAMF output. The reference decoder's tap hands us the
    // reconstructed Bed/Object/HOA elements before its own renderer, so 3FP can
    // render them through the same SpatialEngine used by every other input.
    // The tap is installed only for this pump; if the bridge cannot render a
    // frame (rate mismatch, object layout), the normal libiamf PCM stays in use.
    std::vector<std::pair<AVFrame*, std::int64_t>> renderedFrames;
    std::string renderError;
    const bool spatialBatch = EnsureSpatialAudioBridge(renderError);
    if (spatialBatch) {
        spatialAudioBridge_->BeginSpatialBatch();
        iamfDecoder_->SetSpatialFrameSink(
            [this, &renderedFrames](const FFFPlayer::Spatial::SpatialFrame& frame) {
                std::string error;
                AVFrame* output = spatialAudioBridge_->ProcessSpatialFrame(frame, error);
                if (output == nullptr) return;
                output->pts = frame.pts;
                renderedFrames.emplace_back(output, frame.pts);
            });
    } else {
        iamfDecoder_->SetSpatialFrameSink(nullptr);
    }
    bool atEnd = false;
    std::string error;
    if (!iamfDecoder_->PumpFile(MaxFramesPerPump, frames, atEnd, error)) {
        if (spatialBatch) spatialAudioBridge_->DiscardSpatialBatch();
        iamfDecoder_->SetSpatialFrameSink(nullptr);
        for (auto& entry : renderedFrames) av_frame_free(&entry.first);
        // Decoding can fail *after* the stream looked openable: libiamf reports
        // some unsupported carriages only once it reaches the audio frames.
        // Falling back keeps the track audible -- without it the file would go
        // silent, which is worse than the stereo it played before.
        for (auto& entry : frames) av_frame_free(&entry.first);
        FallBackFromIamf(error);
        return;
    }
    iamfDecoder_->SetSpatialFrameSink(nullptr);
    // Presentation loudness only exists after the first configure inside the
    // pump, so refresh it here -- the open path could only see zeros.
    RefreshSpatialIamfPresentations();
    UpdateSpatialIamfInfo();
    // The element tap is before libiamf's renderer/limiter delay, so it is not
    // guaranteed to produce one AVFrame per final PCM frame. Pair by timeline
    // interval instead of vector length. A bounded history also covers the common
    // case where the tap leads and the delayed final PCM arrives on a later pump.
    auto frameInterval = [](const AVFrame* frame) {
        std::pair<std::int64_t, std::int64_t> interval{AV_NOPTS_VALUE, AV_NOPTS_VALUE};
        if (frame == nullptr || frame->pts == AV_NOPTS_VALUE || frame->sample_rate <= 0 ||
            frame->nb_samples <= 0) return interval;
        interval.first = frame->pts;
        interval.second = frame->pts + av_rescale(
            frame->nb_samples, TicksPerSecond, frame->sample_rate);
        return interval;
    };
    auto overlaps = [](const std::pair<std::int64_t, std::int64_t>& left,
        const IamfRenderedInterval& right) {
        return left.first != AV_NOPTS_VALUE && right.begin100ns < left.second &&
            left.first < right.end100ns;
    };
    std::vector<std::pair<AVFrame*, std::int64_t>> selected;
    const bool renderedThisPump = !renderedFrames.empty();
    if (renderedThisPump) {
        for (auto& entry : renderedFrames) {
            selected.emplace_back(entry.first, entry.second);
            entry.first = nullptr;
            const auto interval = frameInterval(selected.back().first);
            if (interval.first != AV_NOPTS_VALUE && interval.second > interval.first) {
                iamfRenderedIntervals_.push_back({interval.first, interval.second,
                    iamfSpatialGeneration_});
            }
        }
        while (iamfRenderedIntervals_.size() > 256) iamfRenderedIntervals_.pop_front();
    }
    const auto makeAudioSegment = [](const AVFrame* source, const int firstSample,
        const int sampleCount) -> AVFrame* {
        if (source == nullptr || firstSample < 0 || sampleCount <= 0 ||
            firstSample + sampleCount > source->nb_samples || source->sample_rate <= 0)
            return nullptr;
        const auto sampleFormat = static_cast<AVSampleFormat>(source->format);
        const auto bytesPerSample = av_get_bytes_per_sample(sampleFormat);
        if (bytesPerSample <= 0 || source->ch_layout.nb_channels <= 0) return nullptr;
        auto* segment = av_frame_alloc();
        if (segment == nullptr) return nullptr;
        segment->format = source->format;
        segment->sample_rate = source->sample_rate;
        segment->nb_samples = sampleCount;
        segment->pts = source->pts == AV_NOPTS_VALUE ? AV_NOPTS_VALUE :
            source->pts + av_rescale(firstSample, TicksPerSecond, source->sample_rate);
        segment->best_effort_timestamp = segment->pts;
        if (av_channel_layout_copy(&segment->ch_layout, &source->ch_layout) < 0 ||
            av_frame_get_buffer(segment, 0) < 0) {
            av_frame_free(&segment);
            return nullptr;
        }
        const auto channels = source->ch_layout.nb_channels;
        const auto planar = av_sample_fmt_is_planar(sampleFormat) != 0;
        const auto bytes = static_cast<std::size_t>(sampleCount) *
            static_cast<std::size_t>(bytesPerSample);
        if (planar) {
            for (int channel = 0; channel < channels; ++channel) {
                if (source->extended_data == nullptr || source->extended_data[channel] == nullptr) {
                    av_frame_free(&segment);
                    return nullptr;
                }
                std::memcpy(segment->extended_data[channel],
                    source->extended_data[channel] +
                        static_cast<std::size_t>(firstSample) * bytesPerSample, bytes);
            }
        } else {
            if (source->extended_data == nullptr || source->extended_data[0] == nullptr) {
                av_frame_free(&segment);
                return nullptr;
            }
            const auto packedBytes = bytes * static_cast<std::size_t>(channels);
            std::memcpy(segment->extended_data[0], source->extended_data[0] +
                static_cast<std::size_t>(firstSample) * packedBytes, packedBytes);
        }
        return segment;
    };
    for (auto& entry : frames) {
        const auto interval = frameInterval(entry.first);
        if (interval.first == AV_NOPTS_VALUE) {
            selected.emplace_back(entry.first, entry.second);
            entry.first = nullptr;
            continue;
        }
        std::vector<std::pair<int, int>> coveredSamples;
        const auto rate = entry.first->sample_rate;
        const auto totalSamples = entry.first->nb_samples;
        const auto sampleAt = [&](const std::int64_t time, const enum AVRounding rounding) {
            if (time <= interval.first) return 0;
            if (time >= interval.second) return totalSamples;
            return static_cast<int>((std::clamp<std::int64_t>)(av_rescale_rnd(
                time - interval.first, rate, TicksPerSecond, rounding), 0, totalSamples));
        };
        for (const auto& rendered : iamfRenderedIntervals_) {
            if (rendered.generation != iamfSpatialGeneration_ || !overlaps(interval, rendered)) continue;
            const auto first = sampleAt((std::max)(interval.first, rendered.begin100ns), AV_ROUND_DOWN);
            const auto last = sampleAt((std::min)(interval.second, rendered.end100ns), AV_ROUND_UP);
            if (last > first) coveredSamples.emplace_back(first, last);
        }
        if (coveredSamples.empty()) {
            selected.emplace_back(entry.first, entry.second);
            entry.first = nullptr;
            continue;
        }
        // When the tap and final PCM arrive in the same pump, the bridge owns the
        // complete rendered block. Keep the final block whole only when it is not
        // covered; partial splitting is reserved for delayed final frames from a
        // previous pump, where the interval history is the only pairing signal.
        if (renderedThisPump) {
            av_frame_free(&entry.first);
            entry.first = nullptr;
            continue;
        }
        std::sort(coveredSamples.begin(), coveredSamples.end());
        std::vector<std::pair<int, int>> merged;
        for (const auto range : coveredSamples) {
            if (!merged.empty() && range.first <= merged.back().second)
                merged.back().second = (std::max)(merged.back().second, range.second);
            else
                merged.push_back(range);
        }
        std::vector<std::pair<AVFrame*, std::int64_t>> uncovered;
        int cursor = 0;
        bool segmentFailed = false;
        for (const auto range : merged) {
            if (range.first > cursor) {
                auto* segment = makeAudioSegment(entry.first, cursor, range.first - cursor);
                if (segment == nullptr) { segmentFailed = true; break; }
                uncovered.emplace_back(segment, segment->pts);
            }
            cursor = (std::max)(cursor, range.second);
        }
        if (!segmentFailed && cursor < totalSamples) {
            auto* segment = makeAudioSegment(entry.first, cursor, totalSamples - cursor);
            if (segment == nullptr) segmentFailed = true;
            else uncovered.emplace_back(segment, segment->pts);
        }
        if (segmentFailed) {
            for (auto& segment : uncovered) av_frame_free(&segment.first);
            selected.emplace_back(entry.first, entry.second);
        } else {
            av_frame_free(&entry.first);
            selected.insert(selected.end(), uncovered.begin(), uncovered.end());
        }
        entry.first = nullptr;
    }
    std::stable_sort(selected.begin(), selected.end(),
        [](const auto& left, const auto& right) { return left.second < right.second; });
    frames = std::move(selected);
    renderedFrames.clear();
    if (renderedThisPump) {
        iamfPcmFallback_ = false;
        spatialAudioBridge_->CommitSpatialBatch(programmeObserver_);
        PublishSpatialMeter();
    } else {
        if (spatialBatch) spatialAudioBridge_->DiscardSpatialBatch();
        // Empty pumps (including EOF) have no replacement audio. Preserve the
        // last committed scene until a real PCM batch takes over.
        if (!frames.empty()) {
            ClearFallbackSpatialScene();
            if (!iamfPcmFallback_) {
                iamfPcmFallback_ = true;
                Emit(FFF3FPEvent::DeviceChanged,
                    "{\"type\":\"audio\",\"iamf\":true,\"fallback\":true,\"fallbackTo\":\"libiamf-pcm\"}");
            }
        }
    }
    // The content layout only becomes known once libiamf has configured, which happens
    // inside this first PumpFile -- so TryOpenIamfAudioDecoder cannot publish it at open
    // time and the snapshot would carry 0 forever. Read it *after* the pump, on the one
    // thread that owns the decoder, and only until it is known.
    // Measured ordering that made this necessary: the old check ran before PumpFile and
    // saw 0, while the configure that follows sets 8 for a 7.1 file.
    if (snapshot_.iamfContentChannels == 0) {
        const auto contentChannels = iamfDecoder_->ContentChannels();
        if (contentChannels > 0) {
            snapshot_.iamfContentChannels = static_cast<std::uint32_t>(contentChannels);
            // GetSnapshot reads publishedSnapshot_, not snapshot_; without this
            // the field stayed zero until the next unrelated publish (and a
            // short file could finish before one happened).
            PublishSnapshot();
        }
    }
    // Publish the element table for the API side. The decoder owns the handles;
    // the cache is a plain copy guarded by spatialElementMutex_, so a host can
    // enumerate elements without touching libiamf from another thread.
    if (renderedThisPump) {
        std::lock_guard lock(spatialElementMutex_);
        spatialElementsCache_.clear();
        const auto count = iamfDecoder_->ElementCount();
        spatialElementsCache_.reserve(count);
        for (std::uint32_t index = 0; index < count; ++index) {
            IamfElementInfo element;
            if (iamfDecoder_->GetElementInfo(index, element))
                spatialElementsCache_.push_back(element);
        }
    }
    for (auto& entry : frames) {
        // The decoder numbers its frames in 100 ns units, but QueueAudioFrame reads a
        // frame's PTS in the *stream's* time base -- for the raw IAMF demuxer that is
        // 1/48000 -- and rescales it from there. Handing over 100 ns values unchanged
        // therefore multiplied every timestamp by sampleRate/1e7: a 4096-sample frame
        // advancing 0.085 s looked like it advanced 17.7 s. The renderer treats a jump
        // that large as an edit and synthesises silence to cover it, so a 1.02 s file
        // queued 207 s of PCM, and playback stalled while that was drained.
        //
        // Converting here keeps one convention for every codec: PTS in stream time base
        // on the AVFrame, position in 100 ns only after StreamTimestampPosition100ns.
        if (entry.first->pts != AV_NOPTS_VALUE && audioStream_ >= 0 &&
            audioStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
            entry.first->pts = av_rescale_q(entry.first->pts,
                AVRational{1, static_cast<int>(TicksPerSecond)},
                format_->streams[audioStream_]->time_base);
            entry.first->best_effort_timestamp = entry.first->pts;
        }
        QueueAudioFrame(entry.first, format_, audioStream_);
        av_frame_free(&entry.first);
    }
    if (!frames.empty()) iamfProducedAnyAudio_ = true;
    if (iamfDecoder_->ProducedAnyAudio()) iamfProducedAnyAudio_ = true;
    // A stream that ends without ever producing a frame is content libiamf
    // accepted at configure time but cannot actually render (measured on
    // conv_bedonly.iamf, a HOA fixture). Treat it like a hard failure so the track
    // falls back to FFmpeg instead of playing silence.
    if (atEnd && frames.empty()) {
        if (iamfProducedAnyAudio_) audioSourceDrained_ = true;
        else FallBackFromIamf("libiamf produced no audio from this IAMF stream.");
    }
}

// Gives up on the reference IAMF decoder and re-opens the track through FFmpeg.
// Used when libiamf fails on content it cannot handle (FLAC carriage, some HOA
// layouts); the alternative is silence.
void PlayerSession::FallBackFromIamf(const std::string& reason) noexcept {
    ReleaseIamfDecoder();
    ClearFallbackSpatialScene();
    Emit(FFF3FPEvent::DeviceChanged,
        "{\"type\":\"audio\",\"iamf\":true,\"fallback\":true,\"reason\":\"" +
        EscapeJson(reason) + "\"}");
    // Re-open the ordinary decoder for the same stream. The demuxer is untouched,
    // so packets already read stay valid; only the decode path changes.
    if (audioDecoder_ == nullptr && audioStream_ >= 0) {
        AVCodecContext* replacement = nullptr;
        if (OpenDecoder(format_, audioStream_, false, &replacement) == FFFResult::Success)
            audioDecoder_ = replacement;
    }
}

// Bytes read from the head of an IAMF stream to reach its descriptor OBUs. The
// descriptors (sequence header, codec configs, audio elements, mix
// presentations) always precede the first audio frame; libiamf's own reference
// tool uses 960*6*2*16 = 184320 for the same purpose, so that is a proven size.

void PlayerSession::ReleaseIamfDecoder() noexcept {
    iamfDecoder_.reset();
    snapshot_.iamfActive = false;
    iamfPcmFallback_ = false;
    iamfProducedAnyAudio_ = false;
    snapshot_.iamfChannels = 0;
    snapshot_.iamfContentChannels = 0;
    snapshot_.iamfSoundSystem = -1;
    iamfRenderedIntervals_.clear();
    ++iamfSpatialGeneration_;
    {
        std::lock_guard lock(spatialElementMutex_);
        spatialElementsCache_.clear();
    }
    ClearSpatialIamfInfo();
}

void PlayerSession::ReleaseLicensedSpatialDecoder() noexcept {
    licensedSpatialPending_ = false;
    licensedNativeFallbackActive_ = false;
    if (spatialInput_ != nullptr) spatialInput_->Close();
    spatialInput_.reset();
    if (licensedSpatial_ != nullptr) licensedSpatial_->Close();
    licensedSpatial_.reset();
    {
        std::lock_guard lock(licensedSceneMutex_);
        licensedSceneCache_ = {};
        licensedSceneValid_ = false;
    }
}

bool PlayerSession::TryOpenNativeLicensedDecode(std::string& error,
    const FFF3FPAudioModuleReason moduleReason) noexcept {
    error.clear();
    if (format_ == nullptr || audioStream_ < 0 ||
        audioStream_ >= static_cast<std::int32_t>(format_->nb_streams)) {
        error = "No audio stream is selected.";
        return false;
    }
    if (!FFFPlayer::Spatial::IsLicensedCodec(
            format_->streams[audioStream_]->codecpar->codec_id)) {
        return false;
    }
    // One carrier, one owner: drop the module route before the native decoder
    // starts, so a remaining module host can never receive the same packets.
    ReleaseLicensedSpatialDecoder();
    ClearFallbackSpatialScene();
    if (audioDecoder_ != nullptr) FreeDecoderContext(&audioDecoder_);
    licensedNativeFallbackActive_ = true;
    AVCodecContext* decoder = nullptr;
    if (OpenDecoder(format_, audioStream_, false, &decoder) != FFFResult::Success) {
        licensedNativeFallbackActive_ = false;
        error = "FFmpeg has no usable decoder for this licensed audio carrier.";
        return false;
    }
    audioDecoder_ = decoder;
    // The caller knows why the module route was unusable: a missing module and a
    // refused authorization are different stories for the host, and the old
    // hardcoded "module-unavailable" erased that distinction.
    ClearAudioNeedsModule();
    Emit(FFF3FPEvent::DeviceChanged,
        "{\"type\":\"audio\",\"licensed\":true,\"basicPath\":true,"
        "\"fallbackTo\":\"native-pcm\",\"moduleReason\":" +
        std::to_string(static_cast<std::uint32_t>(moduleReason)) + "}");
    UpdateAudioDiagnostics();
    // Clearing the gate must be visible without waiting for the next poll: the
    // host banner is driven by this snapshot field.
    PublishSnapshot();
    return true;
}

void PlayerSession::RefreshLicensedSpatialSceneCache() noexcept {
    FFF3FP_LSSceneInfo scene{};
    const bool valid = licensedSpatial_ != nullptr && licensedSpatial_->GetSceneInfo(scene);
    std::lock_guard lock(licensedSceneMutex_);
    licensedSceneCache_ = scene;
    licensedSceneValid_ = valid && scene.elementCount > 0;
}

namespace {
bool LicensedSpatialModulePathUtf8(const std::string& configuredPath,
    std::string& resolvedUtf8, std::string& error) noexcept {
    try {
        resolvedUtf8.clear();
        error.clear();
        std::wstring path;
        if (!configuredPath.empty()) {
            if (!FFFText::TryFromUtf8(configuredPath.c_str(), path) || path.empty()) {
                error = "The configured licensed spatial module path is not valid UTF-8.";
                return false;
            }
        } else {
            wchar_t environmentPath[32768]{};
            SetLastError(ERROR_SUCCESS);
            const auto length = GetEnvironmentVariableW(
                L"FFF3FP_LICENSED_SPATIAL_MODULE", environmentPath,
                static_cast<DWORD>(std::size(environmentPath)));
            const auto envError = GetLastError();
            if (length > 0 && length < std::size(environmentPath)) {
                path.assign(environmentPath, length);
            } else if (length > 0 || envError != ERROR_ENVVAR_NOT_FOUND) {
                error = "FFF3FP_LICENSED_SPATIAL_MODULE is set to an invalid path.";
                return false;
            } else {
                // The default module lives beside the player binary.
                wchar_t modulePath[32768]{};
                const auto moduleLength = GetModuleFileNameW(nullptr, modulePath,
                    static_cast<DWORD>(std::size(modulePath)));
                if (moduleLength == 0 || moduleLength >= std::size(modulePath)) {
                    error = "The player directory could not be resolved for the spatial module.";
                    return false;
                }
                path.assign(modulePath, moduleLength);
                const auto slash = path.find_last_of(L"\\/");
                if (slash == std::wstring::npos) {
                    error = "The player directory could not be resolved for the spatial module.";
                    return false;
                }
                path.resize(slash + 1);
                path += L"FFF.Player.LicensedSpatial.dll";
            }
        }

        const auto required = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
        if (required == 0) {
            error = "The licensed spatial module path could not be resolved.";
            return false;
        }
        std::wstring absolute(required, L'\0');
        const auto written = GetFullPathNameW(path.c_str(), required,
            absolute.data(), nullptr);
        if (written == 0 || written >= required) {
            error = "The licensed spatial module path could not be resolved.";
            return false;
        }
        absolute.resize(written);
        const auto attributes = GetFileAttributesW(absolute.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            error = "The configured licensed spatial module file does not exist.";
            return false;
        }
        const auto utf8Length = WideCharToMultiByte(CP_UTF8, 0, absolute.c_str(),
            static_cast<int>(absolute.size()), nullptr, 0, nullptr, nullptr);
        if (utf8Length <= 0) {
            error = "The licensed spatial module path could not be encoded as UTF-8.";
            return false;
        }
        resolvedUtf8.resize(static_cast<std::size_t>(utf8Length));
        if (WideCharToMultiByte(CP_UTF8, 0, absolute.c_str(),
                static_cast<int>(absolute.size()), resolvedUtf8.data(), utf8Length,
                nullptr, nullptr) != utf8Length) {
            resolvedUtf8.clear();
            error = "The licensed spatial module path could not be encoded as UTF-8.";
            return false;
        }
        return true;
    } catch (...) {
        resolvedUtf8.clear();
        error = "The licensed spatial module path could not be resolved.";
        return false;
    }
}
} // namespace

void PlayerSession::OpenPendingLicensedSpatialAudioDecoder() noexcept {
    if (!licensedSpatialPending_) return;
    // The endpoint negotiation is the contract: opening a v2/v1 stream before
    // audioRenderer_ exists would pin a guessed stereo/48k target that the real
    // HDMI/AVR endpoint will not match. Keep the track pending until a renderer
    // has published its negotiated format.
    if (audioRenderer_ == nullptr) return;
    licensedSpatialPending_ = false;
    if (audioStream_ >= 0 && TryOpenLicensedSpatialAudioDecoder()) {
        // Module-owned streams keep the FFmpeg decoder closed; the basic path
        // leaves its own decoder open for the carrier.
        if (!licensedNativeFallbackActive_) audioDecoder_ = nullptr;
    } else if (audioStream_ >= 0) {
        // The module and FFmpeg both failed; TryOpen... already published the
        // reason. Stop the track instead of leaving it selected with no owner.
        const auto moduleReason = snapshot_.audioModuleReason == 0
            ? FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_OPEN_FAILED
            : static_cast<FFF3FPAudioModuleReason>(snapshot_.audioModuleReason);
        BlockLicensedAudioTrack(moduleReason,
            "The authorized spatial module and the FFmpeg basic path both failed on this track.");
    }
    snapshot_.selectedAudioStream = audioStream_;
}

bool PlayerSession::EnsureLicensedSpatialModule(const std::int32_t codecId,
    const bool preferV1, std::string& error, FFF3FPAudioModuleReason& reason) noexcept {
    reason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE;
    error.clear();
    if (spatialInput_ != nullptr && spatialInput_->HasStream()) return true;
    if (licensedSpatial_ != nullptr && licensedSpatial_->HasStream()) return true;

    // A loaded module that already authorizes this codec is reused. Anything
    // loaded but unauthorized is closed first so the other contract gets a
    // clean chance: a v2 module may expose no v1 table, and a v1 module may
    // authorize a wider family than its v2 table does.
    if (spatialInput_ != nullptr && spatialInput_->Loaded()) {
        if (!preferV1 && spatialInput_->IsAuthorized(codecId)) return true;
        spatialInput_->Close();
        spatialInput_.reset();
    }
    if (licensedSpatial_ != nullptr && licensedSpatial_->Loaded()) {
        if (licensedSpatial_->IsAuthorized(codecId)) return true;
        licensedSpatial_->Close();
        licensedSpatial_.reset();
    }

    std::string modulePath;
    {
        std::lock_guard lock(licensedSpatialPathMutex_);
        modulePath = licensedSpatialModulePath_;
    }
    std::string resolvedPath;
    if (!LicensedSpatialModulePathUtf8(modulePath, resolvedPath, error)) {
        reason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NOT_INSTALLED;
        if (error.empty())
            error = "This track needs an authorized spatial module, but no module is installed.";
        return false;
    }
    modulePath = std::move(resolvedPath);

    bool installedButRefused = false;
    // v2 is the default: the module decodes the carrier into elements and 3FP
    // owns every render step. `preferV1` is only used after a v2 stream has
    // already failed mid-track.
    if (!preferV1) {
        auto inputHost = std::make_unique<FFFPlayer::Spatial::SpatialInputHost>();
        std::string inputError;
        if (inputHost->Open(modulePath, inputError)) {
            if (inputHost->IsAuthorized(codecId)) {
                spatialInput_ = std::move(inputHost);
                return true;
            }
            installedButRefused = true;
        } else if (!inputError.empty()) {
            error = inputError;
        }
    }

    // v1 fallback: module renders and hands back finished PCM. It is still a
    // module route, so a failure here is a locksmith problem, never a reason to
    // let CodecRouter/OpenDecoder touch the carrier.
    auto pcmHost = std::make_unique<FFFPlayer::Spatial::LicensedSpatialHost>();
    std::string pcmError;
    if (pcmHost->Open(modulePath, pcmError)) {
        if (pcmHost->IsAuthorized(codecId)) {
            licensedSpatial_ = std::move(pcmHost);
            return true;
        }
        installedButRefused = true;
    } else if (!pcmError.empty()) {
        error = pcmError;
    }

    reason = installedButRefused
        ? FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NOT_AUTHORIZED
        : FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_OPEN_FAILED;
    if (error.empty()) {
        error = installedButRefused
            ? "The spatial module is present but is not authorized for this track."
            : "The spatial module could not be loaded.";
    }
    return false;
}

void PlayerSession::MarkAudioNeedsModule(const FFF3FPAudioModuleReason reason,
    std::string message) noexcept {
    snapshot_.audioNeedsModule = 1;
    snapshot_.audioModuleReason = static_cast<std::uint32_t>(reason);
    UpdateAudioDiagnostics();
    PublishSnapshot();
    if (audioModuleNoticeEmitted_) return;
    audioModuleNoticeEmitted_ = true;
    if (message.empty()) message = "The selected audio track needs an authorized spatial module.";
    Emit(FFF3FPEvent::DeviceChanged,
        std::string("{\"type\":\"audio\",\"needsModule\":true,\"reason\":\"") +
        EscapeJson(message) + "\",\"moduleReason\":" + std::to_string(static_cast<std::uint32_t>(reason)) +
        ",\"codecId\":" + std::to_string(licensedModuleCodecId_) + "}");
    ReportError(FFFResult::NotSupported, std::move(message), "audio-module");
}

void PlayerSession::ClearAudioNeedsModule() noexcept {
    snapshot_.audioNeedsModule = 0;
    snapshot_.audioModuleReason = static_cast<std::uint32_t>(
        FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE);
    audioModuleNoticeEmitted_ = false;
}

void PlayerSession::BlockLicensedAudioTrack(const FFF3FPAudioModuleReason reason,
    std::string message) noexcept {
    try {
        const auto failedStream = audioStream_;
        const auto position = std::max<std::int64_t>(0, snapshot_.position100ns);
        if (audioDecoder_ != nullptr) FreeDecoderContext(&audioDecoder_);
        ReleaseIamfDecoder();
        ReleasePassthroughTrack();
        ReleaseLicensedSpatialDecoder();
        if (audioDecodeFrame_ != nullptr) av_frame_unref(audioDecodeFrame_);
        audioStream_ = -1;
        snapshot_.selectedAudioStream = -1;
        internalAudioFailurePending_ = false;
        internalAudioFailureResult_ = FFFResult::Success;
        internalAudioDecodeErrorCount_ = 0;
        ClearPacketQueue(pendingAudioPackets_, pendingAudioPacketBytes_);
        if (audioRenderer_) {
            ResetTempo(position);
            audioRenderer_->Reset(position);
        }
        ResetClock(position);
        MarkAudioNeedsModule(reason, std::move(message));
        Emit(FFF3FPEvent::OperationCompleted,
            "{\"operation\":\"disable-licensed-audio\",\"stream\":" +
            std::to_string(failedStream) + "}");
    } catch (...) {
        MarkAudioNeedsModule(reason, "The licensed audio track could not be stopped cleanly.");
    }
}

bool PlayerSession::TryOpenLicensedSpatialAudioDecoder(const bool preferV1) noexcept {
    if (format_ == nullptr || audioStream_ < 0 ||
        audioStream_ >= static_cast<std::int32_t>(format_->nb_streams)) return false;
    const auto decision = FFFPlayer::Spatial::ClassifyCodec(
        format_->streams[audioStream_]->codecpar->codec_id);
    if (decision.route != FFFPlayer::Spatial::CodecRoute::Licensed &&
        decision.route != FFFPlayer::Spatial::CodecRoute::Passthrough) return false;
    if (licensedSpatial_ != nullptr && licensedSpatial_->HasStream()) return true;
    if (spatialInput_ != nullptr && spatialInput_->HasStream()) return true;
    // The basic FF path already owns this carrier; do not reopen it.
    if (licensedNativeFallbackActive_ && audioDecoder_ != nullptr) return true;

    // This call attempts the authorized module first. A successful module open
    // leaves the flag false and owns the carrier; the basic FF path at the end
    // sets it when the module route is unavailable or failed.
    licensedNativeFallbackActive_ = false;
    const auto codecId = static_cast<std::int32_t>(
        format_->streams[audioStream_]->codecpar->codec_id);
    licensedModuleCodecId_ = codecId;
    std::string error;
    auto reason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE;
    const bool moduleReady = EnsureLicensedSpatialModule(codecId, preferV1, error, reason);

    const auto* stream = format_->streams[audioStream_];
    const auto* parameters = stream->codecpar;
    std::uint32_t targetChannels = 2;
    std::uint32_t targetRate = static_cast<std::uint32_t>(std::max(0, parameters->sample_rate));
    if (audioRenderer_ != nullptr) {
        targetChannels = audioRenderer_->OutputChannels();
        targetRate = audioRenderer_->OutputSampleRate();
    }
    if (targetChannels == 0) targetChannels = 2;
    if (targetRate == 0) targetRate = 48000;

    if (moduleReady) {
        // v2 first: the module decodes the carrier into elements and 3FP renders
        // them through the same SpatialEngine as every open input.
        if (spatialInput_ != nullptr && spatialInput_->Loaded()) {
            FFF3FP_SIOpenDesc inputDesc{};
            inputDesc.size = sizeof(inputDesc);
            inputDesc.version = FFF3FP_SI_API_VERSION;
            inputDesc.codecId = codecId;
            inputDesc.sourceSampleRate = static_cast<std::uint32_t>(
                std::max(0, parameters->sample_rate));
            inputDesc.sourceChannels = static_cast<std::uint32_t>(
                std::max(0, parameters->ch_layout.nb_channels));
            inputDesc.sourceLayout = static_cast<std::uint32_t>(
                FFFPlayer::Spatial::LayoutForChannels(inputDesc.sourceChannels));
            inputDesc.outputSampleRate = targetRate;
            inputDesc.outputChannels = targetChannels;
            inputDesc.outputLayout = static_cast<std::uint32_t>(
                FFFPlayer::Spatial::LayoutForChannels(targetChannels));
            inputDesc.headphone = targetChannels == 2 ? 1u : 0u;
            inputDesc.extradata = parameters->extradata;
            inputDesc.extradataSize = static_cast<std::uint32_t>(
                std::max(0, parameters->extradata_size));
            std::string inputError;
            if (spatialInput_->OpenStream(inputDesc, inputError)) {
                licensedSpatial_.reset();
                ClearAudioNeedsModule();
                RefreshLicensedSpatialSceneCache();
                std::uint32_t capabilities = 0;
                std::uint32_t latencyFrames = 0;
                spatialInput_->GetCapabilities(capabilities);
                spatialInput_->GetLatency(latencyFrames);
                Emit(FFF3FPEvent::DeviceChanged,
                    "{\"type\":\"audio\",\"spatial\":true,\"licensed\":true,\"inputV2\":true,\"module\":\"" +
                    EscapeJson(spatialInput_->Name()) + "\",\"codec\":\"" +
                    EscapeJson(decision.family) + "\",\"capabilities\":" +
                    std::to_string(capabilities) + ",\"latencyFrames\":" +
                    std::to_string(latencyFrames) + "}");
                return true;
            }
            error = inputError.empty()
                ? "The spatial module could not open this track." : inputError;
            reason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_OPEN_FAILED;
            spatialInput_->Close();
            spatialInput_.reset();
        }

        // v1: module renders and hands back finished PCM. Reuse anything the
        // probe already loaded; otherwise load it now (the v2 stream may have
        // refused this particular track).
        if (licensedSpatial_ == nullptr || !licensedSpatial_->Loaded()) {
            std::string configuredPath;
            {
                std::lock_guard lock(licensedSpatialPathMutex_);
                configuredPath = licensedSpatialModulePath_;
            }
            std::string resolvedPath;
            std::string pcmError;
            auto host = std::make_unique<FFFPlayer::Spatial::LicensedSpatialHost>();
            if (!LicensedSpatialModulePathUtf8(configuredPath, resolvedPath, pcmError)) {
                error = pcmError.empty()
                    ? "The licensed spatial module path could not be resolved." : pcmError;
                reason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NOT_INSTALLED;
            } else if (!host->Open(resolvedPath, pcmError)) {
                error = pcmError.empty() ? "The spatial module could not be loaded." : pcmError;
                reason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_OPEN_FAILED;
            } else {
                licensedSpatial_ = std::move(host);
            }
        }
        if (licensedSpatial_ != nullptr) {
            if (!licensedSpatial_->IsAuthorized(codecId)) {
                error = std::string(
                    "The spatial module is present but is not authorized for ") +
                    decision.family + ".";
                reason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NOT_AUTHORIZED;
            } else {
                std::uint32_t route = targetChannels == 2
                    ? FFF3FP_LS_ROUTE_PCM_BINAURAL : FFF3FP_LS_ROUTE_PCM_BED;
                FFF3FP_LSStreamDesc desc{};
                desc.size = sizeof(desc);
                desc.version = FFF3FP_LS_API_VERSION;
                desc.codecId = codecId;
                desc.sampleRate = static_cast<std::uint32_t>(
                    std::max(0, parameters->sample_rate));
                desc.sourceChannels = static_cast<std::uint32_t>(
                    std::max(0, parameters->ch_layout.nb_channels));
                desc.targetChannels = targetChannels;
                desc.targetSampleRate = targetRate;
                desc.route = route;
                desc.extradata = parameters->extradata;
                desc.extradataSize = static_cast<std::uint32_t>(
                    std::max(0, parameters->extradata_size));
                if (licensedSpatial_->OpenStream(desc, error)) {
                    spatialInput_.reset();
                    ClearAudioNeedsModule();
                    RefreshLicensedSpatialSceneCache();
                    Emit(FFF3FPEvent::DeviceChanged,
                        "{\"type\":\"audio\",\"spatial\":true,\"licensed\":true,\"module\":\"" +
                        EscapeJson(licensedSpatial_->Name()) + "\",\"codec\":\"" +
                        EscapeJson(decision.family) + "\"}");
                    return true;
                }
                if (error.empty())
                    error = "The spatial module could not open this track.";
                reason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_OPEN_FAILED;
            }
        }
    }

    // Basic FF path: the module is the authorized route, not the only route.
    // Missing, refused, and failed module openings all fall through here; the
    // carrier stops only when FFmpeg cannot decode it either.
    std::string nativeError;
    if (TryOpenNativeLicensedDecode(nativeError, reason)) return true;

    if (reason == FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE)
        reason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_OPEN_FAILED;
    if (error.empty())
        error = "This track needs an authorized spatial module, but no module route is available.";
    error += " FFmpeg could not decode this carrier either: " + nativeError;
    MarkAudioNeedsModule(reason, std::move(error));
    return false;
}

bool PlayerSession::FallBackFromSpatialInput(const std::string& reason) noexcept {
    if (spatialInput_ != nullptr) {
        spatialInput_->Close();
        spatialInput_.reset();
    }
    Emit(FFF3FPEvent::DeviceChanged,
        "{\"type\":\"audio\",\"spatial\":true,\"fallback\":true,\"reason\":\"" +
        EscapeJson(reason) + "\"}");
    if (!TryOpenLicensedSpatialAudioDecoder(true)) {
        const auto moduleReason = snapshot_.audioModuleReason == 0
            ? FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_OPEN_FAILED
            : static_cast<FFF3FPAudioModuleReason>(snapshot_.audioModuleReason);
        BlockLicensedAudioTrack(moduleReason,
            "The spatial module failed on this track; neither its finished-PCM "
            "fallback nor FFmpeg could take over.");
        return false;
    }
    return true;
}

bool PlayerSession::PumpLicensedSpatialOutput() noexcept {
    if (spatialInput_ == nullptr || !spatialInput_->HasStream()) {
        moduleAudioOutputPending_ = false;
        return false;
    }
    if (!moduleAudioOutputPending_) return false;

    // ReadFrame returns one borrowed frame. Keep this to one call per worker
    // pump so a module with a long output queue cannot monopolize the worker.
    FFFPlayer::Spatial::SpatialFrame spatialFrame;
    bool needMore = false;
    bool endOfStream = false;
    std::string error;
    if (!spatialInput_->ReadFrame(spatialFrame, needMore, endOfStream, error)) {
        if (endOfStream) {
            moduleAudioOutputPending_ = false;
            audioSourceDrained_ = true;
            return true;
        }
        if (needMore) {
            // After EOS has been sent, keep polling one frame per worker tick
            // until the module reports END_OF_STREAM. Before EOS, the next AU
            // is what can release a delayed frame, so let the caller continue.
            if (moduleAudioDrainSent_) return true;
            moduleAudioOutputPending_ = false;
            return false;
        }
        moduleAudioOutputPending_ = false;
        moduleAudioDrainSent_ = false;
        audioSourceDrained_ = false;
        ++snapshot_.decodeErrors;
        FallBackFromSpatialInput(error.empty()
            ? "The spatial input module failed to return a frame."
            : error);
        return true;
    }

    // A successful (even empty) result consumes this pump's single read slot.
    // Keep output pending so the next worker tick resumes the module queue.
    moduleAudioOutputPending_ = true;
    if (spatialFrame.frames == 0 || spatialFrame.elements.empty()) return true;

    // The module owns the element decode; the kernel owns the render. Publish
    // that ownership so GetSpatialScene() reports ModuleLicensed instead of
    // falling back to KernelNative for v2 input.
    spatialFrame.route = spatialFrame.preSpatialized != FFFPlayer::Spatial::PreSpatializedMode::None
        ? FFFPlayer::Spatial::Route::ModulePreSpatialized
        : FFFPlayer::Spatial::Route::ModuleInput;
    if (!EnsureSpatialAudioBridge(error)) {
        moduleAudioOutputPending_ = false;
        moduleAudioDrainSent_ = false;
        audioSourceDrained_ = false;
        ++snapshot_.decodeErrors;
        FallBackFromSpatialInput(error.empty()
            ? "The spatial renderer could not be configured."
            : error);
        return true;
    }
    AVFrame* rendered = spatialAudioBridge_->ProcessSpatialFrame(
        spatialFrame, error, programmeObserver_);
    PublishSpatialMeter();
    if (rendered == nullptr) {
        moduleAudioOutputPending_ = false;
        moduleAudioDrainSent_ = false;
        audioSourceDrained_ = false;
        ++snapshot_.decodeErrors;
        FallBackFromSpatialInput(error.empty()
            ? "The spatial renderer failed."
            : error);
        return true;
    }
    // The SpatialInput ABI uses an absolute 100 ns position; zero is a valid
    // timestamp for the first frame, so do not treat it as an absent-value flag.
    const auto position = spatialFrame.pts;
    if (position != AV_NOPTS_VALUE && audioStream_ >= 0 &&
        audioStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
        rendered->pts = av_rescale_q(position,
            AVRational{1, static_cast<int>(TicksPerSecond)},
            format_->streams[audioStream_]->time_base);
        rendered->best_effort_timestamp = rendered->pts;
    }
    QueueAudioFrame(rendered, format_, audioStream_);
    av_frame_free(&rendered);
    return true;
}

bool PlayerSession::HandleLicensedSpatialPacket(AVPacket* const packet) noexcept {
    if (spatialInput_ != nullptr && spatialInput_->HasStream()) {
        std::string error;
        if (packet == nullptr) {
            if (moduleAudioDrainSent_ || audioSourceDrained_) return true;
            // SpatialInput v2 defines this as the decoder drain operation. Its
            // returned frames are pulled by PumpLicensedSpatialOutput.
            if (!spatialInput_->PushPacket(nullptr, 0, AV_NOPTS_VALUE, 0, error)) {
                moduleAudioOutputPending_ = false;
                moduleAudioDrainSent_ = false;
                audioSourceDrained_ = false;
                ++snapshot_.decodeErrors;
                FallBackFromSpatialInput(error.empty()
                    ? "The spatial input module failed to drain."
                    : error);
                return true;
            }
            moduleAudioDrainSent_ = true;
            moduleAudioOutputPending_ = true;
            return true;
        }
        if (packet->size <= 0) return true;
        auto position = AV_NOPTS_VALUE;
        const auto timestamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
        if (timestamp != AV_NOPTS_VALUE)
            position = StreamTimestampPosition100ns(format_, audioStream_, timestamp);
        if (!spatialInput_->PushPacket(packet->data, static_cast<std::uint32_t>(packet->size),
                position, 0, error)) {
            moduleAudioOutputPending_ = false;
            moduleAudioDrainSent_ = false;
            audioSourceDrained_ = false;
            ++snapshot_.decodeErrors;
            // The module's element contract failed mid-track. The same carrier
            // still has a v1 finished-PCM contract, then the basic FF path;
            // only both failing locks the track.
            if (FallBackFromSpatialInput(error.empty()
                ? "The spatial input module failed to decode."
                : error))
                (void)ReplayAudioAccessUnitAfterFallback(packet);
            return true;
        }
        moduleAudioOutputPending_ = true;
        return true;
    }

    if (licensedSpatial_ == nullptr || !licensedSpatial_->HasStream()) return false;
    const bool draining = packet == nullptr;
    if (packet != nullptr && packet->size <= 0) return true;
    if (draining && audioSourceDrained_) return true;
    auto position = AV_NOPTS_VALUE;
    if (packet != nullptr) {
        const auto timestamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
        if (timestamp != AV_NOPTS_VALUE)
            position = StreamTimestampPosition100ns(format_, audioStream_, timestamp);
    }
    FFFPlayer::Spatial::LicensedPcm pcm;
    std::string error;
    if (!licensedSpatial_->Decode(draining ? nullptr : packet->data,
            draining ? 0u : static_cast<std::uint32_t>(packet->size),
            position, pcm, error)) {
        moduleAudioOutputPending_ = false;
        moduleAudioDrainSent_ = false;
        audioSourceDrained_ = false;
        ++snapshot_.decodeErrors;
        HandleInternalAudioDecodeFailure(FFFResult::FfmpegFailure,
            error.empty() ? "The licensed spatial module failed to decode." : error,
            FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_DECODE_FAILED);
        return true;
    }
    // The v1 contract has no separate output-pull API or explicit drained
    // marker. Honor its single null-input drain result, then consider the source
    // drained; do not invent repeated-null semantics here.
    if (draining) audioSourceDrained_ = true;
    if (pcm.frames == 0 || pcm.interleaved.empty()) return true;

    auto* frame = av_frame_alloc();
    if (frame == nullptr) {
        Fail(FFFResult::NativeFailure,
            "Could not allocate a finished-PCM frame from the licensed module.",
            "licensed-spatial");
        return true;
    }
    frame->format = AV_SAMPLE_FMT_FLT;
    frame->sample_rate = static_cast<int>(pcm.sampleRate);
    frame->nb_samples = static_cast<int>(pcm.frames);
    av_channel_layout_default(&frame->ch_layout, static_cast<int>(pcm.channels));
    if (av_frame_get_buffer(frame, 0) < 0) {
        av_frame_free(&frame);
        Fail(FFFResult::NativeFailure,
            "Could not allocate finished-PCM storage from the licensed module.",
            "licensed-spatial");
        return true;
    }
    const auto bytes = pcm.interleaved.size() * sizeof(float);
    std::memcpy(frame->data[0], pcm.interleaved.data(), bytes);
    // The v1 finished-PCM contract historically uses zero as "no explicit
    // frame position"; retain its packet anchor fallback.
    const auto framePosition = pcm.position100ns != 0 ? pcm.position100ns : position;
    if (framePosition != AV_NOPTS_VALUE && audioStream_ >= 0 &&
        audioStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
        frame->pts = av_rescale_q(framePosition,
            AVRational{1, static_cast<int>(TicksPerSecond)},
            format_->streams[audioStream_]->time_base);
        frame->best_effort_timestamp = frame->pts;
    }
    // Mark the handoff so a future renderer stage can refuse to spatialize a
    // module's finished binaural/bed PCM a second time.
    av_dict_set(&frame->metadata, "FFF3FP_SPATIAL_PROCESSED", "1", 0);
    QueueAudioFrame(frame, format_, audioStream_);
    av_frame_free(&frame);
    return true;
}

bool PlayerSession::ReplayAudioAccessUnitAfterFallback(AVPacket* const packet) noexcept {
    if (packet == nullptr || packet->size <= 0 || audioStream_ < 0 || format_ == nullptr) return false;
    // The caller already rebuilt the owner. Prefer newly opened module routes
    // without recursively invoking their fallback handler; the native decoder is
    // used only when fallback selected the basic path.
    if (spatialInput_ != nullptr && spatialInput_->HasStream()) {
        auto position = AV_NOPTS_VALUE;
        const auto timestamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
        if (timestamp != AV_NOPTS_VALUE)
            position = StreamTimestampPosition100ns(format_, audioStream_, timestamp);
        std::string error;
        if (!spatialInput_->PushPacket(packet->data, static_cast<std::uint32_t>(packet->size),
                position, 0, error)) {
            moduleAudioOutputPending_ = false;
            moduleAudioDrainSent_ = false;
            audioSourceDrained_ = false;
            ++snapshot_.decodeErrors;
            if (!FallBackFromSpatialInput(error.empty()
                    ? "The replacement spatial input module failed on the current access unit."
                    : error)) return false;
            return ReplayAudioAccessUnitAfterFallback(packet);
        }
        moduleAudioOutputPending_ = true;
        return true;
    }
    if (licensedSpatial_ != nullptr && licensedSpatial_->HasStream()) {
        moduleAudioOutputPending_ = false;
        moduleAudioDrainSent_ = false;
        audioSourceDrained_ = false;
        return HandleLicensedSpatialPacket(packet);
    }
    if (audioDecoder_ == nullptr) return false;
    const auto result = DecodePacket(audioDecoder_, packet, false, format_);
    if (result != FFFResult::Success && state_.load() != FFF3FPState::Failed)
        Fail(result, "Could not replay the current audio access unit after route fallback.", "audio-decode");
    return result == FFFResult::Success;
}

FFFResult PlayerSession::DecodeIamfPacket(AVPacket* packet) noexcept {
    if (iamfDecoder_ == nullptr) return FFFResult::InvalidState;
    if (packet == nullptr || packet->size <= 0) return FFFResult::Success;
    // The packet's position drives the frame timestamps, so seek anchoring and
    // gap repair behave exactly as they do for every other codec.
    auto position = AV_NOPTS_VALUE;
    if (packet->pts != AV_NOPTS_VALUE)
        position = StreamTimestampPosition100ns(format_, audioStream_, packet->pts);

    std::string error;
    const auto ok = iamfDecoder_->Decode(packet->data, static_cast<std::size_t>(packet->size),
        position, [this](AVFrame* decoded) {
            // The reference decoder stamps PTS in 100 ns ticks while QueueAudioFrame
            // rescales by the stream time base, so an un-converted value is read as
            // if 1e-7 s were 1/48000 s: a 1024-sample frame's 213333 becomes 4.44 s
            // (~208x), and the renderer treats the jump as an edit and synthesises
            // silence to cover it. Same conversion, same convention as the file pump.
            if (decoded->pts != AV_NOPTS_VALUE && audioStream_ >= 0 &&
                audioStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
                decoded->pts = av_rescale_q(decoded->pts,
                    AVRational{1, static_cast<int>(TicksPerSecond)},
                    format_->streams[audioStream_]->time_base);
                decoded->best_effort_timestamp = decoded->pts;
            }
            QueueAudioFrame(decoded, format_, audioStream_);
        },
        error);
    if (!ok) {
        // A single bad access unit must not take audio down: report and continue,
        // mirroring how the ordinary path treats recoverable decode errors.
        ++internalAudioDecodeErrorCount_;
        if (error.empty()) return FFFResult::FfmpegFailure;
        Emit(FFF3FPEvent::Error, "{\"type\":\"audio\",\"iamf\":true,\"reason\":\"" +
            EscapeJson(error) + "\"}");
        return FFFResult::Success;
    }
    return FFFResult::Success;
}

// ══════════ audio bitstream passthrough (neutral seam) ══════════
// Shape mirrors the IAMF bypass: arm at track bind, intercept the packet loop,
// fall back by re-opening FFmpeg. The kernel's job ends at "complete frame in,
// burst out, exclusive non-PCM endpoint open" -- every format decision lives
// in the module behind FFF3FPAudioPassthroughApi.

// The mapping below uses only FFmpeg's public AV_CODEC_ID values and profiles;
// the target family numbering is owned by the module (contract header) and is
// never interpreted on this side.
std::uint32_t PlayerSession::PassthroughCodecIdFor(const AVStream* stream) noexcept {
    if (stream == nullptr || stream->codecpar == nullptr) return FFF3FP_PT_CODEC_NONE;
    switch (stream->codecpar->codec_id) {
        case AV_CODEC_ID_AC3: return FFF3FP_PT_CODEC_TYPE1;
        case AV_CODEC_ID_EAC3: return FFF3FP_PT_CODEC_TYPE2;
        case AV_CODEC_ID_DTS:
            // AV_CODEC_ID_DTS covers both the core and the HD-extension
            // profiles; the profile tag only decides which family number
            // travels in TrackInfo::codecId. The module re-checks the frame.
            if (stream->codecpar->profile == AV_PROFILE_DTS_HD_HRA ||
                stream->codecpar->profile == AV_PROFILE_DTS_HD_MA)
                return FFF3FP_PT_CODEC_TYPE4;
            return FFF3FP_PT_CODEC_TYPE3;
        case AV_CODEC_ID_TRUEHD: return FFF3FP_PT_CODEC_TYPE5;
        case AV_CODEC_ID_MLP: return FFF3FP_PT_CODEC_TYPE5;
        case AV_CODEC_ID_AC4: return FFF3FP_PT_CODEC_TYPE6;
        default: return FFF3FP_PT_CODEC_NONE;
    }
}

bool PlayerSession::ShouldPreferPassthroughForCurrentTrack() noexcept {
    if (format_ == nullptr || audioStream_ < 0 ||
        audioStream_ >= static_cast<std::int32_t>(format_->nb_streams)) return false;
    const auto codecId = PassthroughCodecIdFor(format_->streams[audioStream_]);
    // Passthrough must never seize an endpoint the user did not put into
    // exclusive mode. AUTO means "use it if the transport is already legal",
    // not "switch the transport behind the host's back".
    return FFFPlayer::Spatial::CanUsePassthrough(audioExclusive_, ptLane_.TableInstalled(),
        ptLane_.Mode(), codecId) && ptLane_.WantsTrack(codecId);
}

void PlayerSession::ArmPassthroughForCurrentTrack() noexcept {
    if (ptLane_.Engaged()) return;
    if (format_ == nullptr || audioStream_ < 0 ||
        audioStream_ >= static_cast<std::int32_t>(format_->nb_streams)) return;
    ArmPassthroughForTrack(format_->streams[audioStream_]);
}

void PlayerSession::ArmPassthroughForTrack(const AVStream* stream) noexcept {
    if (!audioExclusive_) return;
    const auto codecId = PassthroughCodecIdFor(stream);
    if (!ptLane_.WantsTrack(codecId)) return;
    ptArmedCodec_ = codecId;
    ptLane_.Arm();
    // The burst lane owns the carrier while armed; do not let a deferred
    // licensed module open a PCM stream in parallel. Fallback re-opens it.
    licensedSpatialPending_ = false;
    // Parser for the seam (kernel-owned frame-boundary guarantee:
    // av_parser_parse2 is a generic pipeline piece, not packing). Rebuild it per
    // track -- parsers are codec-specific -- and throw away any half-frame the
    // previous track left.
    ReleasePassthroughParserState();
    EnsurePassthroughParser(stream->codecpar->codec_id);
}

bool PlayerSession::EnsurePassthroughParser(const int avCodecId) noexcept {
    if (ptParser_ != nullptr) return true;
    const AVCodec* parserCodec = avcodec_find_decoder(static_cast<AVCodecID>(avCodecId));
    ptParserCodecCtx_ = avcodec_alloc_context3(parserCodec);
    ptParser_ = av_parser_init(static_cast<AVCodecID>(avCodecId));
    ptParserCodecId_ = ptArmedCodec_;
    ptParserAvCodecId_ = avCodecId;
    ptParserDrained_ = false;
    if (ptParser_ == nullptr || ptParserCodecCtx_ == nullptr) {
        // No parser for this container/codec pairing: packets are fed as-is. For
        // MKV/MP4 the blocks are frame-aligned for these codecs; the defensive
        // merge only matters for pathological splitters, and a missing parser
        // must not disable the route outright (the module re-checks sync).
        FreeDecoderContext(&ptParserCodecCtx_);
        ptParser_ = nullptr;
        return false;
    }
    return true;
}

void PlayerSession::ReleasePassthroughParserState() noexcept {
    if (ptParser_) av_parser_close(ptParser_);
    ptParser_ = nullptr;
    if (ptParserCodecCtx_) FreeDecoderContext(&ptParserCodecCtx_);
    ptParserCodecId_ = 0;
    ptParserAvCodecId_ = -1;
    ptParserDrained_ = true;
}

void PlayerSession::ReleasePassthroughTrack() noexcept {
    if (ptLane_.Engaged()) {
        // The renderer still holds burst bytes queued from the track; its next
        // Reset clears them (DoClose stops the renderer right after).
        ptLane_.ModuleReset();
    }
    ptLane_.Disarm();
    ptArmedCodec_ = 0;
    ReleasePassthroughParserState();
    snapshot_.audioPassthroughActive = 0;
    snapshot_.audioPassthroughMode = 0;
    snapshot_.audioPassthroughCodec = 0;
    ptMutexHintEmitted_ = false;
}

void PlayerSession::NotePassthroughSeek() noexcept {
    if (!ptLane_.Engaged() && !ptLane_.Armed()) return;
    ptLane_.ModuleReset();
    // This FFmpeg has no av_parser_flush: rebuild the parser instead, so no
    // half-frame from before the seek can leak into the new burst stream.
    if (ptParser_ != nullptr) {
        const auto avCodecId = ptParserAvCodecId_;
        ReleasePassthroughParserState();
        EnsurePassthroughParser(avCodecId);
    }
}

void PlayerSession::EmitPassthroughMutexHint(const char* control) noexcept {
    if (ptMutexHintEmitted_) return;
    ptMutexHintEmitted_ = true;
    Emit(FFF3FPEvent::OperationCompleted,
        std::string("{\"operation\":\"passthrough-mutex\",\"refused\":\"") +
        EscapeJson(control) + "\"}");
}

FFFResult PlayerSession::SetAudioPassthroughApi(const FFF3FPAudioPassthroughApi* api) noexcept {
    const auto result = ptLane_.InstallTable(api);
    if (result != FFFResult::Success) return result;
    // A table change re-arms nothing retroactively: the active track keeps its
    // route until the next open/track switch (same contract as the mode change).
    return FFFResult::Success;
}

FFFResult PlayerSession::SetAudioPassthroughMode(const std::uint32_t mode) noexcept {
    if (!ptLane_.SetMode(mode)) return FFFResult::InvalidArgument;
    if (mode == FFF3FP_PT_MODE_OFF) {
        // The host treats OFF as "leave the bitstream route now", not merely
        // "do not arm the next track". Tear the live lane down on the worker so
        // the renderer can go back to PCM before any exclusive-mode change is
        // queued behind this call.
        Enqueue([this] {
            if (PassthroughOwnsTrack()) FallBackFromPassthrough("mode-off");
        });
    } else if (audioExclusive_) {
        Enqueue([this] { ArmPassthroughForCurrentTrack(); });
    }
    return FFFResult::Success;
}

void PlayerSession::GetAudioPassthroughState(std::uint32_t& active, std::uint32_t& mode,
    std::uint32_t& codecId, std::string& name, std::uint64_t& burstsRendered) const noexcept {
    const bool engaged = ptLane_.Engaged();
    active = engaged ? 1u : 0u;
    // Host preference, not the effective route (which the snapshot carries).
    mode = ptLane_.Mode();
    codecId = engaged ? ptLane_.EngagedCodec() : FFF3FP_PT_CODEC_NONE;
    name = engaged ? ptLane_.DisplayName() : std::string{};
    burstsRendered = audioRuntimeState_.ptBurstsRendered.load(std::memory_order_relaxed);
}

bool PlayerSession::EngagePassthrough(const std::uint8_t* firstFrame,
    const std::uint32_t firstFrameSize) noexcept {
    FFF3FPAudioPassthroughTrackInfo info{};
    info.size = sizeof(info);
    info.version = FFF3FP_AUDIO_PASSTHROUGH_VERSION;
    info.codecId = ptArmedCodec_;
    // The module may use the endpoint identity to select a carrier profile.
    // The device id is stable and neutral; the module owns any interpretation.
    std::string endpointHint = ToUtf8(audioEndpointId_.c_str());
    info.endpointHint = endpointHint.empty() ? nullptr : endpointHint.c_str();
    if (format_ != nullptr && audioStream_ >= 0 &&
        audioStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
        const auto* parameters = format_->streams[audioStream_]->codecpar;
        info.sampleRate = static_cast<std::uint32_t>(std::max(0, parameters->sample_rate));
        info.channelCount = static_cast<std::uint32_t>(std::max(0, parameters->ch_layout.nb_channels));
    }
    info.firstFrame = firstFrame;
    info.firstFrameSize = firstFrameSize;
    if (!ptLane_.DescribeTrack(info)) {
        FallBackFromPassthrough("module-declined");
        return false;
    }
    // Renderer: exclusive non-PCM with the decided format. Engagement recreates
    // the renderer (the decision must be armed before the endpoint opens), which
    // is cheap here -- the first packet arrives during preroll, when the queue is
    // still empty. Everything runs on this worker, so no burst can slip into an
    // in-between renderer.
    const bool paused = state_.load() != FFF3FPState::Playing;
    std::string error;
    std::int64_t initHresult = 0;
    bool formatRejected = false;
    const auto result = RecreateAudioRendererWithBitstream(ptLane_.Format(), paused, error,
        initHresult, formatRejected);
    if (result != FFFResult::Success) {
        // Distinguish the two endpoint failures a host can act on: the endpoint
        // refused the format outright vs another owner holds exclusive mode.
        FallBackFromPassthrough(formatRejected ? "endpoint-unsupported"
            : (initHresult == AUDCLNT_E_DEVICE_IN_USE ? "exclusive-busy"
                : "endpoint-unsupported"));
        return false;
    }
    ptLane_.MarkEngaged(ptArmedCodec_);
    ptLane_.NoteEndpointSupport(ptArmedCodec_);
    // The renderer is now an exclusive non-PCM endpoint; the host's mode
    // preference and the snapshot must not keep claiming shared mode.
    audioExclusive_ = true;
    ptMutexHintEmitted_ = false;
    UpdateAudioDiagnostics();
    PublishSnapshot();
    const auto displayName = ptLane_.DisplayName();
    const auto ptFlags = ptLane_.TrackFlags();
    const auto linkRate = ptLane_.Format().linkSampleRate;
    const auto burstBytes = ptLane_.Format().burstBytes;
    // Identity lives in displayName, injected by the module; codecId/flags are
    // the neutral numbers of the contract header, never interpreted here.
    Emit(FFF3FPEvent::DeviceChanged,
        std::string("{\"type\":\"audio\",\"passthrough\":true,\"engaged\":true,\"codecId\":") +
        std::to_string(ptArmedCodec_) +
        ",\"flags\":" + std::to_string(ptFlags) +
        ",\"displayName\":\"" + EscapeJson(displayName) +
        "\",\"linkRate\":" + std::to_string(linkRate) +
        ",\"burstBytes\":" + std::to_string(burstBytes) + "}");
    return true;
}

void PlayerSession::FallBackFromPassthrough(const char* reason) noexcept {
    // Release the lane first: the module's accumulation is dead either way.
    const bool wasEngaged = ptLane_.Engaged();
    if (wasEngaged) ptLane_.ModuleReset();
    ptLane_.Disarm();
    ptArmedCodec_ = 0;
    ReleasePassthroughParserState();
    snapshot_.audioPassthroughActive = 0;
    snapshot_.audioPassthroughMode = 0;
    snapshot_.audioPassthroughCodec = 0;
    ptMutexHintEmitted_ = false;

    // FORCE means the host asked for an all-or-nothing route: a module or
    // endpoint failure must be loud instead of silently decoding to PCM.
    // Mode OFF is the explicit leave request and always falls back.
    const bool forceFailure = FFFPlayer::Spatial::IsStrictPassthroughFailure(
        ptLane_.Mode(), reason != nullptr && std::strcmp(reason, "mode-off") == 0);
    if (forceFailure) {
        audioRenderer_.reset();
        audioRuntimeState_.ClearValues();
        ReleaseLicensedSpatialDecoder();
        audioStream_ = -1;
        snapshot_.selectedAudioStream = -1;
        audioModuleNoticeEmitted_ = false;
        MarkAudioNeedsModule(FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_PASSTHROUGH_FAILED,
            "Forced audio passthrough failed; the track was stopped instead of falling back to PCM.");
        Emit(FFF3FPEvent::DeviceChanged,
            std::string("{\"type\":\"audio\",\"passthrough\":true,\"fallback\":true,") +
            "\"reason\":\"" + EscapeJson(reason ? reason : "unknown") + "\"," +
            "\"fallbackTo\":\"none\",\"forceFailed\":true,\"audioUnavailable\":true}");
        return;
    }

    const bool wantExclusive = audioExclusive_;
    bool actualExclusive = wantExclusive;
    bool exclusiveFellBack = false;
    // A failed engagement tears the renderer down; a mid-track fallback leaves
    // the burst-only renderer alive. Both are the wrong object for decoded PCM
    // and must be replaced before any decoder can enqueue.
    if (wasEngaged || audioRenderer_ == nullptr) {
        const bool paused = state_.load() != FFF3FPState::Playing;
        std::string rendererError;
        auto result = RecreateAudioRenderer(audioEndpointId_, wantExclusive, paused, rendererError);
        if (result != FFFResult::Success && wantExclusive) {
            result = RecreateAudioRenderer(audioEndpointId_, false, paused, rendererError);
            if (result == FFFResult::Success) {
                actualExclusive = false;
                exclusiveFellBack = true;
            }
        }
        if (result != FFFResult::Success) {
            audioRenderer_.reset();
            audioExclusive_ = false;
            actualExclusive = false;
        } else {
            audioExclusive_ = actualExclusive;
        }
    }

    // Restore the PCM owner for this track. Licensed carriers first use the v2
    // element input or the v1 finished-PCM route; when neither is available the
    // basic FF path opens the kernel decoder. Native codecs keep the ordinary
    // FFmpeg decoder/shadow.
    bool decoderReady = audioDecoder_ != nullptr;
    std::string fallbackTo = decoderReady ? "native-pcm" : "none";
    const bool rendererReady = audioRenderer_ != nullptr;
    if (!decoderReady && rendererReady && format_ != nullptr && audioStream_ >= 0 &&
        audioStream_ < static_cast<std::int32_t>(format_->nb_streams)) {
        const auto decision = FFFPlayer::Spatial::ClassifyCodec(
            format_->streams[audioStream_]->codecpar->codec_id);
        if (decision.route == FFFPlayer::Spatial::CodecRoute::Licensed) {
            if (TryOpenLicensedSpatialAudioDecoder()) {
                if (licensedNativeFallbackActive_) {
                    // The basic path left its own decoder open.
                    fallbackTo = "native-pcm";
                } else {
                    audioDecoder_ = nullptr;
                    fallbackTo = "module-pcm";
                }
                decoderReady = true;
            }
        } else {
            AVCodecContext* replacement = nullptr;
            if (OpenDecoder(format_, audioStream_, false, &replacement) == FFFResult::Success) {
                audioDecoder_ = replacement;
                decoderReady = true;
                fallbackTo = "native-pcm";
            }
        }
    }

    // A module that only packs bursts cannot leave a PCM track behind. Mark the
    // stream locked rather than letting the UI believe the audio is still live.
    if (!decoderReady) {
        if (audioStream_ >= 0) {
            audioStream_ = -1;
            snapshot_.selectedAudioStream = -1;
        }
        // TryOpenLicensedSpatialAudioDecoder already published the precise module
        // reason when both the module and the basic FF path failed. Only an
        // otherwise-unexplained dead end needs the generic passthrough reason;
        // either way the host sees NeedsModule, not a silent PCM route.
        if (snapshot_.audioNeedsModule == 0) {
            MarkAudioNeedsModule(FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_PASSTHROUGH_FAILED,
                "Passthrough failed and no authorized PCM fallback is available.");
        }
    } else {
        ClearAudioNeedsModule();
    }

    UpdateAudioDiagnostics();
    PublishSnapshot();
    std::string json = std::string("{\"type\":\"audio\",\"passthrough\":true,\"fallback\":true,") +
        "\"reason\":\"" + EscapeJson(reason ? reason : "unknown") + "\"," +
        "\"fallbackTo\":\"" + fallbackTo + "\"," +
        "\"exclusive\":" + (actualExclusive ? "true" : "false");
    if (exclusiveFellBack) json += ",\"exclusiveFallback\":true";
    if (!rendererReady) json += ",\"audioUnavailable\":true";
    json += "}";
    Emit(FFF3FPEvent::DeviceChanged, json);
}

FFFResult PlayerSession::RecreateAudioRendererWithBitstream(
    const FFF3FPAudioPassthroughFormat& format, const bool paused, std::string& error,
    std::int64_t& initHresult, bool& formatRejected) noexcept {
    initHresult = 0;
    formatRejected = false;
    try {
        audioRenderer_.reset();
        auto replacement = std::make_unique<PlayerWasapiRenderer>(audioEndpointId_, true,
            &audioRuntimeState_, [this] { NotifyAudioRestart(); });
        // The one-step GUID degrade lives in the lane (endpoint negotiation is
        // kernel-owned); the renderer calls it between format probes.
        if (!replacement->SetBitstreamFormat(format, [this](FFF3FPAudioPassthroughFormat& f) {
                return ptLane_.DegradeCachedFormat()
                    ? (f = ptLane_.Format(), true) : false;
            })) {
            error = "The module's passthrough format decision is not usable.";
            return FFFResult::InvalidArgument;
        }
        const auto result = replacement->Start();
        if (result != FFFResult::Success) {
            audioFailures_.fetch_add(1, std::memory_order_relaxed);
            error = replacement->LastError();
            initHresult = replacement->LastInitHresult();
            formatRejected = replacement->BitstreamFormatRejected();
            return result;
        }
        replacement->SetPaused(paused ||
            (state_.load() == FFF3FPState::Playing && videoStream_ >= 0));
        audioRenderer_ = std::move(replacement);
        audioTargetBuffer100ns_ = std::max(audioTargetBuffer100ns_,
            audioRenderer_->DeviceBufferDuration100ns());
        return FFFResult::Success;
    } catch (...) {
        error = "Could not allocate the exclusive bitstream renderer.";
        return FFFResult::NativeFailure;
    }
}

bool PlayerSession::HandlePassthroughPacket(const AVPacket* packet) noexcept {
    if (!ptLane_.Armed() && !ptLane_.Engaged()) return false;
    if (format_ == nullptr || audioStream_ < 0 ||
        audioStream_ >= static_cast<std::int32_t>(format_->nb_streams)) return false;
    if (packet == nullptr) return DrainPassthroughParser();
    if (packet->size <= 0) return false;
    // No renderer (device failed at open): there is nowhere for bursts to go.
    // Let the ordinary path run so the track still decodes if the renderer comes
    // back through ResumeAudioRenderer.
    if (!ptLane_.Engaged() && audioRenderer_ == nullptr) return false;
    const auto replayFallbackTail = [this, packet](const int offset) {
        if (offset <= 0) {
            (void)ReplayAudioAccessUnitAfterFallback(const_cast<AVPacket*>(packet));
            return;
        }
        if (offset >= packet->size) return;
        AVPacket tail = *packet;
        tail.data = packet->data + offset;
        tail.size = packet->size - offset;
        tail.pts = AV_NOPTS_VALUE;
        tail.dts = AV_NOPTS_VALUE;
        tail.duration = 0;
        (void)ReplayAudioAccessUnitAfterFallback(&tail);
    };

    if (ptParser_ == nullptr)
        return PackPassthroughAccessUnit(packet->data, packet->size,
            packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts, packet->duration);

    // A container packet can contain more than one access unit. Feed every
    // consumed byte to the parser and synchronously pack each complete AU before
    // this packet is unreferenced by the caller.
    int offset = 0;
    unsigned parseCalls = 0;
    unsigned outputs = 0;
    while (offset < packet->size && parseCalls++ < 128) {
        std::uint8_t* parserOutput = nullptr;
        int parserSize = 0;
        const auto remaining = packet->size - offset;
        const auto consumed = av_parser_parse2(ptParser_, ptParserCodecCtx_,
            &parserOutput, &parserSize, packet->data + offset, remaining,
            packet->pts, packet->dts,
            packet->pos < 0 ? packet->pos : packet->pos + offset);
        if (consumed < 0 || consumed > remaining) {
            FallBackFromPassthrough("pack-error");
            replayFallbackTail(offset);
            return true;
        }
        offset += consumed;
        if (parserSize > 0 && parserOutput != nullptr) {
            const auto parserPts = ptParser_->pts != AV_NOPTS_VALUE ? ptParser_->pts :
                (packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts);
            const auto duration = outputs == 0 && offset == packet->size
                ? packet->duration : 0;
            if (!PackPassthroughAccessUnit(parserOutput, parserSize, parserPts, duration))
                return true;
            ++outputs;
            if (ptParser_ == nullptr) {
                // The fallback replayed the completed AU before parser teardown;
                // preserve any later bytes from the same demux packet as well.
                replayFallbackTail(offset);
                return true;
            }
        }
        if (consumed == 0 && (parserSize <= 0 || parserOutput == nullptr)) break;
    }
    if (offset < packet->size) {
        // A malformed parser that cannot make progress must not silently drop the
        // packet tail. Fall back to the already-open PCM decoder for this track.
        FallBackFromPassthrough("pack-error");
        replayFallbackTail(offset);
    }
    return true;
}

bool PlayerSession::DrainPassthroughParser() noexcept {
    if (ptParser_ == nullptr || ptParserDrained_) return false;
    std::uint8_t* parserOutput = nullptr;
    int parserSize = 0;
    const auto consumed = av_parser_parse2(ptParser_, ptParserCodecCtx_,
        &parserOutput, &parserSize, nullptr, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, -1);
    if (consumed < 0) {
        ptParserDrained_ = true;
        FallBackFromPassthrough("pack-error");
        return true;
    }
    if (parserSize > 0 && parserOutput != nullptr) {
        const auto pts = ptParser_->pts;
        (void)PackPassthroughAccessUnit(parserOutput, parserSize, pts, 0);
        return true;
    }
    ptParserDrained_ = true;
    return false;
}

bool PlayerSession::PackPassthroughAccessUnit(const std::uint8_t* frameData,
    const int frameSize, const std::int64_t parserPts,
    const std::int64_t packetDuration) noexcept {
    if (frameData == nullptr || frameSize <= 0) return true;
    auto sourcePosition100ns = AV_NOPTS_VALUE;
    if (parserPts != AV_NOPTS_VALUE) {
        sourcePosition100ns = StreamTimestampPosition100ns(format_, audioStream_, parserPts);
    }
    // The bitstream renderer follows the delayed playback timeline, while the
    // shadow decoder/tap remains on the source media timeline. Keep these axes
    // separate so changing audioDelay cannot move AI timestamps.
    auto position100ns = sourcePosition100ns;
    if (position100ns != AV_NOPTS_VALUE) position100ns += audioDelay100ns_;
    if (ptLane_.Armed()) {
        // Engage may decline and close the parser whose borrowed parserOutput
        // supplied frameData. Retain the AU before the fallback changes owners.
        AVPacket replay{};
        const bool replayReady = av_new_packet(&replay, frameSize) >= 0;
        if (replayReady) {
            std::memcpy(replay.data, frameData, static_cast<std::size_t>(frameSize));
            replay.pts = parserPts;
            replay.dts = parserPts;
            replay.duration = packetDuration;
            replay.stream_index = audioStream_;
        }
        if (!EngagePassthrough(frameData, static_cast<std::uint32_t>(frameSize))) {
            if (replayReady) (void)ReplayAudioAccessUnitAfterFallback(&replay);
            else Fail(FFFResult::NativeFailure,
                "Could not retain the current audio access unit after passthrough fallback.",
                "audio-passthrough");
            if (replayReady) av_packet_unref(&replay);
            return true;
        }
        if (replayReady) av_packet_unref(&replay);
    }
    if (!ptLane_.Engaged()) return true;
    if (position100ns != AV_NOPTS_VALUE && seekTarget100ns_ >= 0) {
        const auto stream = format_->streams[audioStream_];
        const auto frameDuration = packetDuration > 0
            ? av_rescale_q(packetDuration, stream->time_base,
                AVRational{1, static_cast<int>(TicksPerSecond)})
            : av_rescale(frameSize, TicksPerSecond,
                std::max(1, static_cast<int>(ptLane_.Format().linkSampleRate) * 2 *
                    static_cast<int>(ptLane_.Format().linkChannels)));
        if (position100ns + frameDuration < seekTarget100ns_) return true;
    }
    if (ptBurstBuffer_.size() < FFF3FP_AUDIO_PASSTHROUGH_BURST_CAPACITY_MIN)
        ptBurstBuffer_.resize(FFF3FP_AUDIO_PASSTHROUGH_BURST_CAPACITY_MIN);
    std::uint32_t burstSize = 0;
    std::int64_t burstPts = AV_NOPTS_VALUE;
    std::int64_t burstDuration = 0;
    auto reason = AudioPassthroughLane::Reason::None;
    const auto packResult = ptLane_.Pack(frameData, static_cast<std::uint32_t>(frameSize),
        position100ns, ptBurstBuffer_.data(),
        static_cast<std::uint32_t>(ptBurstBuffer_.size()), &burstSize, &burstPts,
        &burstDuration, &reason);
    if (packResult < 0) {
        AVPacket replay{};
        if (av_new_packet(&replay, frameSize) < 0) {
            Fail(FFFResult::NativeFailure,
                "Could not retain the current audio access unit after passthrough pack failure.",
                "audio-passthrough");
            return true;
        }
        std::memcpy(replay.data, frameData, static_cast<std::size_t>(frameSize));
        replay.pts = parserPts;
        replay.dts = parserPts;
        replay.duration = packetDuration;
        replay.stream_index = audioStream_;
        FallBackFromPassthrough(AudioPassthroughLane::ReasonName(reason));
        (void)ReplayAudioAccessUnitAfterFallback(&replay);
        av_packet_unref(&replay);
        return true;
    }
    if (burstSize > 0 && audioRenderer_ != nullptr) {
        ++snapshot_.decodedAudioFrames;
        (void)audioRenderer_->EnqueueBitstream(ptBurstBuffer_.data(), burstSize,
            burstPts, burstDuration);
    }
    FeedAsrShadow(frameData, static_cast<std::size_t>(frameSize), position100ns,
        sourcePosition100ns);
    return true;
}

FFFResult PlayerSession::QueueSoftwareVideoDecode(AVPacket* packet) noexcept {
    auto* retained = packet ? av_packet_clone(packet) : nullptr;
    if (packet && !retained) {
        Fail(FFFResult::NativeFailure, "Could not retain the software video packet.", "decode");
        return FFFResult::NativeFailure;
    }
    try {
        std::lock_guard lock(softwareVideoMutex_);
        if (!softwareVideoWorker_.joinable()) {
            softwareVideoOutputLimit_ =
                videoDecoder_->width >= 7680 && videoDecoder_->height >= 4320 ? 2u : 1u;
            softwareVideoWorker_ = std::thread(&PlayerSession::SoftwareVideoDecodeWorker, this, videoDecoder_);
        }
        softwareVideoPackets_.push_back(retained);
    } catch (...) {
        av_packet_free(&retained);
        Fail(FFFResult::NativeFailure, "Could not start the software video worker.", "decode");
        return FFFResult::NativeFailure;
    }
    softwareVideoCondition_.notify_one();
    return FFFResult::Success;
}

void PlayerSession::SoftwareVideoDecodeWorker(AVCodecContext* decoder) noexcept {
    FFFThreadNaming::SetCurrentThreadName("FFF.Player.SoftwareDecode");
    auto* frame = av_frame_alloc();
    const auto receive = [&] {
        int result;
        for (;;) {
            {
                std::lock_guard lock(softwareVideoCodecMutex_);
                result = avcodec_receive_frame(decoder, frame);
            }
            if (result < 0) return result;
            std::unique_lock lock(softwareVideoMutex_);
            softwareVideoCondition_.wait(lock, [this] {
                return softwareVideoOutputs_.size() < softwareVideoOutputLimit_ || softwareVideoStopping_;
            });
            if (softwareVideoStopping_) { av_frame_unref(frame); return AVERROR_EXIT; }
            auto* retained = av_frame_clone(frame);
            if (!retained) { av_frame_unref(frame); return AVERROR(ENOMEM); }
            softwareVideoOutputs_.push_back(retained);
            av_frame_unref(frame);
            commandCondition_.notify_one();
        }
    };
    for (;;) {
        AVPacket* packet;
        {
            std::unique_lock lock(softwareVideoMutex_);
            softwareVideoCondition_.wait(lock, [this] { return softwareVideoStopping_ || !softwareVideoPackets_.empty(); });
            if (softwareVideoStopping_) break;
            packet = softwareVideoPackets_.front();
            softwareVideoPackets_.pop_front();
            softwareVideoBusy_ = true;
        }
        const auto send = [&] {
            std::lock_guard lock(softwareVideoCodecMutex_);
            return frame ? avcodec_send_packet(decoder, packet) : AVERROR(ENOMEM);
        };
        // One round of the worker's actual decode workload: the send/receive
        // pair against the codec (both hold softwareVideoCodecMutex_ inside the
        // lambdas). The queue wait above stays outside on purpose.
        const auto decodeStart = std::chrono::steady_clock::now();
        auto result = send();
        if (result == AVERROR(EAGAIN)) {
            result = receive();
            if (result == AVERROR(EAGAIN)) result = send();
        }
        if (result >= 0 || result == AVERROR_EOF) result = receive();
        videoDecode100ns_.fetch_add(To100ns(std::chrono::steady_clock::now() - decodeStart),
            std::memory_order_relaxed);
        av_packet_free(&packet);
        {
            std::lock_guard lock(softwareVideoMutex_);
            if (softwareVideoResult_ >= 0 || softwareVideoResult_ == AVERROR(EAGAIN) || softwareVideoResult_ == AVERROR_EOF)
                softwareVideoResult_ = result;
            softwareVideoBusy_ = false;
        }
        commandCondition_.notify_one();
    }
    av_frame_free(&frame);
}

bool PlayerSession::SoftwareVideoDecodePending() noexcept {
    std::lock_guard lock(softwareVideoMutex_);
    return softwareVideoBusy_ || !softwareVideoPackets_.empty() || !softwareVideoOutputs_.empty();
}

bool PlayerSession::SoftwareVideoInputFull() noexcept {
    std::lock_guard lock(softwareVideoMutex_);
    return softwareVideoPackets_.size() >= MaxQueuedVideoFrames;
}

bool PlayerSession::CollectSoftwareVideoFrame() noexcept {
    const auto queueLimit = VideoQueueLimit();
    AVFrame* frame = nullptr;
    int result;
    {
        std::lock_guard lock(softwareVideoMutex_);
        if (videoFrameQueue_.size() < queueLimit && !softwareVideoOutputs_.empty()) {
            frame = softwareVideoOutputs_.front();
            softwareVideoOutputs_.pop_front();
        }
        result = softwareVideoResult_;
        softwareVideoResult_ = 0;
    }
    if (frame) {
        softwareVideoCondition_.notify_one();
        NormalizeVideoFrameTimestamp(frame);
        QueueVideoFrame(frame);
        av_frame_free(&frame);
    }
    if (result < 0 && result != AVERROR(EAGAIN) && result != AVERROR_EOF) {
        ++snapshot_.decodeErrors;
        Fail(FFFResult::FfmpegFailure, "Software video decoder failed: " + FfmpegError(result), "decode");
        return false;
    }
    return true;
}

void PlayerSession::StopSoftwareVideoDecode() noexcept {
    {
        std::lock_guard lock(softwareVideoMutex_);
        softwareVideoStopping_ = true;
    }
    softwareVideoCondition_.notify_one();
    if (softwareVideoWorker_.joinable()) softwareVideoWorker_.join();
    for (auto* packet : softwareVideoPackets_) av_packet_free(&packet);
    softwareVideoPackets_.clear();
    for (auto* output : softwareVideoOutputs_) av_frame_free(&output);
    softwareVideoOutputs_.clear();
    softwareVideoBusy_ = false;
    softwareVideoStopping_ = false;
    softwareVideoResult_ = 0;
    softwareVideoOutputLimit_ = 1;
}

FFFResult PlayerSession::DecodePacket(AVCodecContext* decoder, AVPacket* packet, const bool video,
    AVFormatContext* owner, const bool receiveOnly, bool* const reachedEof,
    bool* const packetAccepted) noexcept {
    if (reachedEof != nullptr) *reachedEof = false;
    if (packetAccepted != nullptr) *packetAccepted = false;
    if (decoder == nullptr) return FFFResult::Success;
    if (packet != nullptr && packet->size == 0 && packet->side_data_elems == 0)
        return FFFResult::Success;
    const bool baseHardwareDecoder = video && decoder == videoDecoder_ &&
        snapshot_.decodeMode == FFF3FPDecodeMode::Gpu;
    // After a seek or a GPU packet rejection, do not hand NVDEC the middle of a GOP.
    // H.264 open-GOP files and a reopened SMB reader can both expose a leading
    // picture before the decoder's reference chain exists; the decoder answers that
    // with AVERROR_EXTERNAL, which used to end as a permanent CPU session. Dropping
    // to the next keyframe is the recovery, not a decoder switch.
    if (video) PrepareAv1HardwarePacket(decoder, packet, false);
    const bool av1VideoPacket = video && decoder == videoDecoder_ &&
        decoder->codec_id == AV_CODEC_ID_AV1 && packet != nullptr;
    const bool av1RapPacket = av1VideoPacket && IsAv1RandomAccessPacket(packet);
    if (av1RapPacket && (packet->flags & AV_PKT_FLAG_CORRUPT) == 0)
        packet->flags |= AV_PKT_FLAG_KEY;
    if (av1VideoPacket && av1SeekKeyframeGate_) {
        if (av1RapPacket && (packet->flags & AV_PKT_FLAG_CORRUPT) == 0) {
            av1SeekKeyframeGate_ = false;
            av1SeekKeyframeGatePackets_ = 0;
        } else if (++av1SeekKeyframeGatePackets_ <= 2000) {
            if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0)) {
                std::fwprintf(stderr,
                    L"[decode] av1 keyframe gate drop pts=%lld dts=%lld flags=0x%x n=%u mode=%u\n",
                    static_cast<long long>(packet->pts), static_cast<long long>(packet->dts),
                    packet->flags, av1SeekKeyframeGatePackets_,
                    static_cast<unsigned>(snapshot_.decodeMode));
            }
            return FFFResult::Success;
        } else {
            av1SeekKeyframeGate_ = false;
            av1SeekKeyframeGatePackets_ = 0;
        }
    }
    if (baseHardwareDecoder && packet != nullptr && hardwareKeyframeGate_) {
        // For AV1 only a bitstream-verified KEY_FRAME reopens the hardware gate:
        // broken stss/index data marks show_existing_frame samples as KEY.
        const bool gateOpens = decoder->codec_id == AV_CODEC_ID_AV1
            ? av1RapPacket : (packet->flags & AV_PKT_FLAG_KEY) != 0;
        if (gateOpens) {
            hardwareKeyframeGate_ = false;
            hardwareKeyframeGatePackets_ = 0;
        } else if (++hardwareKeyframeGatePackets_ <= (decoder->codec_id == AV_CODEC_ID_AV1 ? 2000u : 300u)) {
            if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0)) {
                std::fwprintf(stderr,
                    L"[decode] gpu keyframe gate drop pts=%lld dts=%lld flags=0x%x n=%u\n",
                    static_cast<long long>(packet->pts), static_cast<long long>(packet->dts),
                    packet->flags, hardwareKeyframeGatePackets_);
            }
            return FFFResult::Success;
        } else {
            // A malformed index that never sets AV_PKT_FLAG_KEY must not turn the
            // gate into a silent EOF. Ask the decoder once; its error handler now
            // has a bounded recovery path of its own.
            hardwareKeyframeGate_ = false;
            hardwareKeyframeGatePackets_ = 0;
        }
    }
    if (video && decoder == videoDecoder_ && decoder->codec && !decoder->hw_device_ctx &&
        !disc_ && !staticImage_ && !animatedImage_ &&
        (std::strcmp(decoder->codec->name, "libdav1d") == 0 || decoder->codec_id == AV_CODEC_ID_HEVC) &&
        state_.load() == FFF3FPState::Playing &&
        seekTarget100ns_ < 0 && seekTargetFrame_ < 0 && !keyframeSeekPending_)
        return QueueSoftwareVideoDecode(packet);
    AVFrame*& reusableFrame = video ? videoDecodeFrame_ :
        (owner == externalFormat_ ? externalAudioDecodeFrame_ : audioDecodeFrame_);
    if (reusableFrame == nullptr) reusableFrame = av_frame_alloc();
    if (reusableFrame == nullptr) {
        const auto message = video ? "Could not allocate a video decode frame." :
            (owner == externalFormat_ ? "Could not allocate an external audio decode frame." :
                "Could not allocate an audio decode frame.");
        if (!video && owner == format_)
            HandleInternalAudioDecodeFailure(FFFResult::NativeFailure, message);
        else
            Fail(FFFResult::NativeFailure, message,
                video ? "decode" : "external-audio");
        return FFFResult::NativeFailure;
    }
    auto* frame = reusableFrame;
    av_frame_unref(frame);
    // A paused seek displays its target once; retain the decoder's later
    // pictures for resume instead of advancing the preview past that target.
    const bool pausedSeek = video && state_.load() != FFF3FPState::Playing &&
        (seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 || keyframeSeekPending_);
    const auto handleFrame = [this, video, owner, pausedSeek](AVFrame* decoded) {
        if (video) {
            NormalizeVideoFrameTimestamp(decoded);
            // GainMap buffer selection (contract §1.2): the open-time probe has
            // already decoded both the applied HDR buffer and the linear SDR base
            // buffer; this only chooses which one goes on screen. No re-probe, no
            // re-decode -- the buffers are held in memory for the whole open.
            AVFrame* presentFrame = decoded;
            const std::vector<float>* gainBuffer = nullptr;
            const bool gainDimensionsOk = gainmapInfo_.outW > 0 && gainmapInfo_.outH > 0;
            if (gainMapEnabled_ && gainmapInfo_.applyOk &&
                !gainmapInfo_.appliedRgba.empty() && gainDimensionsOk) {
                gainBuffer = &gainmapInfo_.appliedRgba;        // default: applied HDR picture
            } else if (!gainMapEnabled_ && !gainmapInfo_.baseRgba.empty() && gainDimensionsOk) {
                gainBuffer = &gainmapInfo_.baseRgba;           // user asked for the original base
            } else if (!gainMapEnabled_ && gainmapInfo_.applyOk &&
                !gainmapInfo_.appliedRgba.empty() && gainDimensionsOk) {
                // Toggle-off with no retained base: stay on the applied buffer
                // rather than going black, and say so once per open.
                if (!gainMapBaseFallbackNoted_) {
                    gainMapBaseFallbackNoted_ = true;
                }
                gainBuffer = &gainmapInfo_.appliedRgba;
            }
            AVFrame* gainFrame = BuildGainMapPresentationFrame(gainBuffer,
                gainmapInfo_.outW, gainmapInfo_.outH,
                decoded->pts, decoded->best_effort_timestamp);
            if (gainFrame) presentFrame = gainFrame;
            const auto seeking = seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 || keyframeSeekPending_;
            if (!seeking && (state_.load() == FFF3FPState::Playing || pausedSeek)) QueueVideoFrame(presentFrame);
            else {
                if (seeking) ++seekDecodedFrames_;
                PresentVideoFrame(presentFrame, owner, ShouldPreviewSeekFrame(presentFrame, owner));
            }
            if (gainFrame) av_frame_free(&gainFrame);
        } else QueueAudioFrame(decoded, owner, owner == format_ ? audioStream_ : externalAudioStream_);
    };
    auto& audioOutputPending = decoder == externalAudioDecoder_
        ? externalAudioDecoderOutputPending_ : audioDecoderOutputPending_;
    auto receiveFrames = [&](const bool mayPause) {
        if (!video) audioOutputPending = false;
        int receiveResult = 0;
        while ((receiveResult = avcodec_receive_frame(decoder, frame)) >= 0) {
            if (video && GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
                std::fwprintf(stderr,
                    L"[seek] decoded frame pts=%lld flags=0x%x seek=%d\n",
                    static_cast<long long>(frame->best_effort_timestamp),
                    frame->flags, (seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 ||
                        keyframeSeekPending_) ? 1 : 0);
            handleFrame(frame);
            av_frame_unref(frame);
            if (!video && mayPause && (!AudioNeedsData() || tempoOutputPending_)) {
                // Keep the rest of this accepted packet in FFmpeg. Next tick
                // receives it before admitting another packet, without replaying
                // tempo/spatial processing of the frame just committed.
                audioOutputPending = true;
                receiveResult = AVERROR(EAGAIN);
                break;
            }
            // A layer-selector item has already selected the only picture it
            // wants. alllayers=1 still makes the decoder produce the later
            // layers from the same packet; stop receiving them instead of
            // decoding and dropping them. The demux loop below also stops
            // reading once this is set, so an explicit low lsel does not pay
            // for the final layer.
            if (video && layeredStillImage_ && layeredLsel_ && layeredLayerId_ >= 0 &&
                layeredLayerId_ != 0xFFFF && layeredPresentDone_) {
                // DecodePacket treats only EAGAIN/EOF as a healthy receive loop.
                // Report the intentional stop as EAGAIN so the selected layer is
                // a success, while leaving the unread layers unrequested.
                receiveResult = AVERROR(EAGAIN);
                break;
            }
            if (hardwareFallbackPending_ || internalAudioFailurePending_) break;
        }
        return receiveResult;
    };
    // Generic/hardware decode arm timing. Only the video path feeds
    // videoDecode100ns_ (audio decoding has its own story and the software video
    // worker records its own arm); early returns below (fallbacks, failures,
    // the software-queue diversion) simply do not record a round.
    const bool timeDecode = video;
    const auto decodeStart = timeDecode ? std::chrono::steady_clock::now()
                                        : std::chrono::steady_clock::time_point{};
    auto result = receiveOnly ? 0 : avcodec_send_packet(decoder, packet);
    if (result == AVERROR(EAGAIN)) {
        // The caller still owns an unaccepted packet. Complete the prior output
        // before retrying it; ordinary feeds drain pending output before send.
        const auto receiveResult = receiveFrames(false);
        if (hardwareFallbackPending_) {
            return CompleteHardwareFallback("Could not fall back to CPU decoding after a GPU frame-transfer failure.");
        }
        if (!video && owner == format_ && internalAudioFailurePending_) {
            const auto failureResult = internalAudioFailureResult_;
            auto message = audioRenderer_ ? audioRenderer_->LastError() : std::string{};
            DisableFailedInternalAudio(failureResult,
                message.empty() ? "The selected audio track could not be rendered." : std::move(message));
            return failureResult;
        }
        if (receiveResult != AVERROR(EAGAIN) && receiveResult != AVERROR_EOF) {
            ++snapshot_.decodeErrors;
            if (video && decoder == videoDecoder_ &&
                HandleVideoPacketError(decoder, packet, receiveResult,
                    "receive-after-eagain") == FFFResult::Success)
                return FFFResult::Success;
            if (video && decoder == videoDecoder_ && snapshot_.decodeMode == FFF3FPDecodeMode::Gpu &&
                FallbackToSoftwareVideoDecoder(("The GPU stopped decoding the video stream: " +
                    FfmpegError(receiveResult) + "; playback continued with CPU decoding.").c_str()) == FFFResult::Success)
                return FFFResult::Success;
            const auto message = std::string(video
                ? "Video decoder failed while making room for a packet: "
                : "Audio decoder failed while making room for a packet: ") + FfmpegError(receiveResult);
            if (!video && owner == format_) HandleInternalAudioDecodeFailure(FFFResult::FfmpegFailure, message);
            else Fail(FFFResult::FfmpegFailure, message, video ? "decode" : "audio-decode");
            return FFFResult::FfmpegFailure;
        }
        result = avcodec_send_packet(decoder, packet);
    }
    if (!receiveOnly && packetAccepted != nullptr &&
        (result >= 0 || result == AVERROR_EOF)) *packetAccepted = true;
    if (result < 0 && result != AVERROR_EOF) {
        ++snapshot_.decodeErrors;
        if (video && decoder == videoDecoder_ &&
            HandleVideoPacketError(decoder, packet, result, "send") == FFFResult::Success)
            return FFFResult::Success;
        if (video && decoder == videoDecoder_ && snapshot_.decodeMode == FFF3FPDecodeMode::Gpu &&
            FallbackToSoftwareVideoDecoder(("The GPU rejected a video packet: " +
                FfmpegError(result) + "; playback continued with CPU decoding.").c_str()) == FFFResult::Success)
            return FFFResult::Success;
        const auto message = "Decoder rejected packet: " + FfmpegError(result);
        if (!video && owner == format_) HandleInternalAudioDecodeFailure(FFFResult::FfmpegFailure, message);
        else Fail(FFFResult::FfmpegFailure, message, video ? "decode" : "audio-decode");
        return FFFResult::FfmpegFailure;
    }
    // A true EOS call completes its final batch before tempo/resampler Finish.
    // receiveOnly never sends the nullptr packet and cannot signal decoder EOF.
    result = receiveFrames(!video);
    if (reachedEof != nullptr && result == AVERROR_EOF) *reachedEof = true;
    if (!video && owner == format_ && internalAudioFailurePending_) {
        const auto failureResult = internalAudioFailureResult_;
        auto message = audioRenderer_ ? audioRenderer_->LastError() : std::string{};
        DisableFailedInternalAudio(failureResult,
            message.empty() ? "The selected audio track could not be rendered." : std::move(message));
        return failureResult;
    }
    if (hardwareFallbackPending_) {
        return CompleteHardwareFallback("Could not fall back to CPU decoding after a GPU frame-transfer failure.");
    }
    if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
        if (baseHardwareDecoder && packet != nullptr &&
            (packet->flags & AV_PKT_FLAG_KEY) != 0) {
            // The decoder accepted and drained a keyframe: the reference chain is
            // healthy and a later isolated rejection gets the same one-rebuild budget.
            hardwarePacketErrorStreak_ = 0;
            hardwareDecoderRecoveryAttempts_ = 0;
            hardwarePacketErrorWindowStartMs_ = 0;
        } else if (video && decoder == videoDecoder_ &&
                   snapshot_.decodeMode == FFF3FPDecodeMode::Cpu) {
            // CPU recovery is per-packet: any accepted packet proves the read position
            // is usable again.
            hardwarePacketErrorStreak_ = 0;
            hardwarePacketErrorWindowStartMs_ = 0;
        }
    }
    if (result < 0 && result != AVERROR(EAGAIN) && result != AVERROR_EOF) ++snapshot_.decodeErrors;
    if (result != AVERROR(EAGAIN) && result != AVERROR_EOF && video &&
        decoder == videoDecoder_ &&
        HandleVideoPacketError(decoder, packet, result, "receive") == FFFResult::Success)
        return FFFResult::Success;
    if (result != AVERROR(EAGAIN) && result != AVERROR_EOF && video &&
        decoder == videoDecoder_ && snapshot_.decodeMode == FFF3FPDecodeMode::Gpu &&
        FallbackToSoftwareVideoDecoder(("The GPU stopped decoding the video stream: " +
            FfmpegError(result) + "; playback continued with CPU decoding.").c_str()) == FFFResult::Success)
        return FFFResult::Success;
    if (result != AVERROR(EAGAIN) && result != AVERROR_EOF && !video && owner == format_) {
        HandleInternalAudioDecodeFailure(FFFResult::FfmpegFailure,
            "The selected audio track stopped decoding: " + FfmpegError(result));
        return FFFResult::FfmpegFailure;
    }
    if (result != AVERROR(EAGAIN) && result != AVERROR_EOF && !video &&
        owner == externalFormat_) {
        const auto message = "The external audio track stopped decoding: " + FfmpegError(result);
        Fail(FFFResult::FfmpegFailure, message, "external-audio");
        return FFFResult::FfmpegFailure;
    }
    if (timeDecode)
        videoDecode100ns_.fetch_add(To100ns(std::chrono::steady_clock::now() - decodeStart),
            std::memory_order_relaxed);
    return result == AVERROR(EAGAIN) || result == AVERROR_EOF ? FFFResult::Success : FFFResult::FfmpegFailure;
}

bool PlayerSession::PumpVideoPresentation() noexcept {
    if (videoFrameQueue_.empty()) return false;
    if (videoRenderer_.HasPendingVideoPresentation()) return false;
    auto* frame = videoFrameQueue_.front();
    const auto position = VideoFramePosition(frame);
    const auto now = ClockPosition();
    const auto primesVisibleVideo = ShouldDelayAudioUntilVideoFrame() &&
        audioUnblockVideoGeneration_ == 0 && videoRenderer_.HasOutputWindow();
    if (playbackPreroll_ && !primesVisibleVideo) return false;
    if (primesVisibleVideo || position <= now + 20'000) {
        // An active auxiliary request needs the paired EL frame before this
        // base frame is consumed: on a GOP-interleaved dual-layer file the EL
        // batch follows the BL batch, and presenting first would discard the
        // base frame before the side data or composition arrives. Hold only
        // while a pair can still come, with a hard timeout for a broken track.
        const bool auxPairing = auxStream_ >= 0 &&
            (auxLayerRequested_.load(std::memory_order_acquire) ||
             auxMetadataRequested_.load(std::memory_order_acquire));
        if (auxPairing && !demuxEnded_ && auxFramesDecoded_ > 0 && !auxPairWaitAbandoned_) {
            const auto framePts = frame->best_effort_timestamp == AV_NOPTS_VALUE
                ? frame->pts : frame->best_effort_timestamp;
            if (!HasPairedAuxiliaryFrame(framePts)) {
                if (auxPairWaitStartMs_ == 0) auxPairWaitStartMs_ = NowMs();
                if (NowMs() - auxPairWaitStartMs_ <= AuxiliaryPairWaitBudgetMs) return false;
                // A run of timeouts means this track is not going to deliver the
                // pairings the caller expects. Present the frame and, once the
                // run is long enough to rule out a one-off stall, stop holding.
                if (++auxPairTimeouts_ >= 5) auxPairWaitAbandoned_ = true;
            } else {
                auxPairTimeouts_ = 0;
            }
        }
        auxPairWaitStartMs_ = 0;
        videoFrameQueue_.pop_front();
        PresentVideoFrame(frame, format_);
        av_frame_unref(frame);
        videoFramePool_.push_back(frame);
        if (hardwareFallbackPending_) {
            (void)CompleteHardwareFallback("Could not fall back to CPU decoding after a GPU frame-transfer failure.");
        }
        return true;
    }
    const auto lookAhead = VideoFramePosition(videoFrameQueue_.back()) - now;
    const auto queueLimit = VideoQueueLimit();
    const auto saturated = videoFrameQueue_.size() >= std::max<std::size_t>(1, queueLimit - 1) ||
        (videoFrameQueue_.size() >= MinimumQueueFrames() &&
            lookAhead >= performance_.VideoLookAhead100ns());
    // Continue demuxing toward audio while video is ahead, retaining compressed
    // video packets instead of several additional full decoded 4K frames.
    const auto audioNeedsData = audioRenderer_ && AudioNeedsData();
    const auto packetCapacityAvailable =
        pendingVideoPackets_.size() < MaximumPendingVideoPackets &&
        pendingVideoPacketBytes_ < MaximumPendingVideoPacketBytes;
    if (saturated && (!audioNeedsData || !packetCapacityAvailable)) {
        std::unique_lock lock(mutex_);
        // The media clock owns presentation.  Once the bounded queue is full,
        // sleep until its front frame becomes due (or a command arrives) instead
        // of polling every millisecond and spending an idle core on look-ahead.
        const auto wait100ns = std::max<std::int64_t>(0, position - now - 20'000);
        const auto waitMilliseconds = std::clamp<std::int64_t>((wait100ns + 9'999) / 10'000, 1, 20);
        if (commands_.empty() && !terminate_)
            commandCondition_.wait_for(lock, std::chrono::milliseconds(waitMilliseconds));
        return true;
    }
    return false;
}

void PlayerSession::QueueVideoFrame(AVFrame* frame) noexcept {
    AVFrame* queued = nullptr;
    if (videoFramePool_.empty()) queued = av_frame_alloc();
    else { queued = videoFramePool_.back(); videoFramePool_.pop_back(); }
    if (queued == nullptr || av_frame_ref(queued, frame) < 0) {
        if (queued != nullptr) { av_frame_unref(queued); videoFramePool_.push_back(queued); }
        Fail(FFFResult::NativeFailure, "Could not queue the decoded video frame.", "decode");
        return;
    }
    videoFrameQueue_.push_back(queued);
    ++snapshot_.decodedVideoFrames;
    snapshot_.queuedVideoFrames = static_cast<std::uint32_t>(videoFrameQueue_.size());
}

void PlayerSession::TrimQueuedVideoForPause() noexcept {
    videoRenderer_.TrimCachesForPause();
    if (videoFrameQueue_.size() <= 1 && videoFramePool_.empty()) return;
    const auto queuedDropped = videoFrameQueue_.size() > 1 ? videoFrameQueue_.size() - 1 : 0;
    while (videoFrameQueue_.size() > 1) {
        auto* frame = videoFrameQueue_.back();
        videoFrameQueue_.pop_back();
        av_frame_free(&frame);
    }
    // ClearVideoQueue normally parks frames in the reusable pool; a pause is the one
    // point where keeping that pool defeats the purpose of shrinking. Destroy the
    // pooled AVFrames too, otherwise the 4K/8K buffers stay resident even though the
    // visible queue is one frame.
    for (auto*& pooled : videoFramePool_) av_frame_free(&pooled);
    videoFramePool_.clear();
    clearedVideoFrames_ += queuedDropped;
    snapshot_.queuedVideoFrames = static_cast<std::uint32_t>(videoFrameQueue_.size());
}

void PlayerSession::ReleaseSoftwareVideoDecoderForPause() noexcept {
    if (!PauseDeepReclaimEnabled() || !SingleRouteProfileActive() || staticImage_ ||
        videoDecoder_ == nullptr || snapshot_.decodeMode != FFF3FPDecodeMode::Cpu) return;
    // Resume re-primes with a seek. At a very high RTT that seek is the expensive
    // operation the pause was trying to avoid, so keep the decoder warm instead.
    if (formatIo_ != nullptr && formatIo_->NetworkRttMs() >= 2000) return;
    // The software decode worker keeps its own AVFrame and packet references;
    // join it before the context disappears. The visible queue is already
    // trimmed, so the only survivor is the picture the renderer is showing.
    StopSoftwareVideoDecode();
    FreeDecoderContext(&videoDecoder_);
    videoDecoderReleasedForPause_ = true;
}

bool PlayerSession::RestoreSoftwareVideoDecoderAfterPause() noexcept {
    if (!videoDecoderReleasedForPause_) return true;
    if (format_ == nullptr || videoStream_ < 0 ||
        videoStream_ >= static_cast<std::int32_t>(format_->nb_streams)) return false;
    if (videoDecoder_ != nullptr) FreeDecoderContext(&videoDecoder_);
    const auto result = OpenDecoder(format_, videoStream_, true, &videoDecoder_,
        -1, nullptr, false);
    if (result != FFFResult::Success || videoDecoder_ == nullptr) {
        videoDecoderReleasedForPause_ = false;
        return false;
    }
    snapshot_.decodeMode = FFF3FPDecodeMode::Cpu;
    videoDecoderReleasedForPause_ = false;
    return true;
}

void PlayerSession::ClearVideoQueue() noexcept {
    // docs/111 D-01: every call site of this function is a point where the timeline
    // the user wants on screen changes (seek, rung reopen, fallback, track switch,
    // open/close). Bumping the presentation epoch here is what makes the presenter
    // hold the last flipped image instead of re-presenting the pre-seek texture.
    // The epoch is monotonic and never reset, so an open/close bump is harmless.
    videoRenderer_.AdvancePresentationEpoch();
    // Frames dropped here (seek, rung reopen, fallback, close) land in no drop counter;
    // keep a running count so the ladder trace can account for them.
    const auto dropped = videoFrameQueue_.size();
    clearedVideoFrames_ += dropped;
    for (auto* frame : videoFrameQueue_) {
        av_frame_unref(frame);
        videoFramePool_.push_back(frame);
    }
    videoFrameQueue_.clear();
    snapshot_.queuedVideoFrames = 0;
    // The presentation index restarts at every flush point, so cached blobs
    // keyed to the old indices would be handed out under a wrong frame number.
    ClearSideDataRing();
    // The rolling PTS table is the presentation-index authority, and it restarts at
    // every flush point exactly like the side-data ring above does. It used to
    // survive a seek: after a backward seek the freshly indexed (smaller)
    // timestamps were lower_bound-inserted ahead of the stale entries while
    // framePtsIndexBase_ kept the old window's offset, so nextIndex came out
    // inflated. That was not merely a wrong frame number in the snapshot -- the
    // same nextIndex is compared against seekTargetFrame_, so a frame seek could
    // satisfy "nextIndex >= target" before the decoder had reached the target
    // picture and present the wrong one.
    framePtsIndex_.clear();
    framePtsIndexBase_ = 0;
    seekIndexKeyframePts_ = AV_NOPTS_VALUE;
    rebuildPacketIndex_ = false;
    // Same reasoning for the auxiliary layer: its queued frames belong to the
    // timeline that just ended. The latest composition request does not: it is
    // the host/module's standing policy for this media, and dropping it makes
    // auxLayerActive_ false after a seek, which also stops the side-data ring
    // from refilling. FlushAuxiliaryLayer keeps that one request and rebases it
    // to the new timeline.
    FlushAuxiliaryLayer();
    ClearPendingPackets();
}

// ---- optional auxiliary video layer ----------------------------------------

FFFResult PlayerSession::SetAuxiliaryComposition(
    const FFF3FPAuxiliaryComposition& composition) noexcept {
    if (composition.size != sizeof(composition) ||
        composition.version != FFF3FP_AUXILIARY_COMPOSITION_VERSION)
        return FFFResult::InvalidArgument;
    {
        std::lock_guard lock(auxMutex_);
        auxCompositionRing_.push_back(AuxCompositionRequest{
            composition.frameIndex, composition.enabled,
            composition.residualCenter, composition.residualShift,
            composition.maxValue});
        while (auxCompositionRing_.size() > MaximumAuxiliaryCompositionRequests)
            auxCompositionRing_.pop_front();
    }
    // enabled != 0 is the only thing that arms the worker; an explicit
    // "skip this frame" request must not open a second decoder.
    if (composition.enabled != 0)
        auxLayerRequested_.store(true, std::memory_order_release);
    return FFFResult::Success;
}

FFFResult PlayerSession::RequestAuxiliaryMetadata(const std::uint32_t enabled) noexcept {
    // Guard the session lifecycle: arming the auxiliary layer before the media
    // is ready, or after it has failed/closed, must not report Success. The
    // valid set mirrors the other playback toggles (Ready/Playing/Paused/Ended).
    const auto state = state_.load(std::memory_order_acquire);
    if (state != FFF3FPState::Ready && state != FFF3FPState::Playing &&
        state != FFF3FPState::Paused && state != FFF3FPState::Ended)
        return FFFResult::InvalidState;
    // A plain session flag: no format knowledge, no ring mutation, no picture
    // change. The worker opens the second stream when either this flag or a
    // composition request is set; PresentVideoFrame forwards the paired
    // auxiliary frame's side data only while this flag is set.
    auxMetadataRequested_.store(enabled != 0, std::memory_order_release);
    return FFFResult::Success;
}

bool PlayerSession::SelectAuxiliaryComposition(const std::int64_t frameIndex,
    AuxCompositionRequest& out) const noexcept {
    std::lock_guard lock(auxMutex_);
    if (auxCompositionRing_.empty()) return false;
    // The kind-3 table's rule, verbatim: the last request at or before the
    // presented index, or the first entry when the index precedes all of them.
    const auto* selected = &auxCompositionRing_.front();
    for (const auto& entry : auxCompositionRing_) {
        if (entry.frameIndex <= frameIndex) selected = &entry;
        else break;
    }
    out = *selected;
    return true;
}

FFFResult PlayerSession::OpenAuxiliaryDecoder() noexcept {
    if (auxDecoder_ != nullptr) return FFFResult::Success;
    if (format_ == nullptr || videoStream_ < 0) return FFFResult::InvalidState;
    auxStream_ = FindAuxiliaryVideoStream(format_, videoStream_);
    if (auxStream_ < 0) return FFFResult::NotSupported;
    // Hardware first when the base layer already runs on the GPU. The auxiliary
    // track supplies side data, and a hardware surface carries the same frame
    // side data a software frame does: a D3D11 decode hands the per-frame
    // metadata blobs back intact. Its 1080p software decode measured ~61
    // points of one core, which was by far the largest cost of enabling the layer;
    // the same decode on the video engine costs no CPU at all. Only a composition
    // request needs the samples, and PresentVideoFrame transfers the surface back
    // exactly there.
    auxDecoderIsHardware_ = false;
    FFFResult result = FFFResult::NotSupported;
    if (!AuxiliarySoftwareDecodeForced() && snapshot_.decodeMode == FFF3FPDecodeMode::Gpu) {
        std::string hardwareFailure;
        result = OpenHardwareVideoDecoder(format_, auxStream_, &auxDecoder_, &hardwareFailure);
        auxDecoderIsHardware_ = result == FFFResult::Success && auxDecoder_ != nullptr;
    }
    if (!auxDecoderIsHardware_) {
        // Software stays the guaranteed route: a track the GPU refuses (an exotic
        // profile, no free decode session) still pairs, at the cost this layer has
        // always paid. Same call the layer used before, so the fallback is exactly
        // the old behaviour.
        result = OpenDecoder(format_, auxStream_, true, &auxDecoder_, -1, nullptr, false);
        auxDecoderIsHardware_ = false;
    }
    if (result != FFFResult::Success || auxDecoder_ == nullptr) {
        auxDecoder_ = nullptr;
        auxStream_ = -1;
        auxDecoderIsHardware_ = false;
        return result == FFFResult::Success ? FFFResult::NativeFailure : result;
    }
    if (auxDecodeFrame_ == nullptr) auxDecodeFrame_ = av_frame_alloc();
    if (auxDecodeFrame_ == nullptr) {
        FreeDecoderContext(&auxDecoder_);
        auxDecoderIsHardware_ = false;
        auxStream_ = -1;
        return FFFResult::NativeFailure;
    }
    if (AuxiliaryTraceEnabled())
        std::fprintf(stderr, "[aux] open stream=%d decoder=%s\n", auxStream_,
            auxDecoderIsHardware_ ? "hardware" : "software");
    return FFFResult::Success;
}

void PlayerSession::FlushAuxiliaryLayer() noexcept {
    if (auxDecoder_ != nullptr) avcodec_flush_buffers(auxDecoder_);
    for (auto& entry : auxFrameQueue_) av_frame_free(&entry.second);
    auxFrameQueue_.clear();
    auxPairWaitStartMs_ = 0;
    // A new timeline deserves a fresh judgement, but the EL decoder's own
    // history does not reset: if the track produced nothing before the flush it
    // still has nothing to pair with.
    auxPairTimeouts_ = 0;
    auxPairWaitAbandoned_ = false;
    if (auxDecodeFrame_ != nullptr) av_frame_unref(auxDecodeFrame_);
    std::lock_guard lock(auxMutex_);
    // Keep the last request as a standing policy. A composition request is
    // host/module state ("this stream has an EL layer, compose it with these
    // parameters"), not a property of the old frame timeline. Dropping every
    // entry here made auxLayerActive_ false after seek: the base layer kept
    // presenting, but the side-data ring could no longer refill, so the module
    // pump saw an empty ring forever and stopped baking. Rebase the retained
    // policy to index 0 so SelectAuxiliaryComposition applies it immediately
    // after the seek lands.
    if (!auxCompositionRing_.empty()) {
        auto retained = auxCompositionRing_.back();
        retained.frameIndex = 0;
        auxCompositionRing_.clear();
        auxCompositionRing_.push_back(retained);
    } else {
        auxCompositionRing_.clear();
    }
}

void PlayerSession::CloseAuxiliaryLayer() noexcept {
    FlushAuxiliaryLayer();
    {
        // Close is a real teardown: unlike seek, the standing policy must not
        // survive into the next media or another video track.
        std::lock_guard lock(auxMutex_);
        auxCompositionRing_.clear();
    }
    if (auxDecodeFrame_ != nullptr) av_frame_free(&auxDecodeFrame_);
    if (auxDecoder_ != nullptr) FreeDecoderContext(&auxDecoder_);
    auxStream_ = -1;
    auxOpenAttempted_ = false;
    auxCatchUpSuspended_ = false;
    auxFramesDecoded_ = 0;
    auxDecoderIsHardware_ = false;
    auxPairTimeouts_ = 0;
    auxPairWaitAbandoned_ = false;
    auxLayerRequested_.store(false, std::memory_order_release);
}

// One receive pass over the auxiliary decoder: everything it is currently holding
// joins the pairing queue. Split out because a decoder whose packet slot is full
// only accepts the next packet after a pass exactly like this one, and because the
// end-of-stream drain needs the same body with no packet to send.
void PlayerSession::ReceiveAuxiliaryFrames() noexcept {
    if (auxDecoder_ == nullptr || auxDecodeFrame_ == nullptr) return;
    while (true) {
        const auto received = avcodec_receive_frame(auxDecoder_, auxDecodeFrame_);
        if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) break;
        if (received < 0) break;
        ++auxFramesDecoded_;
        const auto pts = auxDecodeFrame_->best_effort_timestamp == AV_NOPTS_VALUE
            ? auxDecodeFrame_->pts : auxDecodeFrame_->best_effort_timestamp;
        auto* copy = av_frame_alloc();
        if (copy != nullptr && av_frame_ref(copy, auxDecodeFrame_) >= 0) {
            auxFrameQueue_.emplace_back(pts, copy);
            const auto queueLimit = auxDecoderIsHardware_
                ? MaximumAuxiliaryHardwareQueuedFrames
                : MaximumAuxiliaryQueuedFrames;
            while (auxFrameQueue_.size() > queueLimit) {
                av_frame_free(&auxFrameQueue_.front().second);
                auxFrameQueue_.pop_front();
            }
        } else {
            av_frame_free(&copy);
        }
        av_frame_unref(auxDecodeFrame_);
    }
}

void PlayerSession::DecodeAuxiliaryPacket(AVPacket* packet) noexcept {
    if (auxDecoder_ == nullptr || packet == nullptr) return;
    if (auxDecodeFrame_ == nullptr) auxDecodeFrame_ = av_frame_alloc();
    if (auxDecodeFrame_ == nullptr) return;
    const auto decodeStart = std::chrono::steady_clock::now();
    auto sent = avcodec_send_packet(auxDecoder_, packet);
    if (sent == AVERROR(EAGAIN)) {
        // The decoder's single input slot was still occupied. Draining is the
        // documented way out, and the retry is not optional: this packet owns
        // exactly one enhancement frame, so dropping it here removes that frame's
        // residual from the picture rather than merely delaying it.
        ReceiveAuxiliaryFrames();
        sent = avcodec_send_packet(auxDecoder_, packet);
    }
    if (sent < 0 && sent != AVERROR(EAGAIN)) return;
    ReceiveAuxiliaryFrames();
    auxCostDecode100ns_ += To100ns(std::chrono::steady_clock::now() - decodeStart);
}

// End of stream. The base decoder has always been flushed here (FlushAtEnd ->
// DecodePacket(decoder, nullptr)); the auxiliary decoder was not, so the frames it
// still holds -- a reorder depth's worth, 4 to 8 on HEVC -- never reached the
// pairing queue and the last fraction of a second of a dual-layer title played
// without its enhancement layer.
void PlayerSession::DrainAuxiliaryDecoder() noexcept {
    if (auxDecoder_ == nullptr) return;
    if (auxDecodeFrame_ == nullptr) auxDecodeFrame_ = av_frame_alloc();
    if (auxDecodeFrame_ == nullptr) return;
    if (avcodec_send_packet(auxDecoder_, nullptr) < 0) {
        // Already draining or in an error state: a pass still hands over whatever
        // became available, and an empty pass is harmless.
        ReceiveAuxiliaryFrames();
        return;
    }
    ReceiveAuxiliaryFrames();
}

AVFrame* PlayerSession::TakeAuxiliaryFrame(const std::int64_t basePts,
    AVFormatContext* owner) noexcept {
    if (auxFrameQueue_.empty() || auxStream_ < 0 || owner == nullptr ||
        owner != format_ || videoStream_ < 0 || basePts == AV_NOPTS_VALUE)
        return nullptr;
    const auto* auxiliary = format_->streams[auxStream_];
    const auto* base = format_->streams[videoStream_];
    if (auxiliary == nullptr || base == nullptr) return nullptr;
    const auto target = av_rescale_q(basePts, base->time_base, auxiliary->time_base);
    const auto period = lastVideoFrameDuration100ns_ > 0 ? lastVideoFrameDuration100ns_ : 1'000'000;
    auto tolerance = av_rescale_q(period,
        AVRational{1, static_cast<int>(TicksPerSecond)}, auxiliary->time_base);
    if (tolerance <= 0) tolerance = 1;
    std::size_t best = auxFrameQueue_.size();
    std::int64_t bestDistance = INT64_MAX;
    for (std::size_t index = 0; index < auxFrameQueue_.size(); ++index) {
        const auto pts = auxFrameQueue_[index].first;
        if (pts == AV_NOPTS_VALUE) continue;
        const auto distance = pts >= target ? pts - target : target - pts;
        if (distance < bestDistance) { bestDistance = distance; best = index; }
    }
    if (best == auxFrameQueue_.size() || bestDistance > tolerance) {
        // Nothing close enough: drop what can no longer pair, keep the rest.
        while (!auxFrameQueue_.empty()) {
            const auto pts = auxFrameQueue_.front().first;
            if (pts == AV_NOPTS_VALUE || pts >= target - tolerance) break;
            av_frame_free(&auxFrameQueue_.front().second);
            auxFrameQueue_.pop_front();
        }
        return nullptr;
    }
    AVFrame* result = nullptr;
    for (std::size_t index = 0; index <= best; ++index) {
        auto& entry = auxFrameQueue_.front();
        if (index == best) result = entry.second;
        else av_frame_free(&entry.second);
        auxFrameQueue_.pop_front();
    }
    return result;
}

bool PlayerSession::HasPairedAuxiliaryFrame(const std::int64_t basePts) const noexcept {
    // An empty queue does not mean "nothing to wait for": on a GOP-interleaved
    // dual-layer file the EL batch for this very GOP has simply not been demuxed
    // yet. Reporting ready here let the base layer run a whole batch ahead, and
    // every later pairing attempt found only stale EL frames. Only a missing
    // stream/timestamp is genuinely unpairable; an empty queue is "not yet".
    if (auxStream_ < 0 || format_ == nullptr ||
        videoStream_ < 0 || basePts == AV_NOPTS_VALUE)
        return true;
    if (auxFrameQueue_.empty()) return false;
    const auto* auxiliary = format_->streams[auxStream_];
    const auto* base = format_->streams[videoStream_];
    if (auxiliary == nullptr || base == nullptr) return true;
    const auto target = av_rescale_q(basePts, base->time_base, auxiliary->time_base);
    const auto period = lastVideoFrameDuration100ns_ > 0 ? lastVideoFrameDuration100ns_ : 1'000'000;
    auto tolerance = av_rescale_q(period,
        AVRational{1, static_cast<int>(TicksPerSecond)}, auxiliary->time_base);
    if (tolerance <= 0) tolerance = 1;
    for (const auto& entry : auxFrameQueue_) {
        const auto pts = entry.first;
        if (pts == AV_NOPTS_VALUE) continue;
        const auto distance = pts >= target ? pts - target : target - pts;
        if (distance <= tolerance) return true;
    }
    return false;
}

void PlayerSession::ClearSideDataRing() noexcept {    std::lock_guard lock(sideDataMutex_);
    sideDataRing_.clear();
    sideDataRingBytes_ = 0;
}

void PlayerSession::IndexVideoPacketTimestamp(const std::int64_t pts) noexcept {
    if (pts == AV_NOPTS_VALUE) return;
    // 与 PresentVideoFrame 的滚动索引同一套规则：已存在不重复插，越界从头部裁。
    // seek 期间包按 DTS 顺序到来，绝大多数是 push_back（O(1)）；只有 B 帧重排会
    // 落到中间插入，位移量是重排深度级别，不是整表。
    auto indexed = std::lower_bound(framePtsIndex_.begin(), framePtsIndex_.end(), pts);
    if (indexed == framePtsIndex_.end() || *indexed != pts)
        framePtsIndex_.insert(indexed, pts);
    while (framePtsIndex_.size() > MaximumIndexedVideoFrames) {
        framePtsIndex_.pop_front();
        ++framePtsIndexBase_;
    }
}

void PlayerSession::CacheFrameSideData(const AVFrame* frame,
    const std::int64_t frameIndex) noexcept {
    if (frame == nullptr || frame->side_data == nullptr || frame->nb_side_data <= 0)
        return;
    try {
        CachedSideDataFrame entry;
        entry.frameIndex = frameIndex;
        std::size_t entryBytes = 0;
        for (std::int32_t index = 0; index < frame->nb_side_data; ++index) {
            const auto* side = frame->side_data[index];
            // side->size is size_t in this libavutil, so test it for emptiness
            // rather than against a signed bound.
            if (side == nullptr || side->data == nullptr || side->size == 0) continue;
            const std::size_t size = side->size;
            if (size > MaximumCachedSideDataBlobBytes) continue;
            // Byte-for-byte copy, type carried as a plain number: nothing here
            // reads the payload, which is the whole point of the neutral seam.
            entry.blobs.push_back(SideDataBlob{ static_cast<std::uint32_t>(side->type),
                std::vector<std::uint8_t>(side->data, side->data + size) });
            entryBytes += size;
        }
        if (entry.blobs.empty()) return;
        std::lock_guard lock(sideDataMutex_);
        sideDataRing_.push_back(std::move(entry));
        sideDataRingBytes_ += entryBytes;
        while (!sideDataRing_.empty() && (sideDataRing_.size() > MaximumSideDataRingFrames ||
            sideDataRingBytes_ > MaximumSideDataRingBytes)) {
            std::size_t released = 0;
            for (const auto& blob : sideDataRing_.front().blobs) released += blob.bytes.size();
            sideDataRingBytes_ -= std::min(sideDataRingBytes_, released);
            sideDataRing_.pop_front();
        }
    } catch (...) {
        // The cache is advisory: a blob that could not be stored costs the host
        // one NotFound answer, never a dropped frame or a failed presentation.
    }
}

FFFResult PlayerSession::CopyFrameSideDataAfter(const std::uint32_t sideDataType,
    const std::int64_t fromFrameIndex, void* buffer, const std::uint32_t capacity,
    std::uint32_t& writtenSize, std::int64_t& foundFrameIndex) noexcept {
    try {
        std::lock_guard lock(sideDataMutex_);
        const CachedSideDataFrame* bestFrame = nullptr;
        const SideDataBlob* bestBlob = nullptr;
        for (const auto& entry : sideDataRing_) {
            if (entry.frameIndex < fromFrameIndex) continue;
            if (bestFrame != nullptr && entry.frameIndex >= bestFrame->frameIndex) continue;
            for (const auto& blob : entry.blobs) {
                if (blob.type != sideDataType) continue;
                bestFrame = &entry;
                bestBlob = &blob;
                break;
            }
        }
        if (bestBlob == nullptr) {
            writtenSize = 0;
            foundFrameIndex = -1;
            return FFFResult::NotFound;
        }
        // Reported on every path that found an entry, including BufferTooSmall:
        // that is how the caller learns what to allocate for the retry.
        writtenSize = static_cast<std::uint32_t>(bestBlob->bytes.size());
        foundFrameIndex = bestFrame->frameIndex;
        if (buffer == nullptr) return FFFResult::Success;  // size probe, writes nothing
        if (capacity < writtenSize) return FFFResult::BufferTooSmall;
        std::memcpy(buffer, bestBlob->bytes.data(), writtenSize);
        return FFFResult::Success;
    } catch (...) {
        writtenSize = 0;
        foundFrameIndex = -1;
        return FFFResult::NativeFailure;
    }
}

void PlayerSession::ClearStreamSideData() noexcept {
    std::lock_guard lock(sideDataMutex_);
    streamSideData_.clear();
}

void PlayerSession::CacheStreamSideDataFromStream(const AVStream* stream) noexcept {
    if (stream == nullptr || stream->codecpar == nullptr) return;
    const auto* parameters = stream->codecpar;
    if (parameters->coded_side_data == nullptr || parameters->nb_coded_side_data <= 0) return;
    try {
        std::vector<SideDataBlob> captured;
        std::size_t capturedBytes = 0;
        for (std::int32_t index = 0; index < parameters->nb_coded_side_data; ++index) {
            const auto& side = parameters->coded_side_data[index];
            // side.size is size_t in this libavcodec, so test it for emptiness
            // rather than against a signed bound.
            if (side.data == nullptr || side.size == 0) continue;
            const std::size_t size = side.size;
            if (size > MaximumCachedSideDataBlobBytes) continue;
            // First-seen wins: the demuxer declares these once, so a repeat of
            // the same type further down the list adds nothing.
            bool duplicate = false;
            for (const auto& blob : captured) {
                if (blob.type == static_cast<std::uint32_t>(side.type)) { duplicate = true; break; }
            }
            if (duplicate) continue;
            if (captured.size() >= MaximumStreamSideDataBlobs) break;
            if (capturedBytes + size > MaximumStreamSideDataBytes) continue;
            // Byte-for-byte copy, type carried as a plain number: nothing here
            // reads the payload, which is the whole point of the neutral seam.
            captured.push_back(SideDataBlob{ static_cast<std::uint32_t>(side.type),
                std::vector<std::uint8_t>(side.data, side.data + size) });
            capturedBytes += size;
        }
        // Replace rather than append: the cache belongs to exactly one stream
        // binding, so the new track's records can never be mixed with the
        // previous track's.
        std::lock_guard lock(sideDataMutex_);
        streamSideData_ = std::move(captured);
    } catch (...) {
        // The cache is advisory: a record that could not be stored costs the
        // host one NotFound answer, never a failed open or a stalled stream.
    }
}

FFFResult PlayerSession::CopyStreamSideData(const std::uint32_t sideDataType,
    void* buffer, const std::uint32_t capacity, std::uint32_t& writtenSize) noexcept {
    try {
        std::lock_guard lock(sideDataMutex_);
        const SideDataBlob* found = nullptr;
        for (const auto& blob : streamSideData_) {
            if (blob.type != sideDataType) continue;
            found = &blob;
            break;
        }
        if (found == nullptr) {
            writtenSize = 0;
            return FFFResult::NotFound;
        }
        // Reported on every path that found an entry, including BufferTooSmall:
        // that is how the caller learns what to allocate for the retry.
        writtenSize = static_cast<std::uint32_t>(found->bytes.size());
        if (buffer == nullptr) return FFFResult::Success;  // size probe, writes nothing
        if (capacity < writtenSize) return FFFResult::BufferTooSmall;
        std::memcpy(buffer, found->bytes.data(), writtenSize);
        return FFFResult::Success;
    } catch (...) {
        writtenSize = 0;
        return FFFResult::NativeFailure;
    }
}

void PlayerSession::ClearPendingPackets() noexcept {
    ClearPacketQueue(pendingVideoPackets_, pendingVideoPacketBytes_);
    ClearPacketQueue(pendingAudioPackets_, pendingAudioPacketBytes_);
}

void PlayerSession::ClearPacketQueue(std::deque<AVPacket*>& queue, std::size_t& bytes) noexcept {
    for (auto*& packet : queue) av_packet_free(&packet);
    queue.clear();
    bytes = 0;
}

void PlayerSession::DecodePendingPacket(const bool video) noexcept {
    auto& queue = video ? pendingVideoPackets_ : pendingAudioPackets_;
    auto& bytes = video ? pendingVideoPacketBytes_ : pendingAudioPacketBytes_;
    if (queue.empty()) return;
    auto* packet = queue.front();
    queue.pop_front();
    bytes -= static_cast<std::size_t>(std::max(packet->size, 0));
    // Upstream added a decodeEnhancement flag so a packet whose EL was already
    // decoded ahead of time (its `opaque` is marked) does not decode the EL twice.
    // Our IAMF branch replaces the ordinary audio/video path entirely, so the two
    // changes are independent: keep the flag on the path it belongs to, and keep the
    // IAMF interception ahead of it.
    // Queued audio still has to go through the IAMF decoder when it owns the
    // track and no pump is feeding it, otherwise buffered packets would silently
    // play through FFmpeg. With the pump alive the packet is dropped: one owner
    // per shared libiamf handle (see the same rule in PumpPlayback).
    // The passthrough seam has the same first claim: an armed/engaged lane
    // normalizes and packs the packet instead of decoding it.
    // The passthrough seam has first claim while armed/engaged; a v2 module
    // stream retained for fallback must not consume the carrier behind it.
    if (!video && HandlePassthroughPacket(packet)) {
        av_packet_free(&packet);
        return;
    }
    // Licensed spatial module next: while it owns the carrier it also owns the
    // element decode, so the kernel never sees these access units. It is the
    // preferred route only -- when it is absent or fails, the packets fall
    // through to the FFmpeg basic path under the one-owner rule.
    if (!video && HandleLicensedSpatialPacket(packet)) {
        av_packet_free(&packet);
        return;
    }
    if (!video && iamfDecoder_ != nullptr && audioRenderer_ != nullptr) {
        av_packet_free(&packet);
        return;
    }
    if (!video && iamfDecoder_ != nullptr) (void)DecodeIamfPacket(packet);
    else DecodePacket(video ? videoDecoder_ : audioDecoder_, packet, video, format_);
    av_packet_free(&packet);
}

void PlayerSession::NormalizeVideoFrameTimestamp(AVFrame* frame) noexcept {
    if (frame == nullptr || format_ == nullptr || videoStream_ < 0) return;
    if (frame->decode_error_flags || (frame->flags & AV_FRAME_FLAG_CORRUPT)) ++snapshot_.decodeErrors;
    auto surfaceFormat = frame->format;
    if (frame->hw_frames_ctx) {
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
        surfaceFormat = frames->sw_format;
    }
    if (decodedSurfaceFormat_ != surfaceFormat || decodedSurfaceDecoder_ != videoDecoder_) {
        decodedSurfaceFormat_ = surfaceFormat;
        decodedSurfaceDecoder_ = videoDecoder_;
        surfaceFormatRefreshPending_ = true;
    }
    auto* stream = format_->streams[videoStream_];
    const auto originalPts = frame->best_effort_timestamp == AV_NOPTS_VALUE
        ? frame->pts : frame->best_effort_timestamp;
    std::int64_t duration = 0;
    if (frame->duration > 0) {
        duration = av_rescale_q(frame->duration, stream->time_base,
            AVRational{1, static_cast<int>(TicksPerSecond)});
    } else {
        const auto frameRate = stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0
            ? stream->avg_frame_rate : stream->r_frame_rate;
        if (frameRate.num > 0 && frameRate.den > 0) {
            duration = av_rescale_q(1, av_inv_q(frameRate),
                AVRational{1, static_cast<int>(TicksPerSecond)});
        }
    }
    // Raw elementary streams commonly carry neither PTS nor duration metadata.
    // A 25 fps fallback keeps their presentation clock monotonic until the
    // demuxer or decoder exposes a better cadence.
    if (duration <= 0) duration = TicksPerSecond / 25;

    if (originalPts == AV_NOPTS_VALUE) {
        const auto position = std::max<std::int64_t>(0, nextUntimedVideoPosition100ns_);
        const auto timestamp = av_rescale_q(position,
            AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base) +
            av_rescale_q(TimelineOrigin100ns(format_),
                AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base);
        frame->pts = timestamp;
        frame->best_effort_timestamp = timestamp;
        nextUntimedVideoPosition100ns_ = position + duration;
        return;
    }

    const auto position = StreamTimestampPosition100ns(format_, videoStream_, originalPts);
    nextUntimedVideoPosition100ns_ = std::max(nextUntimedVideoPosition100ns_, position + duration);
}

void PlayerSession::ResetCadenceSpread() noexcept {
    cadenceSpreadMin100ns_ = 0; cadenceSpreadMax100ns_ = 0;
    cadenceSpreadSamples_ = 0; cadenceModeRefreshPending_ = false;
    publishedFrameRateMode_ = nullptr;
    // 观测到的最快速率与散布同生命周期：只在媒体身份变化时清。上限是"初值与观测峰值里
    // 取大的那个"，所以重新发布（seek、设备恢复、EOF 那些路径都会走 RebuildMediaInfo）
    // 不能把已经抬上去的观测值抹掉——实测 12a 那件就因此从 60 掉回 25。
    mediaObservedPeakHz_ = 0.0;
}

const char* PlayerSession::MeasuredFrameRateMode() const noexcept {
    if (cadenceSpreadSamples_ < MinimumCadenceModeSamples || cadenceSpreadMax100ns_ <= 0)
        return nullptr;
    const auto spread = static_cast<double>(cadenceSpreadMax100ns_ - cadenceSpreadMin100ns_) /
        static_cast<double>(cadenceSpreadMax100ns_);
    // 5% 这条线两侧都有实测点：CFR 的取整散布只有 0.6%（16.6 与 16.7 ms 交替），而两段
    // 变速的夹具一上来就是 50%（20 与 40 fps）。12 帧这个门槛是为了不让片头那几帧的
    // 抖动单独定判词。
    return spread > 0.05 ? "variable" : "constant";
}

const char* PlayerSession::FrameRateModeLabel(const AVStream* stream, const AVRational guessed,
    const AVRational nominal) const noexcept {
    if (const auto* measured = MeasuredFrameRateMode()) return measured;
    // nominalFrameRate 在 r_frame_rate 无效时就是 guessed 的复制，比较它等于自己比自己，
    // 那个"constant"没有证据。此时报 unknown——宿主的映射本来就把别的值画成"—"
    // （FFF.Player/Form媒体信息.vb:183），不会多出一个要改的分支。
    if (stream == nullptr || stream->r_frame_rate.num <= 0 || stream->r_frame_rate.den <= 0)
        return "unknown";
    return av_cmp_q(guessed, nominal) == 0 ? "constant" : "variable";
}

std::int64_t PlayerSession::VideoFramePosition(const AVFrame* frame) const noexcept {
    if (frame == nullptr || format_ == nullptr || videoStream_ < 0) return snapshot_.position100ns;
    const auto pts = frame->best_effort_timestamp == AV_NOPTS_VALUE ? frame->pts : frame->best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE) return snapshot_.position100ns;
    return StreamTimestampPosition100ns(format_, videoStream_, pts);
}

void PlayerSession::EngagePresentationPace(const double floorHz, const double contentHz,
    const std::int64_t lag100ns, const char* via) noexcept {
    paceEngaged_ = true;
    paceHz_ = floorHz;
    paceOverDeliverStreak_ = 0;
    pacePacedFrames_ = 0;
    videoRenderer_.SetPresentPaceFloorHz(floorHz);
    paceLateStreak_ = 0;
    ResetPaceWindow();
}

void PlayerSession::ReleasePresentationPace(const char* reason) noexcept {
    if (!paceEngaged_) return;
    paceEngaged_ = false;
    videoRenderer_.SetPresentPaceFloorHz(0.0);
    paceHz_ = 0.0;
    paceLateStreak_ = 0;
    paceOverDeliverStreak_ = 0;
    pacePacedFrames_ = 0;
    ResetPaceWindow();
}

void PlayerSession::ResetPaceWindow() noexcept {
    paceWindowFrames_ = 0;
    paceWindowLate_ = 0;
    paceWindowLateLagSum100ns_ = 0;
}

bool PlayerSession::SettlePaceWindow(const std::int64_t lag100ns, const std::int64_t clock100ns,
    const double contentHz) noexcept {
    if (paceWindowFrames_ < PaceWindowFrames) return false;
    const auto windowFrames = paceWindowFrames_;
    const auto windowLate = paceWindowLate_;
    const auto windowLateLagSum100ns = paceWindowLateLagSum100ns_;
    const auto windowStart100ns = paceWindowStart100ns_;
    // Every outcome restarts the window, so the next settlement measures a fresh
    // stretch instead of averaging across a regime change.
    ResetPaceWindow();
    if (contentHz <= 0.0 || windowLate == 0) return false;
    const auto share = static_cast<double>(windowLate) / static_cast<double>(windowFrames);
    const auto span100ns = clock100ns - windowStart100ns;
    const auto meanLateLag100ns = windowLateLagSum100ns / static_cast<std::int64_t>(windowLate);
    // The evidence bar: persistent lateness, a span long enough for a rate to
    // mean something, and a typical lag still inside the drift budget. The mean
    // is the cap test, not the settling frame's lag alone: that frame is one
    // sawtooth sample, and on the 8K stream it read 20 ms on windows whose late
    // pictures had all sat at 600-740 ms. The settling frame's own lag is
    // checked as well, mirroring the streak path's over-cap hold: taking the
    // cadence over from a picture that is already past the lip-sync budget
    // buys one paced frame and an immediate drift-cap release.
    if (share < PaceWindowLateShare || span100ns < PaceEstimateMinSpan100ns ||
        meanLateLag100ns > PaceDriftCap100ns || lag100ns > PaceDriftCap100ns) {
        return false;
    }
    // The sustainable delivery rate, measured directly: while the pacer is off
    // every decoded picture becomes exactly one arrival (shown or discarded), so
    // the arrival rate over the window IS the rate the pipeline sustains. The
    // lag-growth estimate the streak uses reads an oscillating stream's sawtooth
    // phase rather than its trend -- a window settling on an on-time picture
    // measures negative growth -- so the arrival rate replaces it here. The
    // min/max form rather than std::clamp because a sub-10 Hz source would make
    // the clamp's bounds cross.
    const auto spanSeconds = static_cast<double>(span100ns) / 10'000'000.0;
    const auto popHz = spanSeconds > 0.0 ? static_cast<double>(windowFrames) / spanSeconds : 0.0;
    const auto floorHz = std::min(contentHz, std::max(popHz, PaceMinimumHz));
    if (floorHz > contentHz * PaceDeficitFraction) return false;
    EngagePresentationPace(floorHz, contentHz, lag100ns, "window");
    return true;
}

void PlayerSession::PresentVideoFrame(AVFrame* frame, AVFormatContext* owner,
    const bool seekPreview) noexcept {
    // lsel selects one layer of a layered AV1 item. alllayers makes dav1d hand
    // back every layer; only the selected one belongs on screen. 0xFFFF means
    // "all layers" and keeps the progressive presentation. The selected layer's
    // frame is the one the item is defined to display, so presentation stops
    // there even if more layers follow.
    if (staticImage_ && owner == format_ && layeredStillImage_ && layeredLsel_ &&
        layeredLayerId_ >= 0 && layeredLayerId_ != 0xFFFF) {
        const auto ordinal = layeredPresentOrdinal_++;
        if (layeredPresentDone_ || ordinal != layeredLayerId_) {
            if (ordinal >= layeredLayerId_) layeredPresentDone_ = true;
            return;
        }
        layeredPresentDone_ = true;
    }
    auto* stream = owner->streams[videoStream_];
    const auto pts = frame->best_effort_timestamp == AV_NOPTS_VALUE ? frame->pts : frame->best_effort_timestamp;
    const auto position = pts == AV_NOPTS_VALUE ? snapshot_.position100ns :
        StreamTimestampPosition100ns(owner, videoStream_, pts);
    // 内容周期 = 这一帧要在屏上占多久，是渲染器丢弃分桶与停留判带的操作数来源。它不再
    // 是翻帧率上限——上限改成 per-媒体，打开媒体时由 RebuildMediaInfo 推一次
    // （MediaFrameRateCeilingHz）。按"离呈现时钟最近"取，四级：
    //   ① 队列里下一帧的 PTS − 本帧 PTS。释放闸比的就是这个 position，所以用同一个差
    //      去定这一帧的停留，两者不可能互相掐。可变帧率的间距只有这里是**测出来**的。
    //   ② frame->duration —— 队列已空（片尾、静图）时没有 ① 可用。
    //   ③ 容器率 avg→r —— 整片一个常数，可变帧率在这一档必然失真。实测形状：VFR 的 .ts
    //      包级 duration 170/170 全是 N/A，而 avg 被 demuxer 按流头填成 25/1，于是
    //      后 2 秒的 60fps 被上限掐到 25，4 秒里丢 68 帧（present_pacing_probe ⑥ 的晚段）。
    //   ④ 0 = 未知 —— 渲染器的 min() 自动只剩面板那一半。这一档不是可选项：缺了它，
    //      ①②③ 全落空时这里会静默留着**上一条媒体**的周期，正是 §A9 ⑤ 要抓的形状。
    std::int64_t contentPeriod100ns = 0;
    bool perFrameEvidence = false;
    // ① 只认队列路（PresentVideoFrame 的另一个调用点是暂停/seek 单帧路，那时队列里
    //    还留着 seek 前的帧，front() 不是本帧的下一帧）。判据就用调用方自己那一条
    //    Playing 谓词，不另立标准。
    if (!videoFrameQueue_.empty() && state_.load() == FFF3FPState::Playing) {
        const auto next = VideoFramePosition(videoFrameQueue_.front());
        if (next > position) { contentPeriod100ns = next - position; perFrameEvidence = true; }
    }
    if (contentPeriod100ns <= 0 && frame->duration > 0) {
        contentPeriod100ns = av_rescale_q(frame->duration, stream->time_base,
            AVRational{1, static_cast<int>(TicksPerSecond)});
        perFrameEvidence = true;
    }
    if (contentPeriod100ns <= 0) {
        const auto frameRate = stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0
            ? stream->avg_frame_rate : stream->r_frame_rate;
        if (frameRate.num > 0 && frameRate.den > 0)
            contentPeriod100ns = av_rescale_q(1, av_inv_q(frameRate),
                AVRational{1, static_cast<int>(TicksPerSecond)});
    }
    lastVideoFrameDuration100ns_ = contentPeriod100ns > 0 ? contentPeriod100ns : 0;
    if (perFrameEvidence && contentPeriod100ns > 0) {
        if (cadenceSpreadSamples_ == 0)
            cadenceSpreadMin100ns_ = cadenceSpreadMax100ns_ = contentPeriod100ns;
        else {
            cadenceSpreadMin100ns_ = std::min(cadenceSpreadMin100ns_, contentPeriod100ns);
            cadenceSpreadMax100ns_ = std::max(cadenceSpreadMax100ns_, contentPeriod100ns);
        }
        ++cadenceSpreadSamples_;
        // 上限只允许被"看见的更快的那一帧"抬高，永不自己回落（换媒体才整份替换）。
        // 这条不是保险，是必需的：`r_frame_rate` 的误差方向**不是**只会偏松——TS 没有全局索引，
        // 解容器按流头采样，`12b_vfr_20then40.ts` 实测 `r_frame_rate=20/1`、`av_guess=20/1`，
        // 而后半段真的是 40fps（电池读到的平台段是 [2.60s@20][1.88s@40]）。
        // 消融实测（docs/03 §A12）说清危害的边界：关掉上抬以后报出去的上限停在 20，那是个假数，
        // 但**视频翻帧并没有被它掐住**——后半段仍以 40.1Hz 呈现、传统口径丢弃 0，因为有新画面时
        // presenter 不等排程。所以危害是"读数错"＋"没有新画面时那条覆盖层排程按错周期走"，不是
        // 丢帧；真要让上限去钳视频就只能丢真帧，那是错的。偏松同理无害：上限松只等于让面板那一半
        // （vblank 钳 + 丢弃分桶）继续当限制。
        mediaObservedPeakHz_ = std::max(mediaObservedPeakHz_,
            10'000'000.0 / static_cast<double>(cadenceSpreadMin100ns_));
        videoRenderer_.RaiseMediaFrameRateCeilingHz(mediaObservedPeakHz_ * playbackRate_.load());
        // 判词第一次成立时刷一次 media info：RebuildMediaInfo 只在 open／设备恢复／换轨
        // 那些路径被调，不刷的话这个字段会永远停在"还没测出来"的那一版。只刷一次。
        // 判词变了才重发布（不是每帧刷 JSON，也不是一次性发布）。
        const char* mode = MeasuredFrameRateMode();
        if (mode != nullptr && mode != publishedFrameRateMode_)
            cadenceModeRefreshPending_ = true;
    }
    // Hand the source period to the cadence lock. It is what lets the presenter size each
    // flip in refresh slots (2.4 slots for 60 fps on 144 Hz) instead of taking one slot per
    // flip, which is how a display-synced loop ends up re-scanning-out the same frame.
    videoRenderer_.SetContentFramePeriod100ns(lastVideoFrameDuration100ns_);
    auto nextIndex = snapshot_.frameIndex + 1;
    if (nextIndex < 0) nextIndex = 0;
    if (pts != AV_NOPTS_VALUE) {
        if (rebuildingFrameIndex_) {
            if (rebuildPacketIndex_) {
                // The rebuild now indexes every video packet, including the
                // non-reference pictures AVDISCARD_NONREF drops. Place the
                // decoded picture in that absolute PTS table instead of counting
                // only the pictures that survived the skip.
                auto indexed = std::lower_bound(framePtsIndex_.begin(), framePtsIndex_.end(), pts);
                if (indexed == framePtsIndex_.end() || *indexed != pts)
                    indexed = framePtsIndex_.insert(indexed, pts);
                nextIndex = framePtsIndexBase_ +
                    static_cast<std::int64_t>(std::distance(framePtsIndex_.begin(), indexed));
            } else {
                // During an out-of-window SeekFrame rebuild without the packet
                // index, the rolling PTS table is rebuilt from the stream start.
                // Its absolute index must follow the decoded ordinal rather than
                // the deque's local size.
                nextIndex = std::max<std::int64_t>(0, snapshot_.frameIndex + 1);
                auto indexed = std::lower_bound(framePtsIndex_.begin(), framePtsIndex_.end(), pts);
                if (indexed == framePtsIndex_.end() || *indexed != pts)
                    framePtsIndex_.insert(indexed, pts);
            }
        } else if (framePtsIndex_.empty() || pts > framePtsIndex_.back()) {
            framePtsIndex_.push_back(pts);
            nextIndex = framePtsIndexBase_ + static_cast<std::int64_t>(framePtsIndex_.size() - 1);
        } else {
            auto indexed = std::lower_bound(framePtsIndex_.begin(), framePtsIndex_.end(), pts);
            if (indexed == framePtsIndex_.end() || *indexed != pts)
                indexed = framePtsIndex_.insert(indexed, pts);
            nextIndex = framePtsIndexBase_ +
                static_cast<std::int64_t>(std::distance(framePtsIndex_.begin(), indexed));
        }
        while (framePtsIndex_.size() > MaximumIndexedVideoFrames) {
            framePtsIndex_.pop_front();
            ++framePtsIndexBase_;
        }
    }
    const auto fulfillingSeek = seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 || keyframeSeekPending_;
    // Pictures short of the target are normally held back: presenting them would put a
    // position on screen the seek did not ask for. A preview is the one exception -- it
    // is allowed through precisely so the wait for the exact target has something to
    // show. Everything downstream then treats it as a picture without a timeline move.
    //
    // A frame-index seek has two shapes. Inside the rolling index, DoSeek installs
    // the target PTS too, so time is the authority; comparing the local PTS ordinal
    // against the caller's absolute frame number would never present the target. A
    // rebuild outside the window has no absolute frame number available until the
    // prefix reaches it, so it must keep the ordinal gate.
    const bool frameOrdinalGate = seekTargetFrame_ >= 0 &&
        (rebuildingFrameIndex_ || seekTarget100ns_ < 0);
    if (!seekPreview &&
        ((!keyframeSeekPending_ && seekTarget100ns_ >= 0 && position < seekTarget100ns_) ||
         (frameOrdinalGate && nextIndex < seekTargetFrame_))) { snapshot_.frameIndex = nextIndex; return; }
    // Frame-seek anchor: with the PTS table now rebuilt from the seek's keyframe the
    // window offset is 0, so the target picture would be numbered from the keyframe
    // instead of by the ordinal the caller asked for. Pin it once, here, at the moment
    // the target is in hand; every later frame then continues from the right number.
    // Skipped during a rebuild, where the ordinal is derived from the decoded count.
    if (!seekPreview && !rebuildingFrameIndex_ && seekTargetFrame_ >= 0 &&
        pts != AV_NOPTS_VALUE) {
        auto anchored = std::lower_bound(framePtsIndex_.begin(), framePtsIndex_.end(), pts);
        if (anchored != framePtsIndex_.end() && *anchored == pts) {
            const auto ordinal = static_cast<std::int64_t>(
                std::distance(framePtsIndex_.begin(), anchored));
            framePtsIndexBase_ = seekTargetFrame_ - ordinal;
            nextIndex = seekTargetFrame_;
        }
    }

    // Frames skipped while chasing a seek target never reached this index, but
    // every frame from here on has a final presentation index -- including one
    // dropped for lateness, which still carried metadata for that index. The
    // ring is keyed by that index so the host's injection can use the same
    // matching rule the renderer already applies.
    // A preview frame is about to be replaced by the target on the timeline, and the
    // window offset it was numbered against is about to be re-anchored, so caching its
    // side data would file it under an index the target will later own.
    // A demuxer BACKWARD seek is documented to land on a keyframe, but a broken
    // index or an open-GOP file can hand the decoder a dependent picture. Do not
    // satisfy a keyframe seek with that picture: keep decoding until the decoder
    // actually emits a key frame. This check is codec-gated because some decoders
    // (notably the current VVC path) do not populate key flags reliably.
    if (keyframeSeekPending_ && owner != nullptr && videoStream_ >= 0 &&
        owner->streams[videoStream_] != nullptr &&
        SeekSkipCodecSupported(owner->streams[videoStream_]->codecpar->codec_id) &&
        !(frame->flags & AV_FRAME_FLAG_KEY)) {
        // Some HEVC paths (and cache-replayed packets) omit AV_FRAME_FLAG_KEY
        // on the decoder output even though the demuxer landed on the requested
        // keyframe. A picture at or past the requested keyframe timestamp is a
        // usable landing; refusing it leaves keyframeSeekPending_ set forever.
        const bool reachedTarget = seekTarget100ns_ >= 0 &&
            position != AV_NOPTS_VALUE &&
            position + (lastVideoFrameDuration100ns_ > 0
                ? lastVideoFrameDuration100ns_ : 166667) >= seekTarget100ns_;
        if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
            std::fwprintf(stderr,
                L"[seek] keyframe candidate pos=%.3f target=%.3f flags=0x%x accept=%d\n",
                static_cast<double>(position) / 10'000.0,
                static_cast<double>(seekTarget100ns_) / 10'000.0,
                frame->flags, reachedTarget ? 1 : 0);
        if (!reachedTarget) return;
    }
    if (!seekPreview) CacheFrameSideData(frame, nextIndex);

    if (keyframeSeekPending_) {
        if (seekProfileStartTick_ != 0 && SeekProfileEnabled())
            std::fprintf(stderr,
                "[seek-profile] present kind=keyframe target=%.3fms actual=%.3fms wall=%llums\n",
                seekTarget100ns_ / 10'000.0, position / 10'000.0,
                static_cast<unsigned long long>(GetTickCount64() - seekProfileStartTick_));
        seekProfileStartTick_ = 0;
        keyframeSeekPending_ = false;
        seekTarget100ns_ = -1;
        seekTargetFrame_ = -1;
        cacheSeekActive_ = false;
        ResetClock(position);
        if (audioRenderer_) { ResetTempo(position); audioRenderer_->Reset(position); }
    }

    const auto frameDuration = std::max<std::int64_t>(0, lastVideoFrameDuration100ns_);
    const auto lateTolerance = std::max<std::int64_t>(frameDuration * 2, 500'000);
    const auto clock100ns = ClockPosition();
    // An "arrival" is a picture the worker popped while the session is really
    // playing. The rolling engage window counts every arrival, late or not, so
    // a deficit that oscillates still fills a window even though it never
    // builds the streak the fast path needs. Pause, seek and the pre-first-frame
    // gap are not arrivals: they would stretch the window's span and corrupt
    // its rate estimate, so they reset it instead. The first-frame exclusion
    // carries over from the discard test below -- until one picture has been
    // presented there is no timing relationship to measure.
    const auto arrivalCounts = state_.load() == FFF3FPState::Playing && !fulfillingSeek &&
        !audioBlockedUntilVideoFrame_ && snapshot_.framePts != AV_NOPTS_VALUE;
    const auto late = arrivalCounts &&
        // Drop a late picture only when a newer one can replace it. A decoder
        // below realtime must keep showing its newest output, not freeze forever.
        !videoFrameQueue_.empty() &&
        position + lateTolerance < clock100ns;
    const auto contentHz = frameDuration > 0 ? 10'000'000.0 / static_cast<double>(frameDuration) : 0.0;
    // A late picture is either discarded or, while the pacer is engaged and within
    // its drift budget, shown at the slower cadence the renderer is holding. The
    // bucketing below runs for both outcomes because it decides which is which.
    bool discardLateFrame = false;
    // True when the source cadence is already at the panel cadence (60 on 60 Hz,
    // 59.94 on 59.94 Hz). The occasional late picture there is phase/scheduling
    // noise, not a pipeline bottleneck: fewer decoded frames cannot make the panel
    // scan out more pictures. It stays in the user-visible dropped counter but must
    // not feed the decode-skip ladder.
    bool cadenceLimited = false;
    // True when the pacer, not the pipeline, chose to hand this late picture back
    // to the discard path. Those drops are cadence policy, not evidence of a
    // decode/present bottleneck.
    bool paceManagedDiscard = false;
    // True only when the panel is the binding constraint. That frame belongs to
    // displayRateDiscardedFrames_ alone: it must not also move the traditional counter
    // or feed the adaptive-downscale policy (the panel owns the limit, a smaller
    // picture cannot fix it). The comment below has always said this; the accounting
    // at the end of this block used to ignore the distinction.
    bool displayRateDiscard = false;
    if (late) {
        snapshot_.frameIndex = nextIndex;
        // Two different reasons land at this one test, and they must not share a counter.
        //
        //   content rate > panel rate -- the frame is late because the display can only
        //     scan out DisplayCadenceHz() frames per second while the source delivers more.
        //     Nothing in the pipeline is failing: at 240 fps on a 144 Hz panel the queue
        //     gains ~2.4 ms of lateness per frame and must overflow any tolerance. Counted as
        //     display-rate discards.
        //   otherwise -- the pipeline fell behind the media clock (decode, upload, a costly
        //     frame). Counted as droppedVideoFrames, the traditional reading.
        //
        // The distinction is not cosmetic: the adaptive-downscale policy below exists to
        // relieve a decode/upload bottleneck, and feeding it display-rate discards would make
        // it resample 240 fps content down toward the window size to fix something a smaller
        // picture cannot fix -- the panel is the binding constraint. So it is not fed here.
        //
        // Caveat kept honest: a genuine pipeline stall *during* such content is classified
        // into the display-rate bucket too. The count therefore means "discarded while the
        // panel was the binding constraint", which is what a caller acts on, and it is
        // reported separately so the traditional reading stays clean.
        const auto displayHz = videoRenderer_.DisplayCadenceHz();
        cadenceLimited = videoRenderer_.HasOutputWindow() &&
            contentHz >= displayHz * 0.98;
        // HasOutputWindow() is part of the test, not decoration: with no window the renderer
        // never runs a display detection, so DisplayCadenceHz() falls back to its 60.0f
        // construction default and headless/clip playback of anything faster than 60 fps would
        // be labelled "the panel cannot keep up" when there is no panel in the session at all.
        // Those drops stay in the traditional bucket, where they belong.
        // The 0.5% margin is a deliberate trade-off, and one edge is knowingly on the wrong
        // side of it: 60 fps content on a 59.94 Hz panel really is panel-limited, but 60 is
        // not greater than 59.94 x 1.005, so those ~0.06 discards per second land in the
        // traditional bucket. Without the margin the two buckets would flip back and forth
        // every time the declared refresh rate moved with a display-mode change, which is
        // worse than a stable, documented 0.1% misattribution.
        const auto lag100ns = clock100ns - position;
        if (videoRenderer_.HasOutputWindow() && contentHz > displayHz * 1.005) {
            // The panel is the binding constraint: no cadence can present more pictures
            // per second than the display scans out, so this bucket never engages the
            // pacer and an engaged pacer steps aside for it.
            displayRateDiscardedFrames_.fetch_add(1, std::memory_order_relaxed);
            if (paceEngaged_) ReleasePresentationPace("panel-limited");
            paceLateStreak_ = 0;
            ResetPaceWindow();
            discardLateFrame = true;
            displayRateDiscard = true;
        } else if (paceEngaged_) {
            if (lag100ns > PaceDriftCap100ns) {
                // Past the lip-sync budget the smooth trade is no longer worth it:
                // hand the frame back to the discard path, which burns the lag down.
                ReleasePresentationPace("drift-cap");
                discardLateFrame = true;
                paceManagedDiscard = true;
            } else {
                ++pacePacedFrames_;
                ++paceOverDeliverStreak_;
                if (paceOverDeliverStreak_ >= PaceOverDeliverFrames) {
                    // Every one of the last pictures found a newer one already queued:
                    // the pipeline is delivering faster than the pacer presents (it
                    // recovered, or the floor is now too slow). Hand cadence control
                    // back and let the discard path rebalance the queue.
                    ReleasePresentationPace("over-delivery");
                    discardLateFrame = true;
                    paceManagedDiscard = true;
                }
                // else: show this picture. It falls through to the render path; the
                // renderer's pace floor is what holds it on screen longer.
            }
        } else {
            ++paceLateStreak_;
            if (paceLateStreak_ == 1) {
                paceStreakClock100ns_ = clock100ns;
                paceStreakLag100ns_ = lag100ns;
            }
            // Rolling-window accounting. This arrival counts whether or not the
            // streak fast path fires below: the two are independent evidence of
            // the same deficit, and the window is the only one an oscillating
            // stream ever produces.
            if (paceWindowFrames_ == 0) paceWindowStart100ns_ = clock100ns;
            ++paceWindowFrames_;
            ++paceWindowLate_;
            paceWindowLateLagSum100ns_ += lag100ns;
            if (paceLateStreak_ >= PaceEngageLateFrames && lag100ns > PaceDriftCap100ns) {
                // Already past the lip-sync budget: the classic path owns this stream,
                // and re-evaluating every streak would only spam the trace.
                paceLateStreak_ = 0;
                discardLateFrame = true;
            } else if (paceLateStreak_ >= PaceEngageLateFrames && contentHz > 0.0) {
                // Sustainable delivery rate, measured on the streak itself: the lag
                // grows at (1 - delivered fraction) per second of clock, so the
                // fraction is 1 - dLag/dt from the first late picture of the streak.
                // A burst of late pictures lands inside one render loop and reads as
                // "no growth" -- that is the backlog-burn case, and the full content
                // rate is the right floor for it.
                double fraction = 1.0;
                const auto span100ns = clock100ns - paceStreakClock100ns_;
                if (span100ns >= PaceEstimateMinSpan100ns) {
                    const auto growth = static_cast<double>(lag100ns - paceStreakLag100ns_) /
                        static_cast<double>(span100ns);
                    fraction = std::clamp(1.0 - growth, 0.05, 1.0);
                }
                const auto floorHz = std::clamp(fraction * contentHz, PaceMinimumHz, contentHz);
                if (floorHz <= contentHz * PaceDeficitFraction) {
                    EngagePresentationPace(floorHz, contentHz, lag100ns, "streak");
                    ++pacePacedFrames_;
                } else {
                    // Lateness with no measurable deficit behind it (a one-off costly
                    // frame): pacing at the content rate would only add lag.
                    paceLateStreak_ = 0;
                    discardLateFrame = true;
                }
            } else if (SettlePaceWindow(lag100ns, clock100ns, contentHz)) {
                // The window found the deficit the streak could not: this late
                // picture is the one the pacer shows, at the cadence the window
                // just measured.
                ++pacePacedFrames_;
            } else {
                discardLateFrame = true;
            }
        }
        if (discardLateFrame) {
            if (!displayRateDiscard) {
                ++snapshot_.droppedVideoFrames;
                if (!paceManagedDiscard && !cadenceLimited)
                    pipelineLateDiscardedFrames_.fetch_add(1, std::memory_order_relaxed);
                // Feed the drop to the adaptive-downscale policy. Only software decoding can
                // benefit, because a hardware frame never crosses PCIe as CPU planes.
                if (!IsHardwareFrame(frame))
                    videoRenderer_.ObserveFrameForAdaptiveDownscale(true);
            }
        }
    } else if (arrivalCounts) {
        // An on-time picture breaks both streaks: whatever deficit (or over-delivery)
        // the last stretch showed is over as far as this frame is concerned. While the
        // pacer is engaged this is the steady state -- the queue is empty at pop, so
        // the floor is holding the cadence, not the discard path.
        paceLateStreak_ = 0;
        paceOverDeliverStreak_ = 0;
        if (!paceEngaged_) {
            // It also counts into the rolling window: on an oscillating stream the
            // on-time arrivals are half the evidence, and skipping them would make
            // every window look saturated with lateness.
            if (paceWindowFrames_ == 0) paceWindowStart100ns_ = clock100ns;
            ++paceWindowFrames_;
            if (SettlePaceWindow(clock100ns - position, clock100ns, contentHz))
                ++pacePacedFrames_;
        }
    } else if (paceEngaged_ || paceLateStreak_ != 0 || paceOverDeliverStreak_ != 0 ||
        paceWindowFrames_ != 0) {
        // Not an arrival (pause, seek, the pre-first-frame gap): the timing
        // relationship any window was measuring is gone, so its span would be
        // meaningless. Drop the streaks and the half-filled window alike.
        paceLateStreak_ = 0;
        paceOverDeliverStreak_ = 0;
        ResetPaceWindow();
    }
    if (discardLateFrame) {
        snapshot_.queuedVideoFrames = static_cast<std::uint32_t>(videoFrameQueue_.size());
        PublishSnapshot();
        return;
    }

    AVFrame* renderFrame = frame;
    // A D3D11 surface can be handed to the renderer as-is; so can a CUDA surface when
    // the default-on interop path accepts it (CanImportCudaFrame is the cheap half -- the
    // device-side Probe still runs inside Render and falls back to a download). Anything
    // else (QSV, CUDA with FFF3FP_CUDA_D3D11_INTEROP=0, or a driver/adapter refusal) has
    // to come back to CPU memory first as a semi-planar frame.
    // A still image is downloaded even when it is a D3D11 surface, because the two routes
    // do not agree on chroma siting: the texture route substitutes AVCHROMA_LOC_LEFT for an
    // unspecified site (VideoRenderer::ResolveChromaOffset's caller) while the plane route
    // applies no offset, and images have always been presented through the plane route.
    // Measured: hardware-decoded AVIF stills at 640x480 / 960x540 / 1280x720 differed from
    // the CPU arm on 1.07%-2.24% of pixels, in full-height vertical stripes up to 0.518
    // (docs/99 section 13). Downloading puts both arms on the route that already matched
    // HEVC and every >=1920x1080 sample exactly.
    const auto cudaDirect = videoRenderer_.CanImportCudaFrame(frame);
    // A D3D11 surface decoded on another adapter cannot be pasted into this
    // renderer's textures: the two resources belong to different devices.
    // Download it to CPU planes first. The renderer guards the same case at its
    // own entry point, so no cross-device copy can slip through either path.
    const auto directlyImportable = CanPresentHardwareFrameDirectly(frame, videoRenderer_) || cudaDirect;
    if (IsHardwareFrame(frame) && (!directlyImportable || (staticImage_ && owner == format_))) {
        if (videoTransferFrame_ == nullptr) videoTransferFrame_ = av_frame_alloc();
        if (videoTransferFrame_ == nullptr) {
            Fail(FFFResult::NativeFailure, "Could not allocate the reusable hardware-transfer frame.");
            return;
        }
        av_frame_unref(videoTransferFrame_);
        const auto transferStart = std::chrono::steady_clock::now();
        const auto transferResult = av_hwframe_transfer_data(videoTransferFrame_, frame, 0);
        if (transferResult < 0) {
            if (snapshot_.decodeMode == FFF3FPDecodeMode::Gpu) {
                hardwareFallbackPending_ = true;
                pendingHardwareFallbackReason_ = "The GPU frame transfer failed: " +
                    FfmpegError(transferResult) + "; playback continued with CPU decoding.";
                return;
            }
            Fail(FFFResult::FfmpegFailure, "Could not transfer the hardware-decoded frame for presentation.");
            return;
        }
        snapshot_.hardwareTransfer100ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - transferStart).count() / 100);
        av_frame_copy_props(videoTransferFrame_, frame);
        renderFrame = videoTransferFrame_;
    }
    const auto previousColorMode = snapshot_.actualColorMode;
    const auto firstFrameForMedia = snapshot_.framePts == AV_NOPTS_VALUE;
    // P3 -> BT.2020 runs **before** the frame is cached and rendered, so the
    // retained recovery frame is already converted and a device-loss redraw
    // does not lose the gamut again. It reads CPU planes, so a frame still held on
    // the GPU is left to the renderer's own wide-gamut path instead.
    const AVFrame* frameToRender = renderFrame;
    AVFrame* gamutConverted = nullptr;
    if (staticImage_ && owner == format_ && !IsHardwareFrame(renderFrame) &&
        NeedsPrimariesCarrier(renderFrame)) {
        if (ConvertPrimariesToBt2020(renderFrame, &gamutConverted) == FFFResult::Success &&
            gamutConverted != nullptr) {
            frameToRender = gamutConverted;
        }
    }
    if (staticImage_ && owner == format_) {
        if (stillImageFrame_ == nullptr) stillImageFrame_ = av_frame_alloc();
        if (stillImageFrame_ == nullptr) {
            Fail(FFFResult::NativeFailure, "Could not retain the still-image frame for graphics recovery.");
            if (gamutConverted != nullptr) av_frame_free(&gamutConverted);
            return;
        }
        av_frame_unref(stillImageFrame_);
        const auto retainResult = av_frame_ref(stillImageFrame_, frameToRender);
        if (retainResult < 0) {
            Fail(FFFResult::NativeFailure,
                "Could not retain the still-image frame for graphics recovery: " +
                FfmpegError(retainResult));
            if (gamutConverted != nullptr) av_frame_free(&gamutConverted);
            return;
        }
    }
    // A frame that reaches the renderer counts against the adaptive-downscale drop
    // ratio; hardware frames never engage the policy, so they are excluded here too.
    if (renderFrame != nullptr && !IsHardwareFrame(renderFrame))
        videoRenderer_.ObserveFrameForAdaptiveDownscale(false);
    // Optional auxiliary layer: the caller's per-frame request says "this picture
    // is expected to carry the composed signal". The frame is paired by PTS within
    // one base-frame period; when nothing pairs, the params still go to the
    // renderer so it withholds the caller's colour table instead of sampling it on
    // an uncomposed picture.
    AVFrame* auxiliaryFrame = nullptr;
    FFF3FPAuxiliaryComposition auxiliaryComposition{};
    bool elCompositionRequested = false;
    const bool auxMetadataRequested =
        auxMetadataRequested_.load(std::memory_order_acquire);
    const bool auxLayerActive =
        auxLayerRequested_.load(std::memory_order_acquire);
    if (auxLayerActive || auxMetadataRequested) {
        AuxCompositionRequest request{};
        const bool hasRequest = auxLayerActive &&
            SelectAuxiliaryComposition(nextIndex, request);
        elCompositionRequested = hasRequest && request.enabled != 0;
        if (elCompositionRequested) {
            auxiliaryFrame = TakeAuxiliaryFrame(pts, owner);
            // A composition request is the only reader that needs the auxiliary
            // SAMPLES. When the renderer can sample the decoder's surface, the frame
            // travels there untouched -- no readback, no repack -- and the samples
            // only ever exist on the GPU. The CPU path below is the fallback: an
            // 8-bit layer, a foreign device, or a backend that cannot import it.
            const bool surfaceComposable = auxiliaryFrame != nullptr &&
                IsHardwareFrame(auxiliaryFrame) &&
                videoRenderer_.CanComposeAuxiliaryFromSurface(auxiliaryFrame);
            if (auxiliaryFrame != nullptr && IsHardwareFrame(auxiliaryFrame) &&
                !surfaceComposable) {
                AVFrame* transferred = av_frame_alloc();
                const auto transferStart = std::chrono::steady_clock::now();
                if (transferred != nullptr &&
                    av_hwframe_transfer_data(transferred, auxiliaryFrame, 0) >= 0) {
                    auxCostTransfer100ns_ +=
                        To100ns(std::chrono::steady_clock::now() - transferStart);
                    // The transfer brings the samples only: on this libavutil the
                    // returned frame arrived with nb_side_data == 0, so every
                    // side-data blob was lost and the side-data ring went empty --
                    // the pump then had nothing to bake and withdrew its table.
                    // Copy the properties explicitly (side data, timestamps,
                    // colour tags) instead of trusting the transfer to do it.
                    av_frame_copy_props(transferred, auxiliaryFrame);
                    av_frame_free(&auxiliaryFrame);
                    auxiliaryFrame = transferred;
                } else {
                    // No samples means no composition for this frame: hand the
                    // renderer nothing rather than a surface it cannot sample.
                    av_frame_free(&transferred);
                    av_frame_free(&auxiliaryFrame);
                }
            }
            // The surface's software format is P010; the renderer reads planar.
            if (auxiliaryFrame != nullptr && auxiliaryFrame->format == AV_PIX_FMT_P010LE) {
                const auto repackStart = std::chrono::steady_clock::now();
                AVFrame* planar = RepackP010ToPlanar(auxiliaryFrame);
                auxCostRepack100ns_ += To100ns(std::chrono::steady_clock::now() - repackStart);
                if (planar != nullptr) {
                    av_frame_free(&auxiliaryFrame);
                    auxiliaryFrame = planar;
                }
            }
            auxiliaryComposition = FFF3FPAuxiliaryComposition{
                sizeof(FFF3FPAuxiliaryComposition),
                FFF3FP_AUXILIARY_COMPOSITION_VERSION, nextIndex,
                request.enabled, request.residualCenter, request.residualShift,
                request.maxValue};
        } else if (auxMetadataRequested && !seekPreview) {
            // Metadata-only pairing: the frame is consumed and its side data
            // filed under this presentation index, but the renderer still
            // receives no composition parameter, so the picture is unchanged.
            auxiliaryFrame = TakeAuxiliaryFrame(pts, owner);
        }
        if (auxiliaryFrame != nullptr && auxMetadataRequested && !seekPreview)
            CacheFrameSideData(auxiliaryFrame, nextIndex);
        if (auxiliaryFrame != nullptr) ++auxPairHits_;
        else ++auxPairMisses_;
        // One line a second is enough to tell a pairing stall from a decode stall:
        // `queue` frozen at the limit means the EL decoder stopped producing, a
        // growing `timeouts` with a healthy queue means the two timelines disagree.
        if (AuxiliaryTraceEnabled()) {
            static std::uint64_t lastAuxTraceMs = 0;
            const auto traceNowMs = ::GetTickCount64();
            if (traceNowMs - lastAuxTraceMs >= 1000u) {
                lastAuxTraceMs = traceNowMs;
                std::fprintf(stderr,
                    "[aux] idx=%lld queue=%zu decoded=%lld hits=%lld misses=%lld pair=%s hw=%d timeouts=%lld abandoned=%d\n",
                    static_cast<long long>(nextIndex), auxFrameQueue_.size(),
                    static_cast<long long>(auxFramesDecoded_),
                    static_cast<long long>(auxPairHits_),
                    static_cast<long long>(auxPairMisses_),
                    auxiliaryFrame != nullptr ? "hit" : "miss",
                    auxDecoderIsHardware_ ? 1 : 0,
                    static_cast<std::int64_t>(auxPairTimeouts_),
                    auxPairWaitAbandoned_ ? 1 : 0);
                static std::uint64_t lastCostDecode = 0;
                static std::uint64_t lastCostTransfer = 0;
                static std::uint64_t lastCostRepack = 0;
                const auto costMs = [](const std::uint64_t ticks) noexcept {
                    return static_cast<double>(ticks) / 10000.0;
                };
                std::fprintf(stderr,
                    "[aux] cost/s decode=%.1fms transfer=%.1fms repack=%.1fms frames=%llu\n",
                    costMs(auxCostDecode100ns_ - lastCostDecode),
                    costMs(auxCostTransfer100ns_ - lastCostTransfer),
                    costMs(auxCostRepack100ns_ - lastCostRepack),
                    static_cast<unsigned long long>(auxFramesDecoded_));
                lastCostDecode = auxCostDecode100ns_;
                lastCostTransfer = auxCostTransfer100ns_;
                lastCostRepack = auxCostRepack100ns_;
            }
        }
    }
    const auto renderResult = videoRenderer_.Render(frameToRender, nextIndex,
        staticImage_ && owner == format_, false, false, staticImage_ && owner == format_,
        auxiliaryFrame, elCompositionRequested ? &auxiliaryComposition : nullptr,
        staticImage_ && owner == format_ ? static_cast<std::uint32_t>(stillDisplayWidth_) : 0,
        staticImage_ && owner == format_ ? static_cast<std::uint32_t>(stillDisplayHeight_) : 0);
    if (auxiliaryFrame != nullptr) av_frame_free(&auxiliaryFrame);
    if (gamutConverted != nullptr) av_frame_free(&gamutConverted);
    if (renderResult != FFFResult::Success) {
        if (renderResult == FFFResult::DeviceFailure &&
            videoRenderer_.RequestRecoveryIfDeviceLost()) return;
        if (renderResult == FFFResult::NotSupported &&
            snapshot_.decodeMode == FFF3FPDecodeMode::Gpu) {
            hardwareFallbackPending_ = true;
            pendingHardwareFallbackReason_ = videoRenderer_.LastError();
            if (!pendingHardwareFallbackReason_.empty())
                pendingHardwareFallbackReason_ += " Playback continued with CPU decoding.";
            return;
        }
        Fail(renderResult, videoRenderer_.LastError(), "render"); return;
    }
    // The first successful submission is the point a host may ask for a redraw
    // without waiting for every progressive stage. This is deliberately emitted
    // even when the presenter thread has not flipped yet: the renderer owns an
    // upload/generation, and the event says the picture is now available to its
    // presenter. Do not emit for a seek preview: that picture belongs to an
    // intermediate seek position, not to the newly opened media.
    if (!seekPreview && !firstFramePresentedEmitted_.exchange(true, std::memory_order_acq_rel)) {
        const auto total = tileGrid_
            ? static_cast<std::int64_t>(tileGridTiles_.size())
            : (layeredStillImage_ ? static_cast<std::int64_t>(layeredLayerCount_) : 0);
        std::ostringstream json;
        json << "{\"presented\":" << videoRenderer_.PresentedVideoFrames()
             << ",\"total\":" << total
             << ",\"width\":" << (frameToRender != nullptr ? frameToRender->width : 0)
             << ",\"height\":" << (frameToRender != nullptr ? frameToRender->height : 0)
             << "}";
        Emit(FFF3FPEvent::FirstFramePresented, json.str());
    }
    // A preview opens no gate: the audio that follows a seek belongs to the target
    // position, and letting the first decoded picture release it would start sound
    // up to a whole GOP early.
    if (!seekPreview && ShouldDelayAudioUntilVideoFrame() &&
        audioUnblockVideoGeneration_ == 0 && videoRenderer_.HasOutputWindow()) {
        audioUnblockVideoGeneration_ = videoRenderer_.SubmittedVideoGeneration();
        if (!PresentAudioBoundary()) return;
    }
    snapshot_.queuedVideoFrames = static_cast<std::uint32_t>(videoFrameQueue_.size());
    // A preview is a picture on screen, not a timeline move. Publishing its position
    // would report the keyframe as the seek result and turn the exact target into a
    // second, visible jump.
    if (!seekPreview) {
        snapshot_.position100ns = position; snapshot_.frameIndex = nextIndex; snapshot_.framePts = pts;
    }
    snapshot_.frameTimeBaseNumerator = stream->time_base.num;
    snapshot_.frameTimeBaseDenominator = stream->time_base.den;
    snapshot_.actualColorMode = videoRenderer_.ActualColorMode();
    snapshot_.sourcePeakNits = static_cast<std::uint32_t>(std::lround(videoRenderer_.SourcePeakNits()));
    ApplyHdrState(snapshot_, videoRenderer_.StreamHdrState(), videoRenderer_.HdrState());
    UpdateAudioDiagnostics();
    PublishSnapshot();
    if (firstFrameForMedia && !seekPreview) {
        RebuildMediaInfo();
        // docs/146: the startup CPU-set window ends with the first picture on screen.
        // Idempotent, and a no-op unless FFF_STARTUP_PLACEMENT was enabled; the host keeps
        // a timeout fallback for sessions that never present anything.
        PlacementPolicy::EndProcessStartupPlacement("first-frame");
    }
    if (snapshot_.actualColorMode != previousColorMode) {
        std::ostringstream json; json << "{\"requested\":" << static_cast<unsigned>(snapshot_.requestedColorMode)
            << ",\"actual\":" << static_cast<unsigned>(snapshot_.actualColorMode) << ",\"reason\":\""
            << EscapeJson(videoRenderer_.FallbackReason()) << "\"}";
        Emit(FFF3FPEvent::ColorModeChanged, json.str());
    }
    if (!seekPreview) {
        if (seekProfileStartTick_ != 0 && SeekProfileEnabled())
            std::fprintf(stderr,
                "[seek-profile] present kind=exact target=%.3fms actual=%.3fms wall=%llums\n",
                seekTarget100ns_ / 10'000.0, position / 10'000.0,
                static_cast<unsigned long long>(GetTickCount64() - seekProfileStartTick_));
        seekProfileStartTick_ = 0;
        seekTarget100ns_ = -1; seekTargetFrame_ = -1; keyframeSeekPending_ = false;
        cacheSeekActive_ = false;
        rebuildingFrameIndex_ = false;
        rebuildPacketIndex_ = false;
    }
}

void PlayerSession::QueueAudioFrame(AVFrame* frame, AVFormatContext* owner, const std::int32_t streamIndex) noexcept {
    if (!audioRenderer_ || streamIndex < 0) return;
    if (frame->decode_error_flags || (frame->flags & AV_FRAME_FLAG_CORRUPT))
        audioFailures_.fetch_add(1, std::memory_order_relaxed);
    UpdateInputAudioPeakLevels(frame);
    // The first-video gate pauses the device, not PCM admission. Retain samples
    // while preroll is preparing its first picture.
    auto* stream = owner->streams[streamIndex];
    const auto pts = frame->best_effort_timestamp == AV_NOPTS_VALUE ? frame->pts : frame->best_effort_timestamp;
    auto sourcePosition = AV_NOPTS_VALUE;
    auto position = AV_NOPTS_VALUE;
    auto tapPosition = AV_NOPTS_VALUE;
    if (pts != AV_NOPTS_VALUE) {
        sourcePosition = StreamTimestampPosition100ns(owner, streamIndex, pts);
        position = sourcePosition;
        tapPosition = sourcePosition;
        if (owner == externalFormat_) {
            // External-track offset is part of that track's media mapping and
            // therefore remains visible to the AI tap. The session audio delay
            // is output compensation, so it belongs only to the renderer axis.
            position += externalAudioOffset100ns_;
            tapPosition += externalAudioOffset100ns_;
            position = SaturatingAddInt64(position, audioDelay100ns_);
        }
        // The internal track -- plain decode and the IAMF-rendered frames, which are
        // both queued with owner == format_ -- gets the session delay instead. Chosen
        // by owner, so a frame is never shifted by both knobs. Applied before the
        // seek filter below, i.e. the filter compares already-shifted positions against
        // seekTarget100ns_, exactly as the external offset has always done. Untimed
        // frames skip this whole block (pts == AV_NOPTS_VALUE), so they are not shifted.
        else position += audioDelay100ns_;
    }
    if (pts != AV_NOPTS_VALUE && seekTarget100ns_ >= 0) {
        if (position + av_rescale(frame->nb_samples, TicksPerSecond, frame->sample_rate) < seekTarget100ns_) return;
    }
    ++snapshot_.decodedAudioFrames;
    const auto timestampResolution = av_rescale_q(1, stream->time_base, AVRational{1, TicksPerSecond});
    const auto result = TempoAudio(frame, position, timestampResolution, tapPosition);
    if (result == FFFResult::Success && owner == format_) internalAudioDecodeErrorCount_ = 0;
    if (result != FFFResult::Success) {
        if (owner == format_) {
            internalAudioFailureResult_ = result;
            internalAudioFailurePending_ = true;
        } else {
            Fail(result, audioRenderer_->LastError(), "audio-render");
        }
    }
}

void PlayerSession::UpdateInputAudioPeakLevels(const AVFrame* frame) noexcept {
    if (frame == nullptr || frame->ch_layout.nb_channels <= 0 || frame->nb_samples <= 0) return;
    const auto channels = std::min<std::uint32_t>(
        static_cast<std::uint32_t>(frame->ch_layout.nb_channels), PlayerAudioRuntimeState::MaximumChannels);
    audioRuntimeState_.inputChannelCount.store(channels, std::memory_order_release);
    std::array<float, PlayerAudioRuntimeState::MaximumChannels> peaks{};
    const auto format = static_cast<AVSampleFormat>(frame->format);
    const auto planar = av_sample_fmt_is_planar(format) != 0;
    const auto packedFormat = planar ? av_get_packed_sample_fmt(format) : format;
    for (std::uint32_t channel = 0; channel < channels; ++channel) {
        const auto* data = frame->extended_data[planar ? channel : 0];
        for (int sample = 0; sample < frame->nb_samples; ++sample) {
            const auto index = planar ? sample : sample * frame->ch_layout.nb_channels + channel;
            float value = 0.0f;
            switch (packedFormat) {
                case AV_SAMPLE_FMT_FLT: value = reinterpret_cast<const float*>(data)[index]; break;
                case AV_SAMPLE_FMT_DBL: value = static_cast<float>(reinterpret_cast<const double*>(data)[index]); break;
                case AV_SAMPLE_FMT_U8: value = (static_cast<int>(data[index]) - 128) / 128.0f; break;
                case AV_SAMPLE_FMT_S16: value = reinterpret_cast<const std::int16_t*>(data)[index] / 32768.0f; break;
                case AV_SAMPLE_FMT_S32: value = reinterpret_cast<const std::int32_t*>(data)[index] / 2147483648.0f; break;
                default: break;
            }
            if (std::isfinite(value)) peaks[channel] = std::max(peaks[channel], std::abs(value));
        }
        audioRuntimeState_.inputValues[channel].store(std::clamp(peaks[channel], 0.0f, 1.0f),
            std::memory_order_relaxed);
    }
    for (auto channel = channels; channel < PlayerAudioRuntimeState::MaximumChannels; ++channel)
        audioRuntimeState_.inputValues[channel].store(0.0f, std::memory_order_relaxed);
}

bool PlayerSession::HandleInternalAudioDecodeFailure(const FFFResult result, std::string message,
    const FFF3FPAudioModuleReason moduleReason) noexcept {
    audioFailures_.fetch_add(1, std::memory_order_relaxed);
    // A stream switch seeks on the video timeline. MPEG-TS can land on a partial
    // cinema-surround access unit before the next audio sync word; reject that
    // boundary packet and let the decoder lock onto subsequent complete packets.
    if (++internalAudioDecodeErrorCount_ < 32) {
        if (audioDecoder_ != nullptr) FlushDecoderContext(audioDecoder_);
        if (spatialInput_ != nullptr) {
            std::string flushError;
            spatialInput_->Flush(flushError);
        }
        if (licensedSpatial_ != nullptr) {
            std::string flushError;
            licensedSpatial_->Flush(flushError);
        }
        return false;
    }
    // A module-owned stream that keeps failing is not the end of the track: the
    // FFmpeg basic path may still decode this carrier. Try it once before the
    // track is disabled, and only when the module -- not FFmpeg -- was the owner,
    // so a failing native decode does not reopen the same decoder in a loop.
    if (!licensedNativeFallbackActive_) {
        std::string nativeError;
        if (TryOpenNativeLicensedDecode(nativeError, moduleReason)) {
            internalAudioDecodeErrorCount_ = 0;
            internalAudioFailurePending_ = false;
            internalAudioFailureResult_ = FFFResult::Success;
            return true;
        }
    }
    DisableFailedInternalAudio(result, std::move(message), moduleReason);
    return true;
}

void PlayerSession::DisableFailedInternalAudio(const FFFResult result, std::string message,
    const FFF3FPAudioModuleReason moduleReason) noexcept {
    try {
        const auto failedStream = audioStream_;
        const auto position = std::max<std::int64_t>(0, snapshot_.position100ns);
        if (audioDecoder_ != nullptr) FreeDecoderContext(&audioDecoder_);
        ReleaseIamfDecoder();
        ReleasePassthroughTrack();
        ReleaseLicensedSpatialDecoder();
        if (audioDecodeFrame_ != nullptr) av_frame_unref(audioDecodeFrame_);
        audioStream_ = -1;
        snapshot_.selectedAudioStream = -1;
        internalAudioFailurePending_ = false;
        internalAudioFailureResult_ = FFFResult::Success;
        internalAudioDecodeErrorCount_ = 0;
        ClearPacketQueue(pendingAudioPackets_, pendingAudioPacketBytes_);
        if (audioRenderer_) { ResetTempo(position); audioRenderer_->Reset(position); }
        ResetClock(position);
        UpdateAudioDiagnostics();
        PublishSnapshot();
        if (message.empty()) message = "The selected audio track failed.";
        message += " Playback continued without this audio track; select another track to restore audio.";
        if (moduleReason != FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE) {
            audioModuleNoticeEmitted_ = false;
            MarkAudioNeedsModule(moduleReason, std::move(message));
        } else {
            ClearAudioNeedsModule();
            ReportError(result, std::move(message), "audio-track");
        }
        Emit(FFF3FPEvent::OperationCompleted,
            "{\"operation\":\"disable-failed-audio\",\"stream\":" +
            std::to_string(failedStream) + "}");
    } catch (...) {
        ReportError(FFFResult::NativeFailure,
            "The failed audio track could not be disabled cleanly, but the playback session remains available.",
            "audio-track");
    }
}

void PlayerSession::UpdateAudioDiagnostics() noexcept {
    // Passthrough fields are renderer-independent (the lane owns them), so they
    // are written on both arms of the renderer-null split below.
    snapshot_.audioPassthroughActive = ptLane_.Engaged() ? 1u : 0u;
    // Effective route: 0 = decoded PCM fold, 1 = IEC bitstream.
    snapshot_.audioPassthroughMode = ptLane_.Engaged() ? 1u : 0u;
    snapshot_.audioPassthroughCodec = ptLane_.Engaged()
        ? static_cast<std::int32_t>(ptLane_.EngagedCodec()) : 0;
    if (audioRenderer_ == nullptr) {
        snapshot_.audioPosition100ns = 0;
        snapshot_.bufferedAudio100ns = 0;
        snapshot_.audioUnderruns = 0;
        snapshot_.audioRejectedFrames = 0;
        snapshot_.audioTimestampJitterFrames = 0;
        snapshot_.audioDiscontinuities = 0;
        snapshot_.audioInsertedSilenceFrames = 0;
        snapshot_.audioDroppedOverlapFrames = 0;
        // No renderer, therefore no bed owner. `audioBinaural` had no writer at all
        // before the plug seam existed -- the field could only ever report the value
        // the reset path left in it, which is why the two arms of the seam write it
        // here and DoClose clears it with the other per-media counters.
        snapshot_.audioBinaural = 0;
        return;
    }
    snapshot_.audioPosition100ns = AudioMediaPosition(audioRenderer_->Position100ns());
    snapshot_.bufferedAudio100ns = audioRenderer_->Buffered100ns();
    snapshot_.audioUnderruns = audioRenderer_->UnderrunCount();
    // Preserve the legacy snapshot diagnostic after the hard-reject pool was
    // replaced by compaction: count PCM frames compacted to logical silence.
    snapshot_.audioRejectedFrames = audioRenderer_->PcmCapRejectedFrames();
    snapshot_.audioTimestampJitterFrames = audioRenderer_->TimestampJitterCount();
    snapshot_.audioDiscontinuities = audioRenderer_->DiscontinuityCount();
    snapshot_.audioInsertedSilenceFrames = audioRenderer_->InsertedSilenceFrames();
    snapshot_.audioDroppedOverlapFrames = audioRenderer_->DroppedOverlapFrames();
    // 1 while the external renderer produced the last bed frame, 0 while the matrix
    // fold-down did -- including a mono bed the plug placed, which is a real
    // placement and not a fold-down (2026-10-18 decision). Multichannel devices and
    // 2.0 sources never enter the seam, so they keep it at 0.
    //
    // Read from the published runtime state, not off `audioRenderer_`: this function
    // also runs on paths where the renderer has just been replaced, and
    // `plugBedActive` is written by the renderer on every frame
    // (PlayerWasapiRenderer::PublishRuntimeDiagnostics), so the value the listener
    // sees is the bed owner as of the last processed frame rather than as of
    // whatever publish happened to run last.
    snapshot_.audioBinaural =
        audioRuntimeState_.plugBedActive.load(std::memory_order_relaxed);
}

void PlayerSession::ResetBitRateTracking() noexcept {
    videoBitRateBuckets_.clear();
    audioBitRateBuckets_.clear();
    publishedBitRateSecond_ = -1;
    snapshot_.videoBitRate = snapshot_.audioBitRate = 0;
}

void PlayerSession::TrackPacketBitRate(const AVPacket* packet, AVFormatContext* owner) noexcept {
    if (packet == nullptr || owner == nullptr || packet->size <= 0 ||
        packet->stream_index < 0 || packet->stream_index >= static_cast<int>(owner->nb_streams)) return;
    const auto* stream = owner->streams[packet->stream_index];
    if (stream == nullptr || stream->codecpar == nullptr) return;
    const bool video = stream->codecpar->codec_type == AVMEDIA_TYPE_VIDEO;
    const bool audio = stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO;
    if ((!video || packet->stream_index != videoStream_) &&
        (!audio || (owner == format_ && packet->stream_index != audioStream_) ||
            (owner == externalFormat_ && packet->stream_index != externalAudioStream_))) return;

    const auto timestamp = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
    if (timestamp == AV_NOPTS_VALUE) return;
    auto position = StreamTimestampPosition100ns(owner, packet->stream_index, timestamp);
    if (owner == externalFormat_) position += externalAudioOffset100ns_;
    const auto second = std::max<std::int64_t>(0, position) / TicksPerSecond;
    auto& buckets = video ? videoBitRateBuckets_ : audioBitRateBuckets_;
    auto found = std::find_if(buckets.rbegin(), buckets.rend(), [second](const BitRateBucket& item) {
        return item.secondIndex == second;
    });
    if (found != buckets.rend()) {
        found->bytes += static_cast<std::uint32_t>(packet->size);
    } else {
        const auto insertion = std::lower_bound(buckets.begin(), buckets.end(), second,
            [](const BitRateBucket& item, const std::int64_t value) {
                return item.secondIndex < value;
            });
        buckets.insert(insertion, {second, static_cast<std::uint32_t>(packet->size)});
    }
    constexpr std::size_t MaximumBitRateBuckets = 16;
    while (buckets.size() > MaximumBitRateBuckets) buckets.pop_front();
}

void PlayerSession::UpdateBitRateForPosition(const std::int64_t position) noexcept {
    const auto currentSecond = std::max<std::int64_t>(0, position) / TicksPerSecond;
    if (currentSecond == publishedBitRateSecond_) return;
    publishedBitRateSecond_ = currentSecond;
    const auto completedSecond = currentSecond - 1;
    const auto rateFor = [completedSecond](const std::deque<BitRateBucket>& buckets) {
        if (completedSecond < 0) return std::uint64_t{0};
        const auto found = std::find_if(buckets.rbegin(), buckets.rend(),
            [completedSecond](const BitRateBucket& item) {
                return item.secondIndex == completedSecond;
            });
        if (found == buckets.rend() || found->bytes > std::numeric_limits<std::uint64_t>::max() / 8)
            return std::uint64_t{0};
        return found->bytes * 8;
    };
    snapshot_.videoBitRate = rateFor(videoBitRateBuckets_);
    snapshot_.audioBitRate = rateFor(audioBitRateBuckets_);
    PublishSnapshot();
    UpdateNetworkReadHint();
}

void PlayerSession::UpdateNetworkReadHint() noexcept {
    if (formatIo_ == nullptr || format_ == nullptr) return;
    std::int64_t bitRate = format_->bit_rate > 0 ? format_->bit_rate : 0;
    if (bitRate <= 0) {
        for (unsigned index = 0; index < format_->nb_streams; ++index) {
            const auto* stream = format_->streams[index];
            if (stream != nullptr && stream->codecpar != nullptr && stream->codecpar->bit_rate > 0)
                bitRate += stream->codecpar->bit_rate;
        }
    }
    const auto measured = static_cast<std::int64_t>(snapshot_.videoBitRate) +
        static_cast<std::int64_t>(snapshot_.audioBitRate);
    if (measured > bitRate) bitRate = measured;
    formatIo_->SetNetworkWindowHint(bitRate);
}

void PlayerSession::PumpExternalAudio() noexcept {
    if (externalFormat_ == nullptr || externalAudioDecoder_ == nullptr || externalAudioDrained_) return;
    if (!AudioNeedsData()) return;
    if (externalAudioDecoderOutputPending_) {
        (void)PumpPendingAudioOutput();
        return;
    }
    if (!externalAudioInputEnded_) {
        if (externalAudioPacket_ == nullptr) externalAudioPacket_ = av_packet_alloc();
        if (externalAudioPacket_ == nullptr) {
            Fail(FFFResult::NativeFailure, "Could not allocate an external audio packet.", "external-audio");
            return;
        }
        const auto readResult = av_read_frame(externalFormat_, externalAudioPacket_);
        if (readResult < 0) {
            av_packet_unref(externalAudioPacket_);
            if (readResult != AVERROR_EOF) {
                Fail(FFFResult::FfmpegFailure,
                    "Could not read external audio: " + FfmpegError(readResult), "external-audio");
                return;
            }
            externalAudioInputEnded_ = true;
            return;
        }
        if (externalAudioPacket_->stream_index == externalAudioStream_) {
            TrackPacketBitRate(externalAudioPacket_, externalFormat_);
            const auto decodeResult = DecodePacket(externalAudioDecoder_,
                externalAudioPacket_, false, externalFormat_);
            if (decodeResult != FFFResult::Success && state_.load() != FFF3FPState::Failed)
                Fail(decodeResult, "External audio decode failed.", "external-audio");
        }
        av_packet_unref(externalAudioPacket_);
        return;
    }

    if (!externalAudioSourceDrained_) {
        bool reachedEof = false;
        FFFResult decodeResult = FFFResult::Success;
        if (!externalAudioDecoderFlushSent_) {
            bool packetAccepted = false;
            decodeResult = DecodePacket(externalAudioDecoder_, nullptr, false,
                externalFormat_, false, &reachedEof, &packetAccepted);
            externalAudioDecoderFlushSent_ = packetAccepted;
        } else {
            decodeResult = DecodePacket(externalAudioDecoder_, nullptr, false,
                externalFormat_, true, &reachedEof);
        }
        if (decodeResult != FFFResult::Success || state_.load() == FFF3FPState::Failed) return;
        if (reachedEof) {
            externalAudioSourceDrained_ = true;
            audioSourceDrained_ = true;
        }
        return;
    }

    if (!audioOutputFinalizationStarted_) {
        FinalizeProgramme(true);
        audioOutputFinalizationStarted_ = true;
        if (audioRenderer_ != nullptr && tempoGraph_ != nullptr) {
            const auto tempoResult = TempoAudio(nullptr, 0, 0, 0);
            if (tempoResult != FFFResult::Success) {
                Fail(tempoResult, "Could not signal end of external tempo audio.", "external-audio");
                return;
            }
        } else {
            tempoDrained_ = true;
        }
        return;
    }
    if (!tempoDrained_) return; // PumpPlayback advances one sink frame per tick.
    if (audioRenderer_ == nullptr) {
        externalAudioDrained_ = true;
        return;
    }
    const auto finishResult = audioRenderer_->Finish();
    if (finishResult != FFFResult::Success) {
        Fail(finishResult, audioRenderer_->LastError().empty()
            ? "Could not drain external audio output." : audioRenderer_->LastError(), "external-audio");
        return;
    }
    externalAudioDrained_ = true;
}

FFFResult PlayerSession::GetImageInfo(FFF3FPImageInfo& info) const noexcept {
    if (info.size < sizeof(FFF3FPImageInfo) || info.version != 20) return FFFResult::InvalidArgument;
    // The details were built on the worker thread while the media was opened;
    // handing out that copy keeps the decoder-owned frames off the caller's
    // thread (same contract as GetSnapshot).
    { std::lock_guard lock(snapshotMutex_);
      if (!hasPublishedImageInfo_) return FFFResult::InvalidState;
      info = publishedImageInfo_; }
    return FFFResult::Success;
}

FFFResult PlayerSession::SetRawProcessingOptions(const FFF3FPRawOptions& options) noexcept {
    if (!ValidateRawOptions(options)) return FFFResult::InvalidArgument;
    // The worker owns rawOptions_; queueing the write keeps the setter safe from
    // any thread and guarantees it lands before a subsequent Open command.
    Enqueue([this, options] { rawOptions_ = options; });
    return FFFResult::Success;
}

FFFResult PlayerSession::GetRawInfo(FFF3FPRawInfo& info) const noexcept {
    if (info.size < sizeof(FFF3FPRawInfo) || info.version != 1) return FFFResult::InvalidArgument;
    std::lock_guard lock(snapshotMutex_);
    if (!hasPublishedRawInfo_) {
        info = {};
        info.size = sizeof(FFF3FPRawInfo);
        info.version = 1;
        return FFFResult::NotSupported;
    }
    info = publishedRawInfo_;
    return FFFResult::Success;
}

void PlayerSession::BuildImageInfo(FFF3FPImageInfo& info) noexcept {
    if (format_ == nullptr || videoStream_ < 0) {
        publishedIccProfile_.clear();
        publishedIccJson_ = R"({"status":"absent"})";
        lastIccStatus_ = "absent";
        return;
    }

    const auto* stream = format_->streams[videoStream_];
    const auto* parameters = stream->codecpar;

    info.frameCount = stream->nb_frames > 0 ?
        static_cast<std::int32_t>(stream->nb_frames) : -1;
    // FFmpeg exposes no generic loop count; animated demuxers loop unless told
    // otherwise, which OpenWithOptions is meant to cover.
    info.loopCount = -1;

    std::uint32_t flags = 0;
    if (staticImage_) flags |= FFF3FP_IMAGE_FLAG_STATIC;
    if (animatedImage_) flags |= FFF3FP_IMAGE_FLAG_ANIMATED;
    if (stream->nb_frames > 1) flags |= FFF3FP_IMAGE_FLAG_MULTI_FRAME;

    const auto* frame = stillImageFrame_ != nullptr ? stillImageFrame_ : videoDecodeFrame_;

    // EXIF orientation arrives as a display matrix on the decoded frame.
    // av_display_rotation_get returns NaN when there is no usable matrix, which
    // stays reported as unknown rather than silently meaning "no rotation".
    // LibRaw already applies sizes.flip inside dcraw_make_mem_image, so the
    // retained frame is upright and the renderer must not rotate it again.
    info.rotationQuarterTurns = 0xFFFFFFFFu;
    if (rawStill_ != nullptr) info.rotationQuarterTurns = 0;
    if (frame != nullptr && rawStill_ == nullptr) {
        const auto* matrix = av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);
        if (matrix != nullptr && matrix->size >= 9 * sizeof(std::int32_t)) {
            const auto angle = av_display_rotation_get(
                reinterpret_cast<const std::int32_t*>(matrix->data));
            if (angle == angle) {
                auto normalized = angle;
                while (normalized < 0.0) normalized += 360.0;
                while (normalized >= 360.0) normalized -= 360.0;
                info.rotationQuarterTurns = static_cast<std::uint32_t>(normalized / 90.0 + 0.5) % 4u;
                flags |= FFF3FP_IMAGE_FLAG_HAS_ROTATION;
            }
        }
    }

    // Prefer the decoded frame's pixel format, but fall back to the codec's when
    // the frame carries none: a presented frame is unreffed afterwards, which
    // resets its format to AV_PIX_FMT_NONE, and reading the flags off that would
    // silently drop alpha (and misreport the bit depth).
    //
    // A hardware frame is the second unusable case, and for the same reason: its
    // format names the GPU surface layout (AV_PIX_FMT_D3D11 and friends) rather
    // than the source. Those descriptors declare no components at all, so
    // reporting one misnames the source format AND leaves the bit depth on its
    // 8-bit default -- a 10-bit still was reported as 8-bit. A retained still
    // image frame is a hardware frame, so this is reachable; fall through to the
    // container parameters (which avformat_find_stream_info fills from a software
    // decode, hence independent of the decode path), then to the frame's own
    // underlying software format.
    // A still that was hardware-decoded arrives here as the transferred CPU frame, and a
    // transfer yields a semi-planar layout (NV12/P010/...) for what the source actually
    // stores as separate planes. Report the planar equivalent: the number is a property of
    // the picture, not of whichever decode route the host happened to configure, and the
    // two arms otherwise disagree (measured: 8K HEVC still reported 0 on the CPU arm and
    // 23 on the hardware arm, with the presented pixels identical).
    const auto frameFormat = frame != nullptr && !IsHardwareFrame(frame) ?
        PlanarEquivalent(static_cast<AVPixelFormat>(frame->format)) : AV_PIX_FMT_NONE;
    auto pixelFormat = frameFormat != AV_PIX_FMT_NONE ?
        frameFormat : static_cast<AVPixelFormat>(parameters->format);
    if (pixelFormat == AV_PIX_FMT_NONE && frame != nullptr && frame->hw_frames_ctx != nullptr) {
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
        if (frames != nullptr) pixelFormat = static_cast<AVPixelFormat>(frames->sw_format);
    }
    info.sourcePixelFormat = static_cast<std::int32_t>(pixelFormat);
    info.sourceBitDepth = parameters->bits_per_raw_sample > 0 ?
        static_cast<std::uint32_t>(parameters->bits_per_raw_sample) : 8u;
    if (const auto* descriptor = av_pix_fmt_desc_get(pixelFormat)) {
        if (descriptor != nullptr && descriptor->nb_components > 0 &&
            descriptor->comp[0].depth > 0) info.sourceBitDepth = descriptor->comp[0].depth;
        if (descriptor != nullptr &&
            (descriptor->flags & AV_PIX_FMT_FLAG_ALPHA) != 0) flags |= FFF3FP_IMAGE_FLAG_HAS_ALPHA;
    }

    // ICC profiles arrive as frame side data from the codecs that embed them.
    // The raw bytes are kept whole on an independent member (the 16 KiB side-data
    // ring deliberately skips ICC -- see MaximumCachedSideDataBlobBytes). Structural
    // validation runs here on the worker thread while the frame is still owned:
    // HAS_ICC is set ONLY when the parser reports the profile usable, so a host
    // reading the flag can treat "valid embedded profile" as a fact rather than
    // "some bytes were attached". Parse failures never throw and never touch the
    // picture; they surface through lastIccStatus_ and the JSON export.
    info.iccProfileSizeBytes = 0;
    publishedIccProfile_.clear();
    publishedIccJson_.clear();
    lastIccStatus_.clear();
    if (frame != nullptr) {
        if (const auto* icc = av_frame_get_side_data(frame, AV_FRAME_DATA_ICC_PROFILE);
            icc != nullptr && icc->data != nullptr && icc->size > 0) {
            info.iccProfileSizeBytes = static_cast<std::uint32_t>(icc->size);
            try {
                publishedIccProfile_.assign(icc->data, icc->data + icc->size);
                fff::icc::ProfileInfo parsed{};
                const auto result = fff::icc::Parse(publishedIccProfile_.data(),
                    publishedIccProfile_.size(), parsed);
                lastIccStatus_ = fff::icc::StatusName(result.status);
                if (result.usable) flags |= FFF3FP_IMAGE_FLAG_HAS_ICC;
                publishedIccJson_ = fff::icc::ToJson(parsed, result);
            } catch (...) {
                // Defensive: the parser is contractually non-throwing, but the
                // noexcept build must not std::terminate on an unexpected throw.
                lastIccStatus_ = "exception";
                publishedIccJson_ = R"({"status":"exception","usable":false})";
            }
        }
    }
    if (lastIccStatus_.empty()) {
        lastIccStatus_ = "absent";
        publishedIccJson_ = R"({"status":"absent"})";
    }

    // Colour description. The decoded frame is authoritative when it carries
    // one; the container parameters are the fallback.
    auto primaries = parameters->color_primaries;
    auto colorSpace = parameters->color_space;
    auto transfer = parameters->color_trc;
    if (frame != nullptr) {
        if (frame->color_primaries != AVCOL_PRI_UNSPECIFIED) primaries = frame->color_primaries;
        if (frame->colorspace != AVCOL_SPC_UNSPECIFIED) colorSpace = frame->colorspace;
        if (frame->color_trc != AVCOL_TRC_UNSPECIFIED) transfer = frame->color_trc;
    }
    info.colorPrimaries = primaries == AVCOL_PRI_UNSPECIFIED ? -1 : static_cast<std::int32_t>(primaries);
    info.colorSpace = colorSpace == AVCOL_SPC_UNSPECIFIED ? -1 : static_cast<std::int32_t>(colorSpace);
    info.colorTransfer = transfer == AVCOL_TRC_UNSPECIFIED ? -1 : static_cast<std::int32_t>(transfer);
    // Wider than Rec.709 means the colour cannot survive an SDR swap chain.
    if (primaries == AVCOL_PRI_BT2020 || primaries == AVCOL_PRI_SMPTE431 ||
        primaries == AVCOL_PRI_SMPTE432) {
        flags |= FFF3FP_IMAGE_FLAG_WIDE_GAMUT;
    }

    info.flags = flags;
}

namespace {

// Display P3 and DCI-P3 fit inside BT.2020, so converting to BT.2020 carries
// the gamut **without** clipping it — which is the whole point. Converting to
// Rec.709 instead would throw the extra colours away.
constexpr bool IsP3Primaries(const AVColorPrimaries primaries) noexcept {
    return primaries == AVCOL_PRI_SMPTE431 || primaries == AVCOL_PRI_SMPTE432;
}

}  // namespace

bool PlayerSession::NeedsPrimariesCarrier(const AVFrame* frame) const noexcept {
    if (frame == nullptr) return false;
    // BT.2020 sources already travel the shader's wide-gamut path untouched.
    return IsP3Primaries(static_cast<AVColorPrimaries>(frame->color_primaries));
}

void PlayerSession::ReleasePrimariesCarrierFilter() noexcept {
    if (gamutGraph_ != nullptr) {
        avfilter_graph_free(&gamutGraph_);
        gamutSource_ = nullptr;
        gamutSink_ = nullptr;
        gamutSourceWidth_ = 0;
        gamutSourceHeight_ = 0;
        gamutSourceFormat_ = -1;
    }
}

FFFResult PlayerSession::ConvertPrimariesToBt2020(const AVFrame* input,
    AVFrame** output) noexcept {
    if (input == nullptr || output == nullptr) return FFFResult::InvalidArgument;
    *output = nullptr;
    if (input->width <= 0 || input->height <= 0) return FFFResult::InvalidState;

    if (gamutGraph_ == nullptr || gamutSourceWidth_ != input->width ||
        gamutSourceHeight_ != input->height || gamutSourceFormat_ != input->format) {
        ReleasePrimariesCarrierFilter();
        const auto* bufferSource = avfilter_get_by_name("buffer");
        const auto* bufferSink = avfilter_get_by_name("buffersink");
        const auto* zscale = avfilter_get_by_name("zscale");
        if (bufferSource == nullptr || bufferSink == nullptr || zscale == nullptr)
            return FFFResult::NotSupported;
        auto* graph = avfilter_graph_alloc();
        if (graph == nullptr) return FFFResult::NativeFailure;
        char arguments[192];
        std::snprintf(arguments, sizeof(arguments),
            "video_size=%dx%d:pix_fmt=%d:time_base=1/25:pixel_aspect=1/1",
            input->width, input->height, input->format);
        AVFilterContext* source = nullptr;
        AVFilterContext* sink = nullptr;
        AVFilterContext* gamut = nullptr;
        auto failed = false;
        if (avfilter_graph_create_filter(&source, bufferSource, "in", arguments,
                nullptr, graph) < 0) failed = true;
        if (!failed && avfilter_graph_create_filter(&sink, bufferSink, "out",
                nullptr, nullptr, graph) < 0) failed = true;
        // zscale infers the input primaries from the frame and is told only the
        // output: BT.2020, the gamut the shader already understands.
        if (!failed && avfilter_graph_create_filter(&gamut, zscale, "gamut",
                "primaries=bt2020", nullptr, graph) < 0) failed = true;
        if (!failed && avfilter_link(source, 0, gamut, 0) < 0) failed = true;
        if (!failed && avfilter_link(gamut, 0, sink, 0) < 0) failed = true;
        if (!failed && avfilter_graph_config(graph, nullptr) < 0) failed = true;
        if (failed) {
            avfilter_graph_free(&graph);
            return FFFResult::FfmpegFailure;
        }
        gamutGraph_ = graph;
        gamutSource_ = source;
        gamutSink_ = sink;
        gamutSourceWidth_ = input->width;
        gamutSourceHeight_ = input->height;
        gamutSourceFormat_ = input->format;
    }

    if (av_buffersrc_add_frame_flags(gamutSource_, const_cast<AVFrame*>(input),
            AV_BUFFERSRC_FLAG_KEEP_REF) < 0) return FFFResult::FfmpegFailure;
    auto* converted = av_frame_alloc();
    if (converted == nullptr) return FFFResult::NativeFailure;
    if (av_buffersink_get_frame(gamutSink_, converted) < 0) {
        av_frame_free(&converted);
        return FFFResult::FfmpegFailure;
    }
    *output = converted;
    return FFFResult::Success;
}

void PlayerSession::FlushAtEnd() noexcept {
    if (SoftwareVideoDecodePending()) { Sleep(1); return; }
    if (!draining_) {
        draining_ = true;
        if (videoDecoder_) DecodePacket(videoDecoder_, nullptr, true, format_);
        // The enhancement decoder carries the same reorder delay as the base one and
        // is not reached by DecodePacket above, so it has to be emptied explicitly.
        if (auxDecoder_ != nullptr) DrainAuxiliaryDecoder();
        if (SoftwareVideoDecodePending()) return;
        if (audioBlockedUntilVideoFrame_ && videoFrameQueue_.empty())
            ReleaseAudioWithoutVideo();
    }
    if (!pendingAudioPackets_.empty()) return;
    DrainInternalAudio();
    if (state_.load() == FFF3FPState::Failed) return;
    TryCompletePlaybackPreroll();
    UpdateDrainedAudioClock();
    // Some single-frame image decoders publish their only frame while draining.
    // Do not enter Ended before that queued frame has reached the renderer.
    if (!videoFrameQueue_.empty()) {
        if (!PumpVideoPresentation()) Sleep(1);
        return;
    }
    if (audioRenderer_ && !(externalFormat_ != nullptr ? externalAudioDrained_ : audioDecoderDrained_)) {
        Sleep(1);
        return;
    }
    if (audioRenderer_ && audioRenderer_->Buffered100ns() > 0) { Sleep(2); return; }
    if (videoRenderer_.HasOutputWindow() && videoRenderer_.SubmittedVideoGeneration() >
        videoRenderer_.PresentedVideoGeneration()) {
        const auto result = videoRenderer_.PresentTimedText();
        if (result != FFFResult::Success) {
            if (result == FFFResult::DeviceFailure && videoRenderer_.RequestRecoveryIfDeviceLost()) return;
            Fail(result, videoRenderer_.LastError(), "last-frame-present");
            return;
        }
        if (videoRenderer_.SubmittedVideoGeneration() > videoRenderer_.PresentedVideoGeneration()) return;
    }
    auto endPosition = snapshot_.position100ns;
    if (videoStream_ >= 0 && lastVideoFrameDuration100ns_ > 0)
        endPosition += lastVideoFrameDuration100ns_;
    if (audioRenderer_) endPosition = std::max(endPosition, AudioMediaPosition(audioRenderer_->Position100ns()));
    if (!staticImage_ && ClockPosition() < endPosition) { Sleep(1); return; }
    // A still image has no playback end; keep it visible and interactive.
    if (staticImage_) {
        RebuildMediaInfo();
        SuspendAudioRenderer(true);
        if (state_.load() == FFF3FPState::Playing) SetState(FFF3FPState::Paused, "end-still-image");
        return;
    }
    // Rewind session-looped animations at EOF while retaining the last visible frame.
    if (sessionWrapLoop_) {
        // Retry temporarily refused rewinds, but bound retries for broken seek implementations.
        if (DoSeek(0) != FFFResult::Success) {
            if (++sessionWrapFailures_ >= 8) {
                sessionWrapLoop_ = false;  // fall through to the ended path below
            } else {
                return;
            }
        } else {
            sessionWrapFailures_ = 0;
            RebuildMediaInfo();
            return;
        }
    }
    if (inputReadBlocked_ && (!snapshot_.durationKnown ||
        endPosition + TicksPerSecond / 10 < snapshot_.duration100ns)) {
        inputResumePosition100ns_ = endPosition;
        inputRetryTick_ = GetTickCount64() + 1000;
        snapshot_.waitingForInput = 1;
        snapshot_.position100ns = endPosition;
        if (audioRenderer_) audioRenderer_->SetPaused(true);
        PublishPlaybackClock(endPosition, endPosition);
        PublishSnapshot();
        return;
    }
    inputReadBlocked_ = false;
    snapshot_.duration100ns = std::max(snapshot_.duration100ns, endPosition);
    snapshot_.durationKnown = 1;
    snapshot_.position100ns = snapshot_.duration100ns;
    RebuildMediaInfo();
    SuspendAudioRenderer(true);
    SetState(FFF3FPState::Ended, "end"); Emit(FFF3FPEvent::PlaybackEnded, "{}");
}

bool PlayerSession::TryCacheBackedSeek(const std::int64_t position100ns,
    const std::int64_t targetFrame, const bool exact) noexcept {
    if (format_ == nullptr || videoStream_ < 0 || videoDecoder_ == nullptr) return false;
    if (disc_ != nullptr || staticImage_ || rawStill_ != nullptr || growingInput_ ||
        realtimeInput_ || externalFormat_ != nullptr || iamfDecoder_ != nullptr)
        return false;

    const auto* stream = format_->streams[videoStream_];
    if (stream == nullptr) return false;
    const auto timestamp = av_rescale_q(position100ns + TimelineOrigin100ns(format_),
        AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base);
    if (!packetCache_.Covers(videoStream_, timestamp)) return false;

    // 200000 packets is far above what a 512 MiB cache can hold for normal
    // bitrates; the cap only bounds pathological tiny-packet streams.
    auto packets = packetCache_.CopyFromKeyframeToLatest(videoStream_, timestamp, 200000);
    if (packets.empty()) return false;

    cachedSeekPackets_ = std::move(packets);
    cachedSeekPacketIndex_ = 0;
    cacheSeekActive_ = true;
    const auto generation = snapshot_.timelineGeneration + 1;
    snapshot_.timelineGeneration = generation;
    // Drop the old history only after the replay vector took its own shared
    // references. Future pushes belong to the new generation.
    packetCache_.Reset(generation);

    if (inputCachePaused_) {
        inputCachePaused_ = false;
        if (audioRenderer_ && state_.load() == FFF3FPState::Playing)
            audioRenderer_->SetPaused(false);
        Emit(FFF3FPEvent::OperationCompleted, "{\"operation\":\"buffering\",\"active\":false}");
    }
    inputStarvedSinceMs_ = 0;
    inputReadBlocked_ = false;
    snapshot_.waitingForInput = 0;
    skipWindowStart100ns_ = 0;
    skipDeficitWindows_ = 0;
    ResetTempo(position100ns);
    std::fill(lastPacketDts_.begin(), lastPacketDts_.end(), AV_NOPTS_VALUE);
    // The replay pass below re-feeds the auxiliary decoder alongside the base,
    // so suspend the normal catch-up race once the cache seek is known to land.
    if (snapshot_.frameIndex > 0) auxCatchUpSuspended_ = true;
    ClearVideoQueue();
    ResetBitRateTracking();
    if (videoDecoder_) avcodec_flush_buffers(videoDecoder_);
    if (audioDecoder_) FlushDecoderContext(audioDecoder_);
    TryAudioHeadroomBorrow();
    asrShadowErrors_ = 0;
    asrShadowDisabled_ = false;
    internalAudioDecodeErrorCount_ = 0;
    seekTarget100ns_ = position100ns;
    seekTargetFrame_ = targetFrame;
    keyframeSeekPending_ = !exact && videoStream_ >= 0;
    seekReadRetryStartMs_ = GetTickCount64();
    seekTargetUnresolved_ = false;
    draining_ = false;
    seekPreviewAllowed_ = false;
    seekPreviewPresented_ = false;
    seekPreviewMargin100ns_ = SeekPreviewMargin100ns();
    demuxEnded_ = audioDecoderDrained_ = externalAudioDrained_ = audioClockFinished_ = false;
    ArmAudioUntilVideoFrame();
    lastVideoFrameDuration100ns_ = 0;
    // The replay starts at the keyframe, not at the requested position; the
    // demux timeline origin must stay the same because cached packets carry
    // their original container timestamps.
    nextUntimedVideoPosition100ns_ = position100ns;
    snapshot_.position100ns = position100ns;
    snapshot_.frameIndex = targetFrame >= 0 && position100ns > 0 ? targetFrame - 1 : -1;
    NoteTapGeneration();
    ResetClock(position100ns);
    if (audioRenderer_) audioRenderer_->Reset(position100ns);
    if (state_.load() == FFF3FPState::Ended)
        SetState(FFF3FPState::Paused, "seek-cache");
    else
        PublishSnapshot();
    NotePassthroughSeek();
    if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
        std::fwprintf(stderr, L"[seek] cache replay target=%.3fms packets=%zu generation=%llu\n",
            static_cast<double>(position100ns) / 10'000.0, cachedSeekPackets_.size(),
            static_cast<unsigned long long>(generation));
    return true;
}
bool PlayerSession::TryByteKeyframeSeek(const std::int64_t position100ns) noexcept {
    // Experimental path: direct AVIO seek to an index entry skips matroska's
    // cluster-state restoration and can corrupt the reference chain. Keep it
    // opt-in until the demuxer state reset is proven across containers.
    if (GetEnvironmentVariableW(L"FFF_KEYFRAME_BYTE_SEEK", nullptr, 0) == 0)
        return false;
    if (format_ == nullptr || format_->pb == nullptr || videoStream_ < 0 ||
        format_->streams[videoStream_] == nullptr) return false;
    if ((format_->pb->seekable & AVIO_SEEKABLE_NORMAL) == 0) return false;
    auto* stream = format_->streams[videoStream_];
    const auto targetTimestamp = av_rescale_q(position100ns,
        AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base);
    const auto index = av_index_search_timestamp(stream, targetTimestamp,
        AVSEEK_FLAG_BACKWARD);
    const auto* entry = index >= 0 ? avformat_index_get_entry(stream, index) : nullptr;
    if (entry == nullptr || (entry->flags & AVINDEX_KEYFRAME) == 0 ||
        entry->pos < 0) return false;
    // Prefer the demuxer's byte-seek entry point: it restores matroska cluster
    // state, unlike a bare avio_seek followed by avformat_flush (which starts
    // mid-cluster and breaks the HEVC reference chain).
    if (av_seek_frame(format_, videoStream_, static_cast<std::int64_t>(entry->pos),
            AVSEEK_FLAG_BYTE | AVSEEK_FLAG_BACKWARD) < 0)
        return false;
    format_->pb->eof_reached = 0;
    format_->pb->error = 0;
    ClearVideoQueue();
    ResetBitRateTracking();
    if (videoDecodeFrame_ != nullptr) av_frame_unref(videoDecodeFrame_);
    if (videoTransferFrame_ != nullptr) av_frame_unref(videoTransferFrame_);
    if (videoDecoder_) avcodec_flush_buffers(videoDecoder_);
    if (audioDecoder_) FlushDecoderContext(audioDecoder_);
    hardwareKeyframeGate_ = videoStream_ >= 0 && snapshot_.decodeMode == FFF3FPDecodeMode::Gpu;
    hardwareKeyframeGatePackets_ = 0;
    hardwarePacketErrorStreak_ = 0;
    hardwareDecoderRecoveryAttempts_ = 0;
    hardwarePacketErrorWindowStartMs_ = 0;
    TryAudioHeadroomBorrow();
    asrShadowErrors_ = 0;
    asrShadowDisabled_ = false;
    internalAudioDecodeErrorCount_ = 0;
    draining_ = false;
    seekTarget100ns_ = position100ns;
    seekTargetFrame_ = -1;
    keyframeSeekPending_ = true;
    seekReadRetryStartMs_ = GetTickCount64();
    seekTargetUnresolved_ = false;
    seekPreviewAllowed_ = false;
    seekPreviewPresented_ = false;
    seekPreviewMargin100ns_ = SeekPreviewMargin100ns();
    demuxEnded_ = audioDecoderDrained_ = externalAudioDrained_ = audioClockFinished_ = false;
    ArmAudioUntilVideoFrame();
    lastVideoFrameDuration100ns_ = 0;
    nextUntimedVideoPosition100ns_ = position100ns;
    snapshot_.position100ns = position100ns;
    snapshot_.frameIndex = -1;
    NoteTapGeneration();
    ResetClock(position100ns);
    if (audioRenderer_) audioRenderer_->Reset(position100ns);
    PublishSnapshot();
    NotePassthroughSeek();
    if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
        std::fwprintf(stderr,
            L"[seek] byte-keyframe pos=%lld keyframePos=%lld keyframeTs=%lld targetTs=%lld\n",
            static_cast<long long>(position100ns),
            static_cast<long long>(entry->pos),
            static_cast<long long>(entry->timestamp),
            static_cast<long long>(targetTimestamp));
    return true;
}
void PlayerSession::ResetKeyframeSidecar() noexcept {
    keyframeSidecar_.clear();
    keyframeSidecarLoaded_ = false;
    keyframeSidecarStream_ = -1;
    keyframeSidecarPayloadOffset_ = 0;
    av1RapIndex_.clear();
    av1RapIndexStream_ = -1;
    av1RapIndexBuilt_ = false;
    av1RapIndexComplete_ = false;
    av1RapIndexScannedUntilPts_ = AV_NOPTS_VALUE;
}

bool PlayerSession::LoadKeyframeIndexSidecar() noexcept {
    if (keyframeSidecarLoaded_) return !keyframeSidecar_.empty();
    ResetKeyframeSidecar();
    if (format_ == nullptr || videoStream_ < 0 || format_->streams[videoStream_] == nullptr)
        return false;
    wchar_t environmentPath[1024] = {};
    const auto environmentLength = GetEnvironmentVariableW(
        L"FFF_KEYFRAME_INDEX", environmentPath,
        static_cast<DWORD>(std::size(environmentPath)));
    std::filesystem::path path;
    if (environmentLength > 0 && environmentLength < std::size(environmentPath)) {
        path = environmentPath;
    } else if (!networkInput_) {
        path = FromUtf8(mediaPath_.c_str());
        path += L".fffidx";
    } else {
        // Remote media has no adjacent file to inspect. Keep the sidecar in a
        // stable per-URL cache slot; the builder is responsible for populating
        // it, while lookup stays read-only and cheap.
        wchar_t localAppData[1024] = {};
        const auto localAppDataLength = GetEnvironmentVariableW(
            L"LOCALAPPDATA", localAppData,
            static_cast<DWORD>(std::size(localAppData)));
        std::uint64_t hash = 1469598103934665603ull;
        for (const auto character : mediaPath_) {
            hash ^= static_cast<std::uint8_t>(character);
            hash *= 1099511628211ull;
        }
        wchar_t cacheName[32] = {};
        std::swprintf(cacheName, std::size(cacheName), L"%016llx.fffidx",
            static_cast<unsigned long long>(hash));
        if (localAppDataLength > 0 && localAppDataLength < std::size(localAppData)) {
            path = std::filesystem::path(localAppData) / L"FFF" /
                L"KeyframeIndex" / cacheName;
        } else {
            path = std::filesystem::temp_directory_path() /
                L"FFF-KeyframeIndex" / cacheName;
        }
    }
    if (path.empty()) return false;
    std::ifstream input(path);
    if (!input) return false;
    int timeBaseNumerator = 1;
    int timeBaseDenominator = 1000;
    int declaredStream = -1;
    int declaredCount = -1;
    int declaredPayloadOffset = -1;
    std::int64_t declaredMediaSize = -1;
    std::vector<KeyframeSidecarEntry> parsed;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("FFFKEYFRAME", 0) == 0) continue;
        if (line.rfind("stream=", 0) == 0) {
            declaredStream = std::atoi(line.c_str() + 7);
            continue;
        }
        if (line.rfind("time_base=", 0) == 0) {
            std::sscanf(line.c_str() + 10, "%d/%d", &timeBaseNumerator, &timeBaseDenominator);
            continue;
        }
        if (line.rfind("payload_offset=", 0) == 0) {
            declaredPayloadOffset = std::atoi(line.c_str() + 15);
            continue;
        }
        if (line.rfind("media_size=", 0) == 0) {
            declaredMediaSize = std::atoll(line.c_str() + 11);
            continue;
        }
        if (line.rfind("count=", 0) == 0) {
            declaredCount = std::atoi(line.c_str() + 6);
            continue;
        }
        long long position = 0;
        long long timestamp = 0;
        int size = 0;
        unsigned flags = 0;
        if (std::sscanf(line.c_str(), "%lld %lld %d %u", &position, &timestamp, &size, &flags) != 4)
            continue;
        if (position < 0 || timestamp < 0 || size <= 0) continue;
        KeyframeSidecarEntry entry;
        entry.position = position;
        entry.timestamp = timestamp;
        entry.size = size;
        entry.flags = flags;
        parsed.push_back(entry);
    }
    if (declaredStream < 0 || declaredStream >= static_cast<int>(format_->nb_streams) ||
        timeBaseNumerator <= 0 || timeBaseDenominator <= 0 || parsed.empty())
        return false;
    if (declaredCount > 0 && parsed.size() != static_cast<std::size_t>(declaredCount))
        return false;
    if (declaredStream != videoStream_) {
        // A sidecar for another video track is not interchangeable: its packet
        // positions and timestamps describe a different stream.
        return false;
    }
    const auto actualMediaSize = avio_size(format_->pb);
    if (declaredMediaSize > 0 && actualMediaSize > 0 && declaredMediaSize != actualMediaSize) {
        if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
            std::fwprintf(stderr, L"[seek] sidecar rejected: media size %lld != %lld\n",
                static_cast<long long>(declaredMediaSize),
                static_cast<long long>(actualMediaSize));
        return false;
    }
    auto* stream = format_->streams[videoStream_];
    const AVRational sourceTimeBase{timeBaseNumerator, timeBaseDenominator};
    std::sort(parsed.begin(), parsed.end(), [](const auto& left, const auto& right) {
        return left.timestamp < right.timestamp;
    });
    keyframeSidecar_.reserve(parsed.size());
    for (const auto& entry : parsed) {
        KeyframeSidecarEntry converted = entry;
        converted.timestamp = av_rescale_q(entry.timestamp, sourceTimeBase, stream->time_base);
        if (!keyframeSidecar_.empty() &&
            keyframeSidecar_.back().timestamp == converted.timestamp)
            continue;
        keyframeSidecar_.push_back(converted);
        // The sidecar gives the generic seeker a usable index even when the
        // remote demuxer only parsed the first cluster. It is additive: a
        // container that already has cues keeps them.
        (void)av_add_index_entry(stream, converted.position, converted.timestamp,
            converted.size, 0, AVINDEX_KEYFRAME);
    }
    keyframeSidecarStream_ = declaredStream;
    if (declaredPayloadOffset < 0) {
        const std::string_view demuxerName =
            format_->iformat != nullptr && format_->iformat->name != nullptr
            ? format_->iformat->name : "";
        declaredPayloadOffset = demuxerName.find("matroska") != std::string_view::npos ? 4 : 0;
    }
    keyframeSidecarPayloadOffset_ = std::clamp(declaredPayloadOffset, 0, 32);
    if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
        std::fwprintf(stderr, L"[seek] sidecar loaded entries=%zu stream=%d declared=%d count=%d payloadOffset=%d\n",
            keyframeSidecar_.size(), videoStream_, declaredStream, declaredCount,
            keyframeSidecarPayloadOffset_);
    keyframeSidecarLoaded_ = true;
    return !keyframeSidecar_.empty();
}

bool PlayerSession::TryDirectKeyframePreview(const std::int64_t position100ns) noexcept {
    if (!LoadKeyframeIndexSidecar() || format_ == nullptr || format_->pb == nullptr ||
        videoDecoder_ == nullptr || videoStream_ < 0 ||
        (format_->pb->seekable & AVIO_SEEKABLE_NORMAL) == 0)
        return false;
    auto* stream = format_->streams[videoStream_];
    if (stream == nullptr) return false;
    const auto targetTimestamp = av_rescale_q(position100ns,
        AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base);
    const auto upper = std::upper_bound(keyframeSidecar_.begin(), keyframeSidecar_.end(),
        targetTimestamp, [](const std::int64_t value, const KeyframeSidecarEntry& entry) {
            return value < entry.timestamp;
        });
    if (upper == keyframeSidecar_.begin()) return false;
    const auto& entry = *(upper - 1);
    if ((entry.flags & AVINDEX_KEYFRAME) == 0) return false;
    if (entry.size <= 0 || entry.size > 16 * 1024 * 1024) return false;

    StopInputPump();
    // The packet below is read from an AVIO offset chosen for the preview, not
    // from the demuxer's playback position. Any subsequent Play must run a real
    // seek before it can start the input pump again.
    demuxerNeedsResync_ = true;
    cacheSeekActive_ = false;
    cachedSeekPackets_.clear();
    cachedSeekPacketIndex_ = 0;
    if (closeRequested_.load(std::memory_order_acquire)) return false;
    if (formatIo_) formatIo_->ClearAbort();
    SharedFileInput::ClearNestedAbortIo(this);
    if (formatIo_ && formatIo_->IsHttp() && !formatIo_->HttpSeekable()) return false;
    if (!growingInput_) StopSoftwareVideoDecode();
    if (!RestoreSoftwareVideoDecoderAfterPause()) return false;
    if (videoDecoder_ == nullptr || videoDecoder_->hw_device_ctx != nullptr) return false;

    const auto payloadOffset = keyframeSidecarPayloadOffset_;
    if (payloadOffset < 0 || payloadOffset > 32 ||
        entry.size > 16 * 1024 * 1024 - payloadOffset) return false;
    const auto rawSize = static_cast<std::size_t>(payloadOffset) +
        static_cast<std::size_t>(entry.size);
    std::vector<std::uint8_t> raw(rawSize);
    bool rawReady = false;
    if (formatIo_ != nullptr && formatIo_->IsHttp()) {
        std::string readError;
        rawReady = formatIo_->ReadAtExact(entry.position, raw.data(),
            static_cast<int>(rawSize), readError);
    } else {
        auto* pb = format_->pb;
        if (avio_seek(pb, entry.position, SEEK_SET) >= 0) {
            const auto deadline = GetTickCount64() + 30000;
            int rawOffset = 0;
            while (rawOffset < static_cast<int>(rawSize)) {
                const auto read = avio_read(pb, raw.data() + rawOffset,
                    static_cast<int>(rawSize) - rawOffset);
                if (read < 0) {
                    if (read == AVERROR(EAGAIN) && GetTickCount64() < deadline) {
                        Sleep(2);
                        continue;
                    }
                    break;
                }
                if (read == 0) break;
                rawOffset += read;
            }
            rawReady = rawOffset == static_cast<int>(rawSize);
        }
    }
    if (!rawReady) return false;
    if (payloadOffset >= 4 && (raw[payloadOffset - 1] & 0x80) == 0)
        return false;
    AVPacket* packet = av_packet_alloc();
    if (packet == nullptr || av_new_packet(packet, entry.size) < 0) {
        if (packet != nullptr) av_packet_free(&packet);
        return false;
    }
    std::memcpy(packet->data, raw.data() + payloadOffset,
        static_cast<std::size_t>(entry.size));
    packet->stream_index = videoStream_;
    packet->pts = entry.timestamp;
    packet->dts = entry.timestamp;
    packet->flags |= AV_PKT_FLAG_KEY;

    ClearVideoQueue();
    ResetBitRateTracking();
    avcodec_flush_buffers(videoDecoder_);
    if (audioDecoder_) FlushDecoderContext(audioDecoder_);
    TryAudioHeadroomBorrow();
    asrShadowErrors_ = 0;
    asrShadowDisabled_ = false;
    internalAudioDecodeErrorCount_ = 0;
    draining_ = false;
    const auto directTarget100ns =
        StreamTimestampPosition100ns(format_, videoStream_, entry.timestamp);
    seekTarget100ns_ = directTarget100ns;
    seekTargetFrame_ = -1;
    keyframeSeekPending_ = true;
    seekReadRetryStartMs_ = GetTickCount64();
    seekTargetUnresolved_ = false;
    seekPreviewAllowed_ = false;
    seekPreviewPresented_ = false;
    seekPreviewMargin100ns_ = SeekPreviewMargin100ns();
    demuxEnded_ = audioDecoderDrained_ = externalAudioDrained_ = audioClockFinished_ = false;
    ArmAudioUntilVideoFrame();
    lastVideoFrameDuration100ns_ = 0;
    nextUntimedVideoPosition100ns_ = directTarget100ns;
    snapshot_.position100ns = directTarget100ns;
    snapshot_.frameIndex = -1;
    NoteTapGeneration();
    ResetClock(directTarget100ns);
    if (audioRenderer_) audioRenderer_->Reset(directTarget100ns);
    PublishSnapshot();
    NotePassthroughSeek();

    const auto before = videoRenderer_.PresentedVideoFrames();
    auto result = DecodePacket(videoDecoder_, packet, true, format_);
    if (result == FFFResult::Success && videoRenderer_.PresentedVideoFrames() == before)
        result = DecodePacket(videoDecoder_, nullptr, true, format_);
    av_packet_free(&packet);
    if (result != FFFResult::Success || videoRenderer_.PresentedVideoFrames() == before) {
        keyframeSeekPending_ = false;
        seekTarget100ns_ = -1;
        seekTargetFrame_ = -1;
        PublishSnapshot();
        return false;
    }
    if (state_.load() != FFF3FPState::Playing)
        SetState(FFF3FPState::Paused, "seek-keyframe-preview");
    if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
        std::fwprintf(stderr,
            L"[seek] direct keyframe preview pos=%lld size=%d target=%.3fms\n",
            static_cast<long long>(entry.position), entry.size,
            static_cast<double>(directTarget100ns) / 10'000.0);
    return true;
}

bool PlayerSession::TryAv1PrecedingRapSeekTimestamp(const std::int64_t position100ns,
    const bool forceBuild, std::int64_t& outSeekTimestamp) noexcept {
    if (format_ == nullptr || videoStream_ < 0 ||
        videoStream_ >= static_cast<std::int32_t>(format_->nb_streams) ||
        format_->streams[videoStream_] == nullptr || format_->pb == nullptr ||
        (format_->pb->seekable & AVIO_SEEKABLE_NORMAL) == 0 ||
        networkInput_ || growingInput_ || fragmentedMp4_ || staticImage_) return false;
    auto* stream = format_->streams[videoStream_];
    if (stream->codecpar == nullptr || stream->codecpar->codec_id != AV_CODEC_ID_AV1)
        return false;

    if (!forceBuild) {
        const auto indexCount = avformat_index_get_entries_count(stream);
        const bool builtForThisStream = av1RapIndexBuilt_ && av1RapIndexStream_ == videoStream_;
        bool unreliable = builtForThisStream || indexCount == 0;
        if (!unreliable && indexCount > 32) {
            // Missing stss in MP4 makes mov mark every sample AVINDEX_KEYFRAME.
            bool allSampledKey = true;
            for (int i = 0; i < 32; ++i) {
                const auto idx = static_cast<int>((static_cast<std::int64_t>(indexCount - 1) * i) / 31);
                const auto* entry = avformat_index_get_entry(stream, idx);
                if (entry == nullptr || (entry->flags & AVINDEX_KEYFRAME) == 0) {
                    allSampledKey = false;
                    break;
                }
            }
            unreliable = allSampledKey;
        }
        if (!unreliable) return false;
    }

    const auto targetStreamTs = av_rescale_q(position100ns + TimelineOrigin100ns(format_),
        AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base);
    const bool cacheUsable = av1RapIndexBuilt_ && av1RapIndexStream_ == videoStream_ &&
        (av1RapIndexComplete_ || av1RapIndexScannedUntilPts_ == AV_NOPTS_VALUE ||
         av1RapIndexScannedUntilPts_ >= targetStreamTs);

    if (!cacheUsable) {
        const char* url = format_->url != nullptr && *format_->url != '\0'
            ? format_->url : mediaPath_.c_str();
        AVFormatContext* scanFormat = nullptr;
        if (url == nullptr || *url == '\0' ||
            avformat_open_input(&scanFormat, url, nullptr, nullptr) < 0 || scanFormat == nullptr)
            return false;
        if (avformat_find_stream_info(scanFormat, nullptr) < 0) {
            avformat_close_input(&scanFormat);
            return false;
        }
        const auto scanVideo = av_find_best_stream(scanFormat, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (scanVideo < 0 || scanFormat->streams[scanVideo] == nullptr) {
            avformat_close_input(&scanFormat);
            return false;
        }
        auto* scanStream = scanFormat->streams[scanVideo];
        AVPacket* packet = av_packet_alloc();
        if (packet == nullptr) {
            avformat_close_input(&scanFormat);
            return false;
        }
        struct Candidate {
            std::int64_t blockPos = 0;
            std::int64_t pts = 0;
            std::int32_t size = 0;
        };
        std::vector<Candidate> candidates;
        const auto scanFileSize = scanFormat->pb != nullptr ? avio_size(scanFormat->pb) : -1;
        const bool smallLocalFile = scanFileSize >= 0 && scanFileSize <= 32ll * 1024 * 1024;
        const auto startTick = GetTickCount64();
        std::uint64_t bytesRead = 0;
        std::int64_t maxPtsSeen = AV_NOPTS_VALUE;
        bool foundPastTarget = false;
        int readRet = 0;
        while ((readRet = av_read_frame(scanFormat, packet)) >= 0) {
            if (packet->stream_index == scanVideo && packet->pts != AV_NOPTS_VALUE) {
                maxPtsSeen = maxPtsSeen == AV_NOPTS_VALUE ? packet->pts : std::max(maxPtsSeen, packet->pts);
                bytesRead += static_cast<std::uint64_t>(packet->size > 0 ? packet->size : 0);
                if (IsAv1RandomAccessPacket(packet) && packet->pos >= 0) {
                    candidates.push_back({packet->pos, packet->pts, packet->size});
                    if (packet->pts >= targetStreamTs) foundPastTarget = true;
                }
            }
            av_packet_unref(packet);
            if ((!smallLocalFile && foundPastTarget) || GetTickCount64() - startTick >= 1500 ||
                bytesRead > 512ull * 1024 * 1024) break;
        }
        av_packet_free(&packet);

        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
            return a.pts != b.pts ? a.pts < b.pts : a.blockPos < b.blockPos;
        });
        candidates.erase(std::unique(candidates.begin(), candidates.end(),
            [](const Candidate& a, const Candidate& b) { return a.pts == b.pts; }), candidates.end());

        const std::string_view demuxerName = format_->iformat != nullptr && format_->iformat->name != nullptr
            ? format_->iformat->name : "";
        const bool isMatroska = demuxerName.find("matroska") != std::string_view::npos;

        std::vector<Av1RapIndexEntry> built;
        built.reserve(candidates.size());
        if (isMatroska) {
            std::vector<std::uint8_t> windowBuffer;
            std::int64_t windowStart = -1, windowEnd = -1;
            const auto fileSize = scanFormat->pb != nullptr ? avio_size(scanFormat->pb) : -1;
            for (const auto& candidate : candidates) {
                const auto clusterPos = FindMatroskaClusterStart(scanFormat, candidate.blockPos,
                    fileSize, windowBuffer, windowStart, windowEnd);
                if (clusterPos >= 0) built.push_back({clusterPos, candidate.pts, candidate.size});
            }
        } else {
            for (const auto& candidate : candidates)
                built.push_back({candidate.blockPos, candidate.pts, candidate.size});
        }
        avformat_close_input(&scanFormat);

        if (built.empty()) return false;
        av1RapIndex_ = std::move(built);
        av1RapIndexStream_ = videoStream_;
        av1RapIndexBuilt_ = true;
        av1RapIndexComplete_ = readRet < 0;
        av1RapIndexScannedUntilPts_ = av1RapIndexComplete_ ? AV_NOPTS_VALUE : maxPtsSeen;
        for (const auto& entry : av1RapIndex_)
            (void)av_add_index_entry(stream, entry.seekPos, entry.pts, entry.size, 0, AVINDEX_KEYFRAME);
        if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
            std::fwprintf(stderr, L"[seek] av1 rap index built entries=%zu complete=%d\n",
                av1RapIndex_.size(), av1RapIndexComplete_ ? 1 : 0);
    }

    if (av1RapIndex_.empty()) return false;
    // Choose the last verified RAP at or before the requested position on the
    // same 100ns timeline that PresentVideoFrame uses.
    std::size_t chosen = 0;
    for (std::size_t i = 0; i < av1RapIndex_.size(); ++i) {
        const auto pos100 = StreamTimestampPosition100ns(format_, videoStream_, av1RapIndex_[i].pts);
        if (pos100 == AV_NOPTS_VALUE) continue;
        if (pos100 <= position100ns) chosen = i;
        else break;
    }
    outSeekTimestamp = av1RapIndex_[chosen].pts;
    return true;
}

FFFResult PlayerSession::DoSeek(std::int64_t position, const std::int64_t targetFrame,
    const bool exact, const bool restartNetworkInput,
    const bool preferKeyframeByteSeek) noexcept {
    // A pause released the software decoder; a seek while paused must reopen it
    // before the cache path or any decode can touch the stream.
    if (!RestoreSoftwareVideoDecoderAfterPause()) {
        ReportError(FFFResult::NativeFailure,
            "Could not reopen the software video decoder for seek.", "seek");
        return FFFResult::NativeFailure;
    }
    // P2-2: try the packet cache before touching the demuxer. A hit replays the
    // retained GOP and leaves the input thread and its queue intact. A sidecar
    // preview has already moved the demuxer away from its playback position, so
    // it must force a real seek even if the cache still covers the target.
    const bool forceDemuxerSeek = demuxerNeedsResync_;
    if (!forceDemuxerSeek && format_ != nullptr) {
        const auto clampTarget = std::clamp<std::int64_t>(
            position, 0, snapshot_.durationKnown ? snapshot_.duration100ns : position);
        if (TryCacheBackedSeek(clampTarget, targetFrame, exact)) return FFFResult::Success;
    }
    // A round trip longer than the seek deadline cannot produce a useful frame
    // seek without blocking the worker for tens of seconds. Fail it up front,
    // before StopInputPump, so playback keeps reading and the UI never waits on
    // a doomed request. 10 s links still take the normal path.
    //
    // The fast gate uses the RTT LOWER bound (max(measured RTT, elapsed wait on
    // the in-flight request)) rather than the last measured value: before the
    // first request returns the measured RTT is 0/unknown, which let a 30 s link
    // walk past the guard. An in-flight request already older than 1 s cannot
    // deliver a useful frame seek, so reject it then. The 20 s measured-RTT check
    // stays as a supplementary fallback for links whose pending request has not
    // been tracked yet.
    if (formatIo_ != nullptr && networkInput_ && !growingInput_ && !realtimeInput_ &&
        position != snapshot_.position100ns) {
        const auto rttLowerBound = formatIo_->NetworkRttLowerBoundMs();
        const auto measuredRtt = formatIo_->NetworkRttMs();
        if (rttLowerBound >= 1000 || measuredRtt >= 20000) {
            if (GetEnvironmentVariableW(L"FFF_HTTP_TRACE", nullptr, 0))
                std::fwprintf(stderr,
                    L"[http] seek rejected: rttLowerBound=%u measured=%u ms exceeds useful limit\n",
                    rttLowerBound, measuredRtt);
            ++snapshot_.incompleteReads;
            Emit(FFF3FPEvent::OperationCompleted, "{\"operation\":\"seek-unavailable\"}");
            PublishSnapshot();
            return FFFResult::NotSupported;
        }
    }
    cachedSeekPackets_.clear();
    cachedSeekPacketIndex_ = 0;
    cacheSeekActive_ = false;
    // The input thread is the only av_read_frame caller. Stop it before touching
    // the demuxer's read position/reopen path; DecodeUntilSeekTarget restarts it
    // when the new timeline has landed.
    StopInputPump();
    if (closeRequested_.load(std::memory_order_acquire)) return FFFResult::NotSupported;
    if (formatIo_) formatIo_->ClearAbort();
    SharedFileInput::ClearNestedAbortIo(this);
    // A 200-only HTTP source has a forward-only response. FFmpeg cannot seek
    // it, and pretending otherwise turns a user seek into a Failed session.
    // Report the operation as unavailable and leave the current timeline intact.
    if (GetEnvironmentVariableW(L"FFF_HTTP_TRACE", nullptr, 0))
        std::fwprintf(stderr, L"[http] doseek io=%p http=%d seekable=%d pos=%lld\n",
            static_cast<void*>(formatIo_.get()),
            formatIo_ && formatIo_->IsHttp() ? 1 : 0,
            formatIo_ && formatIo_->HttpSeekable() ? 1 : 0,
            static_cast<long long>(position));
    if (formatIo_ && formatIo_->IsHttp() && !formatIo_->HttpSeekable()) {
        if (GetEnvironmentVariableW(L"FFF_HTTP_TRACE", nullptr, 0))
            std::fwprintf(stderr, L"[http] seek rejected: forward-only source\n");
        if (position == snapshot_.position100ns) {
            PublishSnapshot();
            return FFFResult::Success;
        }
        ++snapshot_.incompleteReads;
        Emit(FFF3FPEvent::OperationCompleted, "{\"operation\":\"seek-unavailable\"}");
        PublishSnapshot();
        return FFFResult::NotSupported;
    }
    if (!growingInput_) StopSoftwareVideoDecode();
    if (disc_) {
        if (!disc_->Seek(position)) { ReportError(FFFResult::NotSupported, "This disc position cannot be seeked.", "seek"); return FFFResult::NotSupported; }
        if (ReopenDiscDemux() && state_.load() != FFF3FPState::Playing && videoStream_ >= 0)
            seekTarget100ns_ = discPositionOffset_;
        return FFFResult::Success;
    }
    if (!format_) return FFFResult::Success;
    // One network deadline covers the seek, any fragmented pre-roll, a demux
    // reopen and the decode-to-target pass. It is deliberately not applied to
    // local media: a slow local disk is allowed to finish.
    std::optional<ScopedInputDeadline> seekDeadline;
    position = std::clamp<std::int64_t>(position, 0, snapshot_.durationKnown ? snapshot_.duration100ns : position);
    // Still-image seek is a no-op: single-image demuxers have no seekable timeline.
    if (staticImage_) { PublishSnapshot(); return FFFResult::Success; }
    if (preferKeyframeByteSeek && !exact && !fragmentedMp4_ &&
        TryByteKeyframeSeek(position)) return FFFResult::Success;
    // Network seek is a stop-and-restart, not a salvage: the current demuxer and
    // its read-ahead pipeline are closed outright, then the same path is reopened
    // on a fresh reader. The av_seek_frame below therefore runs against an empty
    // pipeline instead of waiting out in-flight SMB reads from the old position.
    // The pump already collapses bursts to the newest target, so a rapid second
    // seek reopens once more from that latest target rather than replaying the
    // intermediate one.
    if (restartNetworkInput && networkInput_ && !realtimeInput_ && !growingInput_ &&
        format_ != nullptr && !(formatIo_ && formatIo_->IsHttp())) {
        // Reopen gets the open budget, not the tighter seek budget: a fresh SMB
        // handshake and header parse are part of starting over, and cutting them
        // off at 6 s would turn a slow share into a failed session. The seek
        // budget starts once the new demuxer is in hand.
        ScopedInputDeadline reopenDeadline(inputDeadlineTick_,
            ioOptionsConfigured_ && ioOptions_.openDeadlineMs != 0
                ? ioOptions_.openDeadlineMs : NetworkOpenDeadlineMs);
        if (closeRequested_.load(std::memory_order_acquire)) return FFFResult::NotSupported;
        if (!ReopenNetworkInputForSeek()) return FFFResult::FfmpegFailure;
        if (closeRequested_.load(std::memory_order_acquire)) return FFFResult::NotSupported;
        seekDeadline.emplace(inputDeadlineTick_,
            ioOptionsConfigured_ && ioOptions_.seekDeadlineMs != 0
                ? ioOptions_.seekDeadlineMs : NetworkSeekDeadlineMs);
    }
    if (!seekDeadline && networkInput_ && !realtimeInput_ && !growingInput_ &&
        formatIo_ != nullptr && formatIo_->IsHttp()) {
        // HTTP used to rely only on per-Range timeouts, so av_seek_frame could
        // chain several retries without one overall budget. Keep the same
        // seek-wide deadline that SMB gets.
        seekDeadline.emplace(inputDeadlineTick_,
            ioOptionsConfigured_ && ioOptions_.seekDeadlineMs != 0
                ? ioOptions_.seekDeadlineMs : NetworkSeekDeadlineMs);
    }
    auto decodeStartPosition = position;
    SeekStageProfile seekProfile(position);
    const auto referenceStream = videoStream_ >= 0 ? videoStream_ : audioStream_;
    // 时间戳定位对"没有 read_seek 的解容器"会退到去找一对时间戳——那要把输入一路读下去。
    // 找不到时它返回失败，可输入指针已经停在末尾：裸 Annex-B 就是这个形状，Seek 返回 -5
    // 之后会话读到 EOF、pending 已空，FlushAtEnd 直接判 Ended（实测解码 0 帧，而同一个
    // 文件不 seek 能正常播 88 帧）。所以"定位失败＝没有副作用"不能只写在注释里，必须
    // 真的把读位置还原；avformat_flush 是文档规定的配套调用（绕过解容器去 seek AVIO 之后）。
    const auto byteOffsetBeforeSeek = format_->pb != nullptr ? avio_tell(format_->pb) : -1;
    // —— C-SEEK-FRAGMENTED@1 分派（fragmentedMp4_ 只在这几个分支里生效，F1 路径不受影响）——
    // F3（向前跳）：fragmented 文件的时间↔字节线性估算不成立（moof 在文件中稀疏
    // 分布），改用顺序预滚把 demux 推到目标 fragment 开头；命中后 demux 起点已是
    // 目标，直接落入下方现有成功收尾，keyframeSeekPending_ 机制照常生效（R2.3）。
    // F2（向回跳，target ≤ 当前 demux 已解析参考点）：照走主路径 av_seek_frame
    // BACKWARD——mov demuxer 对 fragmented 的回跳 seek 可靠；但下方字节估算回退
    // 与 position==0 byte-seek 兜底对 fragmented 一律禁用（R2.1），
    // byteOffsetBeforeSeek 只保留给失败还原的诊断日志。
    bool fragmentedPrerollHit = false;
    wchar_t fragPrerollEnv[8] = {};
    const auto fragPrerollEnvLength = GetEnvironmentVariableW(L"FFF_SEEK_FMP4_PREROLL", fragPrerollEnv, 8);
    // The sequential preroll was a workaround for fragmented files whose index
    // could not be trusted. In practice it reads the whole fragment payload and
    // used to drop the keyframe at the stop boundary; standard BACKWARD seek
    // lands on K_prev and decodes the same exact target with far less I/O.
    // Keep preroll as an explicit opt-in for pathological files only.
    const bool fragPrerollAllowed =
        fragPrerollEnvLength > 0 && fragPrerollEnv[0] == L'1';
    if (fragPrerollAllowed && fragmentedMp4_ && position > snapshot_.position100ns) {
        fragmentedPrerollHit = SeekFragmentedPreroll(position);
        if (!fragmentedPrerollHit) {
            // 预滚 EOF/错误/超限/terminate → C-SEEK-ROLLBACK@1 (B2)。
            (void)ReopenFormatForSeek(snapshot_.position100ns);
            seekProfile.Mark("fmp4-fail");
            return FFFResult::FfmpegFailure;
        }
    }
    seekProfile.Mark(fragmentedPrerollHit ? "fmp4-hit" : "fmp4-none");
    auto timestamp = av_rescale_q(position + TimelineOrigin100ns(format_),
        AVRational{1, static_cast<int>(TicksPerSecond)},
        format_->streams[referenceStream]->time_base);
    // 预滚命中时不能真的再 av_seek_frame（会把已推进的读位置甩回去）；0 即
    // "主路径已成功"的等价信号。非 fragmented 时三元取原调用，行为与现状一致。
    std::int64_t av1RapSeekTimestamp = AV_NOPTS_VALUE;
    const bool av1RapSeekPlanned = !growingInput_ && !fragmentedPrerollHit &&
        referenceStream == videoStream_ && targetFrame < 0 &&
        TryAv1PrecedingRapSeekTimestamp(position, false, av1RapSeekTimestamp);
    auto seekResult = growingInput_ ? (PrepareGrowingSeek(position) ? 0 : AVERROR(EAGAIN))
        : fragmentedPrerollHit ? 0
        : av_seek_frame(format_, referenceStream,
            av1RapSeekPlanned ? av1RapSeekTimestamp : timestamp, AVSEEK_FLAG_BACKWARD);
    if (seekResult < 0 && networkInput_ && !growingInput_ && !fragmentedPrerollHit &&
        (seekResult == AVERROR(EIO) || seekResult == AVERROR(ETIMEDOUT)) &&
        byteOffsetBeforeSeek >= 0 && format_->pb != nullptr &&
        avio_seek(format_->pb, byteOffsetBeforeSeek, SEEK_SET) >= 0) {
        // An SMB read/timeout can fail a seek without leaving the demuxer
        // permanently at the failed position. Roll back to the captured byte
        // offset, flush, and retry the same timestamp once. Permission errors,
        // malformed indexes and explicit cancellation are not retried.
        avformat_flush(format_);
        Sleep(200);
        if (!inputDeadlineTick_.load() || GetTickCount64() < inputDeadlineTick_.load()) {
            seekResult = av_seek_frame(format_, referenceStream, timestamp, AVSEEK_FLAG_BACKWARD);
        }
    }
    // When container Cue/stss gave no usable landing at all (e.g. matroska without
    // CuePoints returning EPERM, or a broken index), try a verified AV1 RAP landing
    // before falling back to an arbitrary byte-position seek.
    if (seekResult < 0 && referenceStream == videoStream_ && targetFrame < 0 &&
        !growingInput_ && !fragmentedPrerollHit) {
        std::int64_t fallbackRapTimestamp = AV_NOPTS_VALUE;
        if (TryAv1PrecedingRapSeekTimestamp(position, true, fallbackRapTimestamp)) {
            const auto rapSeekResult = av_seek_frame(format_, referenceStream,
                fallbackRapTimestamp, AVSEEK_FLAG_BACKWARD);
            if (rapSeekResult >= 0) seekResult = rapSeekResult;
        }
    }
    seekProfile.Mark("demux-seek");
    if (growingInput_ && seekResult < 0) {
        if (!snapshot_.waitingForInput) {
            ++snapshot_.incompleteReads;
            Emit(FFF3FPEvent::OperationCompleted, "{\"operation\":\"seek-unavailable\"}");
        }
        PublishSnapshot();
        seekProfile.Mark("growing-fail");
        return FFFResult::FfmpegFailure;
    }
    if (seekResult < 0 && !networkInput_ && format_->pb != nullptr &&
        (format_->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0 && !fragmentedMp4_) {
        const auto fileSize = avio_size(format_->pb);
        const auto timelineExtent = snapshot_.duration100ns > 0
            ? snapshot_.duration100ns
            : std::max(nextUntimedVideoPosition100ns_, snapshot_.position100ns);
        const auto byteExtent = snapshot_.duration100ns > 0
            ? fileSize : std::min(fileSize, avio_tell(format_->pb));
        if (timelineExtent > 0 && byteExtent > 0) {
            constexpr std::int64_t ByteSeekPreroll = 16ll * 1024 * 1024;
            const auto estimatedBytePosition = av_rescale(position, byteExtent, timelineExtent);
            const auto bytePosition = std::max<std::int64_t>(0, estimatedBytePosition - ByteSeekPreroll);
            seekResult = av_seek_frame(format_, -1, bytePosition, AVSEEK_FLAG_BYTE);
            if (seekResult >= 0)
                decodeStartPosition = av_rescale(bytePosition, timelineExtent, byteExtent);
        }
        // 回到开头不需要任何"时间↔字节"映射，所以它不该被上面那个 timelineExtent>0 的门槛
        // 挡掉——而恰恰是无时长源（裸 Annex-B）才需要这条：实测 Seek(0) 在那种文件上把读
        // 位置甩到文件末尾（before=450560 after=1102103=整个文件大小），于是会话立刻
        // Ended、解码 0 帧，而同一个文件不动它能在 450560 处继续正常播。
        // 还原到原字节偏移也救不回来：那个偏移是**带缓冲的 AVIO 的逻辑位置**，多半落在
        // 一个访问单元中间，解出来就是"读得到包、一帧都不出"（实测就是这形状）。
        if (seekResult < 0 && position == 0)
            seekResult = av_seek_frame(format_, -1, 0, AVSEEK_FLAG_BYTE);
    }
    if (seekResult < 0) {
        // C-SEEK-ROLLBACK@1 (B2)：fragmented 时 avio_seek 回原字节偏移的还原不可靠
        // （原偏移多半落在访问单元中间，解出来"读得到包、一帧都不出"），改为整个
        // demux 句柄重开再回定位；B1 的 avio_seek+avformat_flush 只保留给非 fragmented。
        if (fragmentedMp4_) {
            (void)ReopenFormatForSeek(snapshot_.position100ns);
            seekProfile.Mark("fail-fmp4");
            return FFFResult::FfmpegFailure;
        }
        // 还原读位置，让"playback remained active"这句话真的成立。还原失败时不再含糊其辞，
        // 直接把输入已到末尾这件事写进消息——那种情况下会话确实会继续走到结束。
        auto rolledBack = false;
        if (format_->pb != nullptr && byteOffsetBeforeSeek >= 0 &&
            (format_->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0 &&
            avio_seek(format_->pb, byteOffsetBeforeSeek, SEEK_SET) >= 0) {
            avformat_flush(format_);
            rolledBack = true;
        }
        ReportError(FFFResult::FfmpegFailure,
            networkInput_
                ? (rolledBack
                    ? "Network media could not seek to the requested position; the reader was rolled back and playback remains at the previous position."
                    : "Network media could not seek and the reader could not be rolled back; playback may be unavailable until the media is reopened.")
                : (rolledBack
                    ? "FFmpeg could not seek to the requested position; the reader was rolled back and playback remained active."
                    : "FFmpeg could not seek to the requested position and the reader could not be rolled back; playback will run to the end."),
            "seek");
        seekProfile.Mark("fail");
        return FFFResult::FfmpegFailure;
    }
    // A seek re-arms the decode-skip window at the flush point; the rung itself
    // survives (skip_frame lives on the context, and a seek lands on a keyframe, which
    // every rung decodes).
    skipWindowStart100ns_ = 0;
    skipDeficitWindows_ = 0;
    ResetTempo(position);
    inputReadBlocked_ = false;
    snapshot_.waitingForInput = 0;
    std::fill(lastPacketDts_.begin(), lastPacketDts_.end(), AV_NOPTS_VALUE);
    // The seek already proved it can land, and the target pass feeds the EL
    // alongside the base; keep the catch-up race off from this point.
    if (snapshot_.frameIndex > 0) auxCatchUpSuspended_ = true;
    ClearVideoQueue();
    ResetBitRateTracking();
    if (videoDecodeFrame_ != nullptr) av_frame_unref(videoDecodeFrame_);
    if (videoTransferFrame_ != nullptr) av_frame_unref(videoTransferFrame_);
    if (videoDecoder_) avcodec_flush_buffers(videoDecoder_);
    if (audioDecoder_) FlushDecoderContext(audioDecoder_);
    // A demuxer seek is only as good as its landing. H.264 open-GOP files, an
    // inaccurate MP4 index and a reopened SMB reader can all put a leading picture
    // before the clean IDR. Hardware decoders reject that state; make the first
    // accepted video packet a keyframe so the reference chain starts defined.
    hardwareKeyframeGate_ = videoStream_ >= 0 && snapshot_.decodeMode == FFF3FPDecodeMode::Gpu;
    av1SeekKeyframeGate_ = videoStream_ >= 0 && format_->streams[videoStream_] != nullptr &&
        format_->streams[videoStream_]->codecpar->codec_id == AV_CODEC_ID_AV1;
    av1SeekKeyframeGatePackets_ = 0;
    hardwareKeyframeGatePackets_ = 0;
    hardwarePacketErrorStreak_ = 0;
    hardwareDecoderRecoveryAttempts_ = 0;
    hardwarePacketErrorWindowStartMs_ = 0;
    if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0)) {
        std::fwprintf(stderr, L"[seek] hardware keyframe gate=%d mode=%d\n",
            hardwareKeyframeGate_ ? 1 : 0,
            snapshot_.decodeMode == FFF3FPDecodeMode::Gpu ? 1 : 0);
    }
    // docs/111 D-04: the seek just flushed both queues, and the refill burst is what
    // the borrow exists for. It is time-boxed and returns itself once the queue is fed.
    TryAudioHeadroomBorrow();
    // The shadow decode shares this decoder: after a flush it must resync to the
    // new timeline before counting errors again (TrueHD waits for a major sync).
    asrShadowErrors_ = 0;
    // A seek can land on a major sync even when the previous position never had
    // one; allow the shadow to try again instead of staying disabled for the
    // rest of the track. If there is still no sync, the 200-AU threshold re-arms.
    asrShadowDisabled_ = false;
    internalAudioDecodeErrorCount_ = 0;
    seekTarget100ns_ = position; seekTargetFrame_ = targetFrame;
    keyframeSeekPending_ = !exact && videoStream_ >= 0; draining_ = false;
    seekReadRetryStartMs_ = GetTickCount64();
    seekTargetUnresolved_ = false;
    // Arm the preview for this seek only. Read the switch once per seek instead of
    // per decoded frame: GetEnvironmentVariableW is a syscall and this path runs
    // inside the decode loop.
    {
        wchar_t previewEnv[4] = {};
        const auto previewEnvLength = GetEnvironmentVariableW(L"FFF_SEEK_PREVIEW", previewEnv, 4);
        // 同 FFF_SEEK_BATCH：以 '0' 开头一律关闭，"0000" 不再被截断语义翻转。
        seekPreviewAllowed_ = !(previewEnvLength > 0 && previewEnv[0] == L'0');
    }
    // Held keys: a burst of seeks must not pay a preview each time. Repeated presses
    // already change the picture on every seek (each target lands and presents), so a
    // preview there buys no extra feedback -- but its render plus vblank does land on
    // the critical path of the next seek. Measured on 4K HEVC, six presses 40 ms apart:
    // 605-1201 ms without the cooldown versus 1542-1704 ms with it. A single press, where
    // the screen would otherwise sit still for the whole decode, still gets one.
    {
        // 400 ms. The interval that matters is not the key repeat rate but the gap
        // between two DoSeek calls, and that gap is the previous seek's duration when
        // keys queue up -- measured 100-200 ms on 4K. A tighter window therefore cannot
        // tell a held key from a deliberate second press: at 150 ms the burst still
        // previewed on every press (21-25 presented frames against 13 without previews).
        // A press that follows more than 400 ms of quiet is a fresh intent and keeps its
        // preview; everything inside a burst rides on the target pictures themselves.
        constexpr std::int64_t PreviewCooldownMs = 400;
        const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (seekPreviewAllowed_ && lastSeekStartedMs_ != 0 &&
            nowMs - lastSeekStartedMs_ < PreviewCooldownMs)
            seekPreviewAllowed_ = false;
        lastSeekStartedMs_ = nowMs;
    }
    seekPreviewPresented_ = false;
    seekPreviewMargin100ns_ = SeekPreviewMargin100ns();
    demuxEnded_ = audioDecoderDrained_ = externalAudioDrained_ = audioClockFinished_ = false;
    ArmAudioUntilVideoFrame();
    lastVideoFrameDuration100ns_ = 0;
    nextUntimedVideoPosition100ns_ = decodeStartPosition;
    snapshot_.position100ns = position;
    snapshot_.frameIndex = targetFrame >= 0 && position > 0 ? targetFrame - 1 : -1;
    ++snapshot_.timelineGeneration;
    // The tap's ring is seek-invalidated here, in the kernel: blocks stamped
    // with the previous generation can never reach a consumer that already
    // re-anchored, and neither the host nor the worker has to be polite about it.
    NoteTapGeneration();
    ResetClock(position);
    if (licensedSpatial_ != nullptr && licensedSpatial_->HasStream()) {
        // A seek invalidates the module's bitstream continuity just as it does
        // the kernel decoder's. Flush it before the renderer is reset so no
        // pre-seek object tail is emitted against the new timeline.
        std::string flushError;
        (void)licensedSpatial_->Flush(flushError);
    }
    if (spatialInput_ != nullptr && spatialInput_->HasStream()) {
        std::string flushError;
        if (!spatialInput_->Seek(position, flushError))
            (void)spatialInput_->Flush(flushError);
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->Reset();
    }
    if (audioRenderer_) audioRenderer_->Reset(position);
    seekProfile.Mark("flush");
    if (state_.load() == FFF3FPState::Ended)
        SetState(FFF3FPState::Paused, "seek");
    else
        PublishSnapshot();
    if (externalFormat_ && externalAudioStream_ >= 0) {
        // externalAudioOffset maps the external media onto the main timeline;
        // audioDelay is an independent output compensation. Both are already
        // present in external QueueAudioFrame presentation positions, so undo
        // both when converting the current presentation position back to the
        // external source timestamp. The tap keeps only the media mapping and
        // therefore never sees audioDelay.
        const auto externalPresentationOffset = SaturatingAddInt64(
            externalAudioOffset100ns_, audioDelay100ns_);
        auto externalPosition = std::max<std::int64_t>(0,
            SaturatingSubInt64(position, externalPresentationOffset));
        auto* stream = externalFormat_->streams[externalAudioStream_];
        auto externalTimestamp = av_rescale_q(externalPosition + TimelineOrigin100ns(externalFormat_),
            AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base);
        av_seek_frame(externalFormat_, externalAudioStream_, externalTimestamp, AVSEEK_FLAG_BACKWARD);
        FlushDecoderContext(externalAudioDecoder_);
    }
    // The IAMF path does not go through audioDecoder_, so flushing that decoder does
    // nothing for it: libiamf reads the raw file through its own handle and keeps its
    // position. Without this the seek was silently ignored and audio kept playing from
    // wherever it had reached.
    //
    // RestartFileAt replays from byte 0, discarding the real source prefix until the
    // target. Reset the spatial bridge and interval history with the same timeline
    // generation so delayed tap/final output from the old seek cannot cross the boundary.
    if (iamfDecoder_ != nullptr) {
        iamfRenderedIntervals_.clear();
        ++iamfSpatialGeneration_;
        if (spatialAudioBridge_ != nullptr) spatialAudioBridge_->Reset();
        std::string iamfError;
        if (!iamfDecoder_->RestartFileAt(position, iamfError)) {
            // A failed restart must not leave a decoder still reporting old positions;
            // drop it and let the FFmpeg fallback take over.
            FallBackFromIamf("Could not restart the IAMF decoder after a seek: " + iamfError);
        }
        iamfProducedAnyAudio_ = false;
    }
    // Passthrough: the renderer Reset above already cleared the burst queue and
    // the clock anchor; here the module drops its accumulation state and the
    // parser forgets half-frames, so the next complete frame re-packs from the
    // seek target (the module re-waits for the next complete frame).
    NotePassthroughSeek();
    seekProfile.Mark("done");
    demuxerNeedsResync_ = false;
    return FFFResult::Success;
}

bool PlayerSession::SeekFragmentedPreroll(std::int64_t target100ns) noexcept {
    // C-SEEK-FRAGMENTED@1 F3：fragmented 文件无法用字节估算定位（moof 稀疏分布，
    // 时间↔字节线性假设不成立），从当前 demux 位置把参考流包顺序读完，直到越过
    // 判停点（目标 fragment 的起点）。只丢包不入队：解码与入队交给随后的
    // DecodeUntilSeekTarget（keyframeSeekPending_ 机制照常生效，R2.2/R2.3）。
    // worker 线程内同步执行；不等待扫描线程完成（无阻塞 join，契约一致性规则）。
    if (format_ == nullptr) return false;
    const auto referenceStream = videoStream_ >= 0 ? videoStream_ : audioStream_;
    if (referenceStream < 0 ||
        referenceStream >= static_cast<std::int32_t>(format_->nb_streams) ||
        format_->streams[referenceStream] == nullptr) return false;
    if (playbackPacket_ == nullptr) playbackPacket_ = av_packet_alloc();
    if (playbackPacket_ == nullptr) return false;
    const auto* referenceTimeBase = &format_->streams[referenceStream]->time_base;
    const auto origin = TimelineOrigin100ns(format_);
    // "当前 demux 已解析参考点"：初值取当前位置（已知下界），每读到一个参考流包
    // 推进到其中的最大解码时间。换算与扫描表/步进比较同轴（TimelineOrigin100ns 已减）。
    std::int64_t demuxReference100ns = snapshot_.position100ns;
    std::int64_t stopPoint100ns = target100ns;   // 表不可用时的判停点：target 本身
    bool stopPointFromTable = false;             // 当前判停点是否来自扫描表
    std::uint64_t stopPointTableCount = 0;       // 判停点所基于的表条目数（脏检查）
    std::vector<Fmp4FragmentEntry> table;        // 复用的表快照缓冲
    // 判停点刷新（F3.b）：有表 → 取 startDecodeTime100ns ≥ target 的第一个 hasKeyframe
    // entry 的 start（不存在则用表尾 entry 的 end）；表不可用（空表，扫描仍在进行或
    // 扫描完仍无参考流条目）→ 以 target 本身为判停点继续滚，宁可多滚也不卡死。
    // CopyTable 的 O(表长) 拷贝用 ScannedCount 脏检查挡掉，只在表真的增长时发生。
    const auto refreshStopPoint = [&]() noexcept {
        try {
            if (fragmentScanner_ == nullptr) { stopPointFromTable = false; stopPoint100ns = target100ns; return; }
            const auto scanned = static_cast<std::uint64_t>(fragmentScanner_->ScannedCount());
            if (stopPointFromTable && scanned == stopPointTableCount) return;   // 表未增长，沿用
            table.clear();
            if (fragmentScanner_->CopyTable(table) == 0) {
                stopPointFromTable = false;
                stopPoint100ns = target100ns;
                return;
            }
            stopPointTableCount = scanned;
            stopPointFromTable = true;
            const Fmp4FragmentEntry* chosen = nullptr;
            for (const auto& entry : table)
                if (entry.hasKeyframe && entry.startDecodeTime100ns >= target100ns) { chosen = &entry; break; }
            // 表尾 entry 兜底时判停点用它的 endDecodeTime100ns（目标已越过已扫范围）。
            stopPoint100ns = chosen != nullptr ? chosen->startDecodeTime100ns
                : table.back().endDecodeTime100ns;
        } catch (...) {
            // 表快照分配失败：退回 target 判停（预滚语义不变，只是少了 fragment 级精度）。
            stopPointFromTable = false;
            stopPoint100ns = target100ns;
        }
    };
    refreshStopPoint();
    if (SeekProfileEnabled()) {
        std::fprintf(stderr,
            "[seek-profile] fmp4-stop target=%.3f stop=%.3f fromTable=%d table=%zu\n",
            target100ns / 10'000.0, stopPoint100ns / 10'000.0,
            stopPointFromTable ? 1 : 0, table.size());
        const auto shown = (std::min<std::size_t>)(table.size(), 8);
        for (std::size_t i = 0; i < shown; ++i)
            std::fprintf(stderr,
                "[seek-profile] fmp4-entry i=%zu seq=%u start=%.3f end=%.3f key=%d moof=%lld\n",
                i, table[i].sequenceNumber, table[i].startDecodeTime100ns / 10'000.0,
                table[i].endDecodeTime100ns / 10'000.0, table[i].hasKeyframe ? 1 : 0,
                static_cast<long long>(table[i].moofOffset));
    }
    std::int64_t packetsRead = 0;
    std::int64_t bytesRead = 0;
    while (true) {
        if (CoalescedSeekSuperseded()) return false;   // 新目标到来，放弃旧预滚
        const auto readResult = av_read_frame(format_, playbackPacket_);
        if (readResult < 0) {
            av_packet_unref(playbackPacket_);
            return false;   // EOF（目标超出内容）/IO 错误 → B2 还原
        }
        ++packetsRead;
        bytesRead += playbackPacket_->size > 0 ? playbackPacket_->size : 0;
        if (networkInput_ && bytesRead > MaximumNetworkSeekPrerollBytes) {
            av_packet_unref(playbackPacket_);
            return false;
        }
        if (playbackPacket_->stream_index == referenceStream) {
            auto decodeTs = playbackPacket_->dts;
            if (decodeTs == AV_NOPTS_VALUE) decodeTs = playbackPacket_->pts;   // dts 缺失回落 pts
            if (decodeTs != AV_NOPTS_VALUE) {
                // 病态 dts 极值下 av_rescale_q 可能返回不可表示值，饱和化减法
                // 避免 timelineOrigin 相减的有符号溢出（G.INT.OVERFLOW.001）。
                const auto packetPosition = SaturatingSubInt64(
                    av_rescale_q(decodeTs, *referenceTimeBase,
                        AVRational{1, static_cast<int>(TicksPerSecond)}), origin);
                if (packetPosition > demuxReference100ns) demuxReference100ns = packetPosition;
            }
        }
        // 不属参考流的包直接丢弃；全部包 unref——预滚不解码、不入任何队列（R2.2）。
        av_packet_unref(playbackPacket_);
        if (demuxReference100ns >= stopPoint100ns) {
            if (SeekProfileEnabled())
                std::fprintf(stderr,
                    "[seek-profile] fmp4-hit target=%.3f stop=%.3f demux=%.3f packets=%lld bytes=%lld\n",
                    target100ns / 10'000.0, stopPoint100ns / 10'000.0,
                    demuxReference100ns / 10'000.0, static_cast<long long>(packetsRead),
                    static_cast<long long>(bytesRead));
            return true;   // 判停命中（此后不校验是否恰好关键帧）
        }
        if (packetsRead % SeekPrerollInterruptInterval == 0) {
            if (terminate_.load(std::memory_order_acquire)) return false;   // 关闭请求 → B2
            if (networkInput_ && inputDeadlineTick_.load() &&
                GetTickCount64() >= inputDeadlineTick_.load()) return false;
            refreshStopPoint();
        }
        if (packetsRead >= MaximumSeekPrerollPackets) return false;   // R2.5 上限 → B2
    }
}

bool PlayerSession::PrepareGrowingSeek(const std::int64_t position) noexcept {
    inputDeadlineTick_ = GetTickCount64() + 1500;
    struct DeadlineReset {
        std::atomic<ULONGLONG>& deadline;
        ~DeadlineReset() { deadline = 0; }
    } deadlineReset{inputDeadlineTick_};
    AVFormatContext* candidate = nullptr;
    std::unique_ptr<SharedFileInput> candidateIo;
    std::string error;
    if (OpenFormat(mediaPath_, &candidate, candidateIo, error) != FFFResult::Success) return false;
    const auto close = [&] { CloseFormat(&candidate, candidateIo); };
    if (candidate->nb_streams != format_->nb_streams) { close(); return false; }
    candidateIo->DetectUnwrittenData(true);
    const auto reference = videoStream_ >= 0 ? videoStream_ : audioStream_;
    if (reference < 0) { close(); return false; }
    auto* stream = candidate->streams[reference];
    const auto timestamp = av_rescale_q(position + TimelineOrigin100ns(candidate),
        AVRational{1, static_cast<int>(TicksPerSecond)}, stream->time_base);
    bool found = false;
    if (av_seek_frame(candidate, reference, timestamp, AVSEEK_FLAG_BACKWARD) >= 0) {
        auto* packet = av_packet_alloc();
        const auto started = GetTickCount64();
        for (unsigned count = 0; packet && count < 4096 && !terminate_.load() &&
            GetTickCount64() - started < 500; ++count) {
            if (av_read_frame(candidate, packet) < 0) break;
            if (packet->stream_index == reference && (packet->flags & AV_PKT_FLAG_CORRUPT) == 0) {
                const auto pts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
                const auto at = pts == AV_NOPTS_VALUE ? AV_NOPTS_VALUE :
                    StreamTimestampPosition100ns(candidate, reference, pts);
                found = at != AV_NOPTS_VALUE && at >= position - TicksPerSecond / 1000 &&
                    at <= position + TicksPerSecond;
                if (found) { av_packet_unref(packet); break; }
                if (at != AV_NOPTS_VALUE && at > position + TicksPerSecond) break;
            }
            av_packet_unref(packet);
        }
        av_packet_free(&packet);
    }
    // Validate through a disposable demuxer; a failed seek cannot poison the reader.
    if (!found || av_seek_frame(candidate, reference, timestamp, AVSEEK_FLAG_BACKWARD) < 0) {
        close();
        return false;
    }
    StopSoftwareVideoDecode();
    CloseFormat(&format_, formatIo_);
    format_ = candidate;
    formatIo_ = std::move(candidateIo);
    UpdateNetworkReadHint();
    return true;
}

bool PlayerSession::ReopenFormatForSeek(std::int64_t recallPosition100ns) noexcept {
    // C-SEEK-ROLLBACK@1 B2：fragmented 文件上 avio_seek 回原字节偏移的还原不可靠
    // （原偏移多半落在访问单元中间），改为整个 demux 句柄重开：流表由 moov 决定、
    // 确定不变，重开后从 recallPosition 回定位，会话保持可继续（R3.4）。
    const auto previousStreamCount = format_ != nullptr ? format_->nb_streams : 0;
    CloseFormat(&format_, formatIo_);
    std::string reopenError;
    const auto reopenResult = OpenFormat(mediaPath_, &format_, formatIo_, reopenError);
    if (reopenResult != FFFResult::Success || format_ == nullptr) {
        // OpenFormat 失败时已自清 output/io；这里兜底再清一次半开状态（幂等），
        // 然后走现有 Fail 会话失败路径（R3.2）。
        CloseFormat(&format_, formatIo_);
        Fail(reopenResult, reopenError.empty()
            ? "The demuxer could not be reopened after a failed seek." : reopenError, "seek");
        return false;
    }
    if (format_->nb_streams != previousStreamCount) {
        // 流表一致性校验（契约要求）：解码器是按重开前的流索引绑的，流数量/顺序
        // 漂移时按重开失败处理（防御 demuxer 行为漂移）。
        CloseFormat(&format_, formatIo_);
        Fail(FFFResult::FfmpegFailure,
            "The reopened demuxer reports a different stream table; playback cannot continue after the failed seek.",
            "seek");
        return false;
    }
    UpdateNetworkReadHint();
    // 解码器不持有 AVStream 指针（extradata 已内嵌，同一文件流表确定不变），
    // flush 即可，无需重开。
    if (videoDecoder_) avcodec_flush_buffers(videoDecoder_);
    if (audioDecoder_) FlushDecoderContext(audioDecoder_);
    const auto referenceStream = videoStream_ >= 0 ? videoStream_ : audioStream_;
    if (referenceStream >= 0 &&
        referenceStream < static_cast<std::int32_t>(format_->nb_streams) &&
        format_->streams[referenceStream] != nullptr) {
        const auto timestamp = av_rescale_q(recallPosition100ns + TimelineOrigin100ns(format_),
            AVRational{1, static_cast<int>(TicksPerSecond)},
            format_->streams[referenceStream]->time_base);
        // 回定位失败不升级错误：会话已处于重开后的确定状态（文件头附近），随后的
        // 顺序播放会自然推进——比 B1 的字节还原可靠。
        av_seek_frame(format_, referenceStream, timestamp, AVSEEK_FLAG_BACKWARD);
    }
    ArmAudioUntilVideoFrame();
    // 消息语义与 B1 的"playback remained active"一致（R3.4）：seek 没到目标，但播放继续。
    ReportError(FFFResult::FfmpegFailure,
        "FFmpeg could not seek to the requested position; the demuxer was reopened and playback remained active.",
        "seek");
    return true;
}

bool PlayerSession::ReopenNetworkInputForSeek() noexcept {
    // Deliberately does not try to preserve the old read position or its prefetch
    // state. CloseFormat tears down the demuxer, and the SharedFileInput it owns
    // drops the IOCP reader: pending reads are cancelled or abandoned by that
    // reader's bounded stop, and the duplicated handle goes with it. The new
    // OpenFormat starts a brand-new reader, so nothing from the previous seek can
    // stall the next one.
    const auto previousStreamCount = format_ != nullptr ? format_->nb_streams : 0;
    CloseFormat(&format_, formatIo_);
    std::string reopenError;
    const auto reopenResult = OpenFormat(mediaPath_, &format_, formatIo_, reopenError);
    if (reopenResult != FFFResult::Success || format_ == nullptr) {
        CloseFormat(&format_, formatIo_);
        Fail(reopenResult, reopenError.empty()
            ? "The network media could not be reopened for the seek." : reopenError, "seek");
        return false;
    }
    if (format_->nb_streams != previousStreamCount) {
        CloseFormat(&format_, formatIo_);
        Fail(FFFResult::FfmpegFailure,
            "The reopened network demuxer reports a different stream table; the seek was cancelled.",
            "seek");
        return false;
    }
    UpdateNetworkReadHint();
    // Decoders hold codec parameters, not AVStream pointers (see ReopenFormatForSeek):
    // a flush is enough for a same-file reopen with an identical stream table.
    if (videoDecoder_) avcodec_flush_buffers(videoDecoder_);
    if (audioDecoder_) FlushDecoderContext(audioDecoder_);
    if (GetEnvironmentVariableW(L"FFF_SEEK_TRACE", nullptr, 0))
        std::fprintf(stderr, "SEEK network-restart reopened path-streams=%d\n",
            static_cast<int>(format_->nb_streams));
    return true;
}

void PlayerSession::StartFragmentScanIfNeeded(const std::string& path,
    const ULONGLONG openDeadlineTick) noexcept {
    // C-FMP4-SCANNER@1 挂载点（R1.4）：仅在 fragmented 判定成立时构造扫描器并
    // 启动后台 moof 扫描线程。视频优先、无视频用音频；参考流缺失时保持
    // fragmentedMp4_（F3 预滚会失败走 B2，不会退回字节估算毒源）。
    if (!fragmentedMp4_ || staticImage_ || format_ == nullptr) return;
    const auto referenceStream = videoStream_ >= 0 ? videoStream_ : audioStream_;
    if (referenceStream < 0 ||
        referenceStream >= static_cast<std::int32_t>(format_->nb_streams) ||
        format_->streams[referenceStream] == nullptr) return;
    try { fragmentScanner_ = std::make_unique<Fmp4FragmentScanner>(); }
    catch (...) { return; }   // 分配失败：无扫描器（预滚退化为 target 判停），不影响打开
    // Start 失败（旁路打开失败、time_base 非法等）不产生线程：保留 fragmentedMp4_，
    // 让 R2.1 的字节估算禁用与 B2 重开还原照常生效。
    const AVIOInterruptCB openInterrupt{&PlayerSession::ProbeInterrupt, this};
    if (!fragmentScanner_->Start(path.c_str(), format_->streams[referenceStream]->time_base,
        TimelineOrigin100ns(format_),
        static_cast<std::int32_t>(format_->streams[referenceStream]->id),
        openDeadlineTick, &openInterrupt))
        fragmentScanner_.reset();
}

namespace {
// 帧周期（100ns）：优先容器声明的平均帧率，退化到 r_frame_rate，最后一档 60 Hz。
std::int64_t StreamFramePeriod100ns(const AVStream* stream) noexcept {
    if (stream == nullptr) return 166'667;
    const auto frameRate = stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0
        ? stream->avg_frame_rate : stream->r_frame_rate;
    if (frameRate.num <= 0 || frameRate.den <= 0) return 166'667;
    const auto period = av_rescale_q(1, av_inv_q(frameRate),
        AVRational{1, static_cast<int>(TicksPerSecond)});
    return period > 0 ? period : 166'667;
}
} // namespace

std::int64_t PlayerSession::SeekPreviewMargin100ns() const noexcept {
    if (videoDecoder_ == nullptr || format_ == nullptr || videoStream_ < 0 ||
        videoStream_ >= static_cast<std::int32_t>(format_->nb_streams)) return 0;
    // has_b_frames + 4 是重排深度：解码器要先攒够参考帧才会输出目标帧，只留一两帧
    // 余量会在 B 帧金字塔上把目标帧跳掉（与 DecodeUntilSeekTarget 的恢复点同一依据）。
    const auto reorderDepth =
        static_cast<std::int64_t>(std::max(0, videoDecoder_->has_b_frames)) + 4;
    return StreamFramePeriod100ns(format_->streams[videoStream_]) * reorderDepth;
}

bool PlayerSession::ShouldPreviewSeekFrame(const AVFrame* frame,
    const AVFormatContext* owner) noexcept {
    // 一次 seek 只预览一帧。预览的目的是让按键立刻有画面反应；把每张中间帧都放
    // 一遍等于把 seek 变成快放，每次 Present 还要等一次 vblank，反而更慢。
    if (!seekPreviewAllowed_ || seekPreviewPresented_) return false;
    if (seekTarget100ns_ < 0 || keyframeSeekPending_) return false;
    if (frame == nullptr || owner == nullptr || videoStream_ < 0) return false;
    const auto pts = frame->best_effort_timestamp == AV_NOPTS_VALUE
        ? frame->pts : frame->best_effort_timestamp;
    if (pts == AV_NOPTS_VALUE) return false;
    const auto position = StreamTimestampPosition100ns(owner, videoStream_, pts);
    if (position == AV_NOPTS_VALUE) return false;
    // 离目标太近就不预览：那种情况下目标帧马上就到，预览只会多付一次 vblank。
    if (position + seekPreviewMargin100ns_ >= seekTarget100ns_) return false;
    seekPreviewPresented_ = true;
    return true;
}

void PlayerSession::DecodeUntilSeekTarget(const bool timeSliced) noexcept {
    if (format_ == nullptr || videoDecoder_ == nullptr) {
        // Audio-only seeks have no video chain to rebuild; the input pump is the
        // only reader and can resume immediately. The demuxer seek has already
        // installed the new timeline, so there is no video target left to reach;
        // leaving these set made RunSeekPump report a spurious "did not reach
        // its target before EOF" error after every paused audio seek.
        seekTarget100ns_ = -1;
        seekTargetFrame_ = -1;
        keyframeSeekPending_ = false;
        seekTargetUnresolved_ = false;
        (void)StartInputPump();
        return;
    }
    if (playbackPacket_ == nullptr) playbackPacket_ = av_packet_alloc();
    if (playbackPacket_ == nullptr) return;
    // A CPU fallback reached from this pass must not recursively enter DoSeek:
    // the seek target, the input-pump stop and the demuxer read position are all
    // owned by this loop. Save/restore also keeps a nested target pass safe.
    struct SeekDecodeScope {
        bool& flag;
        bool previous;
        explicit SeekDecodeScope(bool& target) : flag(target), previous(target) { flag = true; }
        ~SeekDecodeScope() { flag = previous; }
    } seekDecodeScope(inSeekDecode_);
    // 时间片：批量臂一次 tick 解完整个 GOP 前缀，期间 worker 不回主泵——命令
    // （暂停/停止/换轨）与快照发布全程停摆，长 GOP 大跳可阻塞数百 ms 以上。
    // 250 ms 一片：实测 4K 跳 2 秒整段批量 170 ms，绝大多数 seek 一片完成；超长
    // 前缀被切成多片，片间 worker 回到主泵处理命令并发布快照，seek 目标保持挂起，
    // 下一 tick 的批量分支继续推进（语义与逐 tick 版一致）。仅播放态批量臂传
    // true；暂停态的三处一次性调用保持「一次解到位」语义不受影响。
    const auto batchDeadline = timeSliced
        ? std::chrono::steady_clock::now() + std::chrono::milliseconds(250)
        : std::chrono::steady_clock::time_point::max();
    // FFF_SEEK_PROFILE evidence: packets read and pictures the decoder actually
    // produced during this direct pass. A NONREF pass that helps must lower the
    // second number while keeping the same target picture.
    const auto seekDecodedFramesStart = seekDecodedFrames_;
    std::uint64_t seekPacketsRead = 0;
    std::uint64_t seekPacketsFed = 0;
    // Open-GOP HEVC can hand back leading pictures whose PTS precedes the
    // keyframe the demuxer seek landed on. They are not part of the target
    // timeline: counting them in the packet-side PTS index shifts every
    // ordinal after the seek by the leading-picture depth. Anchor the index at
    // the first video keyframe and reject anything earlier. This anchor is a
    // member, not a local: FFF_SEEK_BATCH can split a seek into several 250 ms
    // passes, and a later pass starts mid-GOP where no new key packet appears.
    // ClearVideoQueue resets it when a new timeline starts.
    // ---- seek 期间的跳帧 ----
    // 精确 seek 只要「目标帧 + 它的参考链」。参考链之外的非参考帧既不上屏、也不被任何
    // 后续帧引用，逐帧重建它们是纯浪费：实测 4K HEVC（has_b_frames=3、GOP 2 s）跳 2 秒，
    // 全解 115 帧 / 11.2 s，只解参考帧 58 帧 / 7.2 s（-36%）。靠近目标时必须恢复全解：
    // 目标帧自己可能就是非参考帧，跳过它就落不到目标上。
    // 只对 H.264/HEVC 启用：AV1/VP9 的「一个包 = 一帧」不成立（show_existing_frame /
    // superframe），按包时间估算的安全边界不适用；VVC 的原生解码器目前没有
    // AVDISCARD/skip_frame 分支，而且帧标记还不稳定。硬件路线由 SeekSkipRouteSupported
    // 收口：D3D11VA 与 D3D12VA 默认启用，其他后端保持 opt-in。
    const auto seekCodecId = videoStream_ >= 0 && format_->streams[videoStream_] != nullptr
        ? format_->streams[videoStream_]->codecpar->codec_id : AV_CODEC_ID_NONE;
    const auto seekFieldOrder = videoStream_ >= 0 && format_->streams[videoStream_] != nullptr
        ? format_->streams[videoStream_]->codecpar->field_order : AV_FIELD_UNKNOWN;
    wchar_t seekSkipEnv[8] = {};
    const auto seekSkipEnvLength = GetEnvironmentVariableW(L"FFF_SEEK_SKIP", seekSkipEnv, 8);
    // 同 FFF_SEEK_BATCH：以 '0' 开头一律关闭。
    const bool seekSkipAllowed =
        !(seekSkipEnvLength > 0 && seekSkipEnv[0] == L'0');
    // Time seek with a concrete target, plus frame-index seek. Out-of-window
    // SeekFrame also qualifies when the progressive packet index can carry the
    // absolute ordinal across the pictures NONREF drops; snapping that rebuild
    // back to a decoded-count gate would make every skipped picture shift the
    // target and land on the wrong frame.
    const bool seekSkipTarget = seekTarget100ns_ >= 0 && !keyframeSeekPending_;
    // Interlaced/field-coded streams are not one packet per picture: the packet
    // PTS index above is progressive-only, so skipping NONREF would make
    // PresentVideoFrame's ordinal fall behind the decoded presentation order.
    // Field order is explicit for real interlaced content; keep the optimization
    // only when the stream declares progressive frames.
    const bool seekSkipEnabled = seekSkipAllowed && seekSkipTarget &&
        seekFieldOrder == AV_FIELD_PROGRESSIVE &&
        SeekSkipCodecSupported(seekCodecId) && SeekSkipRouteSupported(videoDecoder_);
    // Restore the borrowed skip_frame on every exit path. Fast scrubbing can
    // supersede this pass or hit a read error half way through; those returns
    // used to leave AVDISCARD_NONREF behind for normal playback.
    struct SeekSkipRestore final {
        PlayerSession* self;
        bool active;
        ~SeekSkipRestore() {
            if (active) self->RestoreSeekSkipRung();
        }
    } seekSkipRestore{this, seekSkipEnabled};
    // An out-of-window SeekFrame needs the packet-side ordinal table, because
    // NONREF pictures it drops never reach PresentVideoFrame and therefore never
    // advance the decoded-count index. The same progressive one-packet-per-frame
    // rule that makes the time-seek anchor safe applies here.
    const bool rebuildPacketIndex = rebuildingFrameIndex_ && seekSkipEnabled;
    rebuildPacketIndex_ = rebuildPacketIndex;
    // 重排深度决定「提前多少」恢复全解：解码器要先攒够参考帧才会输出目标帧，
    // 只留一两帧余量会在 B 帧金字塔上把目标帧跳掉。预览帧用同一把尺子：离目标
    // 不足这个距离时不预览，否则预览帧会紧接着被目标帧覆盖，白付一次 vblank。
    const auto seekNearMargin100ns = seekSkipEnabled ? SeekPreviewMargin100ns() : 0;
    const auto framePeriod100ns = videoStream_ >= 0 && format_->streams[videoStream_] != nullptr
        ? StreamFramePeriod100ns(format_->streams[videoStream_]) : 0;
    const auto seekNearMarginFrames = framePeriod100ns > 0
        ? (seekNearMargin100ns + framePeriod100ns - 1) / framePeriod100ns : 0;
    const auto setSeekSkip = [this](const AVDiscard discard) {
        // 软件解码卸载线程向同一上下文送包，字段必须在同一把锁下写。
        std::lock_guard lock(softwareVideoCodecMutex_);
        // DecodePacket may replace the context during a GPU fallback.
        if (videoDecoder_ != nullptr) videoDecoder_->skip_frame = discard;
    };
    // EAGAIN from a short HTTP Range response is a retryable read, not the
    // end of the seek. Keep one bound for the whole direct pass so a server
    // that never delivers the next range cannot spin the worker forever.
    constexpr auto kSeekEagainBudget = std::chrono::seconds(30);
    if (seekReadRetryStartMs_ == 0) seekReadRetryStartMs_ = GetTickCount64();
    while ((seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 || keyframeSeekPending_) &&
        !terminate_ && !closeRequested_.load(std::memory_order_acquire)) {
        // A newer fast-forward/rewind target makes the current reference-chain
        // rebuild useless. Return without clearing seekTarget100ns_: RunSeekPump
        // immediately installs the newest target (and DoSeek flushes the old
        // queue/packets), so the intermediate frames are deliberately abandoned.
        if (CoalescedSeekSuperseded()) {
            return;
        }
        if (std::chrono::steady_clock::now() >= batchDeadline) break;
        // A cache-backed seek leaves the input pump and the demuxer at the
        // cached tail. The paused decode path must drain that replay first,
        // otherwise it would read future packets while reporting a target
        // position it never decoded.
        int seekReadResult = 0;
        if (cachedSeekPacketIndex_ < cachedSeekPackets_.size()) {
            av_packet_unref(playbackPacket_);
            const auto& cached = cachedSeekPackets_[cachedSeekPacketIndex_++];
            if (cached == nullptr || av_packet_ref(playbackPacket_, cached.get()) < 0) {
                seekReadResult = AVERROR(ENOMEM);
            } else {
                seekReadResult = 0;
            }
            if (cachedSeekPacketIndex_ >= cachedSeekPackets_.size()) {
                cachedSeekPackets_.clear();
                cachedSeekPacketIndex_ = 0;
            }
        } else {
            if (!cachedSeekPackets_.empty()) {
                cachedSeekPackets_.clear();
                cachedSeekPacketIndex_ = 0;
            }
            // A cache replay leaves the live queue intact. When the cached
            // tail is exhausted, consume that queue instead of calling
            // av_read_frame directly (which would skip every packet the pump
            // has already read ahead).
            if (inputPump_ && !PopInputPumpPacket(playbackPacket_, seekReadResult)) {
                seekReadResult = av_read_frame(format_, playbackPacket_);
            } else if (!inputPump_) {
                seekReadResult = av_read_frame(format_, playbackPacket_);
            }
        }
        if (seekReadResult < 0) {
            if (seekReadResult == AVERROR(EAGAIN)) {
                // Short 206 ranges and transient socket states are not EOF.
                // Retry inside the same pass; a time-sliced caller will break
                // at its batch deadline and resume with the target intact.
                av_packet_unref(playbackPacket_);
                if (closeRequested_.load(std::memory_order_acquire) ||
                    terminate_.load(std::memory_order_acquire)) {
                    return;
                }
                if (GetTickCount64() - seekReadRetryStartMs_ >=
                    static_cast<ULONGLONG>(kSeekEagainBudget.count() * 1000)) {
                    Fail(FFFResult::FfmpegFailure,
                        "Network read did not make progress while seeking; the seek target is still pending.",
                        "seek");
                    return;
                }
                if (timeSliced && std::chrono::steady_clock::now() >= batchDeadline) break;
                Sleep(2);
                continue;
            }
            if (seekReadResult == AVERROR_EXIT) {
                // A newer seek/close cancelled this read. The command that
                // owns the new generation will re-arm the target.
                av_packet_unref(playbackPacket_);
                return;
            }
            if (networkInput_ && seekReadResult != AVERROR_EOF) {
                // A network timeout/EIO is not a successful landing. Reporting
                // it here prevents the old behavior of clearing the target and
                // emitting a seek completion for a frame that was never decoded.
                av_packet_unref(playbackPacket_);
                if (!closeRequested_.load(std::memory_order_acquire) &&
                    !terminate_.load(std::memory_order_acquire)) {
                    Fail(FFFResult::FfmpegFailure,
                        "Could not read media packets while seeking: " + FfmpegError(seekReadResult),
                        "seek");
                }
                return;
            }
            // Delayed B-frames may contain the target nearest EOF. Drain once,
            // then clear any still-unfulfilled seek so later playback does not
            // remain permanently on the seeking path.
            DecodePacket(videoDecoder_, nullptr, true, format_);
            if (seekTarget100ns_ >= 0 || seekTargetFrame_ >= 0 || keyframeSeekPending_) {
                seekTargetUnresolved_ = true;
                seekTarget100ns_ = -1;
                seekTargetFrame_ = -1;
                keyframeSeekPending_ = false;
                av1SeekKeyframeGate_ = false;
                cacheSeekActive_ = false;
                seekReadRetryStartMs_ = 0;
                rebuildingFrameIndex_ = false;
                rebuildPacketIndex_ = false;
                PublishSnapshot();
            }
            break;
        }
        TrackPacketBitRate(playbackPacket_, format_);
        if (CoalescedSeekSuperseded()) {
            av_packet_unref(playbackPacket_);
            return;
        }
        if (playbackPacket_->stream_index == videoStream_) {
            ++seekPacketsRead;
            if (seekSkipEnabled) {
                const auto packetTs = playbackPacket_->pts != AV_NOPTS_VALUE
                    ? playbackPacket_->pts : playbackPacket_->dts;
                const auto packetPosition = packetTs == AV_NOPTS_VALUE ? seekTarget100ns_
                    : StreamTimestampPosition100ns(format_, videoStream_, packetTs);
                // 补索引：被跳过的帧不上屏，也就不会走 PresentVideoFrame 的索引维护。
                // 只对 H.264/HEVC 的渐进流做——它们的「一个包 = 一帧」成立，索引才不会多算。
                // 外窗 SeekFrame 的重建臂还要用这个索引当绝对序号；跳过非参考帧后，
                // PresentVideoFrame 不能再用「已解出多少帧」来数目标。
                const auto* seekStream = format_->streams[videoStream_];
                std::int64_t packetOrdinal = -1;
                if (!rebuildingFrameIndex_ || rebuildPacketIndex) {
                    if (seekIndexKeyframePts_ == AV_NOPTS_VALUE &&
                        (playbackPacket_->flags & AV_PKT_FLAG_KEY) != 0)
                        seekIndexKeyframePts_ = packetTs;
                    if (seekStream != nullptr &&
                        seekStream->codecpar->field_order == AV_FIELD_PROGRESSIVE &&
                        seekIndexKeyframePts_ != AV_NOPTS_VALUE &&
                        packetTs != AV_NOPTS_VALUE && packetTs >= seekIndexKeyframePts_) {
                        IndexVideoPacketTimestamp(packetTs);
                        if (rebuildPacketIndex) {
                            auto indexed = std::lower_bound(framePtsIndex_.begin(),
                                framePtsIndex_.end(), packetTs);
                            if (indexed != framePtsIndex_.end() && *indexed == packetTs)
                                packetOrdinal = framePtsIndexBase_ +
                                    static_cast<std::int64_t>(
                                        std::distance(framePtsIndex_.begin(), indexed));
                        }
                    }
                }
                // 帧序号重建时用帧数余量，而不是 seekTarget100ns_ 的时间余量：
                // DoSeek(0, targetFrame) 的时间目标是 0，拿它比较会永远命中恢复全解。
                const bool nearTarget = rebuildPacketIndex && seekTargetFrame_ >= 0
                    ? (packetOrdinal < 0 ||
                        packetOrdinal + seekNearMarginFrames >= seekTargetFrame_)
                    : packetPosition + seekNearMargin100ns >= seekTarget100ns_;
                setSeekSkip(nearTarget ? AVDISCARD_DEFAULT : AVDISCARD_NONREF);
            }
            DecodePacket(videoDecoder_, playbackPacket_, true, format_);
            ++seekPacketsFed;
        }
        else if (auxStream_ >= 0 && playbackPacket_->stream_index == auxStream_) {
            // The direct seek pass is the only reader while the target is being
            // rebuilt. Feed the EL stream through the same packets, otherwise the
            // base decoder lands on the target while the auxiliary queue is still
            // empty; the normal pump then races the EL decoder ahead of the base
            // timeline and the pair can never meet. Keeping both decoders on the
            // same read position lets the bounded aux queue carry the target and
            // its preceding reorder frames into playback.
            DecodeAuxiliaryPacket(playbackPacket_);
        }
        av_packet_unref(playbackPacket_);
    }
    if (seekSkipEnabled) {
        // Restore the ladder's current rung; this is the normal-exit counterpart
        // of SeekSkipRestore above.
        RestoreSeekSkipRung();
        seekSkipRestore.active = false;
    }
    if (SeekProfileEnabled()) {
        std::fprintf(stderr,
            "[seek-profile] decode packetsRead=%llu packetsFed=%llu frames=%llu skip=%d\n",
            static_cast<unsigned long long>(seekPacketsRead),
            static_cast<unsigned long long>(seekPacketsFed),
            static_cast<unsigned long long>(seekDecodedFrames_ - seekDecodedFramesStart),
            seekSkipEnabled ? 1 : 0);
    }
    // The direct seek read is finished only when no target/keyframe flag remains.
    // A time-sliced batch or a superseded seek leaves the pump stopped so the
    // next direct pass cannot race it; ordinary playback restarts it here.
    if ((seekTarget100ns_ < 0 && seekTargetFrame_ < 0 && !keyframeSeekPending_) &&
        !terminate_.load(std::memory_order_acquire)) {
        (void)StartInputPump();
    }
}

void PlayerSession::DoSelectStream(const std::int32_t index, const bool video) noexcept {
    if (!format_ || index < 0 || index >= static_cast<std::int32_t>(format_->nb_streams) ||
        format_->streams[index]->codecpar->codec_type != (video ? AVMEDIA_TYPE_VIDEO : AVMEDIA_TYPE_AUDIO) ||
        (video && (format_->streams[index]->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0)) { ReportError(FFFResult::InvalidArgument, "The requested media stream is invalid.", "select-stream"); return; }
    const auto position = state_.load() == FFF3FPState::Playing
        ? ClockPosition() : snapshot_.position100ns;
    AVCodecContext* replacement = nullptr;
    const auto previousDecodeMode = snapshot_.decodeMode;
    // Same memory as the open path: a track whose hardware route was already refused
    // is opened on the CPU directly instead of asking the GPU again. The still-JPEG
    // CPU policy from the open path applies here too -- switching streams must not
    // re-open a hardware session the policy already decided against.
    const bool stillJpegCpuPolicy = video && staticImage_ && !StillJpegHardwareEnabled() &&
        IsJpegCodec(format_->streams[index]->codecpar->codec_id);
    const auto tryHardware = video && decodeMode_ == FFF3FPDecodeMode::D3D11 &&
        !HardwareRouteKnownUnsupported(format_->streams[index]) && !stillJpegCpuPolicy;
    const auto selectedCodec = FFFPlayer::Spatial::ClassifyCodec(
        format_->streams[index]->codecpar->codec_id);
    const bool licensedAudioSelected = !video &&
        selectedCodec.route == FFFPlayer::Spatial::CodecRoute::Licensed;
    if (licensedAudioSelected) {
        // Switching onto a licensed track is a module handoff, not an FFmpeg
        // decoder switch. Tear down the previous owner first, then let the host
        // open the new stream against the live endpoint. When the module route is
        // unusable the FFmpeg basic path takes the carrier; the track is locked
        // only when both routes fail.
        if (audioDecoder_) FreeDecoderContext(&audioDecoder_);
        ReleaseIamfDecoder();
        // Stop the burst lane before the module host is released: the PT table
        // and the spatial-input host may be the same module, and module reset
        // must not run after its DLL has been unloaded.
        ReleasePassthroughTrack();
        ReleaseLicensedSpatialDecoder();
        audioDecoder_ = nullptr;
        audioStream_ = index;
        TryAudioHeadroomBorrow();
        audioTargetBuffer100ns_ = performance_.AudioInitial100ns();
        seenAudioUnderruns_ = 0;
        seenAudioJitterFrames_ = 0;
        seenAudioDiscontinuities_ = 0;
        seenAudioInsertedSilence_ = 0;
        seenAudioDroppedOverlap_ = 0;
        bool rendererReady = true;
        if (audioRenderer_ && audioRenderer_->BitstreamActive()) {
            // Burst-only renderer cannot accept a module's PCM. Rebuild the
            // PCM object at the same endpoint before opening the new stream.
            audioRenderer_.reset();
            std::string rendererError;
            rendererReady = RecreateAudioRenderer(audioEndpointId_, audioExclusive_,
                snapshot_.state != FFF3FPState::Playing, rendererError) == FFFResult::Success;
        }
        if (!rendererReady) {
            audioStream_ = -1;
            ClearAudioNeedsModule();
        } else if (ShouldPreferPassthroughForCurrentTrack()) {
            licensedSpatialPending_ = false;
            ClearAudioNeedsModule();
            ArmPassthroughForTrack(format_->streams[audioStream_]);
        } else if (audioRenderer_ != nullptr) {
            // The module route and the FFmpeg basic path are both attempted here;
            // a failure means neither could take the carrier.
            if (!TryOpenLicensedSpatialAudioDecoder()) {
                const auto failedReason = snapshot_.audioModuleReason == 0
                    ? FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_OPEN_FAILED
                    : static_cast<FFF3FPAudioModuleReason>(snapshot_.audioModuleReason);
                BlockLicensedAudioTrack(failedReason,
                    "The authorized spatial module and the FFmpeg basic path both failed on this track.");
            }
        } else {
            // Exclusive mode released the renderer while paused. Wait for the
            // real endpoint negotiation before pinning the module's target, but
            // module presence/authorization is endpoint-independent: probe now,
            // and fall back to the FFmpeg basic path when the probe fails.
            std::string moduleError;
            auto moduleReason = FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE;
            if (!EnsureLicensedSpatialModule(static_cast<std::int32_t>(
                    format_->streams[audioStream_]->codecpar->codec_id), false,
                    moduleError, moduleReason)) {
                std::string nativeError;
                if (!TryOpenNativeLicensedDecode(nativeError, moduleReason)) {
                    BlockLicensedAudioTrack(moduleReason, moduleError.empty()
                        ? "The authorized spatial module is unavailable and FFmpeg cannot decode this carrier: " + nativeError
                        : moduleError + " FFmpeg could not decode this carrier either: " + nativeError);
                }
            } else {
                licensedSpatialPending_ = true;
            }
        }
        snapshot_.selectedAudioStream = audioStream_;
        internalAudioFailurePending_ = false;
        internalAudioFailureResult_ = FFFResult::Success;
        internalAudioDecodeErrorCount_ = 0;
    }
    auto result = licensedAudioSelected ? FFFResult::Success : tryHardware
        ? OpenHardwareVideoDecoder(format_, index, &replacement)
        : OpenDecoder(format_, index, video, &replacement, -1, nullptr, false);
    if (result != FFFResult::Success && video && decodeMode_ == FFF3FPDecodeMode::D3D11) {
        result = OpenDecoder(format_, index, true, &replacement, -1, nullptr, false);
        if (result == FFFResult::Success) snapshot_.decodeMode = FFF3FPDecodeMode::Cpu;
    } else if (result == FFFResult::Success && video) {
        snapshot_.decodeMode = tryHardware ? decodeMode_ : FFF3FPDecodeMode::Cpu;
    }
    if (result != FFFResult::Success) { ReportError(result, "Could not open the selected media stream.", "select-stream"); return; }
    if (video) {
        StopSoftwareVideoDecode();
        if (videoDecoder_) FreeDecoderContext(&videoDecoder_);
        videoDecoder_ = replacement; videoStream_ = index;
        // A track switch drops the old decoder's reference chain. A fresh hardware
        // context must start on a keyframe, not on the next packet in the old GOP.
        hardwareKeyframeGate_ = snapshot_.decodeMode == FFF3FPDecodeMode::Gpu;
        hardwareKeyframeGatePackets_ = 0;
        hardwarePacketErrorStreak_ = 0;
        hardwareDecoderRecoveryAttempts_ = 0;
        hardwarePacketErrorWindowStartMs_ = 0;
        // The auxiliary stream was chosen against the previous base stream, so
        // forget it; the host's next enabled request re-selects against this one.
        CloseAuxiliaryLayer();
        // Rebinding the video stream rebinds its stream-level side data too:
        // the previous track's records must never be answered for the new one.
        ClearStreamSideData();
        CacheStreamSideDataFromStream(format_->streams[index]);
        snapshot_.selectedVideoStream = index;
        videoRenderer_.ConfigureHdrStream(format_->streams[index]->codecpar);
        ApplyHdrState(snapshot_, videoRenderer_.StreamHdrState(), videoRenderer_.HdrState());
        framePtsIndex_.clear(); framePtsIndexBase_ = 0; rebuildingFrameIndex_ = false;
        seekIndexKeyframePts_ = AV_NOPTS_VALUE; rebuildPacketIndex_ = false;
        // The sidecar is keyed to the previous video stream's packet offsets.
        // Never let a preview after this switch read the old track's ranges.
        ResetKeyframeSidecar();
        cachedSeekPackets_.clear();
        cachedSeekPacketIndex_ = 0;
        cacheSeekActive_ = false;
    }
    else if (!licensedAudioSelected) {
        if (audioDecoder_) FreeDecoderContext(&audioDecoder_);
        ReleaseIamfDecoder();
        // Burst ownership ends before the module host is released; see the
        // licensed branch above for the shared-DLL lifetime rule.
        ReleasePassthroughTrack();
        ReleaseLicensedSpatialDecoder();
        audioDecoder_ = replacement; audioStream_ = index; snapshot_.selectedAudioStream = index;
        // docs/111 D-04: a track switch refills the queue from scratch, same shape as a
        // seek, so it borrows the same one-device-buffer headroom under the same cap.
        TryAudioHeadroomBorrow();
        // A new audio track is a new pool round, same as a new file.
        audioTargetBuffer100ns_ = performance_.AudioInitial100ns();
        seenAudioUnderruns_ = 0;
        seenAudioJitterFrames_ = 0;
        seenAudioDiscontinuities_ = 0;
        seenAudioInsertedSilence_ = 0;
        seenAudioDroppedOverlap_ = 0;
        // Re-evaluate the IAMF path for the newly selected track: switching onto an
        // IAMF stream must engage the reference decoder, and switching away from one
        // must release it. No fallback is needed here -- if IAMF cannot be opened we
        // have already opened the FFmpeg decoder above.
        if (TryOpenIamfAudioDecoder()) {
            FreeDecoderContext(&audioDecoder_);
        } else {
            ArmPassthroughForTrack(format_->streams[index]);
        }
        ClearAudioNeedsModule();
        internalAudioFailurePending_ = false;
        internalAudioFailureResult_ = FFFResult::Success;
        internalAudioDecodeErrorCount_ = 0;
    }
    if (disc_ && !video) {
        disc_->SelectAudioStream(format_, index);
        if (audioRenderer_) { ResetTempo(position); audioRenderer_->Reset(position); }
        ClearPendingPackets();
    } else {
        const auto seekResult = DoSeek(position);
        if (seekResult != FFFResult::Success) {
            // DoSeek already reported the failure. Do not announce a completed
            // track switch over a timeline that was never rebuilt.
            RebuildMediaInfo();
            return;
        }
    }
    RebuildMediaInfo();
    if (video && snapshot_.decodeMode != previousDecodeMode) {
        // Same shape as every other route change: "type" names the subsystem and the
        // fallback flag tells a host that surfaces this event that the GPU route was
        // given up rather than chosen. A track the GPU cannot decode is exactly that,
        // and without the flag the host reports a graphics-device change the user
        // never experienced (and resets screen-capture routing for nothing).
        const auto fellBackToCpu = previousDecodeMode == FFF3FPDecodeMode::Gpu &&
            snapshot_.decodeMode == FFF3FPDecodeMode::Cpu;
        Emit(FFF3FPEvent::DeviceChanged,
            "{\"type\":\"video\",\"decodeMode\":" + std::to_string(static_cast<unsigned>(snapshot_.decodeMode)) +
            ",\"fallback\":" + (fellBackToCpu ? "true" : "false") +
            ",\"reason\":\"" + EscapeJson(fellBackToCpu
                ? "The selected video stream cannot be decoded on the GPU; playback is using CPU decoding."
                : "The selected video stream changed the active decoder.") + "\"}");
    }
    Emit(FFF3FPEvent::OperationCompleted, std::string("{\"operation\":\"select-") + (video ? "video" : "audio") + "\",\"stream\":" + std::to_string(index) + "}");
}

void PlayerSession::DoLoadExternalAudio(std::string path, const std::int32_t requestedIndex, const std::int64_t offset) noexcept {
    AVFormatContext* replacementFormat = nullptr;
    std::unique_ptr<SharedFileInput> replacementIo;
    std::string openError;
    const auto openResult = OpenFormat(path, &replacementFormat, replacementIo, openError);
    if (openResult != FFFResult::Success) { ReportError(openResult, std::move(openError), "external-audio"); return; }
    auto index = requestedIndex;
    if (index < 0) index = av_find_best_stream(replacementFormat, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    AVCodecContext* replacementDecoder = nullptr;
    const auto result = OpenDecoder(replacementFormat, index, false, &replacementDecoder);
    if (result != FFFResult::Success) { CloseFormat(&replacementFormat, replacementIo); ReportError(result, "Could not open the external audio stream.", "external-audio"); return; }
    // Capture before recreating a renderer: when output was unavailable, the new
    // endpoint starts from its own clock and must not replace the media position.
    const auto position = state_.load() == FFF3FPState::Playing
        ? ClockPosition() : snapshot_.position100ns;
    if (!audioRenderer_ && (!audioExclusive_ || snapshot_.state == FFF3FPState::Playing)) {
        std::string audioError;
        const auto audioResult = RecreateAudioRenderer(audioEndpointId_, audioExclusive_,
            snapshot_.state != FFF3FPState::Playing, audioError);
        if (audioResult != FFFResult::Success) {
            FreeDecoderContext(&replacementDecoder);
            CloseFormat(&replacementFormat, replacementIo);
            ReportError(audioResult, std::move(audioError), "external-audio");
            return;
        }
    }
    // Neither replacing the format nor changing its offset may change the
    // position from which the replacement track starts. The audio-only snapshot
    // may be stale even though the endpoint clock has kept advancing.
    if (externalAudioDecoder_) FreeDecoderContext(&externalAudioDecoder_); CloseFormat(&externalFormat_, externalFormatIo_);
    externalFormat_ = replacementFormat; externalAudioDecoder_ = replacementDecoder; externalAudioStream_ = index;
    externalFormatIo_ = std::move(replacementIo);
    externalAudioOffset100ns_ = offset; externalAudioPath_ = std::move(path);
    snapshot_.isExternalAudio = 1; snapshot_.externalAudioOffset100ns = offset; DoSeek(position);
    ApplyAudioPlaybackPause(snapshot_.state == FFF3FPState::Playing);
    Emit(FFF3FPEvent::OperationCompleted, "{\"operation\":\"load-external-audio\",\"stream\":" + std::to_string(index) + "}");
}

void PlayerSession::DoClose(const FFF3FPState finalState, const bool preserveVideoOutput,
    const bool keepStillImage) noexcept {
    // docs/108 M-11: detach first, so nothing keeps holding granted bytes after the
    // session is gone and the audio cap returns to "unlimited".
    DetachMemoryBudgetLedger();
    if (hardwareQueueClaimBytes_ != 0) {
        std::uint64_t granted = 0;
        ResizeHardwareQueueClaim(hardwareQueueClaimBytes_, 0, granted);
        hardwareQueueClaimBytes_ = 0;
    }
    StopInputPump();
    cachedSeekPackets_.clear();
    cachedSeekPacketIndex_ = 0;
    cacheSeekActive_ = false;
    demuxerNeedsResync_ = false;
    ResetTempo(0);
    audioFailures_ = 0;
    growingInput_ = false;
    inputReadBlocked_ = false;
    inputCachePaused_ = false;
    inputStarvedSinceMs_ = 0;
    decodedSurfaceFormat_ = -1;
    decodedSurfaceDecoder_ = nullptr;
    surfaceFormatRefreshPending_ = false;
    snapshot_.corruptPackets = snapshot_.timestampAnomalies = snapshot_.slowReads = 0;
    snapshot_.readErrors = snapshot_.decodeErrors = snapshot_.incompleteReads = 0;
    snapshot_.availableDuration100ns = 0;
    snapshot_.durationKnown = snapshot_.waitingForInput = 0;
    lastPacketDts_.clear();
    videoSkipRung_ = 0;
    appliedSkipRung_ = 0;
    videoSkipReason_ = 0;
    snapshot_.decodeSkipRung = 0;
    snapshot_.decodeSkipReason = 0;
    appliedSkipDecoder_ = nullptr;
    skipWindowStart100ns_ = 0;
    skipDeficitWindows_ = 0;
    StopSoftwareVideoDecode();
    placement_.Release();
    if (audioRenderer_) { audioRenderer_->Stop(); audioRenderer_.reset(); }
    // 后台 moof 扫描收敛（R5.2）：扫描线程持有独立的旁路 IO，不与 demux 句柄共享，
    // 先 StopAndJoin 再 reset，避免 close 期间后台还在读文件。StopAndJoin 幂等；
    // 扫描器不依赖 worker 存活，此处在 worker 线程内执行是安全的。
    if (fragmentScanner_) fragmentScanner_->StopAndJoin();
    fragmentScanner_.reset();
    // SetTimedTextLayer is intentionally callable outside the session command
    // queue. Gate renderer teardown with its content lock so a final timer tick
    // cannot restart the presenter while this close is joining it.
    std::unique_lock contentLock(timedTextContentMutex_);
    if (preserveVideoOutput) {
        if (keepStillImage) {
            // Still-image transition: keep the cached textures, the view state and
            // the presenter thread exactly as they are, so the previous picture
            // stays on screen until DoOpen decodes and renders the next one. The
            // per-media renderer state is overwritten by the new image's
            // EnsurePipeline/settings; OpenFormat failure simply leaves the old
            // picture up (better than a black frame plus an error box).
        } else {
            videoRenderer_.ResetMedia();
        }
    } else {
        videoRenderer_.Close(true);
    }
    if (externalAudioDecoder_) FreeDecoderContext(&externalAudioDecoder_); CloseFormat(&externalFormat_, externalFormatIo_);
    CloseAuxiliaryLayer();
    if (videoDecoder_) FreeDecoderContext(&videoDecoder_);
    videoDecoderReleasedForPause_ = false;
    // Drop the worker-side tap view before the decoder/frame it feeds: the
    // shared_ptr in asrTap_ may outlive this close (a host read can still hold
    // its own reference), but nothing may Produce into it from here on.
    if (asrAheadWorker_)
        asrAheadWorker_->Update(nullptr, nullptr, -1, snapshot_.timelineGeneration, 0, 0);
    asrTapWorker_.reset();
    if (audioDecoder_) FreeDecoderContext(&audioDecoder_);
    ReleaseIamfDecoder();
    // The track (and its passthrough ownership) ends with the media. Stop the
    // burst lane before releasing the module host it may share a DLL with.
    ReleasePassthroughTrack();
    ReleaseLicensedSpatialDecoder();
    if (coverArtFrame_) av_frame_free(&coverArtFrame_);
    ReleasePrimariesCarrierFilter();
    // keepStillImage defers the release: PresentVideoFrame's unref/ref overwrites
    // the reference when the next still image is retained, and the video path
    // frees it right after staticImage_ turns false.
    if (stillImageFrame_ && !keepStillImage) av_frame_free(&stillImageFrame_);
    if (videoDecodeFrame_) av_frame_free(&videoDecodeFrame_);
    if (videoTransferFrame_) av_frame_free(&videoTransferFrame_);
    if (audioDecodeFrame_) av_frame_free(&audioDecodeFrame_);
    if (externalAudioDecodeFrame_) av_frame_free(&externalAudioDecodeFrame_);
    if (playbackPacket_) av_packet_free(&playbackPacket_);
    if (stillImagePacket_) av_packet_free(&stillImagePacket_);
    if (externalAudioPacket_) av_packet_free(&externalAudioPacket_);
    // The tile packets belong to the format being closed, so they go with it.
    ResetTileGrid();
    ClearVideoQueue();
    for (auto*& frame : videoFramePool_) av_frame_free(&frame);
    videoFramePool_.clear();
    // Publish "closed" before releasing, so no new caller-thread entry can
    // observe the flag after the object is gone.
    if (disc_) { discOpened_.store(false, std::memory_order_release); disc_->CloseDemux(&format_); disc_.reset(); }
    else CloseFormat(&format_, formatIo_);
    // FFmpeg normally calls io_close2 for every child it opened. This is the
    // safety net for an aborted probe or a demuxer error path that skipped it.
    SharedFileInput::CloseAllNestedIo(this);
    rawStill_.reset();
    discPositionOffset_ = 0; discGraphicsSequence_ = 0; discDrained_ = false;
    discInvalidPackets_ = 0;
    videoRenderer_.SetDiscAspect(0);
    { std::lock_guard lock(snapshotMutex_); discStatus_ = "{}"; }
    videoStream_ = audioStream_ = coverArtStream_ = externalAudioStream_ = -1; externalAudioPath_.clear(); framePtsIndex_.clear(); framePtsIndexBase_ = 0; rebuildingFrameIndex_ = false;
    seekIndexKeyframePts_ = AV_NOPTS_VALUE; rebuildPacketIndex_ = false;
    // The bound video stream is gone; its stream-level side data must not
    // outlive it in the cache.
    ClearStreamSideData();
    timedTextContentCache_.clear();
    externalAudioOffset100ns_ = 0; seekTarget100ns_ = seekTargetFrame_ = -1;
    keyframeSeekPending_ = false; lastVideoFrameDuration100ns_ = 0; ResetCadenceSpread();
    // The session is losing its media identity: with the content period zeroed the
    // ceiling must go panel-only too, or Stop/Close followed by nothing would keep
    // the previous file's bound, and the same-HWND re-open path below DoOpen would
    // show it during the new media's first frames. DoClose never runs through
    // RebuildMediaInfo, so this is the anti-leak site for every close path.
    videoRenderer_.SetMediaFrameRateCeilingHz(0.0);
    nextUntimedVideoPosition100ns_ = 0; draining_ = false;
    demuxEnded_ = audioDecoderDrained_ = externalAudioDrained_ = audioClockFinished_ = false;
    staticImage_ = false;
    animatedImage_ = false;
    fragmentedMp4_ = false;
    gainmapInfo_ = GainMapProbeResult{};
    gainMapEnabled_ = true;
    gainMapBaseFallbackNoted_ = false;
    sessionWrapLoop_ = false; sessionWrapFailures_ = 0;
    { std::lock_guard lock(snapshotMutex_); hasPublishedImageInfo_ = false; hasPublishedRawInfo_ = false; publishedRawInfo_ = {}; hasPublishedIcc_ = false; publishedIccProfile_.clear(); publishedIccJson_.clear(); lastIccStatus_.clear(); }
    audioBlockedUntilVideoFrame_ = false;
    playbackPreroll_ = false;
    audioUnblockVideoGeneration_ = 0;
    audioResumePendingAfterVideoFrame_ = false;
    hardwareFallbackPending_ = false;
    pendingHardwareFallbackReason_.clear();
    hardwareKeyframeGate_ = false;
    hardwareKeyframeGatePackets_ = 0;
    av1SeekKeyframeGate_ = false;
    av1SeekKeyframeGatePackets_ = 0;
    hardwarePacketErrorStreak_ = 0;
    hardwareDecoderRecoveryAttempts_ = 0;
    hardwarePacketErrorWindowStartMs_ = 0;
    inSeekDecode_ = false;
    internalAudioFailurePending_ = false;
    internalAudioFailureResult_ = FFFResult::Success;
    internalAudioDecodeErrorCount_ = 0;
    placementGoodWindows_ = 0;
    ladderWindowDecoded_ = 0;
    ladderWindowPresented_ = 0;
    ladderWindowStart100ns_ = 0;
    ladderSettlingUntil100ns_ = 0;
    pumpIterations_ = pumpSaturatedIterations_ = 0;
    pumpQueueBoundIterations_ = pumpStarvedIterations_ = 0;
    ladderWindowUpload100ns_ = ladderWindowConvert100ns_ = ladderWindowDropped_ = 0;
    clearedVideoFrames_ = 0;
    // The load ladder and the pool rung are per-media state: carrying them across a
    // close hands the next file the previous file's worst case (a VFR-misjudged
    // climb would follow the session). Reset both so every media re-derives its
    // opening rung and starts the thread ladder from its floor.
    decoderThreads_ = 0;
    softwarePoolRung_ = 0;
    softwarePoolHealthyWindows_ = 0;
    poolSettlingUntil100ns_ = 0;
    // The pacer is per-media state as well, and its floor lives in the renderer: a
    // close must clear it there or the next session would inherit the cadence.
    if (paceEngaged_) ReleasePresentationPace("close");
    paceStreakClock100ns_ = 0;
    paceStreakLag100ns_ = 0;
    ResetPaceWindow();
    ResetBitRateTracking();
    {
        std::lock_guard lock(mutex_); snapshot_.state = finalState; snapshot_.position100ns = 0; snapshot_.duration100ns = 0;
        demuxedExtent100ns_ = 0;   // F-A refill accumulator is per-media state (C-DURATION-REFILL@1 §4).
        snapshot_.frameIndex = -1; snapshot_.selectedVideoStream = -1; snapshot_.selectedAudioStream = -1;
        // The licensed-audio gate is per-media state. A new file must not inherit
        // the previous track's NeedsModule badge, and a later module install has
        // to be able to clear it on the next open.
        snapshot_.audioNeedsModule = 0;
        snapshot_.audioModuleReason = static_cast<std::uint32_t>(
            FFF3FPAudioModuleReason::FFF3FP_AUDIO_MODULE_NONE);
        audioModuleNoticeEmitted_ = false;
        licensedModuleCodecId_ = 0;
        snapshot_.videoWidth = snapshot_.videoHeight = 0; snapshot_.isHdrSource = 0;
        snapshot_.isExternalAudio = 0; snapshot_.externalAudioOffset100ns = 0;
        snapshot_.decodedVideoFrames = snapshot_.presentedVideoFrames = snapshot_.droppedVideoFrames = 0;
        displayRateDiscardedFrames_.store(0, std::memory_order_relaxed);
        pipelineLateDiscardedFrames_.store(0, std::memory_order_relaxed);
        snapshot_.decodedAudioFrames = snapshot_.audioUnderruns = 0;
        snapshot_.audioPosition100ns = snapshot_.bufferedAudio100ns = 0;
        snapshot_.audioTimestampJitterFrames = snapshot_.audioDiscontinuities = 0;
        snapshot_.audioInsertedSilenceFrames = snapshot_.audioDroppedOverlapFrames = 0;
        // The seam's bed owner is per-media state like every counter around it: a new
        // media starts with nobody rendering its bed, whether or not a plug is still
        // installed (it is a session-level preference and survives Close/Open, like
        // audioDelay100ns; the next media's first frame re-decides the route).
        snapshot_.audioBinaural = 0;
        snapshot_.coalescedVideoFrames = snapshot_.audioRejectedFrames = 0;
        snapshot_.swapChainPresents = snapshot_.presentWait100ns = 0;
        snapshot_.deviceLockWait100ns = snapshot_.hardwareTransfer100ns = 0;
        snapshot_.softwareConvert100ns = 0;
    snapshot_.videoUpload100ns = 0;
    snapshot_.uploadMapWait100ns = snapshot_.uploadCopy100ns = 0;
    snapshot_.downscaleResample100ns = snapshot_.scalePassCount = 0;
    snapshot_.uploadCount = snapshot_.uploadCopyBytes = 0;
    snapshot_.uploadPath = 0;
        snapshot_.videoBitRate = snapshot_.audioBitRate = 0;
        snapshot_.queuedVideoFrames = 0; snapshot_.sourcePeakNits = 0;
        ApplyHdrState(snapshot_, {}, {});
        // During same-HWND media replacement the flip chain is intentionally
        // retained. Keep reporting its real mode while Opening; the next source
        // commits SDR only after ForceSdrOutputForSdrSource has reconfigured DXGI.
        snapshot_.actualColorMode = preserveVideoOutput
            ? videoRenderer_.ActualColorMode() : FFF3FPColorMode::MapToSdr;
        mediaInfoJson_.clear();
    }
    // The renderer released its swap chain and views, and every decoder/frame
    // reference is gone by this point. Only now is the idle D3D11 device safe to
    // hand to another PlayerSession; deferring the pool return past
    // avcodec_free_context avoids the old decoder releasing hw frames against a
    // device that a new session may already be using.
    if (!preserveVideoOutput) videoRenderer_.ReturnIdleDevice();
    state_.store(finalState);
    progressWatchdog_.OnCancel(NowMs());
    PublishSnapshot();
    if (finalState != FFF3FPState::Opening) routeLease_.Release();
    if (finalState == FFF3FPState::Closed || finalState == FFF3FPState::Idle) {
        Emit(FFF3FPEvent::StateChanged, "{\"state\":" +
            std::to_string(static_cast<unsigned>(finalState)) +
            (finalState == FFF3FPState::Idle ? ",\"operation\":\"stop\"}" : "}"));
    }
}

// Produces the per-media frame-rate ceiling, in Hz, that bounds the renderer's flip
// rate (FrameRateBoundHz = min(declared panel rate, this)). It is computed once when
// a media is opened / switched and pushed from RebuildMediaInfo, instead of being
// re-derived from every presented frame's duration.
//
// Why r_frame_rate, and why its looseness is safe here:
//   - r_frame_rate is NOT "the maximum frame rate recorded in the file". Measured on
//     this machine: the same content (a 25 fps segment plus a 60 fps segment) reports
//     25/1 or 60/1 depending only on the order the two segments were muxed, and a
//     24+30 file reports 120/1 while its real peak is 30. The field's own header note
//     (.deps/native/ffmpeg/include/libavformat/avformat.h) calls it a "Real base
//     framerate ... least common multiple ... just a guess".
//   - avg_frame_rate is the whole-file average and cannot see VFR at all (a real VFR
//     .ts reports avg == r == 20/1), so it is only a fallback for files whose
//     r_frame_rate is absent.
//   - What the error direction really is, and what the session does about it: for
//     container-indexed formats r_frame_rate is derived from every sample timestamp,
//     so it sits at or above the peak (a 24+30 file reports 120/1; bare Annex-B reports
//     40/1 while its rate is 20). For MPEG-TS the demuxer has no index and samples the
//     stream head, so the field can sit **below** a later fast segment - measured on
//     12b_vfr_20then40.ts: r_frame_rate = 20/1 and av_guess = 20/1 while the back half
//     really is 40 fps. That is why this value is only the initial ceiling and
//     PresentVideoFrame raises it (never lowers it) as faster per-frame evidence
//     arrives; a media switch replaces the whole thing via DoClose/RebuildMediaInfo.
//   - Being loose costs nothing here: the presenter flips on new content, so a wide
//     ceiling just leaves the panel half binding. Hence no full-file scan for the exact
//     peak, and the per-frame period keeps feeding the discard buckets and hold bands
//     separately.
//   - 0 = no usable bound (no stream, no valid rate field): the renderer keeps the
//     declared-panel half only.
double PlayerSession::MediaFrameRateCeilingHz(const AVStream* stream) const noexcept {
    if (stream != nullptr && stream->r_frame_rate.num > 0 && stream->r_frame_rate.den > 0)
        return static_cast<double>(stream->r_frame_rate.num) /
            static_cast<double>(stream->r_frame_rate.den);
    if (stream != nullptr && stream->avg_frame_rate.num > 0 && stream->avg_frame_rate.den > 0)
        return static_cast<double>(stream->avg_frame_rate.num) /
            static_cast<double>(stream->avg_frame_rate.den);
    return 0.0;
}

namespace {

// Media-info colour resolution.
//
// RebuildMediaInfo used to publish only the container's colour tags (with a
// decoder-context fallback). When a source legally omits them the host received
// "unknown" and dropped the colour items entirely, even though the render path
// was already decoding that frame with concrete values. The resolver below
// reports the values the render path actually applies, with the evidence each
// one came from, so an information surface can show "BT.709 (inferred)" instead
// of a gap. It mirrors VideoRenderer::ResolveDecodeTransfer / ResolveSourceGamut /
// ToSwsColorSpace / IsFullRange rather than inventing a second colour policy.
enum class MediaColorSource : std::uint8_t {
    Unspecified = 0,
    Container,
    Bitstream,
    Frame,
    Inferred,
};

const char* MediaColorSourceName(const MediaColorSource source) noexcept {
    switch (source) {
    case MediaColorSource::Container: return "container";
    case MediaColorSource::Bitstream: return "bitstream";
    case MediaColorSource::Frame: return "frame";
    case MediaColorSource::Inferred: return "inferred";
    default: return "";
    }
}

struct MediaColorField {
    std::int32_t value = 0;
    MediaColorSource source = MediaColorSource::Unspecified;
    // KF/L6-P1-04: a declared tag that the renderer's CICP gate does not support
    // (BT470M/Film/SMPTE428/etc.) is not reported as frame/bitstream evidence;
    // it is dropped to the next leg (or to inference) and flagged here so the
    // diagnostics can show "declared but ignored" instead of silently lying.
    bool ignored = false;
};

struct MediaColorResolution {
    MediaColorField primaries{};
    MediaColorField transfer{};
    MediaColorField space{};
    MediaColorField range{};
};

enum class MediaColorKind : std::uint8_t { Primaries, Transfer, Space, Range };

bool IsSpecifiedColor(const MediaColorKind kind, const std::int32_t value) noexcept {
    switch (kind) {
    case MediaColorKind::Primaries:
        return value != AVCOL_PRI_UNSPECIFIED && value != AVCOL_PRI_RESERVED0 &&
            value != AVCOL_PRI_RESERVED;
    case MediaColorKind::Transfer:
        return value != AVCOL_TRC_UNSPECIFIED && value != AVCOL_TRC_RESERVED0 &&
            value != AVCOL_TRC_RESERVED;
    case MediaColorKind::Space:
        return value != AVCOL_SPC_UNSPECIFIED && value != AVCOL_SPC_RESERVED;
    case MediaColorKind::Range:
        return value == AVCOL_RANGE_MPEG || value == AVCOL_RANGE_JPEG;
    }
    return false;
}

// Renderer CICP support gate. The whitelist itself lives in
// 3FP/Render/CicpSupport.h (single source of truth with VideoRenderer.cpp);
// the lambda inside PickDeclaredColor dispatches MediaColorKind to the right
// Cicp*Supported function. A declared tag the renderer ignores must not be
// reported here as "frame-identified", or the host advertises a transfer/gamut
// the shader never actually uses.

// Mirror VideoRenderer::ResolveDecodeTransfer (VideoRenderer.cpp:7415-7417):
// these are the trc values the renderer classifies as display-referred SDR.
// On an HDR stream such a frame tag is treated as a remux contradiction and the
// stream-class encoding (PQ/HLG) wins; any other frame-declared trc (PQ, HLG,
// Linear, ...) is trusted as-is. The set is derived from the renderer's
// internal-code mapping (0=BT709/SMPTE170M/BT2020_10/BT2020_12, 4=sRGB,
// 5=Gamma2.2, 6=Gamma2.8, 8=SMPTE240M) rather than re-derived from a policy.
bool IsDisplayReferredSdrTransfer(const std::int32_t value) noexcept {
    switch (value) {
    case AVCOL_TRC_BT709:
    case AVCOL_TRC_SMPTE170M:
    case AVCOL_TRC_BT2020_10:
    case AVCOL_TRC_BT2020_12:
    case AVCOL_TRC_GAMMA22:
    case AVCOL_TRC_GAMMA28:
    case AVCOL_TRC_SMPTE240M:
    case AVCOL_TRC_IEC61966_2_1:
        return true;
    default:
        return false;
    }
}

// Evidence order follows the render path: the frame is what the shader reads,
// the decoder context is what the bitstream's VUI/SPS declared, the container
// tag is last. A missing tag is not evidence; it falls through to the next leg.
//
// Two extra rules keep the reported tags honest:
//  * A declared value the renderer's CICP gate does not support is NOT trusted
//    as evidence (L6-P1-04): it falls through to the next leg (or to inference)
//    and `ignored` is set on whatever leg wins, so diagnostics can show
//    "declared BT470M, ignored" instead of advertising a gamut the shader
//    falls back out of.
//  * The decoder-context value is FFmpeg's copy of the container codecpar
//    unless the bitstream VUI actually overrode it (L6-P2-01). When decoder and
//    container agree, the decoder leg is an echo, not independent bitstream
//    evidence, and is labelled Container rather than Bitstream.
MediaColorField PickDeclaredColor(const MediaColorKind kind,
    const AVCodecParameters* parameters, const AVCodecContext* decoder,
    const bool decoderAvailable, const HdrSourceColor& frame,
    const bool frameAvailable) noexcept {
    // Dispatcher to the shared Cicp*Supported whitelist in Render/CicpSupport.h.
    // Range has no renderer whitelist (IsFullRange treats anything that is not
    // explicitly JPEG as limited range), so a declared range is always honoured.
    // For Space, RGB (0) is also accepted: the renderer's matrix gate only fires
    // on YUV frames (sourceYuv && !CicpMatrixSupported), so an RGB frame's
    // colorspace tag is never rejected -- advertising it as frame-declared is
    // honest and matches the pre-F2 behaviour. The genuinely unsupported YUV
    // matrices (RESERVED=3, SMPTE2085=11, CHROMA_DERIVED_*, ICTCP, IPT_C2,
    // YCGCO_RE/RO) are now correctly marked ignored instead of being advertised.
    const auto rendererSupports = [kind](const std::int32_t value) noexcept -> bool {
        switch (kind) {
        case MediaColorKind::Primaries: return fff::render::CicpPrimariesSupported(value);
        case MediaColorKind::Transfer:  return fff::render::CicpTransferSupported(value);
        case MediaColorKind::Space:
            return value == AVCOL_SPC_RGB || fff::render::CicpMatrixSupported(value);
        case MediaColorKind::Range:     return true;
        }
        return true;
    };
    bool ignored = false;
    const auto* frameValue = [&]() -> const std::int32_t* {
        if (!frameAvailable || !frame.observed) return nullptr;
        switch (kind) {
        case MediaColorKind::Primaries: return &frame.primaries;
        case MediaColorKind::Transfer: return &frame.transfer;
        case MediaColorKind::Space: return &frame.space;
        case MediaColorKind::Range: return &frame.range;
        }
        return nullptr;
    }();
    if (frameValue != nullptr && IsSpecifiedColor(kind, *frameValue)) {
        if (rendererSupports(*frameValue))
            return {*frameValue, MediaColorSource::Frame, false};
        ignored = true;
    }
    const auto decoderValue = [&]() -> std::int32_t {
        if (!decoderAvailable || decoder == nullptr) return 0;
        switch (kind) {
        case MediaColorKind::Primaries: return decoder->color_primaries;
        case MediaColorKind::Transfer: return decoder->color_trc;
        case MediaColorKind::Space: return decoder->colorspace;
        case MediaColorKind::Range: return decoder->color_range;
        }
        return 0;
    }();
    const auto containerValue = [&]() -> std::int32_t {
        switch (kind) {
        case MediaColorKind::Primaries: return parameters->color_primaries;
        case MediaColorKind::Transfer: return parameters->color_trc;
        case MediaColorKind::Space: return parameters->color_space;
        case MediaColorKind::Range: return parameters->color_range;
        }
        return 0;
    }();
    const bool containerSpecified = IsSpecifiedColor(kind, containerValue);
    if (decoderAvailable && decoder != nullptr && IsSpecifiedColor(kind, decoderValue)) {
        if (rendererSupports(decoderValue)) {
            // Decoder value that merely echoes the container tag is not
            // independent VUI/SPS evidence: label it container.
            const auto src = containerSpecified && decoderValue == containerValue
                ? MediaColorSource::Container : MediaColorSource::Bitstream;
            return {decoderValue, src, ignored};
        }
        ignored = true;
    }
    if (containerSpecified) {
        if (rendererSupports(containerValue))
            return {containerValue, MediaColorSource::Container, ignored};
        ignored = true;
    }
    return {0, MediaColorSource::Unspecified, ignored};
}

bool IsBt2020Space(const std::int32_t value) noexcept {
    return value == AVCOL_SPC_BT2020_NCL || value == AVCOL_SPC_BT2020_CL;
}

bool IsJpegFullRangeFormat(const AVPixelFormat format) noexcept {
    switch (format) {
    case AV_PIX_FMT_YUVJ420P:
    case AV_PIX_FMT_YUVJ422P:
    case AV_PIX_FMT_YUVJ444P:
    case AV_PIX_FMT_YUVJ440P:
    case AV_PIX_FMT_YUVJ411P:
        return true;
    default:
        return false;
    }
}

bool IsRgbPixelFormat(const AVPixelFormat format) noexcept {
    const auto* descriptor = av_pix_fmt_desc_get(format);
    return descriptor != nullptr && (descriptor->flags & AV_PIX_FMT_FLAG_RGB) != 0;
}

MediaColorResolution ResolveAppliedMediaColor(
    const AVCodecParameters* parameters, const AVCodecContext* decoder,
    const bool decoderAvailable, const HdrSourceColor& frame,
    const bool frameAvailable, const FFF3FPHdrFormat hdrFormat,
    const AVPixelFormat formatForDescription) noexcept {
    MediaColorResolution result;
    result.primaries = PickDeclaredColor(MediaColorKind::Primaries, parameters,
        decoder, decoderAvailable, frame, frameAvailable);
    result.transfer = PickDeclaredColor(MediaColorKind::Transfer, parameters,
        decoder, decoderAvailable, frame, frameAvailable);
    result.space = PickDeclaredColor(MediaColorKind::Space, parameters,
        decoder, decoderAvailable, frame, frameAvailable);
    result.range = PickDeclaredColor(MediaColorKind::Range, parameters,
        decoder, decoderAvailable, frame, frameAvailable);

    // HDR class in force. A stream-level SDR classification is promoted only when
    // evidence says so: dynamic HDR10+ side data, or a declared PQ/HLG transfer.
    // This is the same promotion ProcessFrame performs from frame color_trc.
    auto effectiveHdr = hdrFormat;
    if (effectiveHdr == FFF3FPHdrFormat::Sdr) {
        if (av_packet_side_data_get(parameters->coded_side_data,
            parameters->nb_coded_side_data, AV_PKT_DATA_DYNAMIC_HDR10_PLUS) != nullptr) {
            effectiveHdr = FFF3FPHdrFormat::Hdr10Plus;
        } else if (result.transfer.value == AVCOL_TRC_SMPTE2084) {
            effectiveHdr = FFF3FPHdrFormat::Hdr10;
        } else if (result.transfer.value == AVCOL_TRC_ARIB_STD_B67) {
            effectiveHdr = FFF3FPHdrFormat::Hlg;
        }
    }

    // Transfer: non-SDR sources decode through the fixed PQ/HLG shader paths,
    // exactly as ResolveDecodeTransfer selects (Vivid's baseline ends up on PQ
    // unless the frame declares otherwise). SDR decodes through the BT.709 path.
    //
    // L6-P1-03: mirror ResolveDecodeTransfer's contradiction rule exactly. The
    // frame's own trc wins UNLESS it is a display-referred SDR tag (BT.709 /
    // sRGB / gamma / SMPTE170M / SMPTE240M / BT.2020-tr) on an HDR stream --
    // the remux shape where a container overwrote the VUI with an SDR label and
    // PQ code values would otherwise be pushed through the 709 curve. PQ/HLG/
    // Linear declared by the frame are trusted as-is, so the host report and
    // the shader agree (previously the stream-class encoding unconditionally
    // overrode the frame, producing "host says PQ, shader runs HLG").
    if (effectiveHdr != FFF3FPHdrFormat::Sdr) {
        const auto appliedTransfer = effectiveHdr == FFF3FPHdrFormat::Hlg
            ? AVCOL_TRC_ARIB_STD_B67 : AVCOL_TRC_SMPTE2084;
        const bool frameDeclaresTransfer = result.transfer.source == MediaColorSource::Frame;
        const bool frameTagIsSdrContradiction = frameDeclaresTransfer &&
            IsDisplayReferredSdrTransfer(result.transfer.value);
        if (frameDeclaresTransfer && !frameTagIsSdrContradiction) {
            // Trust the frame: the shader uses the same frame value, so leave
            // the reported transfer and its Frame source untouched.
        } else if (result.transfer.value == appliedTransfer &&
                   result.transfer.source != MediaColorSource::Unspecified) {
            // Bitstream/container already declared the stream-class encoding;
            // keep its provenance.
        } else {
            // No usable frame tag, or a display-referred SDR contradiction on an
            // HDR stream: fall back to the stream-class encoding, exactly as
            // ResolveDecodeTransfer does.
            result.transfer = {appliedTransfer, MediaColorSource::Inferred,
                result.transfer.ignored};
        }
    } else if (result.transfer.source == MediaColorSource::Unspecified) {
        result.transfer = {AVCOL_TRC_BT709, MediaColorSource::Inferred,
            result.transfer.ignored};
    }

    // Primaries: declared wins; otherwise the gamut the renderer picks (BT.2020
    // for HDR or a BT.2020 matrix, BT.709 everywhere else). DCI/Display P3 can
    // only come from a declaration, never from an inference.
    if (result.primaries.source == MediaColorSource::Unspecified) {
        if (effectiveHdr != FFF3FPHdrFormat::Sdr || IsBt2020Space(result.space.value))
            result.primaries = {AVCOL_PRI_BT2020, MediaColorSource::Inferred,
                result.primaries.ignored};
        else
            result.primaries = {AVCOL_PRI_BT709, MediaColorSource::Inferred,
                result.primaries.ignored};
    }

    // Matrix: same rule as ToSwsColorSpace — HDR falls back to BT.2020 NCL,
    // SDR picks BT.709 at HD/UHD and BT.601 below 1280 columns.
    if (result.space.source == MediaColorSource::Unspecified) {
        if (effectiveHdr != FFF3FPHdrFormat::Sdr)
            result.space = {AVCOL_SPC_BT2020_NCL, MediaColorSource::Inferred,
                result.space.ignored};
        else if (parameters->width >= 1280)
            result.space = {AVCOL_SPC_BT709, MediaColorSource::Inferred,
                result.space.ignored};
        else
            result.space = {AVCOL_SPC_SMPTE170M, MediaColorSource::Inferred,
                result.space.ignored};
    }

    // Range: the renderer treats full-range YUV and RGB as JPEG range, everything
    // else as limited (IsFullRange). An omitted tag does not make the range unknown
    // to the shader; it has already committed to one of the two.
    if (result.range.source == MediaColorSource::Unspecified) {
        result.range = IsJpegFullRangeFormat(formatForDescription) ||
            IsRgbPixelFormat(formatForDescription)
            ? MediaColorField{AVCOL_RANGE_JPEG, MediaColorSource::Inferred,
                result.range.ignored}
            : MediaColorField{AVCOL_RANGE_MPEG, MediaColorSource::Inferred,
                result.range.ignored};
    }
    return result;
}

}  // namespace

void PlayerSession::RebuildMediaInfo() noexcept {
    std::lock_guard codecLock(softwareVideoCodecMutex_);
    if (!format_) return;
    // Publish the per-media frame-rate ceiling on every media-info rebuild. This runs
    // from every path that can change the media identity (open, select-stream, disc
    // title change) as well as the idempotent re-rebuilds (device recovery, hardware
    // fallback, first frame, end-of-file refresh); recomputing from the current
    // videoStream_ is correct in all of them. A media switch must never carry the
    // previous file's ceiling over - DoClose clears it separately for the paths that
    // tear the session down without reaching this function.
    const AVStream* ceilingStream = nullptr;
    if (videoStream_ >= 0 && videoStream_ < static_cast<std::int32_t>(format_->nb_streams))
        ceilingStream = format_->streams[videoStream_];
    // 发布的是"容器初值与已观测峰值里大的那个"：RebuildMediaInfo 也被 seek／设备恢复／
    // EOF 这些路径调用，那里必须只是重新发布同一份上限，不能把抬上去的观测值抹回容器值。
    videoRenderer_.SetMediaFrameRateCeilingHz(
        std::max(MediaFrameRateCeilingHz(ceilingStream), mediaObservedPeakHz_) * playbackRate_.load());
    std::ostringstream json;
    const auto formatName = format_->iformat && format_->iformat->name ? format_->iformat->name : "";
    const auto formatLongName = format_->iformat && format_->iformat->long_name ? format_->iformat->long_name : "";
    const auto* majorBrand = av_dict_get(format_->metadata, "major_brand", nullptr, 0);
    const auto* compatibleBrands = av_dict_get(format_->metadata, "compatible_brands", nullptr, 0);
    json << "{\"format\":\"" << EscapeJson(formatName)
        << "\",\"formatLongName\":\"" << EscapeJson(formatLongName)
        << "\",\"formatCodecId\":\"" << EscapeJson(majorBrand ? majorBrand->value : "")
        << "\",\"compatibleBrands\":\"" << EscapeJson(compatibleBrands ? compatibleBrands->value : "")
        << "\",\"duration100ns\":" << snapshot_.duration100ns
        << ",\"startTime100ns\":" << (format_->start_time == AV_NOPTS_VALUE ? 0 :
            av_rescale_q(format_->start_time, AV_TIME_BASE_Q, AVRational{1, static_cast<int>(TicksPerSecond)}))
        << ",\"bitRate\":" << std::max<std::int64_t>(0, format_->bit_rate)
        << ",\"fileSize\":" << std::max<std::int64_t>(0, format_->pb ? avio_size(format_->pb) : 0)
        << ",\"probeScore\":" << format_->probe_score
        << ",\"staticImage\":" << (staticImage_ ? "true" : "false")
        << ",\"hardwareDecodable\":" << (HardwareDecodableForCurrentStream() ? "true" : "false")
        << ",\"layeredStillImage\":" << (layeredStillImage_ ? "true" : "false")
        << ",\"layeredLayerCount\":" << layeredLayerCount_
        << ",\"layeredLsel\":" << (layeredLsel_ ? "true" : "false")
        << ",\"layeredLayerId\":" << layeredLayerId_
        << ",\"layeredOpIndex\":" << layeredOpIndex_
        << ",\"stillDisplayWidth\":" << stillDisplayWidth_
        << ",\"stillDisplayHeight\":" << stillDisplayHeight_
        << ",\"tileGrid\":" << (tileGrid_ ? "true" : "false")
        << ",\"tileGridWidth\":" << tileGridWidth_
        << ",\"tileGridHeight\":" << tileGridHeight_
        << ",\"tileGridTileCount\":" << tileGridTiles_.size()
        << ",\"gainmap\":{\"present\":" << (gainmapInfo_.present ? "true" : "false")
        << ",\"form\":\"" << EscapeJson(gainmapInfo_.form) << "\""
        << ",\"verdict\":\"" << EscapeJson(gainmapInfo_.verdict) << "\""
        << ",\"headroomLinear\":" << gainmapInfo_.headroomLinear
        << ",\"baseHdrHeadroomLog2\":" << gainmapInfo_.baseHdrHeadroomLog2
        << ",\"altHdrHeadroomLog2\":" << gainmapInfo_.altHdrHeadroomLog2
        << ",\"reason\":\"" << EscapeJson(gainmapInfo_.reason) << "\""
        << ",\"applyOk\":" << (gainmapInfo_.applyOk ? "true" : "false")
        << ",\"baseAvailable\":" << (!gainmapInfo_.baseRgba.empty() ? "true" : "false")
        << ",\"outW\":" << gainmapInfo_.outW
        << ",\"outH\":" << gainmapInfo_.outH
        << ",\"targetHeadroomLog2\":" << gainmapInfo_.targetHeadroomLog2
        << ",\"applyWeight\":" << gainmapInfo_.applyWeight
        << ",\"enabled\":" << (gainMapEnabled_ ? "true" : "false")
        << "}"
        << ",\"metadata\":";
    AppendDictionaryJson(json, format_->metadata);
    json << ",\"chapters\":[";
    for (unsigned index = 0; index < format_->nb_chapters; ++index) {
        if (index) json << ',';
        const auto* chapter = format_->chapters[index];
        const auto* title = av_dict_get(chapter->metadata, "title", nullptr, 0);
        const auto start100ns = av_rescale_q(chapter->start, chapter->time_base,
            AVRational{1, static_cast<int>(TicksPerSecond)}) - TimelineOrigin100ns(format_);
        json << "{\"startTime100ns\":" << std::max<std::int64_t>(0, start100ns)
            << ",\"title\":\"" << EscapeJson(title && title->value ? title->value : "") << "\"}";
    }
    json << ']';
    json << ",\"streams\":[";
    for (unsigned index = 0; index < format_->nb_streams; ++index) {
        if (index) json << ',';
        auto* stream = format_->streams[index];
        const auto* parameters = stream->codecpar;
        const auto* descriptor = avcodec_descriptor_get(parameters->codec_id);
        const auto frameRate = av_guess_frame_rate(format_, stream, nullptr);
        const auto nominalFrameRate = stream->r_frame_rate.num > 0 && stream->r_frame_rate.den > 0
            ? stream->r_frame_rate : frameRate;
        const auto sampleAspect = av_guess_sample_aspect_ratio(format_, stream, nullptr);
        const auto displayAspect = (sampleAspect.num > 0 && sampleAspect.den > 0)
            ? av_mul_q(AVRational{std::max(1, parameters->width), std::max(1, parameters->height)}, sampleAspect)
            : AVRational{std::max(1, parameters->width), std::max(1, parameters->height)};
        const auto streamBitRate = std::max<std::int64_t>(0, parameters->bit_rate);
        std::int64_t streamSize = 0;
        if (streamBitRate > 0 && stream->duration != AV_NOPTS_VALUE && stream->time_base.den != 0) {
            const auto seconds = static_cast<long double>(stream->duration) * stream->time_base.num / stream->time_base.den;
            const auto bytes = seconds > 0 ? seconds * streamBitRate / 8.0L : 0.0L;
            streamSize = bytes >= static_cast<long double>(INT64_MAX) ? INT64_MAX :
                static_cast<std::int64_t>(std::llround(std::max(0.0L, bytes)));
        }
        const auto* pixelDescriptor = parameters->codec_type == AVMEDIA_TYPE_VIDEO
            ? av_pix_fmt_desc_get(static_cast<AVPixelFormat>(parameters->format)) : nullptr;
        const auto sourceBitDepth = pixelDescriptor == nullptr ? parameters->bits_per_raw_sample :
            std::max(parameters->bits_per_raw_sample, PixelFormatBitDepth(static_cast<AVPixelFormat>(parameters->format)));
        const auto isLossless = descriptor != nullptr &&
            (descriptor->props & AV_CODEC_PROP_LOSSLESS) != 0 && (descriptor->props & AV_CODEC_PROP_LOSSY) == 0;
        json << "{\"index\":" << index << ",\"type\":\"" << MediaTypeName(parameters->codec_type)
             << "\",\"streamId\":" << stream->id
             << ",\"codec\":\"" << EscapeJson(descriptor ? descriptor->name : "unknown")
             << "\",\"codecLongName\":\"" << EscapeJson(descriptor && descriptor->long_name ? descriptor->long_name : "")
             << "\",\"codecTag\":\"" << EscapeJson(CodecTagName(parameters->codec_tag))
             << "\",\"timeBaseNumerator\":"
             << stream->time_base.num << ",\"timeBaseDenominator\":" << stream->time_base.den
             << ",\"bitRate\":" << streamBitRate
             << ",\"streamSize\":" << streamSize
             << ",\"lossless\":" << (isLossless ? "true" : "false")
             << ",\"startTime100ns\":" << (stream->start_time == AV_NOPTS_VALUE ? 0 :
                 av_rescale_q(stream->start_time, stream->time_base, AVRational{1, static_cast<int>(TicksPerSecond)}))
             << ",\"duration100ns\":" << (stream->duration == AV_NOPTS_VALUE ? 0 :
                 av_rescale_q(stream->duration, stream->time_base, AVRational{1, static_cast<int>(TicksPerSecond)}))
             << ",\"frames\":" << std::max<std::int64_t>(0, stream->nb_frames)
             << ",\"extradataSize\":" << std::max(0, parameters->extradata_size)
             << ",\"default\":" << ((stream->disposition & AV_DISPOSITION_DEFAULT) != 0 ? "true" : "false")
             << ",\"forced\":" << ((stream->disposition & AV_DISPOSITION_FORCED) != 0 ? "true" : "false")
             << ",\"disposition\":\"";
        std::vector<std::string> dispositions;
        const auto addDisposition = [&](const int flag, const char* name) {
            if ((stream->disposition & flag) != 0) dispositions.emplace_back(name);
        };
        addDisposition(AV_DISPOSITION_DEFAULT, "default"); addDisposition(AV_DISPOSITION_DUB, "dub");
        addDisposition(AV_DISPOSITION_ORIGINAL, "original"); addDisposition(AV_DISPOSITION_COMMENT, "comment");
        addDisposition(AV_DISPOSITION_LYRICS, "lyrics"); addDisposition(AV_DISPOSITION_KARAOKE, "karaoke");
        addDisposition(AV_DISPOSITION_FORCED, "forced"); addDisposition(AV_DISPOSITION_HEARING_IMPAIRED, "hearing_impaired");
        addDisposition(AV_DISPOSITION_VISUAL_IMPAIRED, "visual_impaired"); addDisposition(AV_DISPOSITION_CLEAN_EFFECTS, "clean_effects");
        addDisposition(AV_DISPOSITION_ATTACHED_PIC, "attached_pic"); addDisposition(AV_DISPOSITION_TIMED_THUMBNAILS, "timed_thumbnails");
        for (std::size_t item = 0; item < dispositions.size(); ++item) {
            if (item) json << ',';
            json << EscapeJson(dispositions[item]);
        }
        json << "\",\"metadata\":";
        AppendDictionaryJson(json, stream->metadata);
        const auto* profile = avcodec_profile_name(parameters->codec_id, parameters->profile);
        if (profile != nullptr) json << ",\"profile\":\"" << EscapeJson(profile) << "\"";
        if (parameters->codec_type == AVMEDIA_TYPE_VIDEO) {
            // 容器允许不写色彩元数据（Matroska 的 Colour、MP4 的 colr 都是可选项），
            // 而码流自身的 VUI/SPS 里有真值；解码器打开后会把它解析进 AVCodecContext。
            // 所以 codecpar 的 UNSPECIFIED 在「当前播放的视频流」上回退到解码器上下文，
            // 否则一条带 VUI 的 HDR 片会被报成「未标注」。
            const auto isCurrentVideoStream =
                static_cast<std::int32_t>(index) == videoStream_ && videoDecoder_ != nullptr;
            const auto effectivePrimaries =
                parameters->color_primaries != AVCOL_PRI_UNSPECIFIED || !isCurrentVideoStream
                ? parameters->color_primaries : videoDecoder_->color_primaries;
            const auto effectiveTransfer =
                parameters->color_trc != AVCOL_TRC_UNSPECIFIED || !isCurrentVideoStream
                ? parameters->color_trc : videoDecoder_->color_trc;
            const auto effectiveSpace =
                parameters->color_space != AVCOL_SPC_UNSPECIFIED || !isCurrentVideoStream
                ? parameters->color_space : videoDecoder_->colorspace;
            const auto effectiveRange =
                parameters->color_range != AVCOL_RANGE_UNSPECIFIED || !isCurrentVideoStream
                ? parameters->color_range : videoDecoder_->color_range;
            json << ",\"width\":" << parameters->width << ",\"height\":" << parameters->height
                 << ",\"averageFrameRateNumerator\":" << frameRate.num
                 << ",\"averageFrameRateDenominator\":" << frameRate.den
                 << ",\"nominalFrameRateNumerator\":" << nominalFrameRate.num
                 << ",\"nominalFrameRateDenominator\":" << nominalFrameRate.den
                 << ",\"frameRateMode\":\"" <<
                    FrameRateModeLabel(index == static_cast<unsigned>(videoStream_) ? stream : nullptr,
                        frameRate, nominalFrameRate) << "\""
                 << ",\"sampleAspectNumerator\":" << sampleAspect.num
                 << ",\"sampleAspectDenominator\":" << sampleAspect.den
                 << ",\"displayAspectNumerator\":" << displayAspect.num
                 << ",\"displayAspectDenominator\":" << displayAspect.den
                  << ",\"hdr\":" << ((effectiveTransfer == AVCOL_TRC_SMPTE2084 ||
                    effectiveTransfer == AVCOL_TRC_ARIB_STD_B67 ||
                    av_packet_side_data_get(parameters->coded_side_data,
                        parameters->nb_coded_side_data, AV_PKT_DATA_DYNAMIC_HDR10_PLUS) != nullptr) ? "true" : "false")
                  << ",\"attachedPicture\":" << ((stream->disposition & AV_DISPOSITION_ATTACHED_PIC) != 0 ? "true" : "false");
            const auto* sphericalData = av_packet_side_data_get(parameters->coded_side_data,
                parameters->nb_coded_side_data, AV_PKT_DATA_SPHERICAL);
            if (sphericalData != nullptr && sphericalData->size >= sizeof(AVSphericalMapping)) {
                const auto* spherical = reinterpret_cast<const AVSphericalMapping*>(sphericalData->data);
                const auto* projectionName = av_spherical_projection_name(spherical->projection);
                if (projectionName != nullptr)
                    json << ",\"projection\":\"" << EscapeJson(projectionName) << "\"";
            }
            // 同一回事：容器可以只写编码格式而不写像素格式，此时 codecpar->format
            // 是 AV_PIX_FMT_NONE，色度抽样/色彩模型/位深并非「不存在」而是「还没探测到」。
            // 解码器已解析出的格式（解码表面优先，其次解码输出、再次软件格式）才是
            // 能落地的答案，用它顶上来，避免实际可解的 4:2:0 显示成空白。
            auto formatForDescription = static_cast<AVPixelFormat>(parameters->format);
            if (av_pix_fmt_desc_get(formatForDescription) == nullptr && isCurrentVideoStream) {
                const AVPixelFormat candidates[] = {
                    decodedSurfaceDecoder_ == videoDecoder_ && decodedSurfaceFormat_ >= 0
                        ? static_cast<AVPixelFormat>(decodedSurfaceFormat_) : AV_PIX_FMT_NONE,
                    videoDecoder_->pix_fmt, videoDecoder_->sw_pix_fmt};
                for (const auto candidate : candidates) {
                    if (av_pix_fmt_desc_get(candidate) == nullptr) continue;
                    formatForDescription = candidate;
                    break;
                }
            }
            const auto* pixelFormatName = av_get_pix_fmt_name(formatForDescription);
            if (pixelFormatName != nullptr)
                json << ",\"pixelFormat\":\"" << EscapeJson(pixelFormatName) << "\"";
            const auto sourceBitDepth = std::max(parameters->bits_per_raw_sample,
                PixelFormatBitDepth(formatForDescription));
            if (sourceBitDepth > 0)
                json << ",\"bitDepth\":" << sourceBitDepth;
            const auto* colorDescriptor = av_pix_fmt_desc_get(formatForDescription);
            const bool rgb = colorDescriptor != nullptr && (colorDescriptor->flags & AV_PIX_FMT_FLAG_RGB) != 0;
            const bool paletted = colorDescriptor != nullptr && (colorDescriptor->flags & AV_PIX_FMT_FLAG_PAL) != 0;
            const bool hardwareSurface = colorDescriptor != nullptr &&
                (colorDescriptor->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0;
            // 色彩模型按分量数判，不能按 RGB 旗标判：实测 gray/gray10le 的 flags 里
            // 并没有 AV_PIX_FMT_FLAG_RGB，以前一律落进「YUV / 4:4:4」分支，等于把黑白片
            // 说成 4:4:4。pal8 是调色板索引，硬件表面是 0 分量，两者都不是 YUV。
            // 色度抽样只对真正带独立色度分量的格式成立。
            const bool xyz = colorDescriptor != nullptr && (colorDescriptor->flags & AV_PIX_FMT_FLAG_XYZ) != 0;
            // bayer（拜耳 CFA）描述符自带 RGB 旗标且 nb=3（实测 bayer_bggr8 等
            // log2 全 0、flags=RGB|BAYER），不查 BAYER 会落进「RGB」支。
            const bool bayer = colorDescriptor != nullptr && (colorDescriptor->flags & AV_PIX_FMT_FLAG_BAYER) != 0;
            const bool hasChroma = colorDescriptor != nullptr && !hardwareSurface && !paletted && !rgb && !xyz && !bayer &&
                colorDescriptor->nb_components >= 3;
            const auto colorModel = colorDescriptor == nullptr || hardwareSurface ||
                colorDescriptor->nb_components == 0 ? "" :
                (paletted ? "调色板" :
                 (xyz ? "XYZ" :
                  (bayer ? "拜耳阵列" :
                   (hasChroma ? "YUV" :
                    (rgb && colorDescriptor->nb_components >= 3 ? "RGB" : "灰度")))));
            std::string chromaSubsampling;
            if (hasChroma) {
                // 已覆盖抽样比：4:2:0（1,1）、4:2:2（1,0）、4:1:1（2,0）、4:4:0（0,1）、
                // 4:4:4（0,0）、4:1:0（2,2）；其余比值不落表，「色度」留空。
                const int log2W = colorDescriptor->log2_chroma_w;
                const int log2H = colorDescriptor->log2_chroma_h;
                if (log2W == 1 && log2H == 1) chromaSubsampling = "4:2:0";
                else if (log2W == 1 && log2H == 0) chromaSubsampling = "4:2:2";
                else if (log2W == 2 && log2H == 0) chromaSubsampling = "4:1:1";
                else if (log2W == 0 && log2H == 1) chromaSubsampling = "4:4:0";
                else if (log2W == 0 && log2H == 0) chromaSubsampling = "4:4:4";
                else if (log2W == 2 && log2H == 2) chromaSubsampling = "4:1:0";
            }
            json << ",\"colorModel\":\"" << EscapeJson(colorModel)
                 << "\",\"chromaSubsampling\":\"" << EscapeJson(chromaSubsampling) << "\"";
            if (static_cast<std::int32_t>(index) == videoStream_ && videoDecoder_ != nullptr) {
                const auto decoderFormat = videoDecoder_->pix_fmt;
                const auto decoderSurfaceFormat = decodedSurfaceDecoder_ == videoDecoder_ && decodedSurfaceFormat_ >= 0
                    ? static_cast<AVPixelFormat>(decodedSurfaceFormat_) : videoDecoder_->sw_pix_fmt;
                const auto* decoderFormatName = av_get_pix_fmt_name(decoderFormat);
                const auto* decoderSurfaceName = av_get_pix_fmt_name(decoderSurfaceFormat);
                if (decoderFormatName != nullptr)
                    json << ",\"decoderPixelFormat\":\"" << EscapeJson(decoderFormatName) << "\"";
                if (decoderSurfaceName != nullptr)
                    json << ",\"decoderSurfaceFormat\":\"" << EscapeJson(decoderSurfaceName) << "\"";
                const auto decoderBitDepth = PixelFormatBitDepth(
                    decoderSurfaceFormat != AV_PIX_FMT_NONE ? decoderSurfaceFormat : decoderFormat);
                if (decoderBitDepth > 0) json << ",\"decoderBitDepth\":" << decoderBitDepth;
                const auto acceleration = HardwareAccelerationName(videoDecoder_);
                if (!acceleration.empty())
                    json << ",\"hardwareAcceleration\":\"" << EscapeJson(acceleration) << "\"";
            }
            // Applied colour basis: what the render path is actually using right now.
            // Evidence order is frame -> decoder VUI/SPS -> container tag -> inferred
            // fallback, mirroring ResolveDecodeTransfer / ResolveSourceGamut /
            // ToSwsColorSpace / IsFullRange. The raw tags above stay untouched for
            // consumers that need the declaration itself; these fields are the
            // "do not leave the colour line blank" leg, with provenance attached.
            HdrProcessor streamHdr;
            streamHdr.ConfigureStream(parameters);
            const auto hdr = streamHdr.State();
            const auto frameColor = isCurrentVideoStream
                ? videoRenderer_.FrameSourceColor() : HdrSourceColor{};
            const auto hdrForApplied = isCurrentVideoStream && frameColor.observed
                ? videoRenderer_.HdrState() : hdr;
            const auto appliedColor = ResolveAppliedMediaColor(parameters, videoDecoder_,
                isCurrentVideoStream, frameColor, isCurrentVideoStream,
                hdrForApplied.format, formatForDescription);
            json << ",\"colorRange\":" << effectiveRange
                 << ",\"colorSpace\":" << effectiveSpace
                 << ",\"colorPrimaries\":" << effectivePrimaries
                 << ",\"colorTransfer\":" << effectiveTransfer
                 << ",\"colorRangeApplied\":" << appliedColor.range.value
                 << ",\"colorSpaceApplied\":" << appliedColor.space.value
                 << ",\"colorPrimariesApplied\":" << appliedColor.primaries.value
                 << ",\"colorTransferApplied\":" << appliedColor.transfer.value
                 << ",\"colorRangeAppliedSource\":\"" << MediaColorSourceName(appliedColor.range.source) << "\""
                 << ",\"colorSpaceAppliedSource\":\"" << MediaColorSourceName(appliedColor.space.source) << "\""
                 << ",\"colorPrimariesAppliedSource\":\"" << MediaColorSourceName(appliedColor.primaries.source) << "\""
                 << ",\"colorTransferAppliedSource\":\"" << MediaColorSourceName(appliedColor.transfer.source) << "\""
                 << ",\"colorPrimariesAppliedIgnored\":" << (appliedColor.primaries.ignored ? "true" : "false")
                 << ",\"colorTransferAppliedIgnored\":" << (appliedColor.transfer.ignored ? "true" : "false")
                 << ",\"chromaLocation\":" << parameters->chroma_location
                 << ",\"fieldOrder\":" << parameters->field_order
                 << ",\"level\":" << parameters->level;
            const auto* masteringData = av_packet_side_data_get(parameters->coded_side_data,
                parameters->nb_coded_side_data, AV_PKT_DATA_MASTERING_DISPLAY_METADATA);
            const auto* lightData = av_packet_side_data_get(parameters->coded_side_data,
                parameters->nb_coded_side_data, AV_PKT_DATA_CONTENT_LIGHT_LEVEL);
            const auto formatName = std::string(HdrProcessor::FormatName(hdr.format));
            const auto processingPath = std::string(HdrProcessor::ProcessingPathName(hdr.processingPath));
            json << ",\"hdrFormat\":\"" << EscapeJson(formatName) << "\""
                 << ",\"hdrCompatibility\":\"" << EscapeJson(HdrProcessor::CompatibilityNames(hdr.compatibility)) << "\""
                 << ",\"hdrProcessingPath\":\"" << EscapeJson(processingPath) << "\""
                 << ",\"hdrFallback\":" << (hdr.fallback ? "true" : "false")
                 << ",\"dynamicHdrMetadata\":" << (hdr.dynamicMetadata ? "true" : "false");
            if (masteringData != nullptr && masteringData->size >= sizeof(AVMasteringDisplayMetadata)) {
                const auto* mastering = reinterpret_cast<const AVMasteringDisplayMetadata*>(masteringData->data);
                std::string primaries;
                if (mastering->has_primaries) {
                    // 制片显示器色彩原色（SMPTE ST 2086 / CTA-861.3）：按坐标等于哪套标准
                    // 报标准名，而不是只认 Display P3、其余一律丢给「自定义」——
                    // HDR10 的制片显示器绝大多数就是 BT.2020，报成自定义等于没说。坐标是
                    // 小分母有理数，0.002 的绝对容差已经足够宽；DCI-P3 与 Display P3
                    // 原色三角相同，靠白点区分（DCI 0.314/0.351，D65 0.3127/0.3290）。
                    // 实在对不上任何标准时报出坐标本身，让读者自己判断。
                    const auto px = [mastering](int i, int c) {
                        return av_q2d(mastering->display_primaries[i][c]);
                    };
                    const auto IsClose = [](double value, double reference) {
                        return std::abs(value - reference) < 0.002;
                    };
                    const auto redX = px(0, 0);
                    const auto redY = px(0, 1);
                    const auto greenX = px(1, 0);
                    const auto greenY = px(1, 1);
                    const auto blueX = px(2, 0);
                    const auto blueY = px(2, 1);
                    const auto whiteX = av_q2d(mastering->white_point[0]);
                    const auto whiteY = av_q2d(mastering->white_point[1]);
                    // 脏值闸（同 HdrProcessor.cpp 的 ValidChromaticity 语义，那是另一编译
                    // 单元的内部函数，不能直接调）：白点/原色是小分母有理数，分母为 0
                    // 会得 NaN，0/50000 会得 0.0000，直接拼进用户可见串等于输出脏数据。
                    const auto validChromaticity = [](double value) {
                        return std::isfinite(value) && value >= 0.0 && value <= 1.0;
                    };
                    const bool whiteValid = validChromaticity(whiteX) && validChromaticity(whiteY) &&
                        whiteX > 0.0 && whiteY > 0.0;
                    const bool coordsValid = validChromaticity(redX) && validChromaticity(redY) &&
                        validChromaticity(greenX) && validChromaticity(greenY) &&
                        validChromaticity(blueX) && validChromaticity(blueY);
                    const auto describeCustom = [&]() {
                        std::ostringstream text;
                        text << std::fixed << std::setprecision(4)
                             << "自定义 (R " << redX << "," << redY
                             << " G " << greenX << "," << greenY
                             << " B " << blueX << "," << blueY;
                        if (whiteValid)
                            text << " W " << whiteX << "," << whiteY;
                        text << ")";
                        return text.str();
                    };
                    const auto appendWhite = [&](const char* name) {
                        std::ostringstream text;
                        text << std::fixed << std::setprecision(4)
                             << name << " (W " << whiteX << "," << whiteY << ")";
                        return text.str();
                    };
                    if (!coordsValid) {
                        // 六个原色坐标任一非法：按缺席口径处理（整行不显示），不打印 NaN。
                        primaries.clear();
                    } else if (IsClose(redX, 0.708) && IsClose(redY, 0.292) && IsClose(greenX, 0.170) &&
                               IsClose(greenY, 0.797) && IsClose(blueX, 0.131) && IsClose(blueY, 0.046)) {
                        // 正常 HDR10 的白点就是 D65 或缺席；白点有效且偏离 D65 才括注实际白点。
                        primaries = whiteValid && !(IsClose(whiteX, 0.3127) && IsClose(whiteY, 0.3290))
                            ? appendWhite("BT.2020") : std::string("BT.2020");
                    } else if (IsClose(redX, 0.680) && IsClose(redY, 0.320) && IsClose(greenX, 0.265) &&
                               IsClose(greenY, 0.690) && IsClose(blueX, 0.150) && IsClose(blueY, 0.060)) {
                        // 同一组原色三角对应 DCI-P3 与 Display P3，只有白点能区分：
                        // DCI 用 0.314/0.351，Display P3 用 D65 0.3127/0.3290。以前只要不是 DCI
                        // 白点就报 Display P3，白点缺失时等于替片子编了个白点。
                        // 白点无效或两个都对不上就报坐标，不替读者下结论。
                        if (!whiteValid) primaries = describeCustom();
                        else if (IsClose(whiteX, 0.314) && IsClose(whiteY, 0.351)) primaries = "DCI-P3";
                        else if (IsClose(whiteX, 0.3127) && IsClose(whiteY, 0.3290)) primaries = "Display P3";
                        else primaries = describeCustom();
                    } else if (IsClose(redX, 0.640) && IsClose(redY, 0.330) && IsClose(greenX, 0.300) &&
                               IsClose(greenY, 0.600) && IsClose(blueX, 0.150) && IsClose(blueY, 0.060)) {
                        primaries = whiteValid && !(IsClose(whiteX, 0.3127) && IsClose(whiteY, 0.3290))
                            ? appendWhite("BT.709") : std::string("BT.709");
                    } else {
                        primaries = describeCustom();
                    }
                }
                json << ",\"masteringPrimaries\":\"" << EscapeJson(primaries) << "\"";
                if (mastering->has_luminance)
                    json << ",\"masteringMinLuminance\":" << std::setprecision(12) << av_q2d(mastering->min_luminance)
                         << ",\"masteringMaxLuminance\":" << std::setprecision(12) << av_q2d(mastering->max_luminance);
            }
            if (lightData != nullptr && lightData->size >= sizeof(AVContentLightMetadata)) {
                const auto* light = reinterpret_cast<const AVContentLightMetadata*>(lightData->data);
                json << ",\"maxCLL\":" << light->MaxCLL << ",\"maxFALL\":" << light->MaxFALL;
            }
            const char* codecConfiguration = nullptr;
            if (parameters->codec_id == AV_CODEC_ID_AV1) codecConfiguration = "av1C";
            else if (parameters->codec_id == AV_CODEC_ID_H264) codecConfiguration = "avcC";
            else if (parameters->codec_id == AV_CODEC_ID_HEVC) codecConfiguration = "hvcC";
            if (codecConfiguration != nullptr)
                json << ",\"codecConfigurationBox\":\"" << codecConfiguration << "\"";
        }
        if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
            const auto* sampleFormat = av_get_sample_fmt_name(static_cast<AVSampleFormat>(parameters->format));
            json << ",\"sampleRate\":" << parameters->sample_rate << ",\"channels\":" << parameters->ch_layout.nb_channels
                 << ",\"channelLayout\":\"" << EscapeJson(ChannelLayoutName(parameters->ch_layout)) << "\""
                 << ",\"sampleFormat\":\"" << EscapeJson(sampleFormat ? sampleFormat : "") << "\""
                 << ",\"bitsPerCodedSample\":" << parameters->bits_per_coded_sample
                 << ",\"frameSize\":" << parameters->frame_size
                 << ",\"initialPadding\":" << parameters->initial_padding
                 << ",\"trailingPadding\":" << parameters->trailing_padding
                 << ",\"seekPreroll\":" << parameters->seek_preroll;
            // IAMF splits one audio element across several dependent elementary
            // streams, so codecpar describes ONE substream (a stereo pair of a 7.1.4
            // element), not the element. Report the mix presentation's real layout
            // alongside it: a host that shows "stereo" for a 7.1.4 file is stating
            // something false, and the mismatch is silent otherwise.
            const auto iamf = ResolveIamfLayout(format_);
            if (iamf.isIamf) {
                json << ",\"iamf\":{\"substreams\":" << iamf.substreamCount
                     << ",\"elementChannels\":" << iamf.elementChannels
                     << ",\"presentationChannels\":" << iamf.presentationChannels
                     << ",\"presentationLayout\":\""
                     << EscapeJson(iamf.presentationLayoutName) << "\"}";
            }
            const auto rawBits = std::max(parameters->bits_per_raw_sample, parameters->bits_per_coded_sample);
            json << ",\"rawSampleBits\":" << rawBits
                 << ",\"compressionMode\":\"" << (isLossless ? "无损" : "有损") << "\"";
            if (parameters->codec_id == AV_CODEC_ID_FLAC && parameters->extradata != nullptr && parameters->extradata_size >= 16) {
                static constexpr char Hex[] = "0123456789ABCDEF";
                std::string md5;
                md5.reserve(32);
                for (int byte = parameters->extradata_size - 16; byte < parameters->extradata_size; ++byte) {
                    md5.push_back(Hex[parameters->extradata[byte] >> 4]);
                    md5.push_back(Hex[parameters->extradata[byte] & 0x0f]);
                }
                json << ",\"md5\":\"" << md5 << "\"";
            }
            if (static_cast<std::int32_t>(index) == audioStream_ && audioRenderer_ != nullptr) {
                const auto validBits = audioRenderer_->OutputValidBitsPerSample();
                json << ",\"outputSampleRate\":" << audioRenderer_->OutputSampleRate()
                     << ",\"outputChannels\":" << audioRenderer_->OutputChannels()
                     << ",\"outputBitsPerSample\":" << audioRenderer_->OutputBitsPerSample()
                     << ",\"outputValidBitsPerSample\":" << validBits
                     << ",\"outputFloat\":" << (audioRenderer_->OutputIsFloat() ? "true" : "false");
            }
            // Passthrough seam facts for the selected track.
            // supported = codec families the module engaged on a REAL endpoint
            // this session (measured, not a capability table); flags = the
            // module's cached decision bits for the current track, meaning
            // owned by the module. Only present when the lane is armed/engaged
            // -- module absent keeps the media info unchanged.
            if (static_cast<std::int32_t>(index) == audioStream_ &&
                (ptLane_.Engaged() || ptLane_.Armed())) {
                const auto supported = ptLane_.EndpointSupportedCodecs();
                json << ",\"passthrough\":{\"supported\":[";
                for (std::size_t entry = 0; entry < supported.size(); ++entry) {
                    if (entry > 0) json << ",";
                    json << supported[entry];
                }
                json << "],\"flags\":" << ptLane_.TrackFlags() << "}";
            }
        }
        AVDictionaryEntry* language = av_dict_get(stream->metadata, "language", nullptr, 0);
        AVDictionaryEntry* title = av_dict_get(stream->metadata, "title", nullptr, 0);
        json << ",\"language\":\"" << EscapeJson(language ? language->value : "") << "\",\"title\":\"" << EscapeJson(title ? title->value : "") << "\"}";
    }
    json << "]}"; std::lock_guard lock(mutex_); mediaInfoJson_ = json.str();
}

void PlayerSession::SetState(const FFF3FPState state, const char* operation) noexcept {
    const auto previous = state_.exchange(state);
    snapshot_.state = state;
    PublishSnapshot();
    if (previous == state) return;
    // CPU placement follows the playing state: tier 3 is dropped as soon as playback
    // stops, and tier 1 is (re)applied on every start. Placement is cheap enough to do
    // inline, and doing it here keeps every state transition in one place.
    if (state == FFF3FPState::Playing) {
        placement_.OnPlaybackStart(workerThreadId_);
    } else if (previous == FFF3FPState::Playing) {
        placement_.OnPlaybackStop();
    }
    std::string json = "{\"state\":" + std::to_string(static_cast<unsigned>(state));
    if (operation) json += ",\"operation\":\"" + EscapeJson(operation) + "\""; json += '}';
    Emit(FFF3FPEvent::StateChanged, json);
}

void PlayerSession::Fail(const FFFResult result, std::string message, const char* operation) noexcept {
    if (state_.load(std::memory_order_acquire) == FFF3FPState::Opening &&
        inputCancelGeneration_.load(std::memory_order_acquire) !=
            activeInputGeneration_.load(std::memory_order_acquire)) {
        // A replacement Open or Close is already queued. Let that command own
        // teardown without emitting an old failure/Closed into the new attempt.
        return;
    }
    try {
        SuspendAudioRenderer(true); snapshot_.state = FFF3FPState::Failed; state_.store(FFF3FPState::Failed); PublishSnapshot();
        // Terminal failure returns the route lease now rather than leaving it
        // pinned until Close/teardown. Idempotent: DoClose releases again on the
        // way out, and a replacement Open re-acquires only when Active() is false.
        routeLease_.Release();
        ReportError(result, std::move(message), operation, true); }
    catch (...) {}
}

void PlayerSession::ReportError(const FFFResult result, std::string message,
    const char* operation, const bool terminal) noexcept {
    if (operation && std::string_view(operation).find("audio") != std::string_view::npos) {
        audioFailures_.fetch_add(1, std::memory_order_relaxed);
    }
    try {
        { std::lock_guard lock(errorMutex_); lastError_ = message; }
        std::string json = "{\"result\":" + std::to_string(static_cast<int>(result)) +
            ",\"message\":\"" + EscapeJson(message) + "\"";
        if (operation) json += ",\"operation\":\"" + EscapeJson(operation) + "\"";
        if (terminal) json += ",\"terminal\":true,\"state\":" +
            std::to_string(static_cast<unsigned>(FFF3FPState::Failed));
        json += '}';
        Emit(FFF3FPEvent::Error, json);
    } catch (...) {}
}

void PlayerSession::Emit(const FFF3FPEvent event, const std::string& json) const noexcept {
    if (callback_ == nullptr) return; try { callback_(callbackContext_, event, json.c_str()); } catch (...) {}
}

std::int64_t PlayerSession::AudioMediaPosition(const std::int64_t position) const noexcept {
    const auto origin = tempoOrigin_.load(std::memory_order_relaxed);
    return position < origin ? position : origin +
        static_cast<std::int64_t>((position - origin) * playbackRate_.load(std::memory_order_relaxed));
}

std::int64_t PlayerSession::ClockPosition() const noexcept {
    if (snapshot_.waitingForInput) {
        PublishPlaybackClock(inputResumePosition100ns_, inputResumePosition100ns_);
        return inputResumePosition100ns_;
    }
    if (playbackPreroll_) {
        const auto position = clockOriginPosition100ns_.load();
        PublishPlaybackClock(position, position);
        return position;
    }
    if (!audioClockFinished_ && audioRenderer_ && audioRenderer_->ClockRunning() &&
        (audioStream_ >= 0 || externalAudioStream_ >= 0)) {
        const auto audioPosition = AudioMediaPosition(audioRenderer_->Position100ns());
        PublishPlaybackClock(audioPosition, AudioMediaPosition(audioRenderer_->TimelineLimit100ns()));
        return audioPosition;
    }
    LARGE_INTEGER now{}; QueryPerformanceCounter(&now);
    const auto origin = clockOriginQpc_.load(); if (origin == 0 || qpcFrequency_ <= 0) return clockOriginPosition100ns_.load();
    const auto position = clockOriginPosition100ns_.load() + static_cast<std::int64_t>((now.QuadPart - origin) * double(TicksPerSecond) * playbackRate_.load() / qpcFrequency_);
    PublishPlaybackClock(position, snapshot_.duration100ns > 0
        ? snapshot_.duration100ns : (std::numeric_limits<std::int64_t>::max)());
    return position;
}

void PlayerSession::PublishPlaybackClock(const std::int64_t position,
    const std::int64_t limit) const noexcept {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    playbackClockSequence_.fetch_add(1, std::memory_order_acq_rel);
    playbackPosition100ns_.store(position, std::memory_order_relaxed);
    playbackClockLimit100ns_.store(std::max(position, limit), std::memory_order_relaxed);
    playbackClockSampleQpc_.store(now.QuadPart, std::memory_order_relaxed);
    playbackClockRate_.store(playbackRate_.load(), std::memory_order_relaxed);
    playbackClockIdentityUntil_.store(!audioClockFinished_ && audioRenderer_ &&
        audioRenderer_->ClockRunning() ? tempoOrigin_.load() : 0, std::memory_order_relaxed);
    playbackClockSequence_.fetch_add(1, std::memory_order_release);
}

void PlayerSession::ResetClock(const std::int64_t position) noexcept {
    // Every clock reset (play, seek, keyframe-seek completion) restarts the timing
    // relationship the pacer was balancing, so an engaged pacer steps aside here.
    if (paceEngaged_) ReleasePresentationPace("clock-reset");
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    clockOriginPosition100ns_ = position;
    clockOriginQpc_ = now.QuadPart;
    PublishPlaybackClock(position, position);
}

void PlayerSession::UpdateAsrReadAhead() noexcept {
    if (!asrAheadWorker_) return;
    // Use the exact selected track of regular, seekable containers. Live capture,
    // disc navigation, IAMF and external tracks retain the playback PCM tap.
    const auto* demuxer = format_ ? format_->iformat : nullptr;
    const auto name = demuxer && demuxer->name ? std::string_view(demuxer->name) : std::string_view{};
    const bool eligible = (name == "matroska,webm" || name == "mov,mp4,m4a,3gp,3g2,mj2" ||
        name == "avi" || name == "mpegts") && !disc_ && !externalFormat_ && !iamfDecoder_ &&
        audioStream_ >= 0 && format_->pb && (format_->pb->seekable & AVIO_SEEKABLE_NORMAL) != 0;
    asrAheadWorker_->Update(eligible ? &mediaPath_ : nullptr, eligible ? demuxer : nullptr,
        eligible ? audioStream_ : -1, snapshot_.timelineGeneration,
        eligible ? TimelineOrigin100ns(format_) : 0, snapshot_.position100ns);
}

void PlayerSession::PublishSnapshot() noexcept {
    UpdateAsrReadAhead();
    snapshot_.presentedVideoFrames = videoRenderer_.PresentedVideoFrames();
    snapshot_.coalescedVideoFrames = videoRenderer_.CoalescedVideoFrames();
    snapshot_.swapChainPresents = videoRenderer_.SwapChainPresents();
    snapshot_.presentWait100ns = videoRenderer_.PresentWait100ns();
    snapshot_.deviceLockWait100ns = videoRenderer_.DeviceLockWait100ns();
    snapshot_.softwareConvert100ns = videoRenderer_.SoftwareConvert100ns();
    snapshot_.videoUpload100ns = videoRenderer_.Upload100ns();
    snapshot_.uploadMapWait100ns = videoRenderer_.UploadMapWait100ns();
    snapshot_.uploadCopy100ns = videoRenderer_.UploadCopy100ns();
    snapshot_.downscaleResample100ns = videoRenderer_.DownscaleResample100ns();
    snapshot_.scalePassCount = videoRenderer_.ScalePassCount();
    snapshot_.uploadCount = videoRenderer_.UploadCount();
    snapshot_.uploadCopyBytes = videoRenderer_.UploadCopyBytes();
    snapshot_.uploadPath = videoRenderer_.UploadPath();
    snapshot_.videoDecode100ns = videoDecode100ns_.load(std::memory_order_relaxed);
    snapshot_.demuxRead100ns = demuxRead100ns_.load(std::memory_order_relaxed);
    snapshot_.trueHdrBlit100ns = videoRenderer_.TrueHdrBlit100ns();
    snapshot_.vsrBlit100ns = videoRenderer_.VsrBlit100ns();
    snapshot_.mainDraw100ns = videoRenderer_.MainDraw100ns();
    snapshot_.scalePass100ns = videoRenderer_.ScalePass100ns();
    std::lock_guard lock(snapshotMutex_);
    publishedSnapshot_ = snapshot_;
}

namespace {
bool IsNetworkMediaPath(const std::vector<wchar_t>& path) noexcept {
    if (path.size() >= 2 &&
        ((path[0] == L'\\' && path[1] == L'\\') ||
         (path[0] == L'/' && path[1] == L'/'))) return true;
    if (path.size() >= 2 && path[1] == L':') {
        const wchar_t root[4] = {path[0], L':', L'\\', L'\0'};
        return GetDriveTypeW(root) == DRIVE_REMOTE;
    }
    return false;
}

bool NormalizeMediaPath(const char* path, bool allowNetwork, std::string& normalized,
    std::string& error) noexcept {
    try {
        auto wide = FromUtf8(path);
        if (wide.empty()) { error = "A non-empty UTF-8 media path is required."; return false; }
        const bool hasScheme = wide.find(L"://") != std::wstring::npos;
        if (allowNetwork && (IsHttpMediaUrl(wide) || IsRealtimeMediaUrl(wide))) {
            const auto first = wide.find_first_not_of(L" \t\r\n");
            const auto last = wide.find_last_not_of(L" \t\r\n");
            if (first == std::wstring::npos) { error = "The network media URL is empty."; return false; }
            const auto trimmed = wide.substr(first, last - first + 1);
            if (trimmed.find(L'\\') != std::wstring::npos ||
                trimmed.find_first_of(L" \t\r\n") != std::wstring::npos) {
                error = "The network media URL contains whitespace or a backslash.";
                return false;
            }
            normalized = ToUtf8(trimmed.c_str());
            if (normalized.empty()) { error = "The network media URL is empty."; return false; }
            return true;
        }
        std::replace(wide.begin(), wide.end(), L'/', L'\\');
        if (hasScheme || wide.starts_with(L"\\\\.\\") || wide.starts_with(L"\\\\?\\") ||
            (!allowNetwork && wide.starts_with(L"\\\\"))) {
            error = "The media path must refer to a disk file.";
            return false;
        }
        std::vector<wchar_t> full(32768);
        const auto length = GetFullPathNameW(wide.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
        if (length == 0 || length >= full.size()) { error = "The media path is invalid."; return false; }
        const std::wstring_view canonical(full.data(), length);
        if (canonical.starts_with(L"\\\\")) {
            const auto serverEnd = canonical.find(L'\\', 2);
            const auto shareEnd = serverEnd == std::wstring_view::npos ? std::wstring_view::npos
                : canonical.find(L'\\', serverEnd + 1);
            if (!allowNetwork || canonical.starts_with(L"\\\\.\\") || canonical.starts_with(L"\\\\?\\") ||
                serverEnd == 2 || shareEnd == std::wstring_view::npos || shareEnd <= serverEnd + 1 ||
                shareEnd + 1 == length || canonical.find(L':') != std::wstring_view::npos) {
                error = "The network media path must identify a file on a UNC share.";
                return false;
            }
            const std::wstring share(canonical.substr(serverEnd + 1, shareEnd - serverEnd - 1));
            if (_wcsicmp(share.c_str(), L"pipe") == 0 || _wcsicmp(share.c_str(), L"mailslot") == 0 ||
                _wcsicmp(share.c_str(), L"IPC$") == 0) {
                error = "The network media path must refer to a disk file.";
                return false;
            }
        }
        const bool networkPath = IsNetworkMediaPath(full);
        // GetFileAttributesW has no timeout and no cancellation. On a dead
        // share it can block the open worker before CreateFileW's 15-second
        // budget is even applied. Let the asynchronous open job own network
        // existence/permission validation; only local paths are checked here.
        if (!networkPath) {
            const auto attributes = GetFileAttributesW(full.data());
            if (SeekProfileEnabled()) {
                std::fprintf(stderr,
                    "[seek-profile] normalize full=%ls attrs=0x%lx lastError=%lu\n",
                    full.data(), static_cast<unsigned long>(attributes),
                    static_cast<unsigned long>(GetLastError()));
            }
            if (attributes == INVALID_FILE_ATTRIBUTES) {
                error = "The path must identify an existing regular media file.";
                return false;
            }
            if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                // Cloud sync clients expose not-yet-downloaded files as reparse
                // points. Opening one would either fail here or trigger a
                // synchronous hydration with no deadline/cancel on the caller's
                // thread, so reject it explicitly instead of blocking playback.
                error = "Reparse-point media (cloud placeholder, symlink, or junction) "
                    "is not supported; download the file locally first.";
                return false;
            }
        }
        normalized = ToUtf8(full.data());
        return !normalized.empty();
    } catch (...) {
        error = "The media path could not be normalized.";
        return false;
    }
}
}

bool PlayerSession::NormalizeLocalPath(const char* path, std::string& normalized, std::string& error) noexcept {
    return NormalizeMediaPath(path, false, normalized, error);
}

bool PlayerSession::NormalizeNetworkPath(const char* path, std::string& normalized, std::string& error) noexcept {
    return NormalizeMediaPath(path, true, normalized, error);
}
