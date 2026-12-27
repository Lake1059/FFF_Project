#include "pch.h"
#include "3FP/Render/D3D12/D3D12VideoRenderer.h"
#include "3FP/Render/D3D12/BackdropBlurBytecode.h"
#include "3FP/Render/ShaderBytecode.h"

#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d12va.h>
}

#pragma comment(lib, "d3d12.lib")

#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
extern "C" void FFF_ZCDirect(std::uint64_t, std::uint64_t) noexcept;
extern "C" void FFF_ZCDecoderSet(std::uint64_t) noexcept;
extern "C" void FFF_ZCCopyFrame(std::uint64_t, std::uint64_t) noexcept;
extern "C" void FFF_ZCCopyCall(std::uint64_t, std::uint64_t, std::uint64_t) noexcept;
extern "C" void FFF_ZCBarrier(std::uint64_t) noexcept;
extern "C" void FFF_ZCDecodedTex(std::uint64_t, std::uint64_t, std::uint64_t) noexcept;
extern "C" void FFF_ZCGpuCopy(std::uint64_t) noexcept;
extern "C" void FFF_ZCColorConvert(std::uint64_t kind) noexcept;
#endif

namespace {
constexpr UINT64 MiB = 1024 * 1024;
constexpr UINT64 MaxCpuBuffers = 640 * MiB;
constexpr UINT64 RetainedReadbackBytes = 8 * MiB;
constexpr UINT ConstantStride = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;

bool DecoderExclusiveEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_D3D12_DECODER_EXCLUSIVE", value, 8);
        const bool on = written > 0 && written < 8 && value[0] == L'1';
        if (on) std::fprintf(stderr, "[d3d12] decoder surfaces are exclusive (diagnostic)\n");
        return on;
    }();
    return enabled;
}

// Reasons a frame can leave the direct decoder-surface path. One bit each in
// D3D12VideoRenderer::noticedDirectBits_, so every reason is recorded at most
// once per playback in the host's in-memory notice list.
enum DirectNoticeBit : std::uint32_t {
    DirectNoticeGeometry = 0,
    DirectNoticeBridge,
    DirectNoticeCpuPlanes,
    DirectNoticeAuxNotImportable,
    DirectNoticeAuxMismatch,
    DirectNoticeDrawFallback,
    DirectNoticeNvidiaUnavailable,
    DirectNoticeNvidiaNoOutput,
    DirectNoticeScaleBudget,
    DirectNoticeNvidiaInitFailed,
};

// One-shot notice for a decision that moves frames off the direct
// decoder-surface path. Two independent "first time" gates:
//  - `consoleOnce` (process-wide): stderr + OutputDebugString, at most one line
//    per reason per process for diagnostics; static flags are process-wide so
//    the packaged player never floods a log.
//  - `bits` (per playback, reset by ResetVideo/ResetDiagnosticNotices): records
//    the reason once into the host's in-memory notice list (media info view,
//    never written to disk).
// The message is formatted only when one of the gates fires, so a stream that
// stays on the fallback path pays one relaxed atomic operation per frame.
template <class Format>
void NoteDirectDiagnostic(std::atomic<std::uint32_t>& bits, const std::uint32_t bit,
    D3D12VideoRenderer::DiagnosticSink sink, void* sinkContext,
    std::atomic<bool>& consoleOnce, Format&& format) noexcept {
    const auto flag = 1u << bit;
    bool expected = false;
    const bool firstConsole =
        consoleOnce.compare_exchange_strong(expected, true, std::memory_order_relaxed);
    const bool firstPlayback = (bits.fetch_or(flag, std::memory_order_relaxed) & flag) == 0;
    if (!firstConsole && !firstPlayback) return;
    char text[224]{};
    format(text, sizeof(text));
    if (firstPlayback && sink != nullptr) sink(sinkContext, text);
    if (firstConsole) {
        std::fprintf(stderr, "[d3d12] %s\n", text);
        OutputDebugStringA("[3FP] ");
        OutputDebugStringA(text);
        OutputDebugStringA("\n");
    }
}

UINT64 Elapsed100ns(const std::chrono::steady_clock::time_point start) noexcept {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count() / 100;
}

DXGI_RATIONAL FrameRateRational(const double hz) noexcept {
    if (!(hz > 0.0) || !std::isfinite(hz)) return {60, 1};
    auto numerator = static_cast<UINT>(std::lround(std::clamp(hz, 1.0, 240.0) * 1000.0));
    UINT denominator = 1000;
    auto a = numerator;
    auto b = denominator;
    while (b != 0) {
        const auto remainder = a % b;
        a = b;
        b = remainder;
    }
    const auto divisor = a != 0 ? a : 1;
    return {numerator / divisor, denominator / divisor};
}

// 0 = process at target size, 1080/1440 = cap the TrueHDR pass, 1 = source size.
// The high-frame-rate 4K path defaults to 1080p because TrueHDR at 3836x1921
// costs ~40 ms; the picture shader already does the final upscale.
UINT TrueHdrMaxDimension() noexcept {
    static const UINT value = [] {
        wchar_t text[16]{};
        const auto written = GetEnvironmentVariableW(
            L"FFF3FP_TRUEHDR_MAX_DIM", text, ARRAYSIZE(text));
        if (written == 0 || written >= ARRAYSIZE(text)) return 1080u;
        if (_wcsicmp(text, L"source") == 0 || _wcsicmp(text, L"src") == 0) return 1u;
        return static_cast<UINT>(_wtoi(text));
    }();
    return value;
}

bool TrueHdrForceEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t text[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_TRUEHDR_FORCE", text, ARRAYSIZE(text));
        return written > 0 && text[0] == L'1';
    }();
    return enabled;
}

UINT OutputIndex(const DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: return 0;
    case DXGI_FORMAT_R10G10B10A2_UNORM: return 1;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return 2;
    default: return UINT_MAX;
    }
}

D3D12_RESOURCE_DESC TextureDesc(const UINT width, const UINT height, const DXGI_FORMAT format,
    const D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE, const UINT depth = 1) noexcept {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = depth == 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE2D : D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = static_cast<UINT16>(depth);
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Flags = flags;
    return desc;
}

D3D12_HEAP_PROPERTIES Heap(const D3D12_HEAP_TYPE type) noexcept {
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = type;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    return heap;
}

// Process-wide D3D12 texture/back-buffer ledger. One window used to size its
// own allocations against the whole adapter budget, so N windows could each
// pass CanAllocateLocal() and then evict one another. This is deliberately a
// soft ledger: decoder DPB surfaces are not visible here, but every renderer
// texture and swap-chain buffer is.
std::atomic<std::uint64_t> gD3D12TextureBytes{0};

void AddD3D12Vram(const std::uint64_t bytes) noexcept {
    if (bytes != 0) gD3D12TextureBytes.fetch_add(bytes, std::memory_order_relaxed);
}

void ReleaseD3D12Vram(const std::uint64_t bytes) noexcept {
    if (bytes == 0) return;
    auto current = gD3D12TextureBytes.load(std::memory_order_relaxed);
    while (current >= bytes) {
        if (gD3D12TextureBytes.compare_exchange_weak(current, current - bytes,
                std::memory_order_relaxed)) return;
    }
}

bool GlobalVramLedgerEnabled() noexcept {
    static const bool enabled = [] {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_D3D12_GLOBAL_VRAM", value, 8);
        return !(written > 0 && written < 8 && value[0] == L'0');
    }();
    return enabled;
}

}

D3D12VideoRenderer::~D3D12VideoRenderer() {
    if (textContext_) {
        textContext_->ClearState();
        textContext_->Flush();
    }
    (void)DrainQueue();
    for (auto& slot : uploads_) {
        av_buffer_unref(&slot.decoded);
        av_buffer_unref(&slot.elDecoded);
    }
    for (auto& slot : draws_) {
        av_buffer_unref(&slot.decoded);
        av_buffer_unref(&slot.elDecoded);
    }
    av_buffer_unref(&directFrameRef_);
    av_buffer_unref(&elDirectFrameRef_);
    // Member ComPtrs are about to release every texture/back buffer; remove
    // their bytes from the process ledger in one step.
    ReleaseD3D12Vram(stats_.localBytes + backBufferBytes_);
    stats_.localBytes = 0;
    backBufferBytes_ = 0;
    if (nvidiaSourceFenceHandle_ != nullptr) CloseHandle(nvidiaSourceFenceHandle_);
    if (event_ != nullptr) CloseHandle(event_);
}

HRESULT D3D12VideoRenderer::Initialize(IDXGIAdapter* adapter) noexcept {
    auto hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device_));
    if (FAILED(hr)) return hr;
    if (adapter != nullptr) (void)adapter->QueryInterface(IID_PPV_ARGS(&budgetAdapter_));
    D3D12_COMMAND_QUEUE_DESC queue{};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(hr = device_->CreateCommandQueue(&queue, IID_PPV_ARGS(&queue_))) ||
        FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
        return hr;
    queue_->SetName(L"3FP D3D12 graphics queue");
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event_ == nullptr) return HRESULT_FROM_WIN32(GetLastError());
    // The bridge is optional: a machine without NVIDIA extensions must still
    // render through D3D12 normally. Keep the shared source fence whenever the
    // device supports it, and let the bridge initialize lazily.
    if (SUCCEEDED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED,
            IID_PPV_ARGS(&nvidiaSourceFence_)))) {
        hr = device_->CreateSharedHandle(nvidiaSourceFence_.Get(), nullptr, GENERIC_ALL,
            nullptr, &nvidiaSourceFenceHandle_);
    }
    if (FAILED(hr)) {
        nvidiaSourceFence_.Reset();
        if (nvidiaSourceFenceHandle_ != nullptr) {
            CloseHandle(nvidiaSourceFenceHandle_);
            nvidiaSourceFenceHandle_ = nullptr;
        }
        hr = S_OK;
    }
    const auto allocator = [this](Slot& slot) noexcept {
        return device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
    };
    for (auto& slot : draws_) if (FAILED(hr = allocator(slot))) return hr;
    for (auto& slot : uploads_) if (FAILED(hr = allocator(slot))) return hr;
    if (FAILED(hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            draws_[0].allocator.Get(), nullptr, IID_PPV_ARGS(&commands_))) ||
        FAILED(hr = commands_->Close())) return hr;

    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    heap.NumDescriptors = DrawSlots * DescriptorsPerDraw;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(hr = device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&views_)))) return hr;
    viewStride_ = device_->GetDescriptorHandleIncrementSize(heap.Type);
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.NumDescriptors = DrawSlots * RtvsPerDraw;
    heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(hr = device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&targets_)))) return hr;
    targetStride_ = device_->GetDescriptorHandleIncrementSize(heap.Type);
    // Fresh heaps invalidate any descriptor cached by a previous initialization.
    ++descriptorEpoch_;

    // Opt-in sampling avoids timestamp query traffic during ordinary playback.
    wchar_t timing[2]{};
    if (GetEnvironmentVariableW(L"FFF3FP_D3D12_GPU_TIMING", timing, ARRAYSIZE(timing)) == 1 &&
        timing[0] == L'1' && SUCCEEDED(queue_->GetTimestampFrequency(&timestampHz_))) {
        D3D12_QUERY_HEAP_DESC query{};
        query.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        query.Count = MaxBufferCount * 2;
        if (FAILED(device_->CreateQueryHeap(&query, IID_PPV_ARGS(&timestamps_))) ||
            FAILED(EnsureBuffer(timestampReadback_, query.Count * sizeof(UINT64), D3D12_HEAP_TYPE_READBACK)))
            timestamps_.Reset();
    }
    return S_OK;
}

HRESULT D3D12VideoRenderer::DeviceStatus() const noexcept {
    return device_ ? device_->GetDeviceRemovedReason() : S_OK;
}

void D3D12VideoRenderer::SetNvidiaRequests(
    const NvidiaD3D12VideoBridge::Request& request) noexcept {
    nvidiaRequest_ = request;
}

void D3D12VideoRenderer::ResetNvidiaFailures() noexcept {
    if (nvidiaBridge_) nvidiaBridge_->ResetFailures();
    nvidiaStatus_.lastHr = S_OK;
    nvidiaStatus_.lastStage = "";
    nvidiaBridgeFailures_ = 0;
    nvidiaBridgeRetryCountdown_ = 0;
    nvidiaBridgeDisabled_ = false;
}

namespace {
// Fill the geometry/source facts from the current frame request so status reads
// stay meaningful even when Process() is skipped or has not run yet. Target axes
// match Process()'s rotation-adjusted swap.
void ApplyNvidiaRequestFields(NvidiaD3D12VideoBridge::Status& status,
    const NvidiaD3D12VideoBridge::Request& request) noexcept {
    status.sourceWidth = request.sourceWidth;
    status.sourceHeight = request.sourceHeight;
    UINT targetW = request.targetWidth;
    UINT targetH = request.targetHeight;
    if ((request.rotation & 1u) != 0) std::swap(targetW, targetH);
    status.targetWidth = targetW;
    status.targetHeight = targetH;
    status.hdrOutputAvailable = request.hdrOutputAvailable;
    status.sourceSdr = request.sourceSdr;
}
} // namespace

void D3D12VideoRenderer::MarkNvidiaBridgeSkipped(const char* stage) noexcept {
    nvidiaStatus_.vsrActive = false;
    nvidiaStatus_.hdrActive = false;
    nvidiaStatus_.hdrRgbActive = false;
    nvidiaStatus_.vsrYieldedToHdr = false;
    nvidiaStatus_.vsrNotUpscaling = false;
    nvidiaStatus_.vsrResolutionOutOfRange = false;
    nvidiaStatus_.lastHr = S_OK;
    nvidiaStatus_.lastStage = stage != nullptr ? stage : "frame bypassed the NVIDIA bridge";
    nvidiaStatus_.initialized = nvidiaBridge_ != nullptr;
    nvidiaStatus_.outputWidth = 0;
    nvidiaStatus_.outputHeight = 0;
    nvidiaStatus_.outputFormat = DXGI_FORMAT_UNKNOWN;
    ApplyNvidiaRequestFields(nvidiaStatus_, nvidiaRequest_);
}

void D3D12VideoRenderer::MarkNvidiaBridgeFailed(const HRESULT hr) noexcept {
    nvidiaStatus_.vsrActive = false;
    nvidiaStatus_.hdrActive = false;
    nvidiaStatus_.hdrRgbActive = false;
    nvidiaStatus_.vsrYieldedToHdr = false;
    nvidiaStatus_.vsrNotUpscaling = false;
    nvidiaStatus_.vsrResolutionOutOfRange = false;
    nvidiaStatus_.lastHr = hr;
    nvidiaStatus_.lastStage = "D3D12 submission failed after NVIDIA bridge";
    nvidiaStatus_.outputWidth = 0;
    nvidiaStatus_.outputHeight = 0;
    nvidiaStatus_.outputFormat = DXGI_FORMAT_UNKNOWN;
}

HRESULT D3D12VideoRenderer::Wait(const UINT64 value) noexcept {
    if (FAILED(submissionError_)) return submissionError_;
    if (value == 0) return S_OK;
    const auto completed = fence_->GetCompletedValue();
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (completed >= value) return S_OK;
    const auto start = std::chrono::steady_clock::now();
    const auto hr = fence_->SetEventOnCompletion(value, event_);
    if (FAILED(hr)) return hr;
    const auto wait = WaitForSingleObject(event_, 2000);
    stats_.wait100ns += Elapsed100ns(start);
    if (wait == WAIT_OBJECT_0 && fence_->GetCompletedValue() >= value) return DeviceStatus();
    return wait == WAIT_FAILED ? HRESULT_FROM_WIN32(GetLastError()) : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
}

void D3D12VideoRenderer::Reclaim() noexcept {
    if (!fence_) return;
    const auto completed = fence_->GetCompletedValue();
    for (auto& slot : uploads_) if (slot.fence <= completed) {
        av_buffer_unref(&slot.decoded);
        av_buffer_unref(&slot.elDecoded);
    }
    for (UINT index = 0; index < DrawSlots; ++index)
        if (draws_[index].fence <= completed) {
            av_buffer_unref(&draws_[index].decoded);
            av_buffer_unref(&draws_[index].elDecoded);
        }
    for (UINT index = 0; index < OverlayCount; ++index)
        if (retiredFences_[index] <= completed) Release(retiredOverlays_[index]);
    if (!timestamps_ || completed == UINT64_MAX) return;
    for (UINT index = 0; index < bufferCount_; ++index) {
        auto& slot = draws_[index];
        if (slot.timestamp && slot.fence <= completed) {
            const auto offset = index * 2 * sizeof(UINT64);
            D3D12_RANGE range{offset, offset + 2 * sizeof(UINT64)};
            void* mapped = nullptr;
            if (SUCCEEDED(timestampReadback_.resource->Map(0, &range, &mapped))) {
                const auto* ticks = static_cast<const UINT64*>(mapped) + index * 2;
                if (ticks[1] >= ticks[0] && timestampHz_ > 0) {
                    stats_.gpu100ns += static_cast<UINT64>(
                        static_cast<double>(ticks[1] - ticks[0]) * 1e7 / timestampHz_);
                    ++stats_.gpuSamples;
                }
                D3D12_RANGE noWrite{};
                timestampReadback_.resource->Unmap(0, &noWrite);
            }
            slot.timestamp = false;
        }
    }
}

HRESULT D3D12VideoRenderer::Drain() noexcept {
    const auto hr = Wait(value_);
    if (SUCCEEDED(hr)) Reclaim();
    return hr;
}

HRESULT D3D12VideoRenderer::DrainQueue() noexcept {
    // The fence attached to a command list precedes DXGI Present, and a
    // D3D11On12 flush can also submit work outside our command lists. A new
    // queue-tail signal is required before ResizeBuffers or device teardown.
    if (!queue_ || !fence_ || !event_) return S_OK;
    if (FAILED(submissionError_)) return submissionError_;
    submissionError_ = queue_->Signal(fence_.Get(), value_ + 1);
    if (FAILED(submissionError_)) return submissionError_;
    ++value_;
    return Drain();
}

HRESULT D3D12VideoRenderer::Begin(Slot& slot) noexcept {
    auto hr = Wait(slot.fence);
    if (FAILED(hr)) return hr;
    Reclaim();
    hr = slot.allocator->Reset();
    if (SUCCEEDED(hr)) viewportDirty_ = true;
    return FAILED(hr) ? hr : commands_->Reset(slot.allocator.Get(), nullptr);
}

HRESULT D3D12VideoRenderer::Execute(Slot& slot) noexcept {
    const auto close = commands_->Close();
    if (FAILED(close)) return close;
    ID3D12CommandList* lists[] = {commands_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    submissionError_ = queue_->Signal(fence_.Get(), value_ + 1);
    if (SUCCEEDED(submissionError_)) slot.fence = ++value_;
    return submissionError_;
}

bool D3D12VideoRenderer::CanAllocateLocal(const UINT64 bytes) const noexcept {
    const auto tracked = GlobalVramLedgerEnabled()
        ? gD3D12TextureBytes.load(std::memory_order_relaxed)
        : stats_.localBytes + backBufferBytes_;
    if (bytes == UINT64_MAX || bytes > UINT64_MAX - tracked) return false;
    if (!budgetAdapter_) return true;
    DXGI_QUERY_VIDEO_MEMORY_INFO memory{};
    if (FAILED(budgetAdapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory)) ||
        memory.Budget == 0) return true;
    const auto reserve = std::clamp(memory.Budget / 8, 64 * MiB, 512 * MiB);
    const auto used = std::max(memory.CurrentUsage, tracked);
    return memory.Budget > reserve && used <= memory.Budget - reserve &&
        bytes <= memory.Budget - reserve - used;
}

HRESULT D3D12VideoRenderer::EnsureTexture(Texture& texture, const D3D12_RESOURCE_DESC& desc,
    const D3D12_RESOURCE_STATES initial, const bool shared) noexcept {
    const auto& current = texture.desc;
    if (texture.resource && texture.sharedHeap == shared && desc.Width == current.Width &&
        desc.Height == current.Height &&
        desc.DepthOrArraySize == current.DepthOrArraySize && desc.Format == current.Format &&
        desc.Flags == current.Flags) return S_OK;
    if (texture.resource) {
        const auto hr = Drain();
        if (FAILED(hr)) return hr;
        Release(texture);
        // The bridge caches the shared NT handle and the D3D11 texture opened
        // from it. A re-created decoded/EL surface must invalidate that cache,
        // otherwise the next Process() can sample an old allocation.
        if (nvidiaBridge_ && (&texture == &decodedTexture_ || &texture == &elTexture_))
            nvidiaBridge_->Reset();
    }
    const auto bytes = device_->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    if (!CanAllocateLocal(bytes)) return E_OUTOFMEMORY;
    const auto heap = Heap(D3D12_HEAP_TYPE_DEFAULT);
    const auto heapFlags = shared ? D3D12_HEAP_FLAG_SHARED : D3D12_HEAP_FLAG_NONE;
    const auto hr = device_->CreateCommittedResource(&heap, heapFlags, &desc,
        initial, nullptr, IID_PPV_ARGS(&texture.resource));
    if (FAILED(hr)) return hr;
    if (shared) {
        auto shareHr = device_->CreateSharedHandle(texture.resource.Get(), nullptr, GENERIC_ALL,
            nullptr, &texture.sharedHandle);
        if (FAILED(shareHr)) {
            texture.resource.Reset();
            return shareHr;
        }
    }
    texture.desc = desc;
    texture.bytes = bytes;
    texture.sharedHeap = shared;
    stats_.localBytes += bytes;
    AddD3D12Vram(bytes);
    texture.resource->SetName(L"3FP D3D12 owned texture");
    return S_OK;
}

void D3D12VideoRenderer::Release(Texture& texture) noexcept {
    if (texture.sharedHandle != nullptr) CloseHandle(texture.sharedHandle);
    stats_.localBytes -= texture.bytes;
    ReleaseD3D12Vram(texture.bytes);
    texture = {};
    ++descriptorEpoch_;
}

HRESULT D3D12VideoRenderer::EnsureBuffer(Buffer& buffer, const UINT64 size,
    const D3D12_HEAP_TYPE type) noexcept {
    if (buffer.size >= size) return S_OK;
    Release(buffer);
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto bytes = device_->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
    if (bytes > MaxCpuBuffers || stats_.uploadBytes + stats_.readbackBytes > MaxCpuBuffers - bytes)
        return E_OUTOFMEMORY;
    const auto heap = Heap(type);
    // Upload/readback 的内容在首次使用前会被完整写入或读回，不需要驱动清零。
    // 这主要削掉大缓冲首次分配时的同步清零，不改变稳态带宽。
    const auto heapFlags = D3D12_HEAP_FLAG_CREATE_NOT_ZEROED;
    auto hr = device_->CreateCommittedResource(&heap, heapFlags, &desc,
        type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&buffer.resource));
    if (FAILED(hr)) return hr;
    if (type == D3D12_HEAP_TYPE_UPLOAD) {
        D3D12_RANGE noRead{};
        void* mapped = nullptr;
        hr = buffer.resource->Map(0, &noRead, &mapped);
        if (FAILED(hr)) { buffer.resource.Reset(); return hr; }
        buffer.mapped = static_cast<std::uint8_t*>(mapped);
        stats_.uploadBytes += bytes;
    } else {
        stats_.readbackBytes += bytes;
    }
    buffer.size = size;
    buffer.bytes = bytes;
    buffer.resource->SetName(type == D3D12_HEAP_TYPE_UPLOAD ? L"3FP D3D12 upload buffer" :
        L"3FP D3D12 readback buffer");
    return S_OK;
}

void D3D12VideoRenderer::Release(Buffer& buffer) noexcept {
    if (buffer.mapped != nullptr) {
        buffer.resource->Unmap(0, nullptr);
        stats_.uploadBytes -= buffer.bytes;
    } else {
        stats_.readbackBytes -= buffer.bytes;
    }
    buffer = {};
}

D3D12VideoRenderer::Stats D3D12VideoRenderer::GetStats() noexcept {
    Reclaim();
    auto result = stats_;
    result.localBytes += backBufferBytes_;
    return result;
}

void D3D12VideoRenderer::SetSwapChainBufferCount(const UINT count) noexcept {
    bufferCount_ = count < 2 ? 2 : (count > MaxBufferCount ? MaxBufferCount : count);
}

HRESULT D3D12VideoRenderer::PrepareBuffers(IDXGISwapChain4* chain) noexcept {
    auto hr = S_OK;
    ++descriptorEpoch_;
    // A second PrepareBuffers() without ReleaseBuffers() replaces the array;
    // keep the process ledger symmetric with what is actually resident.
    ReleaseD3D12Vram(backBufferBytes_);
    backBufferBytes_ = 0;
    for (UINT index = 0; index < bufferCount_; ++index) {
        auto& buffer = backBuffers_[index];
        hr = chain->GetBuffer(index, IID_PPV_ARGS(buffer.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            // GetBuffer(k) can fail after 0..k-1 succeeded. Leaving those COM
            // references and their ledger entries behind turns the next Submit
            // into DXGI_ERROR_INVALID_CALL and hides the real allocation failure.
            backBuffers_ = {};
            ReleaseD3D12Vram(backBufferBytes_);
            backBufferBytes_ = 0;
            return hr;
        }
        buffer->SetName(L"3FP D3D12 swap-chain buffer");
        auto desc = buffer->GetDesc();
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        const auto bytes = device_->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        if (bytes != UINT64_MAX) {
            backBufferBytes_ += bytes;
            AddD3D12Vram(bytes);
        }
    }
    hr = PreparePipelines(backBuffers_[0]->GetDesc().Format);
    if (FAILED(hr)) {
        // The chain is unusable without a pipeline; release the references as a
        // unit so a retry starts from an empty array rather than a half-filled one.
        backBuffers_ = {};
        ReleaseD3D12Vram(backBufferBytes_);
        backBufferBytes_ = 0;
    }
    return hr;
}

HRESULT D3D12VideoRenderer::ReleaseBuffers() noexcept {
    if (textContext_) textContext_->Flush();
    const auto hr = DrainQueue();
    if (FAILED(hr)) return hr;
    ReleaseD3D12Vram(backBufferBytes_);
    backBuffers_ = {};
    backBufferBytes_ = 0;
    ++descriptorEpoch_;
    Release(readTarget_);
    Release(readback_);
    return S_OK;
}

HRESULT D3D12VideoRenderer::ResetVideo() noexcept {
    const auto hr = Drain();
    if (FAILED(hr)) return hr;
    // The bridge caches the decode texture, processor and shared output ring.
    // Keeping them across ResetVideo would let the next clip reuse a stale
    // input handle after the decoder texture was released.
    if (nvidiaBridge_) nvidiaBridge_->Reset();
    nvidiaDrawActive_ = false;
    nvidiaOutput_ = nullptr;
    nvidiaOutputSlot_ = UINT_MAX;
    nvidiaBridgeFailures_ = 0;
    nvidiaBridgeRetryCountdown_ = 0;
    nvidiaBridgeDisabled_ = false;
    for (auto& texture : textures_) Release(texture);
    Release(decodedTexture_);
    decodedTextureFenceValue_ = 0;
    Release(elTexture_);
    elPacked_ = false;
    directDecoded_.Reset();
    directFence_.Reset();
    av_buffer_unref(&directFrameRef_);
    directDecodeActive_ = false;
    directFallbackPending_ = false;
    elDirectActive_ = false;
    elDirectDecoded_.Reset();
    elDirectFence_.Reset();
    av_buffer_unref(&elDirectFrameRef_);
    Release(readTarget_);
    Release(readback_);
    for (auto& slot : uploads_) Release(slot.buffer);
    for (auto& scale : scales_) {
        for (auto& pass : scale.passes) Release(pass.texture);
        scale = {};
    }
    for (auto& texture : backdrop_) Release(texture);
    ++pictureGeneration_;
    scaledGeneration_ = backdropGeneration_ = 0;
    decodedActive_ = false;
    // New playback starts with a clean per-playback notice history; the host
    // notice list itself is cleared by PlayerSession when a media opens.
    noticedDirectBits_.store(0, std::memory_order_relaxed);
    stats_.draws = stats_.scalePasses = stats_.overlayDraws = stats_.scaleBudgetSkips = 0;
    stats_.wait100ns = stats_.gpu100ns = stats_.gpuSamples = stats_.scaleCpu100ns = 0;
    return S_OK;
}

void D3D12VideoRenderer::SetDiagnosticSink(const DiagnosticSink sink, void* const context) noexcept {
    diagnosticSink_ = sink;
    diagnosticSinkContext_ = context;
}

void D3D12VideoRenderer::ResetDiagnosticNotices() noexcept {
    noticedDirectBits_.store(0, std::memory_order_relaxed);
}

void D3D12VideoRenderer::TrimCachesForPause() noexcept {
    if (!device_) return;
    if (FAILED(Drain())) return;
    // The bridge owns a second D3D11 device, a processor and a 2-3 slot output
    // ring. None of it is needed to keep the paused back buffer on screen, and
    // all of it is recreated on the first resumed frame.
    if (nvidiaBridge_) nvidiaBridge_->Reset();
    nvidiaDrawActive_ = false;
    nvidiaOutput_ = nullptr;
    nvidiaOutputSlot_ = UINT_MAX;
    nvidiaStatus_.vsrActive = false;
    nvidiaStatus_.hdrActive = false;
    nvidiaStatus_.hdrRgbActive = false;
    nvidiaStatus_.vsrYieldedToHdr = false;
    nvidiaStatus_.vsrNotUpscaling = false;
    nvidiaStatus_.vsrResolutionOutOfRange = false;
    nvidiaStatus_.outputWidth = 0;
    nvidiaStatus_.outputHeight = 0;
    nvidiaStatus_.outputFormat = DXGI_FORMAT_UNKNOWN;
    // Keep textures_/decodedTexture_/elTexture_: they are the pixels the paused
    // presenter may re-present. Everything below is a cache or a staging copy.
    for (auto& slot : uploads_) {
        Release(slot.buffer);
        av_buffer_unref(&slot.decoded);
        av_buffer_unref(&slot.elDecoded);
        slot.fence = 0;
    }
    for (auto& scale : scales_) {
        for (auto& pass : scale.passes) Release(pass.texture);
        scale = {};
    }
    for (auto& texture : backdrop_) Release(texture);
    for (auto& texture : retiredOverlays_) Release(texture);
    for (auto& fence : retiredFences_) fence = 0;
    Release(readTarget_);
    Release(readback_);
    scaledGeneration_ = backdropGeneration_ = 0;
}

void D3D12VideoRenderer::Transition(ID3D12Resource* resource, const D3D12_RESOURCE_STATES before,
    const D3D12_RESOURCE_STATES after) noexcept {
    if (before == after) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    commands_->ResourceBarrier(1, &barrier);
}

bool D3D12VideoRenderer::CanImport(const AVFrame* frame) const noexcept {
    if (!frame || frame->format != AV_PIX_FMT_D3D12 || !frame->data[0] || !frame->buf[0]) return false;
    const auto* decoded = reinterpret_cast<const AVD3D12VAFrame*>(frame->data[0]);
    if (!decoded->texture || !decoded->sync_ctx.fence || !frame->hw_frames_ctx) return false;
    ComPtr<ID3D12Device> owner;
    if (FAILED(decoded->texture->GetDevice(IID_PPV_ARGS(&owner))) || owner.Get() != device_.Get())
        return false;
    const auto desc = decoded->texture->GetDesc();
    return decoded->subresource_index >= 0 && decoded->subresource_index < desc.DepthOrArraySize &&
        ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0 ||
            DecoderExclusiveEnabled()) &&
        desc.MipLevels == 1 && (desc.Format == DXGI_FORMAT_NV12 || desc.Format == DXGI_FORMAT_P010) &&
        static_cast<UINT>(frame->width) <= desc.Width && static_cast<UINT>(frame->height) <= desc.Height;
}

bool D3D12VideoRenderer::CanImportAuxiliary(const AVFrame* frame) const noexcept {
    if (!CanImport(frame)) return false;
    const auto* decoded = reinterpret_cast<const AVD3D12VAFrame*>(frame->data[0]);
    return decoded->texture->GetDesc().Format == DXGI_FORMAT_P010;
}

HRESULT D3D12VideoRenderer::UploadPicture(std::span<const UploadPlane, ResourceCount> planes,
    const AVFrame* decoded, UINT64& bytes, const AVFrame* elDecoded,
    const bool directDecodeAllowed, const DXGI_FORMAT cpuBridgeFormat) noexcept {
    return Upload(planes, decoded, true, bytes, elDecoded, directDecodeAllowed, cpuBridgeFormat);
}

HRESULT D3D12VideoRenderer::UpdateColorResources(std::span<const UploadPlane, ResourceCount> planes) noexcept {
    UINT64 bytes = 0;
    return Upload(planes, nullptr, false, bytes);
}

HRESULT D3D12VideoRenderer::Upload(std::span<const UploadPlane, ResourceCount> planes,
    const AVFrame* decoded, const bool replacePicture, UINT64& bytes,
    const AVFrame* elDecoded, const bool directDecodeAllowed,
    const DXGI_FORMAT cpuBridgeFormat) noexcept {
    bytes = 0;
    (void)ElVerifyEnabled();
    // CPU-uploaded 4:2:0 NV12 / P010 planes can also feed the NVIDIA bridge on
    // D3D12: pack the R8/R8G8 (or R16/R16G16) textures into the shared NV12/P010
    // decodedTexture_ below instead of rejecting every non-decoder surface.
    bool cpuPackedBridge = false;
    UINT packedWidth = 0, packedHeight = 0;
    if (!decoded && replacePicture && cpuBridgeFormat != DXGI_FORMAT_UNKNOWN &&
        NeedsNvidiaBridgeSource() &&
        planes[0].data != nullptr && planes[1].data != nullptr &&
        (cpuBridgeFormat == DXGI_FORMAT_NV12
            ? (planes[0].format == DXGI_FORMAT_R8_UNORM && planes[1].format == DXGI_FORMAT_R8G8_UNORM)
            : (cpuBridgeFormat == DXGI_FORMAT_P010 &&
                planes[0].format == DXGI_FORMAT_R16_UNORM && planes[1].format == DXGI_FORMAT_R16G16_UNORM))) {
        const auto w = planes[0].width;
        const auto h = planes[0].height;
        if (w != 0 && h != 0 && (w & 1u) == 0 && (h & 1u) == 0 &&
            planes[1].width == w / 2u && planes[1].height == h / 2u) {
            cpuPackedBridge = true;
            packedWidth = w;
            packedHeight = h;
        }
    }
    auto& slot = uploads_[uploadIndex_];
    auto hr = Wait(slot.fence);
    if (FAILED(hr)) return hr;
    Reclaim();
    if (replacePicture) {
        // Keep exactly one source representation resident. This only drains
        // on a source-layout change (e.g. hardware decoder fallback).
        bool retire = !decoded && !cpuPackedBridge && decodedTexture_.resource;
        for (UINT i = 0; i < VideoPlaneCount; ++i)
            retire = retire || (!planes[i].data && textures_[i].resource);
        if (retire) {
            if (FAILED(hr = Drain())) return hr;
            if (!decoded && !cpuPackedBridge) {
                Release(decodedTexture_);
                decodedTextureFenceValue_ = 0;
            }
            for (UINT i = 0; i < VideoPlaneCount; ++i)
                if (!planes[i].data) Release(textures_[i]);
        }
    }
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, ResourceCount> footprints{};
    std::array<UINT, ResourceCount> rows{};
    std::array<UINT64, ResourceCount> rowBytes{};
    UINT64 end = 0;
    for (UINT i = 0; i < ResourceCount; ++i) {
        const auto& plane = planes[i];
        if (!plane.data) continue;
        if (!plane.width || !plane.height || !plane.depth || plane.depth > 2048) return E_INVALIDARG;
        const auto desc = TextureDesc(plane.width, plane.height, plane.format,
            D3D12_RESOURCE_FLAG_NONE, plane.depth);
        const auto offset = (end + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
            ~(static_cast<UINT64>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) - 1);
        UINT64 size = 0;
        device_->GetCopyableFootprints(&desc, 0, 1, offset, &footprints[i], &rows[i], &rowBytes[i], &size);
        if (size > MaxCpuBuffers || offset > MaxCpuBuffers - size ||
            plane.rowPitch < -PTRDIFF_MAX ||
            static_cast<UINT64>(plane.rowPitch < 0 ? -plane.rowPitch : plane.rowPitch) < rowBytes[i])
            return E_INVALIDARG;
        end = offset + size;
        hr = EnsureTexture(textures_[i], desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (FAILED(hr)) return hr;
    }

    const AVD3D12VAFrame* surface = nullptr;
    UINT copyWidth = 0, copyHeight = 0;
    bool direct = false;
    if (decoded) {
        if (!CanImport(decoded)) return DXGI_ERROR_UNSUPPORTED;
        surface = reinterpret_cast<const AVD3D12VAFrame*>(decoded->data[0]);
        const auto source = surface->texture->GetDesc();
        copyWidth = (static_cast<UINT>(decoded->width) + 1u) & ~1u;
        copyHeight = (static_cast<UINT>(decoded->height) + 1u) & ~1u;
        if (copyWidth > source.Width || copyHeight > source.Height) return E_INVALIDARG;
        // Direct sampling binds the decoder surface itself, so the shader takes
        // the sampling extent from GetDimensions(surface) rather than from the
        // visible frame. A surface whose allocation is larger than the frame
        // (coded-size padding, e.g. 1088 rows for a 1080p picture) would make
        // the direct path sample the padding and scale the visible picture
        // differently from the owned copy, which crops to copyWidth x
        // copyHeight. Bind the decoder surface only when its geometry is
        // exactly the owned copy's geometry; otherwise keep the copy.
        const bool surfaceGeometryMatches = source.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            source.Width == copyWidth && source.Height == copyHeight;
        // Direct sampling stays 1:1 on the decoder slice. A present layer either
        // goes direct too (combined array+packed pipeline) or both sides fall back
        // to the owned copy; a mixed array-base / copied-EL pipeline is not built.
        const bool elImportable = elDecoded && CanImportAuxiliary(elDecoded);
        const bool directRequested = directDecodeAllowed && DirectDecodeEnabled();
        const bool directBlockedByBridge = NeedsNvidiaBridgeSource();
        const bool directBlockedByCpuPlanes = planes[0].data || planes[1].data;
        const bool directBlockedByAux = elDecoded && !elImportable;
        direct = directRequested && surfaceGeometryMatches && !directBlockedByBridge &&
            !directBlockedByCpuPlanes && !directBlockedByAux;
        if (directRequested && !direct) {
            const std::uint32_t noticeBit = !surfaceGeometryMatches ? DirectNoticeGeometry :
                directBlockedByBridge ? DirectNoticeBridge :
                directBlockedByCpuPlanes ? DirectNoticeCpuPlanes : DirectNoticeAuxNotImportable;
            static std::atomic<bool> consoleOnce{false};
            NoteDirectDiagnostic(noticedDirectBits_, noticeBit, diagnosticSink_,
                diagnosticSinkContext_, consoleOnce, [&](char* text, const std::size_t size) noexcept {
                    if (!surfaceGeometryMatches)
                        std::snprintf(text, size,
                            "直采被跳过：解码面 %llux%u 与画面 %ux%u 尺寸不一致，已用内部拷贝保留可见区域",
                            static_cast<unsigned long long>(source.Width), source.Height,
                            copyWidth, copyHeight);
                    else if (directBlockedByBridge)
                        std::snprintf(text, size,
                            "直采被跳过：NVIDIA VSR/TrueHDR 接管画面源（内部拷贝供其读取）");
                    else if (directBlockedByCpuPlanes)
                        std::snprintf(text, size,
                            "直采被跳过：本帧由 CPU 平面上传");
                    else
                        std::snprintf(text, size,
                            "直采被跳过：增强层不是可导入的解码面");
                });
        }
        // The bridge opens a shared NT handle on this texture and reads it from
        // its own D3D11 device. Without a bridge request the copy target is only
        // sampled by this renderer: a default heap avoids the shared-heap
        // allocation flags and the ALLOW_RENDER_TARGET metadata entirely.
        const bool bridgeSource = NeedsNvidiaBridgeSource();
        // D3D11's OpenSharedResource1 rejects a D3D12 texture with no bind
        // flags (E_INVALIDARG). ALLOW_RENDER_TARGET is what gives the D3D11
        // view a usable binding; the bridge only ever samples it as a video
        // processor input, so this does not change the texture contents.
        hr = EnsureTexture(decodedTexture_, TextureDesc(copyWidth, copyHeight, source.Format,
                bridgeSource ? (D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) :
                    D3D12_RESOURCE_FLAG_NONE),
            D3D12_RESOURCE_STATE_COMMON, bridgeSource);
        if (FAILED(hr)) return hr;
        // The video decoder can still reference this picture while the copy queue
        // reads it. Its allocation enables simultaneous access. Do not change
        // the decoder surface's state; use COMMON read promotion on our queue.
        slot.decoded = av_buffer_ref(decoded->buf[0]);
        if (!slot.decoded) return E_OUTOFMEMORY;
        if (direct) {
            av_buffer_unref(&directFrameRef_);
            directFrameRef_ = av_buffer_ref(decoded->buf[0]);
            if (!directFrameRef_) return E_OUTOFMEMORY;
            directDecoded_ = surface->texture;
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
            // The direct SRV binds this frame's decoder output texture
            // (surface->texture); record the same pointer so identityMatch
            // proves the bound SRV is the decoder resource, not a CPU copy.
            FFF_ZCDecoderSet(reinterpret_cast<std::uint64_t>(surface->texture));
            FFF_ZCDecodedTex(1, copyWidth, copyHeight);
#endif
            static std::atomic<bool> loggedDirectSurface{false};
            if (GetEnvironmentVariableW(L"FFF3FP_D3D12_NATIVE_VP_DIRECT", nullptr, 0) > 0 &&
                !loggedDirectSurface.exchange(true, std::memory_order_relaxed)) {
                const auto d = surface->texture->GetDesc();
                const auto* framesHw = decoded->hw_frames_ctx != nullptr
                    ? reinterpret_cast<const AVD3D12VAFramesContext*>(
                        reinterpret_cast<const AVHWFramesContext*>(
                            decoded->hw_frames_ctx->data)->hwctx)
                    : nullptr;
                std::fprintf(stderr,
                    "[d3d12] upload surface: texture=%p sub=%d frameFlags=0x%x depth=%u poolArray=%p\n",
                    static_cast<void*>(surface->texture), surface->subresource_index,
                    static_cast<unsigned>(surface->flags), d.DepthOrArraySize,
                    static_cast<void*>(framesHw != nullptr ? framesHw->texture_array : nullptr));
            }
            directFence_ = surface->sync_ctx.fence;
            directFenceValue_ = surface->sync_ctx.fence_value;
            static std::atomic<bool> loggedDirectFence{false};
            if (!loggedDirectFence.exchange(true, std::memory_order_relaxed)) {
                std::fprintf(stderr,
                    "[d3d12] direct fence=%p value=%llu completed=%llu texture=%p\n",
                    static_cast<void*>(surface->sync_ctx.fence),
                    static_cast<unsigned long long>(surface->sync_ctx.fence_value),
                    static_cast<unsigned long long>(surface->sync_ctx.fence != nullptr
                        ? surface->sync_ctx.fence->GetCompletedValue() : 0),
                    static_cast<void*>(surface->texture));
            }
            directSlice_ = surface->subresource_index;
            directWidth_ = copyWidth;
            directHeight_ = copyHeight;
            directFormat_ = source.Format;
            directSimultaneous_ =
                (source.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
            directDecodeActive_ = true;
            directFallbackPending_ = false;
            // Evidence marker for the direct-import regression suite: the
            // renderer actually bound a decoder surface instead of falling
            // back to the owned-copy path. Printed once per process.
            static std::atomic<bool> loggedDirectActive{false};
            if (!loggedDirectActive.exchange(true, std::memory_order_relaxed)) {
                std::fprintf(stderr,
                    "[d3d12] direct decoder-surface sampling active "
                    "(surface=%ux%u flags=0x%x implicitCommon=%d)\n",
                    copyWidth, copyHeight, static_cast<unsigned>(source.Flags),
                    directSimultaneous_ ? 1 : 0);
            }
        } else {
            directDecodeActive_ = false;
            directFallbackPending_ = false;
            directSimultaneous_ = false;
            directDecoded_.Reset();
            directFence_.Reset();
            av_buffer_unref(&directFrameRef_);
            elDirectActive_ = false;
            elDirectDecoded_.Reset();
            elDirectFence_.Reset();
            av_buffer_unref(&elDirectFrameRef_);
        }
    }
    if (cpuPackedBridge) {
        // Same shared + bind flags as the decoder-surface copy when the bridge
        // is active (see the bridgeSource branch above): the bridge opens an
        // NT handle and samples via D3D11 video processor input views.
        hr = EnsureTexture(decodedTexture_, TextureDesc(packedWidth, packedHeight, cpuBridgeFormat,
                D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS |
                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
            D3D12_RESOURCE_STATE_COMMON, true);
        if (FAILED(hr)) return hr;
    }
    // Auxiliary layer. Same import contract as the base picture (this device's
    // resource, simultaneous-access P010, signalled decoder fence). When qualified
    // the EL decoder slice is borrowed directly as an SRV; otherwise it joins the
    // owned elTexture_ copy and the packed 2D pipeline. `end == 0 && !surface`
    // below must not treat this as "nothing to upload", so it joins the early-out.
    const AVD3D12VAFrame* elSurface = nullptr;
    UINT elWidth = 0, elHeight = 0;
    bool elDirect = false;
    if (elDecoded) {
        // Both refusals below are invariant checks, not decisions: the caller only
        // passes a layer after CanImportAuxiliary() said yes, and that is what keeps a
        // format mismatch from being routed through HandleD3D12Error (which treats any
        // failure as a device loss and rebuilds the device).
        if (!CanImportAuxiliary(elDecoded)) return DXGI_ERROR_UNSUPPORTED;
        elSurface = reinterpret_cast<const AVD3D12VAFrame*>(elDecoded->data[0]);
        const auto source = elSurface->texture->GetDesc();
        if (source.Format != DXGI_FORMAT_P010) return DXGI_ERROR_UNSUPPORTED;
        elWidth = (static_cast<UINT>(elDecoded->width) + 1u) & ~1u;
        elHeight = (static_cast<UINT>(elDecoded->height) + 1u) & ~1u;
        if (elWidth > source.Width || elHeight > source.Height) return E_INVALIDARG;
        // Same geometry contract as the base layer: the packed shader samples
        // the decoder slice as-is, so only an exact-size slice may be borrowed.
        const bool elGeometryMatches = source.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
            source.Width == elWidth && source.Height == elHeight;
        // EL direct: borrow the EL decoder surface the same way the base direct path
        // borrows its own. Qualified when the base went direct and an EL fence
        // signals. A single-slice 2D surface qualifies exactly like an array slice:
        // the default D3D12VA pool hands out one 2D texture per frame with
        // subresource_index 0, the decoder writes that texture (OutputSubresource
        // is 0 for a 2D resource), and the packed 2D pipeline + TEXTURE2D plane
        // views consume it. Any other case keeps the owned copy so the pipeline
        // stays matched.
        // The packed shader has separate resource declarations for a 2D source and
        // a texture-array source. Both layers therefore have to have the same array
        // shape before they can be sampled directly. Independently opened D3D12VA
        // decoders may hand back different shapes, so mixed shapes use the owned 2D
        // copies instead of binding an array SRV to a Texture2D slot.
        const bool baseArray = surface != nullptr &&
            surface->texture->GetDesc().DepthOrArraySize > 1;
        const bool auxiliaryArray = source.DepthOrArraySize > 1;
        elDirect = direct && elGeometryMatches && elSurface->sync_ctx.fence != nullptr &&
            baseArray == auxiliaryArray;
        if (elDirect) {
            av_buffer_unref(&elDirectFrameRef_);
            elDirectFrameRef_ = av_buffer_ref(elDecoded->buf[0]);
            if (!elDirectFrameRef_) return E_OUTOFMEMORY;
            elDirectDecoded_ = elSurface->texture;
            elDirectFence_ = elSurface->sync_ctx.fence;
            elDirectFenceValue_ = elSurface->sync_ctx.fence_value;
            elDirectSlice_ = elSurface->subresource_index;
            elDirectWidth_ = elWidth;
            elDirectHeight_ = elHeight;
            elDirectFormat_ = source.Format;
            elDirectArray_ = source.DepthOrArraySize > 1;
            elDirectSimultaneous_ =
                (source.Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0;
            elDirectActive_ = true;
        } else {
            // A previous frame may have used a direct EL surface. Clear that
            // per-frame borrow before preparing the copy path; the draw-slot AVBuffer
            // lease, not this raw pointer, keeps an already submitted surface alive.
            elDirectActive_ = false;
            elDirectSimultaneous_ = false;
            elDirectDecoded_.Reset();
            elDirectFence_.Reset();
            av_buffer_unref(&elDirectFrameRef_);
            const bool bridgeSource = NeedsNvidiaBridgeSource();
            hr = EnsureTexture(elTexture_, TextureDesc(elWidth, elHeight, source.Format,
                    bridgeSource ? D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS :
                        D3D12_RESOURCE_FLAG_NONE),
                D3D12_RESOURCE_STATE_COMMON, bridgeSource);
            if (FAILED(hr)) return hr;
            slot.elDecoded = av_buffer_ref(elDecoded->buf[0]);
            if (!slot.elDecoded) return E_OUTOFMEMORY;
        }
    }
    if (!elDecoded) elDirectActive_ = false;
    // A base-direct frame whose EL could not go direct must not bind an array-base
    // SRV to the packed 2D pipeline: fall the base back to the owned copy as well.
    if (decoded && directDecodeActive_ && elDecoded && !elDirect) {
        static std::atomic<bool> consoleOnce{false};
        NoteDirectDiagnostic(noticedDirectBits_, DirectNoticeAuxMismatch, diagnosticSink_,
            diagnosticSinkContext_, consoleOnce, [](char* text, const std::size_t size) noexcept {
                std::snprintf(text, size,
                    "直采被跳过：增强层解码面与基层不匹配，基层与增强层均使用内部拷贝");
            });
        direct = false;
        directDecodeActive_ = false;
        directFallbackPending_ = false;
        directSimultaneous_ = false;
        elDirectSimultaneous_ = false;
        directDecoded_.Reset();
        directFence_.Reset();
        av_buffer_unref(&directFrameRef_);
    }
    // Pure direct-import frame: no CPU planes and no owned-copy work means the
    // command list below would be submitted empty (the decoder fence waits are
    // queue operations, not command-list records). Skip the whole
    // reset/close/execute cycle and issue the queue waits here; the draw's
    // submission is enqueued afterwards, so the ordering is unchanged. This
    // removes one full command-list submit per frame from the default path.
    if (end == 0 && surface && direct && (!elSurface || elDirect)) {
        if (directFence_ && directFence_->GetCompletedValue() < directFenceValue_)
            hr = queue_->Wait(directFence_.Get(), directFenceValue_);
        if (SUCCEEDED(hr) && elSurface && elDirectFence_ &&
            elDirectFence_->GetCompletedValue() < elDirectFenceValue_)
            hr = queue_->Wait(elDirectFence_.Get(), elDirectFenceValue_);
        if (FAILED(hr)) return hr;
        if (replacePicture) {
            decodedActive_ = decoded != nullptr;
            elPacked_ = elSurface != nullptr;
            ++pictureGeneration_;
        } else {
            backdropGeneration_ = 0;
        }
        uploadIndex_ = (uploadIndex_ + 1u) % UploadSlots;
        return hr;
    }
    if (end == 0 && !surface && !elSurface) return replacePicture ? E_INVALIDARG : S_OK;
    // A 4:4:4/float still can be larger than the two-slot budget. Reuse one slot
    // rather than allocating an equally large second staging buffer on redraw.
    if (end > MaxCpuBuffers / UploadSlots) {
        auto& other = uploads_[(uploadIndex_ + UploadSlots - 1) % UploadSlots];
        hr = Wait(other.fence);
        if (FAILED(hr)) {
            av_buffer_unref(&slot.decoded);
            av_buffer_unref(&slot.elDecoded);
            return hr;
        }
        Release(other.buffer);
    }
    if (slot.buffer.size > std::max(16 * MiB, end * 2)) Release(slot.buffer);
    if (end && FAILED(hr = EnsureBuffer(slot.buffer, end, D3D12_HEAP_TYPE_UPLOAD))) {
        av_buffer_unref(&slot.decoded);
        av_buffer_unref(&slot.elDecoded);
        return hr;
    }
    // Begin() reclaims finished imports. Attach the frame refs only afterwards.
    auto* lease = std::exchange(slot.decoded, nullptr);
    auto* elLease = std::exchange(slot.elDecoded, nullptr);
    hr = Begin(slot);
    if (FAILED(hr)) {
        av_buffer_unref(&lease);
        av_buffer_unref(&elLease);
        return hr;
    }
    // The asynchronous TrueHDR/VSR bridge may still be reading the shared
    // source texture from an earlier frame. Put a GPU-side wait on this command
    // list before the decoder surface or staging upload overwrites it; without
    // this, an async Blt can sample the next frame or a torn plane.
    if (nvidiaBridge_) {
        hr = nvidiaBridge_->WaitSourceConsumed(queue_.Get());
        if (FAILED(hr)) {
            (void)commands_->Close();
            av_buffer_unref(&lease);
            av_buffer_unref(&elLease);
            return hr;
        }
    }

    std::array<D3D12_RESOURCE_BARRIER, ResourceCount> toCopy{};
    UINT toCopyCount = 0;
    for (UINT i = 0; i < ResourceCount; ++i) {
        if (!planes[i].data) continue;
        auto& barrier = toCopy[toCopyCount++];
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.pResource = textures_[i].resource.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    if (toCopyCount) commands_->ResourceBarrier(toCopyCount, toCopy.data());
    for (UINT i = 0; i < ResourceCount; ++i) {
        const auto& plane = planes[i];
        if (!plane.data) continue;
        const auto& fp = footprints[i];
        auto* out = slot.buffer.mapped + fp.Offset;
        const auto* in = static_cast<const std::uint8_t*>(plane.data);
        for (UINT z = 0; z < plane.depth; ++z) {
            for (UINT y = 0; y < rows[i]; ++y) {
                const auto row = static_cast<std::ptrdiff_t>(z) * rows[i] + y;
                std::memcpy(out + row * fp.Footprint.RowPitch, in + row * plane.rowPitch,
                    static_cast<std::size_t>(rowBytes[i]));
            }
        }
        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = slot.buffer.resource.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        from.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION to{};
        to.pResource = textures_[i].resource.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        commands_->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        if (i < VideoPlaneCount) bytes += rowBytes[i] * rows[i] * plane.depth;
    }
    std::array<D3D12_RESOURCE_BARRIER, ResourceCount> toShader{};
    UINT toShaderCount = 0;
    for (UINT i = 0; i < ResourceCount; ++i) {
        if (!planes[i].data) continue;
        auto& barrier = toShader[toShaderCount++];
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.pResource = textures_[i].resource.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    }
    if (toShaderCount) commands_->ResourceBarrier(toShaderCount, toShader.data());
    if (cpuPackedBridge) {
        // textures_[0..1] were just transitioned back to PIXEL_SHADER_RESOURCE
        // above; borrow them as COPY_SOURCE and restore PIXEL_SHADER_RESOURCE so
        // the ordinary plane-shader fallback state contract stays intact.
        D3D12_RESOURCE_BARRIER planeCopyBarrier[2]{};
        for (UINT plane = 0; plane < 2; ++plane) {
            planeCopyBarrier[plane].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            planeCopyBarrier[plane].Transition.pResource = textures_[plane].resource.Get();
            planeCopyBarrier[plane].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            planeCopyBarrier[plane].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            planeCopyBarrier[plane].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        }
        commands_->ResourceBarrier(2, planeCopyBarrier);
        auto* dest = decodedTexture_.resource.Get();
        Transition(dest, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT plane = 0; plane < 2; ++plane) {
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = textures_[plane].resource.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            from.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION to{};
            to.pResource = dest;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.SubresourceIndex = plane;
            const D3D12_BOX crop{0, 0, 0, packedWidth >> plane, packedHeight >> plane, 1};
            commands_->CopyTextureRegion(&to, 0, 0, 0, &from, &crop);
        }
        Transition(dest, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        for (UINT plane = 0; plane < 2; ++plane) {
            planeCopyBarrier[plane].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            planeCopyBarrier[plane].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        }
        commands_->ResourceBarrier(2, planeCopyBarrier);
        bytes += static_cast<UINT64>(packedWidth) * packedHeight *
            (cpuBridgeFormat == DXGI_FORMAT_NV12 ? 3u : 6u) / 2u;
    }
    if (surface && !direct) {
        const auto src = surface->texture->GetDesc();
        auto* dest = decodedTexture_.resource.Get();
        Transition(dest, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT plane = 0; plane < 2; ++plane) {
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = surface->texture;
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            from.SubresourceIndex = surface->subresource_index + plane * src.DepthOrArraySize;
            D3D12_TEXTURE_COPY_LOCATION to{};
            to.pResource = dest;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.SubresourceIndex = plane;
            const D3D12_BOX crop{0, 0, 0, copyWidth >> plane, copyHeight >> plane, 1};
            commands_->CopyTextureRegion(&to, 0, 0, 0, &from, &crop);
        }
        Transition(dest, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        bytes = static_cast<UINT64>(copyWidth) * copyHeight * (src.Format == DXGI_FORMAT_NV12 ? 3u : 6u) / 2;
        if (surface->sync_ctx.fence->GetCompletedValue() < surface->sync_ctx.fence_value)
            hr = queue_->Wait(surface->sync_ctx.fence, surface->sync_ctx.fence_value);
    } else if (surface && direct) {
        // Direct sampling keeps the decoder surface in COMMON (implicit SRV
        // promotion on the draw), but the draw must not start before the decoder
        // fence has signalled. The wait is queue-side; no CPU block here.
        if (directFence_ && directFence_->GetCompletedValue() < directFenceValue_)
            hr = queue_->Wait(directFence_.Get(), directFenceValue_);
    }
    if (elSurface && !elDirect) {
        const auto src = elSurface->texture->GetDesc();
        auto* dest = elTexture_.resource.Get();
        Transition(dest, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT plane = 0; plane < 2; ++plane) {
            D3D12_TEXTURE_COPY_LOCATION from{};
            from.pResource = elSurface->texture;
            from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            from.SubresourceIndex = elSurface->subresource_index + plane * src.DepthOrArraySize;
            D3D12_TEXTURE_COPY_LOCATION to{};
            to.pResource = dest;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            to.SubresourceIndex = plane;
            const D3D12_BOX crop{0, 0, 0, elWidth >> plane, elHeight >> plane, 1};
            commands_->CopyTextureRegion(&to, 0, 0, 0, &from, &crop);
        }
        Transition(dest, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        if (elSurface->sync_ctx.fence->GetCompletedValue() < elSurface->sync_ctx.fence_value)
            hr = queue_->Wait(elSurface->sync_ctx.fence, elSurface->sync_ctx.fence_value);
        // 诊断读回排在导入拷贝之后、同一条命令列表里，所以它读到的一定是这次导入的结果。
        if (SUCCEEDED(hr) && ElVerifyEnabled()) hr = RecordElReadback();
    } else if (elSurface && elDirect) {
        // Direct EL keeps the decoder surface in COMMON (implicit SRV promotion);
        // the draw still waits on the EL decoder fence queue-side, no CPU block.
        if (elDirectFence_ && elDirectFence_->GetCompletedValue() < elDirectFenceValue_)
            hr = queue_->Wait(elDirectFence_.Get(), elDirectFenceValue_);
    }
    if (FAILED(hr)) {
        (void)commands_->Close();
        av_buffer_unref(&lease);
        av_buffer_unref(&elLease);
        return hr;
    }
    slot.decoded = lease;
    slot.elDecoded = elLease;
    hr = Execute(slot);
    if (FAILED(hr)) return hr;
    if (replacePicture && (decoded != nullptr || cpuPackedBridge)) {
        // The copy into decodedTexture_ was submitted on the graphics queue.
        // Keep its fence so a non-direct native-VP call can put a queue wait
        // before ProcessFrames instead of sampling a texture that is still
        // being written (or has not reached COMMON yet).
        decodedTextureFenceValue_ = slot.fence;
    }
    if (elVerify_.enabled == 1 && elSurface && !elDirect) (void)VerifyElImport(elDecoded);
    if ((surface || cpuPackedBridge) && nvidiaSourceFence_ != nullptr) {
        hr = queue_->Signal(nvidiaSourceFence_.Get(), ++nvidiaSourceFenceValue_);
        if (FAILED(hr)) return hr;
    }
    if (replacePicture) {
        decodedActive_ = decoded != nullptr || cpuPackedBridge;
        elPacked_ = elSurface != nullptr;
        ++pictureGeneration_;
    } else {
        backdropGeneration_ = 0;
    }
    if (end <= MaxCpuBuffers / UploadSlots)
        uploadIndex_ = (uploadIndex_ + 1u) % UploadSlots;
    return S_OK;
}

bool D3D12VideoRenderer::ElVerifyEnabled() noexcept {
    if (elVerify_.enabled < 0) {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_EL_VERIFY", value, 8);
        elVerify_.enabled = written > 0 && written < 8 && value[0] != L'0' ? 1 : 0;
        if (elVerify_.enabled == 1) std::fprintf(stderr, "[elverify] enabled\n");
    }
    return elVerify_.enabled == 1;
}

bool D3D12VideoRenderer::FastScaleEnabled(const bool requested) noexcept {
    if (fastScale_ < 0) {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_D3D12_FAST_SCALE", value, 8);
        fastScale_ = written > 0 && written < 8 && value[0] == L'1' ? 1 :
            written > 0 && written < 8 && value[0] == L'0' ? 0 : 2;
        if (fastScale_ == 1) std::fprintf(stderr, "[d3d12] single-pass scale forced on\n");
        if (fastScale_ == 0) std::fprintf(stderr, "[d3d12] single-pass scale forced off\n");
    }
    return fastScale_ == 1 || (fastScale_ == 2 && requested);
}

bool D3D12VideoRenderer::SkipPictureEnabled() noexcept {
    if (skipPicture_ < 0) {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_D3D12_SKIP_PICTURE", value, 8);
        skipPicture_ = written > 0 && written < 8 && value[0] == L'1' ? 1 : 0;
        if (skipPicture_ == 1) std::fprintf(stderr, "[d3d12] picture draw skipped (diagnostic)\n");
    }
    return skipPicture_ == 1;
}

bool D3D12VideoRenderer::SkipClearEnabled() noexcept {
    if (skipClear_ < 0) {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_D3D12_SKIP_CLEAR", value, 8);
        skipClear_ = written > 0 && written < 8 && value[0] == L'1' ? 1 : 0;
        if (skipClear_ == 1) std::fprintf(stderr, "[d3d12] clear skipped (diagnostic)\n");
    }
    return skipClear_ == 1;
}

bool D3D12VideoRenderer::DirectDecodeEnabled() noexcept {
    if (directDecodeSetting_ < 0) {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_D3D12_DIRECT_DECODE", value, 8);
        // Direct decoder-surface sampling is the default; the env is an opt-out:
        // =0 falls back to the internal decodedTexture_ copy path (A/B and fault
        // isolation). Any other value or unset keeps direct sampling on.
        const bool forcedOff = written > 0 && written < 8 && value[0] == L'0';
        directDecodeSetting_ = forcedOff ? 0 : 1;
        std::fprintf(stderr, "[d3d12] direct decoder-surface sampling %s\n",
            forcedOff ? "disabled (internal copy path)" : "enabled");
    }
    return directDecodeSetting_ == 1;
}

bool D3D12VideoRenderer::HdrVpEnabled() noexcept {
    if (hdrVp_ < 0) {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_D3D12_HDR_VP", value, 8);
        hdrVp_ = written > 0 && written < 8 && value[0] == L'1' ? 1 :
            written > 0 && written < 8 && value[0] == L'0' ? 0 : 2;
        if (hdrVp_ == 1) std::fprintf(stderr, "[d3d12] HDR video-processor RGB forced on\n");
        if (hdrVp_ == 0) std::fprintf(stderr, "[d3d12] HDR video-processor RGB disabled\n");
    }
    return hdrVp_ != 0;
}

bool D3D12VideoRenderer::HdrVpSizeEligible(const UINT width, const UINT height) noexcept {
    (void)HdrVpEnabled();
    if (hdrVp_ == 1) return true;
    if (hdrVp_ == 0) return false;
    return static_cast<UINT64>(width) * height <= 2560ull * 1440ull;
}

HRESULT D3D12VideoRenderer::RecordElReadback() noexcept {
    // P010 的两个子资源：平面 0 = R16_UNORM 全分辨率，平面 1 = R16G16_UNORM 半分辨率。
    // 布局按子资源索引一只取一只，footprint 自带对齐后的行距。
    const auto desc = elTexture_.desc;
    UINT64 total = 0;
    for (UINT plane = 0; plane < 2; ++plane) {
        const auto offset = (total + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) &
            ~(static_cast<UINT64>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT) - 1);
        UINT rows = 0;
        UINT64 rowBytes = 0, size = 0;
        device_->GetCopyableFootprints(&desc, plane, 1, offset, &elVerify_.footprints[plane],
            &rows, &rowBytes, &size);
        elVerify_.rows[plane] = rows;
        total = offset + size;
    }
    const auto hr = EnsureBuffer(elVerify_.buffer, total, D3D12_HEAP_TYPE_READBACK);
    if (FAILED(hr)) return hr;
    elVerify_.total = total;
    for (UINT plane = 0; plane < 2; ++plane) {
        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = elTexture_.resource.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.SubresourceIndex = plane;
        D3D12_TEXTURE_COPY_LOCATION to{};
        to.pResource = elVerify_.buffer.resource.Get();
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint = elVerify_.footprints[plane];
        commands_->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    return S_OK;
}

HRESULT D3D12VideoRenderer::VerifyElImport(const AVFrame* elDecoded) noexcept {
    auto hr = Wait(value_);
    if (FAILED(hr)) return hr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(elVerify_.total)};
    void* mapped = nullptr;
    if (FAILED(elVerify_.buffer.resource->Map(0, &range, &mapped)) || mapped == nullptr) return E_FAIL;
    AVFrame* reference = av_frame_alloc();
    if (reference == nullptr) return E_OUTOFMEMORY;
    hr = av_hwframe_transfer_data(reference, elDecoded, 0) < 0 ? E_FAIL : S_OK;
    if (FAILED(hr)) {
        av_frame_free(&reference);
        D3D12_RANGE noWrite{};
        elVerify_.buffer.resource->Unmap(0, &noWrite);
        return hr;
    }
    // 逐字节比对两侧，同时算一份 FNV-1a，让日志里的"相同"是可复核的数值而不是结论。
    UINT64 bad = 0, first = UINT64_MAX, hashLeft = 1469598103934665603ull,
        hashRight = 1469598103934665603ull;
    const UINT width = static_cast<UINT>(elTexture_.desc.Width);
    const UINT height = elTexture_.desc.Height;
    for (UINT plane = 0; plane < 2; ++plane) {
        const auto& footprint = elVerify_.footprints[plane];
        const auto planeWidth = plane == 0 ? width : width >> 1;
        const auto planeHeight = plane == 0 ? height : height >> 1;
        const auto* source = reference->data[plane];
        const auto stride = reference->linesize[plane];
        if (source == nullptr || stride <= 0) continue;
        const auto rowBytes = static_cast<std::size_t>(planeWidth) * 2u;
        for (UINT y = 0; y < planeHeight; ++y) {
            const auto* left = static_cast<const std::uint8_t*>(mapped) +
                footprint.Offset + static_cast<UINT64>(y) * footprint.Footprint.RowPitch;
            const auto* right = source + static_cast<std::ptrdiff_t>(y) * stride;
            for (std::size_t x = 0; x < rowBytes; ++x) {
                hashLeft = (hashLeft ^ left[x]) * 1099511628211ull;
                hashRight = (hashRight ^ right[x]) * 1099511628211ull;
                if (left[x] == right[x]) continue;
                ++bad;
                if (first == UINT64_MAX) first = static_cast<UINT64>(plane) << 40 |
                    static_cast<UINT64>(y) << 20 | x;
            }
        }
    }
    ++elVerify_.frames;
    if (bad != 0) ++elVerify_.mismatchedFrames;
    if (bad != 0 || elVerify_.frames % 24u == 0)
        std::fprintf(stderr,
            "[elverify] frame=%llu size=%ux%u bytes=%llu bad=%llu at=%llu hash=%016llx/%016llx "
            "frames=%llu mismatched=%llu\n",
            static_cast<unsigned long long>(elVerify_.frames), width, height,
            static_cast<unsigned long long>(elVerify_.total), static_cast<unsigned long long>(bad),
            static_cast<unsigned long long>(first == UINT64_MAX ? 0 : first),
            static_cast<unsigned long long>(hashLeft), static_cast<unsigned long long>(hashRight),
            static_cast<unsigned long long>(elVerify_.frames),
            static_cast<unsigned long long>(elVerify_.mismatchedFrames));
    av_frame_free(&reference);
    D3D12_RANGE noWrite{};
    elVerify_.buffer.resource->Unmap(0, &noWrite);
    return bad == 0 ? S_OK : E_FAIL;
}

HRESULT D3D12VideoRenderer::CreatePipeline(ID3D12RootSignature* root, const D3D12_SHADER_BYTECODE ps,
    const DXGI_FORMAT format, const bool blend, ID3D12PipelineState** pipeline) noexcept {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root;
    desc.VS = {FFFVertexShaderBytecode, sizeof(FFFVertexShaderBytecode)};
    desc.PS = ps;
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = format;
    desc.SampleDesc.Count = 1;
    auto& output = desc.BlendState.RenderTarget[0];
    output.BlendEnable = blend;
    output.SrcBlend = output.SrcBlendAlpha = D3D12_BLEND_ONE;
    output.DestBlend = output.DestBlendAlpha = blend ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_ZERO;
    output.BlendOp = output.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    output.LogicOp = D3D12_LOGIC_OP_NOOP;
    output.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    return device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(pipeline));
}

HRESULT D3D12VideoRenderer::PreparePipelines(const DXGI_FORMAT format) noexcept {
    const auto index = OutputIndex(format);
    if (index == UINT_MAX) return DXGI_ERROR_UNSUPPORTED;
    auto hr = S_OK;
    if (!pictureRoot_ || !overlayRoot_) {
        D3D12_STATIC_SAMPLER_DESC sampler[3]{};
        for (UINT s = 0; s < ARRAYSIZE(sampler); ++s) {
            auto& item = sampler[s];
            item.Filter = s == 1 ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            item.AddressU = s == 2 ? D3D12_TEXTURE_ADDRESS_MODE_WRAP : D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            item.AddressV = item.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            item.ShaderRegister = s;
            item.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            item.MaxLOD = D3D12_FLOAT32_MAX;
            item.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, ResourceCount, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[4]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1, &range};
        for (UINT i = 1; i < ARRAYSIZE(params); ++i) {
            params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            params[i].Descriptor.ShaderRegister = i == 1 ? 0 : i;
        }
        for (auto& param : params) param.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC layout{};
        layout.NumParameters = ARRAYSIZE(params);
        layout.pParameters = params;
        layout.NumStaticSamplers = ARRAYSIZE(sampler);
        layout.pStaticSamplers = sampler;
        const auto create = [this, &layout](ID3D12RootSignature** out) noexcept {
            ComPtr<ID3DBlob> serial;
            const auto hr = D3D12SerializeRootSignature(&layout, D3D_ROOT_SIGNATURE_VERSION_1, &serial, nullptr);
            if (FAILED(hr)) return hr;
            return device_->CreateRootSignature(0, serial->GetBufferPointer(), serial->GetBufferSize(), IID_PPV_ARGS(out));
        };
        if (!pictureRoot_ && FAILED(hr = create(&pictureRoot_))) return hr;
        layout.NumParameters = 2;
        layout.NumStaticSamplers = 1;
        range.NumDescriptors = 1;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = {0, 0, 12};
        if (!overlayRoot_ && FAILED(hr = create(&overlayRoot_))) return hr;
    }
    if (!picturePipelines_[index] && FAILED(hr = CreatePipeline(pictureRoot_.Get(),
            {FFFPixelShaderBytecode, sizeof(FFFPixelShaderBytecode)}, format, false,
            &picturePipelines_[index]))) return hr;
    // Array-source permutation: the only difference is a Texture2DArray declaration
    // and a slice taken from ImageMode.y, so the direct D3D12VA path can sample the
    // decoder's DPB slice without a full-surface copy.
    if (!directPipelines_[index] && FAILED(hr = CreatePipeline(pictureRoot_.Get(),
            {FFFDirectPixelShaderBytecode, sizeof(FFFDirectPixelShaderBytecode)}, format, false,
            &directPipelines_[index]))) return hr;
    // Packed auxiliary-layer variant. Created with the rest so the first layered
    // frame does not pay a pipeline compile on the present thread.
    if (!elPackedPipelines_[index] && FAILED(hr = CreatePipeline(pictureRoot_.Get(),
            {FFFPixelPackedShaderBytecode, sizeof(FFFPixelPackedShaderBytecode)}, format, false,
            &elPackedPipelines_[index]))) return hr;
    // Combined variant: array base source + packed EL layer, both sampled straight
    // off their decoder slices. Built eagerly like the others so a layered direct
    // frame does not compile a pipeline on the present thread.
    if (!directPackedPipelines_[index] && FAILED(hr = CreatePipeline(pictureRoot_.Get(),
            {FFFPixelDirectPackedShaderBytecode, sizeof(FFFPixelDirectPackedShaderBytecode)}, format, false,
            &directPackedPipelines_[index]))) return hr;
    if (!overlayPipelines_[index] && FAILED(hr = CreatePipeline(overlayRoot_.Get(),
            {FFFTimedTextPixelShaderBytecode, sizeof(FFFTimedTextPixelShaderBytecode)}, format,
            true, &overlayPipelines_[index]))) return hr;
    return S_OK;
}

void D3D12VideoRenderer::WriteView(const UINT drawIndex, const UINT offset, View input,
    const bool texture3d) noexcept {
    if (drawIndex >= DrawSlots || offset >= DescriptorsPerDraw) return;
    auto& cached = viewCache_[drawIndex][offset];
    if (cached.epoch == descriptorEpoch_ && cached.resource == input.resource &&
        cached.format == input.format && cached.plane == input.plane &&
        cached.arraySlice == input.arraySlice && cached.textureArray == input.textureArray &&
        cached.texture3d == texture3d) return;
    D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = input.format;
    desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (texture3d) {
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        desc.Texture3D.MipLevels = 1;
    } else if (input.textureArray) {
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        desc.Texture2DArray.MostDetailedMip = 0;
        desc.Texture2DArray.MipLevels = 1;
        desc.Texture2DArray.FirstArraySlice = input.arraySlice;
        desc.Texture2DArray.ArraySize = 1;
        desc.Texture2DArray.PlaneSlice = input.plane;
    } else {
        desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        desc.Texture2D.MipLevels = 1;
        desc.Texture2D.PlaneSlice = input.plane;
    }
    auto handle = views_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(drawIndex * DescriptorsPerDraw + offset) * viewStride_;
    device_->CreateShaderResourceView(input.resource, &desc, handle);
    cached = {input.resource, input.format, input.plane, input.arraySlice,
        input.textureArray, texture3d, descriptorEpoch_};
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12VideoRenderer::ViewHandle(const UINT index, const UINT offset) const noexcept {
    auto handle = views_->GetGPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<UINT64>(index * DescriptorsPerDraw + offset) * viewStride_;
    return handle;
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12VideoRenderer::Rtv(const UINT index, const UINT offset,
    ID3D12Resource* resource) noexcept {
    auto handle = targets_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(index * RtvsPerDraw + offset) * targetStride_;
    if (index < DrawSlots && offset < RtvsPerDraw &&
        rtvCache_[index][offset] == resource && rtvEpoch_[index][offset] == descriptorEpoch_)
        return handle;
    device_->CreateRenderTargetView(resource, nullptr, handle);
    if (index < DrawSlots && offset < RtvsPerDraw) {
        rtvCache_[index][offset] = resource;
        rtvEpoch_[index][offset] = descriptorEpoch_;
    }
    return handle;
}

void D3D12VideoRenderer::SetViewport(const D3D12_VIEWPORT viewport, const UINT width,
    const UINT height) noexcept {
    const D3D12_RECT scissor{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    // The command list resets state, so the cache is invalidated in Begin();
    // within a frame the scale chain and overlay loop often re-issue identical
    // viewport/scissor pairs, which the driver would otherwise revalidate.
    if (viewportDirty_ || memcmp(&viewport, &lastViewport_, sizeof(viewport)) != 0 ||
        memcmp(&scissor, &lastScissor_, sizeof(scissor)) != 0) {
        commands_->RSSetViewports(1, &viewport);
        commands_->RSSetScissorRects(1, &scissor);
        lastViewport_ = viewport;
        lastScissor_ = scissor;
        viewportDirty_ = false;
    }
}

HRESULT D3D12VideoRenderer::PrepareScale(const Picture& picture,
    std::array<View, VideoPlaneCount>& inputs, bool& runScale) noexcept {
    runScale = false;
    if (!picture.allowScale) return S_OK;
    auto width = static_cast<UINT>(std::max(picture.viewport.Width, 1.0f));
    auto height = static_cast<UINT>(std::max(picture.viewport.Height, 1.0f));
    if (static_cast<UINT>(picture.video.viewRotation) & 1u) std::swap(width, height);
    bool changed = false;
    const auto releaseChains = [this] {
        for (auto& chain : scales_) {
            for (auto& pass : chain.passes) Release(pass.texture);
            chain = {};
        }
        scaledGeneration_ = 0;
    };
    const bool fastScale = FastScaleEnabled(picture.fastScale);
    if (scaleFastMode_ != fastScale) {
        // The chain metadata is also the "already prepared" cache. Flipping
        // Balanced/HighQuality must discard it, otherwise the zero-pass fast
        // chain would make the quality mode reuse a stale empty chain.
        const auto hr = Drain();
        if (FAILED(hr)) return hr;
        releaseChains();
        scaleFastMode_ = fastScale;
        changed = true;
    }
    constexpr DXGI_FORMAT formats[] = {DXGI_FORMAT_R16_FLOAT, DXGI_FORMAT_R16G16_FLOAT,
        DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
    for (UINT plane = 0; plane < picture.planeCount; ++plane) {
        const auto desc = inputs[plane].resource->GetDesc();
        const auto sw = static_cast<UINT>(desc.Width) >> inputs[plane].plane;
        const auto sh = desc.Height >> inputs[plane].plane;
        const auto dw = std::min(width, sw);
        const auto dh = std::min(height, sh);
        const UINT kind = picture.video.inputLayout == 0 || picture.video.inputLayout == 3 ?
            (inputs[plane].format == DXGI_FORMAT_R32G32B32A32_FLOAT ? 3u : 2u) :
            (picture.video.inputLayout == 2 && plane == 1 ? 1u : 0u);
        auto& chain = scales_[plane];
        const auto format = formats[kind];
        if (chain.width == sw && chain.height == sh && chain.destWidth == dw && chain.destHeight == dh &&
            chain.format == format) continue;
        if (chain.count != 0) {
            const auto hr = Drain();
            if (FAILED(hr)) return hr;
            for (auto& pass : chain.passes) Release(pass.texture);
        }
        chain = {};
        changed = true;
        // 单 pass 路径：不建中间缩放链，直接把原始平面交给 picture shader，
        // 由目标 viewport 的归一化采样一次完成缩放 + YUV→RGB。Balanced
        // 画质档自动走这里，HighQuality 仍走逐级减半链；环境变量可强制开关。
        if (fastScale) {
            chain.width = sw;
            chain.height = sh;
            chain.destWidth = dw;
            chain.destHeight = dh;
            chain.format = format;
            continue;
        }
        auto cw = sw;
        auto ch = sh;
        const auto step = [&](const UINT w, const UINT h, const UINT axis) noexcept {
            if (cw == w && ch == h) return S_OK;
            if (chain.count >= MaxScalePasses) return E_INVALIDARG;
            auto& pass = chain.passes[chain.count];
            auto hr = EnsureTexture(pass.texture, TextureDesc(w, h, format,
                    D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            if (FAILED(hr)) return hr;
            pass.axis = axis;
            ++chain.count;
            cw = w;
            ch = h;
            return S_OK;
        };
        auto hr = S_OK;
        if ((sw != dw || sh != dh) && !scalePipelines_[kind])
            hr = CreatePipeline(overlayRoot_.Get(), {FFFScalePixelShaderBytecode, sizeof(FFFScalePixelShaderBytecode)},
                format, false, &scalePipelines_[kind]);
        while (SUCCEEDED(hr) && (cw != dw || ch != dh)) {
            const auto nw = std::max(dw, (cw + 1) / 2);
            const auto nh = std::max(dh, (ch + 1) / 2);
            if (static_cast<UINT64>(nw) * ch <= static_cast<UINT64>(cw) * nh) {
                hr = step(nw, ch, 0);
                if (SUCCEEDED(hr)) hr = step(nw, nh, 1);
            } else {
                hr = step(cw, nh, 1);
                if (SUCCEEDED(hr)) hr = step(nw, nh, 0);
            }
        }
        if (FAILED(hr)) {
            if (hr != E_OUTOFMEMORY) return hr;
            const auto drain = Drain();
            if (FAILED(drain)) return drain;
            releaseChains();
            // Avoid retrying expensive allocations at every flip for this geometry.
            for (UINT i = 0; i < picture.planeCount; ++i) {
                const auto src = inputs[i].resource->GetDesc();
                auto& skip = scales_[i];
                skip.width = static_cast<UINT>(src.Width) >> inputs[i].plane;
                skip.height = src.Height >> inputs[i].plane;
                skip.destWidth = std::min(width, skip.width);
                skip.destHeight = std::min(height, skip.height);
                skip.format = formats[picture.video.inputLayout == 0 || picture.video.inputLayout == 3 ?
                    (inputs[i].format == DXGI_FORMAT_R32G32B32A32_FLOAT ? 3u : 2u) :
                    (picture.video.inputLayout == 2 && i == 1 ? 1u : 0u)];
            }
            ++stats_.scaleBudgetSkips;
            static std::atomic<bool> consoleOnce{false};
            NoteDirectDiagnostic(noticedDirectBits_, DirectNoticeScaleBudget, diagnosticSink_,
                diagnosticSinkContext_, consoleOnce, [](char* text, const std::size_t size) noexcept {
                    std::snprintf(text, size,
                        "显存不足：本帧跳过缩放链，按原始尺寸绘制");
                });
            return S_OK;
        }
        chain.width = sw;
        chain.height = sh;
        chain.destWidth = dw;
        chain.destHeight = dh;
        chain.format = format;
    }
    bool anyScale = false;
    for (const auto& chain : scales_) anyScale = anyScale || chain.count != 0;
    runScale = anyScale &&
        (changed || scaledGeneration_ != pictureGeneration_ || scaledFilter_ != picture.scaleFilter);
    return S_OK;
}

void D3D12VideoRenderer::RecordScale(const UINT index, UINT& viewOffset, UINT& rtvOffset,
    const Picture& picture, std::array<View, VideoPlaneCount>& inputs, const bool runScale) noexcept {
    if (!picture.allowScale) return;
    const auto start = std::chrono::steady_clock::now();
    if (runScale) commands_->SetGraphicsRootSignature(overlayRoot_.Get());
    for (UINT i = 0; i < picture.planeCount; ++i) {
        const auto& chain = scales_[i];
        if (chain.count == 0) continue;
        auto sw = chain.width;
        auto sh = chain.height;
        auto view = inputs[i];
        if (runScale) {
            const auto kind = chain.format == DXGI_FORMAT_R16_FLOAT ? 0u :
                chain.format == DXGI_FORMAT_R16G16_FLOAT ? 1u :
                chain.format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 2u : 3u;
            commands_->SetPipelineState(scalePipelines_[kind].Get());
            for (UINT p = 0; p < chain.count; ++p) {
                const auto& pass = chain.passes[p];
                const auto dw = static_cast<UINT>(pass.texture.desc.Width);
                const auto dh = pass.texture.desc.Height;
                WriteView(index, viewOffset, view);
                commands_->SetGraphicsRootDescriptorTable(0, ViewHandle(index, viewOffset++));
                const UINT constants[] = {std::bit_cast<UINT>(static_cast<float>(sw)),
                    std::bit_cast<UINT>(static_cast<float>(sh)), std::bit_cast<UINT>(static_cast<float>(dw)),
                    std::bit_cast<UINT>(static_cast<float>(dh)), pass.axis, picture.scaleFilter, 0, 0};
                commands_->SetGraphicsRoot32BitConstants(1, ARRAYSIZE(constants), constants, 0);
                auto* target = pass.texture.resource.Get();
                if (p > 0) {
                    // The previous pass's render target hands back as an SRV exactly
                    // when this pass's input is promoted to an RT: independent
                    // resources, so both directions ride in one barrier call.
                    D3D12_RESOURCE_BARRIER pair[2]{};
                    auto& back = pair[0];
                    back.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    back.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    back.Transition = {chain.passes[p - 1].texture.resource.Get(),
                        D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
                    auto& forward = pair[1];
                    forward.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    forward.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
                    forward.Transition = {target, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
                    commands_->ResourceBarrier(2, pair);
                } else {
                    Transition(target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                }
                const auto rtv = Rtv(index, rtvOffset++, target);
                commands_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                SetViewport({0, 0, static_cast<float>(dw), static_cast<float>(dh), 0, 1}, dw, dh);
                commands_->DrawInstanced(3, 1, 0, 0);
                view = {target, chain.format};
                sw = dw;
                sh = dh;
                ++stats_.scalePasses;
            }
            // Hand the final pass's render target back as the picture shader's input.
            if (chain.count != 0)
                Transition(chain.passes[chain.count - 1].texture.resource.Get(),
                    D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        inputs[i] = {chain.passes[chain.count - 1].texture.resource.Get(), chain.format};
    }
    if (runScale) {
        scaledGeneration_ = pictureGeneration_;
        scaledFilter_ = picture.scaleFilter;
        stats_.scaleCpu100ns += Elapsed100ns(start);
    }
}

HRESULT D3D12VideoRenderer::PrepareBackdrop(const Picture* picture) noexcept {
    if (!picture || !picture->coverBackdrop) return S_OK;
    const auto factor = std::max(1u, picture->backdropDownsample);
    const auto width = std::clamp(static_cast<UINT>(picture->video.sourceWidth) / factor, 1u, 2048u);
    const auto height = std::clamp(static_cast<UINT>(picture->video.sourceHeight) / factor, 1u, 2048u);
    const auto desc = TextureDesc(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    if (backdrop_[0].desc.Width != width || backdrop_[0].desc.Height != height) backdropGeneration_ = 0;
    auto hr = EnsureTexture(backdrop_[0], desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (FAILED(hr)) return hr;
    hr = PreparePipelines(desc.Format);
    if (FAILED(hr)) return hr;
    if (!picture->backdropPasses) return S_OK;
    hr = EnsureTexture(backdrop_[1], desc, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (FAILED(hr)) return hr;
    if (!blurPipeline_)
        hr = CreatePipeline(overlayRoot_.Get(), {FFFBackdropBlurBytecode, sizeof(FFFBackdropBlurBytecode)},
            desc.Format, false, &blurPipeline_);
    return hr;
}

void D3D12VideoRenderer::RecordBackdrop(const UINT index, UINT& viewOffset, UINT& rtvOffset,
    const Picture& picture, const UINT videoViews, const D3D12_GPU_VIRTUAL_ADDRESS constants,
    const D3D12_CPU_DESCRIPTOR_HANDLE output, const UINT outputWidth, const UINT outputHeight,
    const DXGI_FORMAT outputFormat) noexcept {
    const auto& desc = backdrop_[0].desc;
    const auto width = static_cast<UINT>(desc.Width);
    const auto height = desc.Height;
    const float cacheScale = std::max(picture.video.sourceWidth / width,
        picture.video.sourceHeight / height);
    const float sigma = std::max(0.1f, picture.backdropRadius * std::sqrt(picture.backdropPasses / 3.0f)
        / std::max(1.0f, cacheScale));
    if (backdropGeneration_ != pictureGeneration_ || backdropSigma_ != sigma ||
        backdropPasses_ != picture.backdropPasses || backdropColorMode_ != picture.video.colorMode) {
        auto* source = backdrop_[0].resource.Get();
        Transition(source, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        const auto rtv = Rtv(index, rtvOffset++, source);
        commands_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        SetViewport({0, 0, static_cast<float>(width), static_cast<float>(height), 0, 1}, width, height);
        commands_->SetGraphicsRootSignature(pictureRoot_.Get());
        commands_->SetGraphicsRootDescriptorTable(0, ViewHandle(index, videoViews));
        commands_->SetGraphicsRootConstantBufferView(1, constants + 3 * ConstantStride);
        commands_->SetGraphicsRootConstantBufferView(2, constants + ConstantStride);
        commands_->SetGraphicsRootConstantBufferView(3, constants + 2 * ConstantStride);
        commands_->SetPipelineState(picturePipelines_[OutputIndex(desc.Format)].Get());
        commands_->DrawInstanced(3, 1, 0, 0);
        Transition(source, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

        if (picture.backdropPasses) {
            commands_->SetGraphicsRootSignature(overlayRoot_.Get());
            commands_->SetPipelineState(blurPipeline_.Get());
            for (UINT axis = 0; axis < 2; ++axis) {
                const auto input = backdrop_[axis].resource.Get();
                auto* dest = backdrop_[1u - axis].resource.Get();
                WriteView(index, viewOffset, {input, desc.Format});
                commands_->SetGraphicsRootDescriptorTable(0, ViewHandle(index, viewOffset++));
                const auto w = std::bit_cast<UINT>(static_cast<float>(width));
                const auto h = std::bit_cast<UINT>(static_cast<float>(height));
                const UINT blur[] = {w, h, w, h, axis, 3, std::bit_cast<UINT>(sigma), 0};
                commands_->SetGraphicsRoot32BitConstants(1, ARRAYSIZE(blur), blur, 0);
                Transition(dest, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                const auto target = Rtv(index, rtvOffset++, dest);
                commands_->OMSetRenderTargets(1, &target, FALSE, nullptr);
                commands_->DrawInstanced(3, 1, 0, 0);
                Transition(dest, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
        }
        backdropGeneration_ = pictureGeneration_;
        backdropSigma_ = sigma;
        backdropPasses_ = picture.backdropPasses;
        backdropColorMode_ = picture.video.colorMode;
    }
    WriteView(index, viewOffset, {backdrop_[0].resource.Get(), desc.Format});
    const UINT parameters[] = {picture.video.colorMode, 0, 0, picture.backdropTint,
        std::bit_cast<UINT>(picture.video.sdrPeak), std::bit_cast<UINT>(picture.video.hdrPeak), std::bit_cast<UINT>(picture.video.paperWhite), std::bit_cast<UINT>(picture.video.targetPeak),
        std::bit_cast<UINT>(static_cast<float>(width)), std::bit_cast<UINT>(static_cast<float>(height)),
        std::bit_cast<UINT>(static_cast<float>(outputWidth)), std::bit_cast<UINT>(static_cast<float>(outputHeight))};
    commands_->SetGraphicsRootSignature(overlayRoot_.Get());
    commands_->SetGraphicsRootDescriptorTable(0, ViewHandle(index, viewOffset++));
    commands_->SetGraphicsRoot32BitConstants(1, ARRAYSIZE(parameters), parameters, 0);
    commands_->SetPipelineState(backdropPipelines_[OutputIndex(outputFormat)].Get());
    commands_->OMSetRenderTargets(1, &output, FALSE, nullptr);
    SetViewport({0, 0, static_cast<float>(outputWidth), static_cast<float>(outputHeight), 0, 1}, outputWidth, outputHeight);
    commands_->DrawInstanced(3, 1, 0, 0);
}

HRESULT D3D12VideoRenderer::TryNvidiaBridge(const Picture* picture,
    std::array<View, VideoPlaneCount>& source, Picture& bridgePicture, bool& active) noexcept {
    active = false;
    nvidiaDrawActive_ = false;
    nvidiaOutput_ = nullptr;
    if (!nvidiaRequest_.vsrRequested && !nvidiaRequest_.hdrRequested &&
        !nvidiaRequest_.hdrRgbRequested) {
        nvidiaStatus_.vsrActive = false;
        nvidiaStatus_.hdrActive = false;
        nvidiaStatus_.hdrRgbActive = false;
        nvidiaStatus_.vsrYieldedToHdr = false;
        return S_FALSE;
    }
    if (picture == nullptr || !decodedTexture_.resource) {
        MarkNvidiaBridgeSkipped(picture == nullptr ?
            "frame bypassed the NVIDIA bridge" : "no shared source");
        return S_FALSE;
    }
    {
        static int baselineSdrDirect_ = -1;
        if (baselineSdrDirect_ < 0) {
            wchar_t value[8]{};
            const auto written = GetEnvironmentVariableW(L"FFF3FP_BASELINE_SDR_DIRECT", value, 8);
            baselineSdrDirect_ = written > 0 && written < 8 && value[0] == L'1' ? 1 : 0;
        }
        // Baseline A/B: keep the three-plane direct shader on SDR frames; the
        // TrueHDR VP upconvert must not capture them in the scRGB chain.
        if (baselineSdrDirect_ == 1 && nvidiaRequest_.sourceSdr) return S_FALSE;
    }
    if (!nvidiaBridgeVendorChecked_ && budgetAdapter_ != nullptr) {
        DXGI_ADAPTER_DESC desc{};
        if (SUCCEEDED(budgetAdapter_->GetDesc(&desc))) {
            nvidiaBridgeVendorNvidia_ = desc.VendorId == 0x10DE;
            nvidiaBridgeVendorChecked_ = true;
        }
    }
    if (nvidiaBridgeVendorChecked_ && !nvidiaBridgeVendorNvidia_) {
        // The RTX extensions only exist on NVIDIA video processors. Do not
        // allocate/initialize the D3D11 device every backoff on AMD/Intel.
        MarkNvidiaBridgeSkipped("renderer adapter is not NVIDIA");
        nvidiaStatus_.initialized = false;
        nvidiaStatus_.nvidiaAdapter = false;
        nvidiaStatus_.lastHr = E_NOINTERFACE;
        static std::atomic<bool> consoleOnce{false};
        NoteDirectDiagnostic(noticedDirectBits_, DirectNoticeNvidiaUnavailable,
            diagnosticSink_, diagnosticSinkContext_, consoleOnce,
            [](char* text, const std::size_t size) noexcept {
                std::snprintf(text, size,
                    "NVIDIA 超分/自动 HDR 未生效：当前渲染显卡不是 NVIDIA 显卡");
            });
        return S_FALSE;
    }
    // The D3D12 bridge consumes the same unrotated NV12/P010 planes as the
    // shader path. Interlaced, projection and cover-art modes deliberately
    // bypass the video processor, matching the D3D11 renderer.
    if (picture->planeCount != 2 || picture->interlaced ||
        picture->coverBackdrop || !picture->allowScale) {
        MarkNvidiaBridgeSkipped();
        return S_FALSE;
    }
    if (nvidiaBridgeDisabled_) {
        MarkNvidiaBridgeSkipped("NVIDIA bridge disabled after repeated failures");
        nvidiaStatus_.initialized = false;
        nvidiaStatus_.lastHr = E_FAIL;
        static std::atomic<bool> consoleOnce{false};
        NoteDirectDiagnostic(noticedDirectBits_, DirectNoticeNvidiaUnavailable,
            diagnosticSink_, diagnosticSinkContext_, consoleOnce,
            [](char* text, const std::size_t size) noexcept {
                std::snprintf(text, size,
                    "NVIDIA 超分/自动 HDR 未生效：桥接组件连续失败已禁用");
            });
        return S_FALSE;
    }
    if (!nvidiaBridge_) {
        // The shared fence and adapter are created with the renderer, but a frame
        // can arrive before both are ready. Do not burn the only attempt on that
        // race: wait until the prerequisites exist, and back off after a real
        // initialization failure instead of retrying every presented frame.
        if (nvidiaSourceFenceHandle_ == nullptr || budgetAdapter_ == nullptr) {
            MarkNvidiaBridgeSkipped("NVIDIA bridge prerequisites not ready");
            return S_FALSE;
        }
        if (nvidiaBridgeRetryCountdown_ > 0) {
            --nvidiaBridgeRetryCountdown_;
            // Keep the previous failed init's lastStage/lastHr so status
            // reporting sees DriverRejected rather than a generic skip.
            nvidiaStatus_.vsrActive = nvidiaStatus_.hdrActive = nvidiaStatus_.hdrRgbActive = false;
            nvidiaStatus_.vsrYieldedToHdr = false;
            nvidiaStatus_.initialized = false;
            ApplyNvidiaRequestFields(nvidiaStatus_, nvidiaRequest_);
            return S_FALSE;
        }
        auto bridge = std::make_unique<NvidiaD3D12VideoBridge>();
        const auto init = bridge->Initialize(device_.Get(), budgetAdapter_.Get(),
            nvidiaSourceFenceHandle_);
        nvidiaStatus_ = bridge->GetStatus();
        if (SUCCEEDED(init) && nvidiaStatus_.initialized) {
            nvidiaBridge_ = std::move(bridge);
            nvidiaBridgeStats_ = {};
            nvidiaBridgeFailures_ = 0;
            nvidiaBridgeRetryCountdown_ = 0;
        } else {
            ++nvidiaBridgeFailures_;
            ApplyNvidiaRequestFields(nvidiaStatus_, nvidiaRequest_);
            const auto failStage = nvidiaStatus_.lastStage != nullptr ?
                nvidiaStatus_.lastStage : "Initialize";
            const auto failHr = FAILED(init) ? init : nvidiaStatus_.lastHr;
            nvidiaStatus_.lastHr = failHr;
            {
                static std::atomic<bool> consoleInitOnce{false};
                NoteDirectDiagnostic(noticedDirectBits_, DirectNoticeNvidiaInitFailed,
                    diagnosticSink_, diagnosticSinkContext_, consoleInitOnce,
                    [&](char* text, const std::size_t size) noexcept {
                        std::snprintf(text, size,
                            "NVIDIA 超分/自动 HDR 桥接初始化未通过（阶段 %s，hr=0x%08X），将退避重试",
                            failStage, static_cast<unsigned>(failHr));
                    });
            }
            if (nvidiaBridgeFailures_ >= 5) {
                nvidiaBridgeDisabled_ = true;
                nvidiaBridgeRetryCountdown_ = 0;
                static std::atomic<bool> consoleOnce{false};
                NoteDirectDiagnostic(noticedDirectBits_, DirectNoticeNvidiaUnavailable,
                    diagnosticSink_, diagnosticSinkContext_, consoleOnce,
                    [](char* text, const std::size_t size) noexcept {
                        std::snprintf(text, size,
                            "NVIDIA 超分/自动 HDR 未生效：桥接组件初始化连续失败，已停用（重新开关功能可重新探测）");
                    });
            } else {
                nvidiaBridgeRetryCountdown_ = 60u << (nvidiaBridgeFailures_ - 1);
            }
            return S_FALSE;
        }
    }
    if (!nvidiaBridge_ || !nvidiaStatus_.initialized) {
        MarkNvidiaBridgeSkipped("bridge unavailable");
        nvidiaStatus_.initialized = false;
        return S_FALSE;
    }

    auto request = nvidiaRequest_;
    request.sourceWidth = request.sourceWidth != 0 ? request.sourceWidth :
        static_cast<UINT>(decodedTexture_.desc.Width);
    request.sourceHeight = request.sourceHeight != 0 ? request.sourceHeight : decodedTexture_.desc.Height;
    request.targetWidth = request.targetWidth != 0 ? request.targetWidth :
        static_cast<UINT>(std::max(picture->viewport.Width, 1.0f));
    request.targetHeight = request.targetHeight != 0 ? request.targetHeight :
        static_cast<UINT>(std::max(picture->viewport.Height, 1.0f));
    request.rotation = static_cast<UINT>(picture->video.viewRotation);

    ++nvidiaReadyValue_;
    ID3D12Resource* output = nullptr;
    UINT outputSlot = UINT_MAX;
    const auto hr = nvidiaBridge_->Process(decodedTexture_.resource.Get(),
        decodedTexture_.sharedHandle, nvidiaSourceFenceValue_, request, nvidiaReadyValue_,
        &output, outputSlot);
    nvidiaStatus_ = nvidiaBridge_->GetStatus();
    const auto bridgeStats = nvidiaBridge_->GetStats();
    const auto addDelta = [](UINT64& destination, const UINT64 current, const UINT64 previous) noexcept {
        if (current >= previous) destination += current - previous;
    };
    addDelta(stats_.bridgeFrames, bridgeStats.frames, nvidiaBridgeStats_.frames);
    addDelta(stats_.bridgeSourceWaits, bridgeStats.sourceWaits, nvidiaBridgeStats_.sourceWaits);
    addDelta(stats_.bridgeConsumedWaits, bridgeStats.consumedWaits, nvidiaBridgeStats_.consumedWaits);
    addDelta(stats_.bridgeRingWaits, bridgeStats.ringWaits, nvidiaBridgeStats_.ringWaits);
    addDelta(stats_.bridgeProcessCpu100ns, bridgeStats.processCpu100ns, nvidiaBridgeStats_.processCpu100ns);
    addDelta(stats_.bridgeSourceWait100ns, bridgeStats.sourceWait100ns, nvidiaBridgeStats_.sourceWait100ns);
    addDelta(stats_.bridgeConsumedWait100ns, bridgeStats.consumedWait100ns, nvidiaBridgeStats_.consumedWait100ns);
    addDelta(stats_.bridgeBltCall100ns, bridgeStats.bltCall100ns, nvidiaBridgeStats_.bltCall100ns);
    addDelta(stats_.bridgeReadySignal100ns, bridgeStats.readySignal100ns, nvidiaBridgeStats_.readySignal100ns);
    addDelta(stats_.bridgeFlush100ns, bridgeStats.flush100ns, nvidiaBridgeStats_.flush100ns);
    nvidiaBridgeStats_ = bridgeStats;
    if (FAILED(hr) || output == nullptr) {
        nvidiaStatus_.vsrActive = false;
        nvidiaStatus_.hdrActive = false;
        nvidiaStatus_.hdrRgbActive = false;
        if (SUCCEEDED(hr) && output == nullptr) {
            // Clean policy skip from Process(): it already published the exact
            // reason (vsrResolutionOutOfRange, vsrNotUpscaling, sourceSdr/HDR
            // gates, driver rejection latch) and lastStage. Preserve them;
            // wiping them misreported 4K/non-upscale as a driver failure and
            // fired a bogus "produced no output" notice.
            return S_OK;
        }
        // Genuine processing failure: clear derived active flags, keep the
        // bridge's failure lastStage and lastHr for reason mapping.
        nvidiaStatus_.vsrYieldedToHdr = false;
        nvidiaStatus_.vsrNotUpscaling = false;
        nvidiaStatus_.vsrResolutionOutOfRange = false;
        if (FAILED(nvidiaStatus_.lastHr) == false) nvidiaStatus_.lastHr = hr;
        const auto failStage = nvidiaStatus_.lastStage != nullptr ?
            nvidiaStatus_.lastStage : "Process";
        const auto failHr = nvidiaStatus_.lastHr;
        static std::atomic<bool> consoleOnce{false};
        NoteDirectDiagnostic(noticedDirectBits_, DirectNoticeNvidiaNoOutput,
            diagnosticSink_, diagnosticSinkContext_, consoleOnce,
            [&](char* text, const std::size_t size) noexcept {
                std::snprintf(text, size,
                    "NVIDIA 超分/自动 HDR 本帧处理未通过（阶段 %s，hr=0x%08X）：已回退普通渲染路径",
                    failStage, static_cast<unsigned>(failHr));
            });
        return S_OK;
    }

    // Waiting for every bridge Blt turns the async worker back into a
    // synchronous producer: the D3D12 queue cannot record the next draw until
    // the D3D11 Blt has finished. At high source rates the picture is allowed
    // to sample the previous completed ring slot while the worker stays one
    // frame ahead. Low-rate sources keep the exact per-frame wait so A/V sync
    // does not gain a frame of latency.
    const bool highRateSource = nvidiaRequest_.sourceFrameRateNum >= 90u;
    const bool asyncPipeline = nvidiaBridge_->AsyncEnabled() && highRateSource &&
        bridgeStats.frames > 4u;
    if (!asyncPipeline) {
        auto wait = queue_->Wait(nvidiaBridge_->ReadyFence(), nvidiaReadyValue_);
        if (FAILED(wait)) return wait;
    }

    bridgePicture = *picture;
    const auto status = nvidiaBridge_->GetStatus();
    if (status.hdrActive) {
        // Same re-tag as ApplyTrueHdr: the extension wrote PQ-coded BT.2020
        // samples into an R10G10B10A2 surface.
        bridgePicture.video.inputLayout = 0;
        bridgePicture.video.sampleScale = 1.0f;
        bridgePicture.video.transfer = 1;
        bridgePicture.video.gamut = 1;
        bridgePicture.video.hdrPeak = 1000.0f;
        bridgePicture.planeCount = 1;
        source[0] = {output, DXGI_FORMAT_R10G10B10A2_UNORM, 0};
        source[1] = {};
        source[2] = {};
    } else if (status.hdrRgbActive) {
        // Standard video processor HDR10 -> linear scRGB (R16F). The shader
        // receives linear light at 80 nits/unit, so ColorMode==2 can return it
        // without decoding PQ per pixel.
        bridgePicture.video.inputLayout = 0;
        bridgePicture.video.sampleScale = 1.0f;
        bridgePicture.video.transfer = 3;
        bridgePicture.video.gamut = 0;
        bridgePicture.planeCount = 1;
        source[0] = {output, DXGI_FORMAT_R16G16B16A16_FLOAT, 0};
        source[1] = {};
        source[2] = {};
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
        FFF_ZCColorConvert(1); // HDR10 PQ -> linear scRGB
#endif
    } else {
        const auto eightBit = decodedTexture_.desc.Format == DXGI_FORMAT_NV12;
        bridgePicture.planeCount = 2;
        source[0] = {output, eightBit ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM, 0};
        source[1] = {output, eightBit ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R16G16_UNORM, 1};
        source[2] = {};
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
        // Single shader conversion; classify by the decoded transfer/gamut.
        const std::uint64_t colorKind = bridgePicture.video.transfer == 1 ? 1u :
            bridgePicture.video.gamut == 1 ? 2u : 0u;
        FFF_ZCColorConvert(colorKind);
#endif
    }
    active = true;
    nvidiaDrawActive_ = true;
    nvidiaOutput_ = output;
    nvidiaOutputSlot_ = outputSlot;
    return S_OK;
}

HRESULT D3D12VideoRenderer::RecordDirectFallbackCopy() noexcept {
    if (!directFallbackPending_ || !directDecoded_ || !decodedTexture_.resource) return S_OK;
    directFallbackPending_ = false;
    auto* dest = decodedTexture_.resource.Get();
    Transition(dest, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
    for (UINT plane = 0; plane < 2; ++plane) {
        D3D12_TEXTURE_COPY_LOCATION from{};
        from.pResource = directDecoded_.Get();
        from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        from.SubresourceIndex = directSlice_ + plane * directDecoded_->GetDesc().DepthOrArraySize;
        D3D12_TEXTURE_COPY_LOCATION to{};
        to.pResource = dest;
        to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        to.SubresourceIndex = plane;
        const D3D12_BOX crop{0, 0, 0, directWidth_ >> plane, directHeight_ >> plane, 1};
        commands_->CopyTextureRegion(&to, 0, 0, 0, &from, &crop);
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
        FFF_ZCCopyCall(reinterpret_cast<std::uint64_t>(directDecoded_.Get()),
            reinterpret_cast<std::uint64_t>(dest), 0);
#endif
    }
    Transition(dest, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
    {
        const auto eightBitFb = directFormat_ == DXGI_FORMAT_NV12;
        const std::uint64_t fbBytes = static_cast<std::uint64_t>(directWidth_) *
            directHeight_ * (eightBitFb ? 3u : 4u) / 2u;
        FFF_ZCCopyFrame(NeedsNvidiaBridgeSource() ? 2u : 5u, fbBytes);
    }
#endif
    if (directFence_ && directFence_->GetCompletedValue() < directFenceValue_)
        return queue_->Wait(directFence_.Get(), directFenceValue_);
    return S_OK;
}

HRESULT D3D12VideoRenderer::RecordDraw(const UINT index, ID3D12Resource* target,
    const Picture* picture, std::span<const Overlay> overlays, const D3D12_RESOURCE_STATES initial,
    const D3D12_RESOURCE_STATES final) noexcept {
    nvidiaDrawActive_ = false;
    nvidiaOutput_ = nullptr;
    nvidiaOutputSlot_ = UINT_MAX;
    const auto desc = target->GetDesc();
    const auto formatIndex = OutputIndex(desc.Format);
    const bool skipPicture = SkipPictureEnabled();
    auto hr = PreparePipelines(desc.Format);
    if (FAILED(hr)) return hr;
    // Leases for the decoder surfaces this draw samples. They are installed on
    // draws_[index] only after Wait(slot.fence) below proves that slot's
    // previous draw has finished, so the surfaces it leased stay out of
    // FFmpeg's pool until the GPU is done with them. Until that handover the
    // old leases stay in draws_[index] and this frame's refs live in this
    // guard (released automatically on any early return).
    struct PendingLeases {
        AVBufferRef* base = nullptr;
        AVBufferRef* el = nullptr;
        ~PendingLeases() noexcept {
            av_buffer_unref(&base);
            av_buffer_unref(&el);
        }
    } pendingLeases;
    auto& slot = draws_[index];
    std::array<View, VideoPlaneCount> source{};
    bool decodedNeedsTransition = false;
    constexpr DXGI_FORMAT nullFormats[ResourceCount] = {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM,
        DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
        DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_UINT, DXGI_FORMAT_R16_UINT};
    bool scale = false;
    bool directSource = false;
    bool directNeedsTransition = false;
    bool directArraySource = false;
    bool elDirectSource = false;
    bool backdrop = picture && !skipPicture && picture->coverBackdrop;
    Picture bridgePicture{};
    bool nvidiaActive = false;
    if (picture && !skipPicture) {
        if (picture->planeCount == 0 || picture->planeCount > VideoPlaneCount) return E_INVALIDARG;
        // Run the bridge check on every video draw (including CPU-plane frames)
        // so per-frame status never reflects a stale previous frame and CPU
        // NV12/P010 input packed by Upload() reaches the bridge as well.
        const auto bridgeResult = TryNvidiaBridge(picture, source, bridgePicture, nvidiaActive);
        if (FAILED(bridgeResult)) return bridgeResult;
        if (nvidiaActive) {
            picture = &bridgePicture;
        } else if (decodedActive_) {
            {
                if (picture->planeCount != 2 || !decodedTexture_.resource) return E_INVALIDARG;
                    // Direct sampling is valid for scaled/rotated viewports too: the
                    // three-plane shader handles Lanczos3/bilinear sampling and UV
                    // rotation from the decoder surface directly. The old gate forced
                    // a copy for any viewport≠source mismatch; relaxing it saves the
                    // copy (466 µs/frame) at the cost of the shader doing the scaling
                    // itself (which it already does for the copy path).
                    bool needsScale = false;
                    if (directDecodeActive_ && picture->allowScale) {
                        const auto rotate = static_cast<UINT>(picture->video.viewRotation) & 1u;
                        const auto width = rotate ? picture->viewport.Height : picture->viewport.Width;
                        const auto height = rotate ? picture->viewport.Width : picture->viewport.Height;
                        needsScale = std::abs(width - static_cast<float>(directWidth_)) > 0.5f ||
                            std::abs(height - static_cast<float>(directHeight_)) > 0.5f;
                    }
                    if (directDecodeActive_ &&
                        (!picture->auxiliary.enabled || elDirectActive_)) {
                        directSource = true;
                        directNeedsTransition = true;
                        elDirectSource = picture->auxiliary.enabled && elDirectActive_;
                        const auto eightBit = directFormat_ == DXGI_FORMAT_NV12;
                        const bool directArray = directDecoded_->GetDesc().DepthOrArraySize > 1;
                        directArraySource = directArray;
                        source[0] = {directDecoded_.Get(), eightBit ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM,
                            0, directSlice_, directArray};
                        source[1] = {directDecoded_.Get(), eightBit ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R16G16_UNORM,
                            1, directSlice_, directArray};
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
                        {
                            const std::uint64_t directBytes = static_cast<std::uint64_t>(directWidth_) *
                                directHeight_ * (eightBit ? 3u : 4u) / 2u;
                            FFF_ZCDirect(reinterpret_cast<std::uint64_t>(directDecoded_.Get()), directBytes);
                        }
#endif
                        // Take this frame's lease; it is installed on the draw
                        // slot only once Wait(slot.fence) has retired the slot's
                        // previous draw (see the handover after PrepareScale).
                        if (directFrameRef_)
                            pendingLeases.base = std::exchange(directFrameRef_, nullptr);
                        // The EL frame shares the same draw-slot lease: it stays alive
                        // until this slot's fence signals, mirroring the base ref above.
                        if (elDirectSource && elDirectFrameRef_)
                            pendingLeases.el = std::exchange(elDirectFrameRef_, nullptr);
                    } else {
                        if (directDecodeActive_) {
                            directFallbackPending_ = true;
                            static std::atomic<bool> consoleOnce{false};
                            NoteDirectDiagnostic(noticedDirectBits_, DirectNoticeDrawFallback,
                                diagnosticSink_, diagnosticSinkContext_, consoleOnce,
                                [&](char* text, const std::size_t size) noexcept {
                                    std::snprintf(text, size,
                                        "直采绘制回退：本帧改用内部拷贝（增强层=%d，桥源=%d）",
                                        picture->auxiliary.enabled ? 1 : 0,
                                        NeedsNvidiaBridgeSource() ? 1 : 0);
                                });
                        }
                        const auto eightBit = decodedTexture_.desc.Format == DXGI_FORMAT_NV12;
                        source[0] = {decodedTexture_.resource.Get(), eightBit ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM, 0};
                        source[1] = {decodedTexture_.resource.Get(), eightBit ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R16G16_UNORM, 1};
                        decodedNeedsTransition = true;
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
                        {
                            const std::uint64_t copyBytes = static_cast<std::uint64_t>(directWidth_) *
                                directHeight_ * (eightBit ? 3u : 4u) / 2u;
                            const std::uint32_t reason = picture->auxiliary.enabled ? 1u :
                                NeedsNvidiaBridgeSource() ? 2u :
                                (needsScale ? 0u : 5u);
                            FFF_ZCCopyFrame(reason, copyBytes);
                        }
#endif
                        // Same rule as the direct branch: the lease is handed to
                        // the slot only after Wait(slot.fence) retires the draw
                        // the slot still holds (a direct upload whose frame fell
                        // back to the copy path still lives in draws_[index].
                        // decoded).
                        if (directFrameRef_)
                            pendingLeases.base = std::exchange(directFrameRef_, nullptr);
                    }
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
                    // Bridge/native-VP inactive: the three-plane shader performs the
                    // single conversion. Classify by decoded transfer/gamut.
                    const std::uint64_t colorKind = picture->video.transfer == 1 ? 1u :
                        picture->video.gamut == 1 ? 2u : 0u;
                    FFF_ZCColorConvert(colorKind);
#endif
                }
            } else {
            for (UINT i = 0; i < picture->planeCount; ++i) {
                if (!textures_[i].resource) return E_INVALIDARG;
                source[i] = {textures_[i].resource.Get(), textures_[i].desc.Format};
            }
#if defined(FFF_LEDGER_BUILD) && FFF_LEDGER_BUILD
            // CPU-uploaded source (no decoder binding): classify as a cpuPlane
            // copy frame and record the single shader conversion, so per-frame
            // counters close against presented frames on 8K / CPU decode.
            {
                const std::uint64_t uploadBytes = static_cast<std::uint64_t>(picture->viewport.Width) *
                    static_cast<std::uint64_t>(picture->viewport.Height) * 2u;
                FFF_ZCCopyFrame(5u, uploadBytes);
                const std::uint64_t uploadColorKind = picture->video.transfer == 1 ? 1u :
                    picture->video.gamut == 1 ? 2u : 0u;
                FFF_ZCColorConvert(uploadColorKind);
            }
#endif
        }
        hr = PrepareScale(*picture, source, scale);
        if (FAILED(hr)) return hr;
        if (backdrop) {
            hr = PrepareBackdrop(picture);
            if (hr == E_OUTOFMEMORY) {
                const auto drain = Drain();
                if (FAILED(drain)) return drain;
                for (auto& texture : backdrop_) Release(texture);
                backdropGeneration_ = 0;
                backdrop = false;
            } else if (FAILED(hr)) return hr;
            if (backdrop && !backdropPipelines_[formatIndex]) {
                hr = CreatePipeline(overlayRoot_.Get(), {FFFCoverBackdropPixelShaderBytecode,
                    sizeof(FFFCoverBackdropPixelShaderBytecode)}, desc.Format, false, &backdropPipelines_[formatIndex]);
                if (FAILED(hr)) return hr;
            }
        }
        hr = Wait(slot.fence);
        if (FAILED(hr)) return hr;
        // This slot's previous draw has finished on the GPU: retire the leases
        // it held and install this frame's. Handing over here (after the CPU
        // side preparation) keeps the original late wait, so that preparation
        // still overlaps the tail of any in-flight GPU frame.
        if (pendingLeases.base != nullptr) {
            av_buffer_unref(&draws_[index].decoded);
            draws_[index].decoded = std::exchange(pendingLeases.base, nullptr);
        }
        if (pendingLeases.el != nullptr) {
            av_buffer_unref(&draws_[index].elDecoded);
            draws_[index].elDecoded = std::exchange(pendingLeases.el, nullptr);
        }
        hr = EnsureBuffer(slot.buffer, (backdrop ? 4 : 3) * ConstantStride, D3D12_HEAP_TYPE_UPLOAD);
        if (FAILED(hr)) return hr;
    }
    hr = Begin(slot);
    if (FAILED(hr)) return hr;
    // The direct fallback copy writes decodedTexture_ through COMMON <->
    // COPY_DEST. It has to run before the entry barriers below, which then
    // borrow that same texture as an SRV: running it afterwards starts from a
    // texture already moved to PIXEL_SHADER_RESOURCE and leaves it in COMMON
    // while the shader is about to sample it.
    if (directFallbackPending_) {
        hr = RecordDirectFallbackCopy();
        if (FAILED(hr)) return hr;
    }
    // Entry transitions all touch independent resources, so a single
    // ResourceBarrier call carries them (each call has driver-side validation
    // cost; the default direct frame previously issued these one by one).
    // A simultaneous-access decoder surface has an immutable layout and is
    // promoted from COMMON implicitly on the first shader read; transitioning
    // it explicitly would ask the driver for a layout/flush pass on a resource
    // the video decode queue also writes. Only exclusive surfaces (diagnostic
    // DECODER_EXCLUSIVE mode) get the explicit borrow.
    const bool elNeedsTransition = picture != nullptr && picture->auxiliary.enabled &&
        elPacked_ && elTexture_.resource != nullptr;
    {
        D3D12_RESOURCE_BARRIER entry[6]{};
        UINT entryCount = 0;
        const auto borrowAsSrv = [&](ID3D12Resource* resource) noexcept {
            if (resource == nullptr) return;
            auto& barrier = entry[entryCount++];
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
        };
        if (directNeedsTransition && !directSimultaneous_) borrowAsSrv(directDecoded_.Get());
        if (elDirectSource && !elDirectSimultaneous_) borrowAsSrv(elDirectDecoded_.Get());
        if (decodedNeedsTransition) borrowAsSrv(decodedTexture_.resource.Get());
        if (elNeedsTransition) borrowAsSrv(elTexture_.resource.Get());
        if (nvidiaActive) borrowAsSrv(nvidiaOutput_);
        if (entryCount) commands_->ResourceBarrier(entryCount, entry);
    }
    const auto timing = timestamps_ && index < bufferCount_;
    if (timing) commands_->EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index * 2);
    UINT viewOffset = 0, rtvOffset = 0;
    ID3D12DescriptorHeap* heaps[] = {views_.Get()};
    commands_->SetDescriptorHeaps(1, heaps);
    commands_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const auto rtv = Rtv(index, rtvOffset++, target);
    const auto width = static_cast<UINT>(desc.Width);
    const auto height = desc.Height;
    Transition(target, initial, D3D12_RESOURCE_STATE_RENDER_TARGET);
    constexpr float black[4] = {0, 0, 0, 1};
    constexpr float transparent[4]{};
    // 视频铺满整个 backbuffer 时，清屏结果会被 picture draw 完全覆盖；
    // 只在有黑边、无视频或 backdrop 需要底色时清除。DWM 合成仍能看到
    // 上一帧残留的唯一窗口是 picture 不覆盖全屏，因此这个判断按 viewport
    // 的四个边界做，不依赖内容是否透明。
    bool fullCover = false;
    if (picture && !picture->coverBackdrop && width > 0 && height > 0) {
        const auto& vp = picture->viewport;
        fullCover = vp.TopLeftX <= 0.5f && vp.TopLeftY <= 0.5f &&
            vp.Width >= static_cast<float>(width) - 0.5f &&
            vp.Height >= static_cast<float>(height) - 0.5f;
    }
    if (!fullCover && !SkipClearEnabled())
        commands_->ClearRenderTargetView(rtv, !picture && index == ReadSlot ? transparent : black, 0, nullptr);

    if (picture && !skipPicture) {
        const auto constants = slot.buffer.resource->GetGPUVirtualAddress();
        auto videoSettings = picture->video;
        if (directSource) videoSettings.padding2 = static_cast<float>(directSlice_);
        // Only the array+array direct-packed permutation reads Reserved as the EL
        // slice; the packed 2D variant samples the single-slice surface directly
        // and keeps the caller's value.
        if (elDirectSource && elDirectArray_)
            videoSettings.reserved = static_cast<UINT>(elDirectSlice_);
        std::memcpy(slot.buffer.mapped, &videoSettings, sizeof(videoSettings));
        std::memcpy(slot.buffer.mapped + ConstantStride, &picture->dynamic, sizeof(picture->dynamic));
        std::memcpy(slot.buffer.mapped + 2 * ConstantStride, &picture->auxiliary, sizeof(picture->auxiliary));
        const auto bindViews = [&](const std::array<View, VideoPlaneCount>& planes) noexcept {
            const auto base = viewOffset;
            for (UINT i = 0; i < ResourceCount; ++i) {
                auto view = i < planes.size() ? planes[i] : View{};
                const bool active = (i == 3 && picture->dynamic.enabled) || (i == 4 && picture->dynamic.transformEnabled) ||
                    (i >= 5 && picture->auxiliary.enabled);
                if (active && i >= 5 && elDirectSource) {
                    // Direct EL: P010 decoder slice, t5 luma / t6 interleaved chroma.
                    // The array slice and plane make the view R16_UNORM / R16G16_UNORM.
                    view = i == 5
                        ? View{elDirectDecoded_.Get(), DXGI_FORMAT_R16_UNORM, 0, elDirectSlice_, elDirectArray_}
                        : View{elDirectDecoded_.Get(), DXGI_FORMAT_R16G16_UNORM, 1, elDirectSlice_, elDirectArray_};
                    if (i == 7) view = View{};
                } else if (active && i >= 5 && elPacked_ && elTexture_.resource) {
                    // P010 plane pair: t5 is luma, t6 is U and V interleaved, and the
                    // packed variant declares no t7. The plane slice is what makes the
                    // view R16_UNORM / R16G16_UNORM rather than the whole surface.
                    view = i == 5
                        ? View{elTexture_.resource.Get(), DXGI_FORMAT_R16_UNORM, 0}
                        : View{elTexture_.resource.Get(), DXGI_FORMAT_R16G16_UNORM, 1};
                    if (i == 7) view = View{};
                } else if (active && textures_[i].resource) {
                    view = {textures_[i].resource.Get(), textures_[i].desc.Format};
                }
                if (!view.resource) view.format = nullFormats[i];
                WriteView(index, viewOffset++, view, i == 4);
            }
            return base;
        };
        if (backdrop) {
            auto settings = picture->video;
            settings.reserved = 1;
            settings.outputWidth = static_cast<float>(backdrop_[0].desc.Width);
            settings.outputHeight = static_cast<float>(backdrop_[0].desc.Height);
            settings.imageModeX = settings.viewRotation = 0; settings.projection360 = 0;
            std::memcpy(slot.buffer.mapped + 3 * ConstantStride, &settings, sizeof(settings));
            const auto views = bindViews(source);
            RecordBackdrop(index, viewOffset, rtvOffset, *picture, views, constants, rtv, width, height, desc.Format);
        }
        RecordScale(index, viewOffset, rtvOffset, *picture, source, scale);
        const auto videoViews = bindViews(source);
        commands_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        SetViewport(picture->viewport, width, height);
        commands_->SetGraphicsRootSignature(pictureRoot_.Get());
        commands_->SetGraphicsRootDescriptorTable(0, ViewHandle(index, videoViews));
        for (UINT i = 0; i < 3; ++i)
            commands_->SetGraphicsRootConstantBufferView(i + 1, constants + i * ConstantStride);
        // The packed variant is the same picture shader with the auxiliary layer's
        // interleaved chroma in mind; it is selected only for the frames whose layer
        // actually arrived as a hardware surface.
        const bool packedEl = picture->auxiliary.enabled && elPacked_ && elPackedPipelines_[formatIndex];
        const bool directPacked = elDirectSource && elDirectArray_ &&
            directPackedPipelines_[formatIndex];
        commands_->SetPipelineState(directPacked
            ? directPackedPipelines_[formatIndex].Get()
            : packedEl ? elPackedPipelines_[formatIndex].Get()
            : directSource && directArraySource ? directPipelines_[formatIndex].Get()
                           : picturePipelines_[formatIndex].Get());
        commands_->DrawInstanced(3, 1, 0, 0);
    }

    if (!overlays.empty()) {
        // The picture draw above already bound this RTV; only rebind when the
        // picture was skipped entirely (no OMSetRenderTargets happened yet).
        if (!picture || skipPicture)
            commands_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        commands_->SetGraphicsRootSignature(overlayRoot_.Get());
        commands_->SetPipelineState(overlayPipelines_[formatIndex].Get());
        for (const auto& overlay : overlays) {
            if (overlay.index >= OverlayCount || !overlays_[overlay.index].resource ||
                overlay.viewport.Width <= 0 || overlay.viewport.Height <= 0) continue;
            const auto& texture = overlays_[overlay.index];
            WriteView(index, viewOffset, {texture.resource.Get(), texture.desc.Format});
            commands_->SetGraphicsRootDescriptorTable(0, ViewHandle(index, viewOffset++));
            commands_->SetGraphicsRoot32BitConstants(1, static_cast<UINT>(overlay.constants.size()),
                overlay.constants.data(), 0);
            SetViewport(overlay.viewport, width, height);
            commands_->DrawInstanced(3, 1, 0, 0);
        }
    }
    // Exit transitions: backbuffer hand-back plus every borrowed surface parked
    // to COMMON for the next decode/upload. Independent resources — one call.
    {
        D3D12_RESOURCE_BARRIER exit[5]{};
        UINT exitCount = 0;
        const auto park = [&](ID3D12Resource* resource, const D3D12_RESOURCE_STATES before,
            const D3D12_RESOURCE_STATES after) noexcept {
            if (resource == nullptr || before == after) return;
            auto& barrier = exit[exitCount++];
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
            barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        };
        park(target, D3D12_RESOURCE_STATE_RENDER_TARGET, final);
        if (nvidiaActive)
            park(nvidiaOutput_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        else if (decodedNeedsTransition)
            // Upload() always begins from COMMON. The shader path borrowed the
            // decoded texture as an SRV for this draw, so hand it back in the
            // state the next frame's upload expects instead of leaving it
            // PIXEL_SHADER_RESOURCE (which made the next COPY_DEST transition
            // invalid and failed playback after the first frame).
            park(decodedTexture_.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        else if (directNeedsTransition && !directSimultaneous_)
            // The exclusive direct decoder texture is handed back to COMMON for
            // the next decode. A simultaneous-access decoder surface was never
            // transitioned and already reads as COMMON (implicit decay).
            park(directDecoded_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        if (elNeedsTransition)
            // Same hand-back for the auxiliary surface: its copy always starts from COMMON.
            park(elTexture_.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        if (elDirectSource && !elDirectSimultaneous_)
            // Hand the exclusive borrowed EL decoder slice back to COMMON for the next decode.
            park(elDirectDecoded_.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COMMON);
        if (exitCount) commands_->ResourceBarrier(exitCount, exit);
    }
    if (timing) {
        commands_->EndQuery(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index * 2 + 1);
        commands_->ResolveQueryData(timestamps_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
            index * 2, 2, timestampReadback_.resource.Get(), index * 2 * sizeof(UINT64));
    }
    slot.timestamp = timing;
    return S_OK;
}

HRESULT D3D12VideoRenderer::Submit(IDXGISwapChain4* chain, const Picture* picture,
    std::span<const Overlay> overlays) noexcept {
    const auto index = chain->GetCurrentBackBufferIndex();
    if (!backBuffers_[index]) return DXGI_ERROR_INVALID_CALL;
    auto hr = RecordDraw(index, backBuffers_[index].Get(), picture, overlays,
        D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_PRESENT);
    if (FAILED(hr)) return hr;
    hr = Execute(draws_[index]);
    if (SUCCEEDED(hr)) {
        if (nvidiaDrawActive_ && nvidiaBridge_)
            hr = nvidiaBridge_->SignalConsumed(queue_.Get(), nvidiaOutputSlot_);
        if (SUCCEEDED(hr) && picture) ++stats_.draws;
        for (const auto& overlay : overlays) {
            if (overlay.index >= OverlayCount || !overlays_[overlay.index].resource) continue;
            overlayFences_[overlay.index] = value_;
            ++stats_.overlayDraws;
        }
        nvidiaDrawActive_ = false;
    }
    return hr;
}

HRESULT D3D12VideoRenderer::EnsureTextDevice() noexcept {
    if (textDevice_) return S_OK;
    IUnknown* queues[] = {queue_.Get()};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    auto hr = D3D11On12CreateDevice(device_.Get(), D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, queues, ARRAYSIZE(queues), 0, &device, &context, nullptr);
    if (FAILED(hr)) return hr;
    hr = device.As(&on12_);
    if (FAILED(hr)) return hr;
    (void)device.As(&on12Checkout_);
    ComPtr<ID3D11Multithread> multithread;
    if (SUCCEEDED(context.As(&multithread))) multithread->SetMultithreadProtected(TRUE);
    textDevice_ = std::move(device);
    textContext_ = std::move(context);
    return S_OK;
}

HRESULT D3D12VideoRenderer::CreateOverlay(const UINT index, const UINT width, const UINT height,
    const DXGI_FORMAT format, ID3D11Texture2D** texture) noexcept {
    if (index >= OverlayCount || !texture || overlays_[index].bytes) return E_INVALIDARG;
    *texture = nullptr;
    auto hr = EnsureTextDevice();
    if (FAILED(hr)) return hr;
    Reclaim();
    auto& overlay = overlays_[index];
    const auto desc = TextureDesc(width, height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    if (on12Checkout_) {
        // D2D creates the allocation through D3D11On12; the native renderer
        // checks that same texture out after rasterization. No copy or sharing
        // with an independent D3D11 device is involved.
        const auto bytes = device_->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes;
        if (!CanAllocateLocal(bytes)) return E_OUTOFMEMORY;
        D3D11_TEXTURE2D_DESC text{};
        text.Width = width;
        text.Height = height;
        text.MipLevels = text.ArraySize = 1;
        text.Format = format;
        text.SampleDesc.Count = 1;
        text.Usage = D3D11_USAGE_DEFAULT;
        text.BindFlags = D3D11_BIND_RENDER_TARGET;
        hr = textDevice_->CreateTexture2D(&text, nullptr, texture);
        if (SUCCEEDED(hr)) {
            overlay.desc = desc;
            overlay.bytes = bytes;
            stats_.localBytes += bytes;
        }
        return hr;
    }
    hr = EnsureTexture(overlay, desc,
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (FAILED(hr)) return hr;
    overlay.resource->SetName(L"3FP D3D12 timed-text layer");
    D3D11_RESOURCE_FLAGS flags{};
    flags.BindFlags = D3D11_BIND_RENDER_TARGET;
    hr = on12_->CreateWrappedResource(overlay.resource.Get(), &flags,
        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, IID_PPV_ARGS(texture));
    if (FAILED(hr)) Release(overlay);
    // CreateWrappedResource starts acquired. The first D2D write uses it in
    // RENDER_TARGET; subsequent draws transition explicitly before Acquire.
    return hr;
}

HRESULT D3D12VideoRenderer::BeginOverlay(const UINT index, ID3D11Texture2D* texture) noexcept {
    if (index >= OverlayCount || !texture || !overlays_[index].bytes) return E_INVALIDARG;
    if (on12Checkout_) {
        auto& overlay = overlays_[index];
        if (!overlay.resource) return S_OK;
        ID3D12Fence* fences[] = {fence_.Get()};
        const auto hr = on12Checkout_->ReturnUnderlyingResource(texture, 1, &overlayFences_[index], fences);
        if (SUCCEEDED(hr)) overlay.resource.Reset();
        return hr;
    }
    if (overlayFences_[index] == 0) return S_OK;
    auto& slot = uploads_[uploadIndex_];
    auto hr = Begin(slot);
    if (FAILED(hr)) return hr;
    Transition(overlays_[index].resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    hr = Execute(slot);
    if (FAILED(hr)) return hr;
    ID3D11Resource* resources[] = {texture};
    on12_->AcquireWrappedResources(resources, 1);
    return S_OK;
}

HRESULT D3D12VideoRenderer::EndOverlay(const UINT index, ID3D11Texture2D* texture) noexcept {
    if (!on12Checkout_) {
        ID3D11Resource* resources[] = {texture};
        on12_->ReleaseWrappedResources(resources, 1);
    }
    if (on12Checkout_) {
        const auto hr = on12Checkout_->UnwrapUnderlyingResource(texture, queue_.Get(),
            IID_PPV_ARGS(&overlays_[index].resource));
        if (FAILED(hr)) return hr;
    }
    // Checkout records a transition to COMMON; the wrapped-resource path
    // records its output transition too. Flush after either, not before it.
    textContext_->Flush();
    // D2D writes are not submitted through Execute(); fence them as well so
    // a layer cleared before its first composite can be retired safely.
    submissionError_ = queue_->Signal(fence_.Get(), value_ + 1);
    if (SUCCEEDED(submissionError_)) overlayFences_[index] = ++value_;
    return submissionError_;
}

void D3D12VideoRenderer::ReleaseOverlay(const UINT index, ID3D11Texture2D* texture) noexcept {
    if (index >= OverlayCount || !overlays_[index].bytes) return;
    Reclaim();
    const auto value = overlayFences_[index];
    if (on12Checkout_ && texture && overlays_[index].resource) {
        ID3D12Fence* fences[] = {fence_.Get()};
        (void)on12Checkout_->ReturnUnderlyingResource(texture, 1, &overlayFences_[index], fences);
    }
    if (value > fence_->GetCompletedValue()) {
        if (retiredOverlays_[index].resource) {
            if (FAILED(Wait(retiredFences_[index]))) return;
            Release(retiredOverlays_[index]);
        }
        retiredOverlays_[index] = std::exchange(overlays_[index], {});
        retiredFences_[index] = value;
    } else {
        Release(overlays_[index]);
    }
    overlayFences_[index] = 0;
}

HRESULT D3D12VideoRenderer::ReadTexture(ID3D12Resource* image, const D3D12_BOX& region,
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint) noexcept {
    auto desc = image->GetDesc();
    if (region.left >= region.right || region.top >= region.bottom ||
        region.right > desc.Width || region.bottom > desc.Height) return E_INVALIDARG;
    desc.Width = region.right - region.left;
    desc.Height = region.bottom - region.top;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    UINT64 required = 0;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &required);
    // Some drivers report only the tightly packed texel bytes in pTotalBytes for
    // a single-row footprint, while CopyTextureRegion still uses RowPitch. Size
    // the readback buffer by the actual footprint so a 1x1 Map does not fail
    // with E_INVALIDARG against a 4-byte allocation.
    const auto footprintBytes = static_cast<UINT64>(footprint.Footprint.RowPitch) *
        footprint.Footprint.Height;
    if (required < footprintBytes) required = footprintBytes;
    auto hr = EnsureBuffer(readback_, required, D3D12_HEAP_TYPE_READBACK);
    if (FAILED(hr)) return hr;
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.pResource = image;
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.pResource = readback_.resource.Get();
    to.PlacedFootprint = footprint;
    commands_->CopyTextureRegion(&to, 0, 0, 0, &from, &region);
    return S_OK;
}

HRESULT D3D12VideoRenderer::ReadPicture(const UINT width, const UINT height, const DXGI_FORMAT format,
    const Picture* picture, std::span<const Overlay> overlays, const D3D12_BOX& region,
    void* destination, const UINT64 capacity) noexcept {
    if (!destination || region.left >= region.right || region.top >= region.bottom ||
        region.right > width || region.bottom > height || OutputIndex(format) == UINT_MAX)
        return E_INVALIDARG;
    const auto row = static_cast<UINT64>(region.right - region.left) *
        (format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8u : 4u);
    const auto required = row * (region.bottom - region.top);
    if (required > capacity) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    auto hr = EnsureTexture(readTarget_, TextureDesc(width, height, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET),
        D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (FAILED(hr)) return hr;
    hr = RecordDraw(ReadSlot, readTarget_.resource.Get(), picture, overlays,
        D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    if (FAILED(hr)) return hr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    hr = ReadTexture(readTarget_.resource.Get(), region, fp);
    if (FAILED(hr)) {
        (void)commands_->Close();
        return hr;
    }
    auto& slot = draws_[ReadSlot];
    if (FAILED(hr = Execute(slot))) return hr;
    if (nvidiaDrawActive_ && nvidiaBridge_)
        if (FAILED(hr = nvidiaBridge_->SignalConsumed(queue_.Get(), nvidiaOutputSlot_))) return hr;
    nvidiaDrawActive_ = false;
    if (FAILED(hr = Wait(slot.fence))) return hr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(fp.Footprint.RowPitch) * fp.Footprint.Height};
    void* mapped = nullptr;
    hr = readback_.resource->Map(0, &range, &mapped);
    if (FAILED(hr)) return hr;
    for (UINT y = 0; y < fp.Footprint.Height; ++y)
        std::memcpy(static_cast<std::uint8_t*>(destination) + y * row,
            static_cast<const std::uint8_t*>(mapped) + static_cast<UINT64>(y) * fp.Footprint.RowPitch,
            static_cast<std::size_t>(row));
    D3D12_RANGE noWrite{};
    readback_.resource->Unmap(0, &noWrite);
    if (readback_.bytes > RetainedReadbackBytes) Release(readback_);
    if (readTarget_.bytes > RetainedReadbackBytes) Release(readTarget_);
    return S_OK;
}

HRESULT D3D12VideoRenderer::ReadOverlayAlpha(const UINT index, UINT64& visible) noexcept {
    visible = 0;
    if (index >= OverlayCount || !overlays_[index].resource || !overlayFences_[index]) return E_INVALIDARG;
    auto& slot = draws_[ReadSlot];
    auto hr = Begin(slot);
    if (FAILED(hr)) return hr;
    const auto& texture = overlays_[index];
    auto* source = texture.resource.Get();
    const auto state = on12Checkout_ ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    Transition(source, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const D3D12_BOX box{0, 0, 0, static_cast<UINT>(texture.desc.Width), texture.desc.Height, 1};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    hr = ReadTexture(source, box, fp);
    Transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
    if (FAILED(hr)) { (void)commands_->Close(); return hr; }
    if (FAILED(hr = Execute(slot)) || FAILED(hr = Wait(slot.fence))) return hr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(fp.Footprint.RowPitch) * box.bottom};
    void* mapped = nullptr;
    hr = readback_.resource->Map(0, &range, &mapped);
    if (FAILED(hr)) return hr;
    const bool half = texture.desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT;
    for (UINT y = 0; y < box.bottom; ++y) {
        const auto* row = static_cast<const std::uint8_t*>(mapped) + static_cast<UINT64>(y) * fp.Footprint.RowPitch;
        for (UINT x = 0; x < box.right; ++x)
            visible += half ? (reinterpret_cast<const std::uint16_t*>(row)[x * 4u + 3u] & 0x7fffu) != 0 :
                row[x * 4u + 3u] != 0;
    }
    D3D12_RANGE noWrite{};
    readback_.resource->Unmap(0, &noWrite);
    if (readback_.bytes > RetainedReadbackBytes) Release(readback_);
    return S_OK;
}
