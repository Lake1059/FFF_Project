#pragma once

#include "3FP/Render/VideoShaderSettings.h"
#include "3FP/Render/D3D12/NvidiaD3D12VideoBridge.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>
#include <d3d11on12.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

struct AVFrame;
struct AVBufferRef;

struct FFF3FPD3D12Overlay {
    UINT index;
    D3D12_VIEWPORT viewport;
    std::array<std::uint32_t, 8> constants;
};

struct FFF3FPD3D12Picture {
    D3D12_VIEWPORT viewport{};
    VideoShaderSettings video{};
    DynamicShaderSettings dynamic{};
    ElCompositionSettings auxiliary{};
    UINT planeCount = 0;
    UINT scaleFilter = 1;
    std::uint32_t backdropTint = 0;
    float backdropRadius = 0;
    UINT backdropPasses = 0, backdropDownsample = 0;
    bool allowScale = true;
    bool fastScale = false;
    bool coverBackdrop = false;
    // Source metadata that is not expressible in VideoShaderSettings but is
    // needed by fixed-function paths: VP color space and deinterlace gating.
    bool fullRange = false;
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_CUSTOM;
    bool interlaced = false;
};

// Owns the native video, scale and composite resources. D3D11On12 is created
// lazily for Direct2D/DirectWrite; it does not participate in video rendering.
class D3D12VideoRenderer final {
public:
    // 4K and below keep a third back buffer so DWM/present can overlap the next
    // draw; 8K stays at two because one extra 16F frame is 265 MB. The actual
    // count is selected before the swap chain is created and is never changed
    // while buffers are alive.
    static constexpr UINT MaxBufferCount = 3;
    static constexpr UINT OverlayCount = 5;
    static constexpr UINT VideoPlaneCount = 3;
    static constexpr UINT ResourceCount = 8; // shader t0..t7

    struct UploadPlane {
        const void* data = nullptr;
        std::ptrdiff_t rowPitch = 0;
        UINT width = 0, height = 0, depth = 1;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    using Overlay = FFF3FPD3D12Overlay;
    using Picture = FFF3FPD3D12Picture;
    struct Stats {
        UINT64 draws = 0, scalePasses = 0, overlayDraws = 0;
        UINT64 scaleCpu100ns = 0, wait100ns = 0, gpu100ns = 0, gpuSamples = 0;
        UINT64 localBytes = 0, uploadBytes = 0, readbackBytes = 0;
        UINT64 scaleBudgetSkips = 0;
        // NVIDIA D3D12->D3D11 bridge, split by stage. These are cumulative and
        // copied from the bridge on the render thread; GetStats() never touches
        // the D3D11 context.
        UINT64 bridgeFrames = 0, bridgeSourceWaits = 0, bridgeConsumedWaits = 0;
        UINT64 bridgeRingWaits = 0;
        UINT64 bridgeProcessCpu100ns = 0, bridgeSourceWait100ns = 0;
        UINT64 bridgeConsumedWait100ns = 0, bridgeBltCall100ns = 0;
        UINT64 bridgeReadySignal100ns = 0, bridgeFlush100ns = 0;
    };

    D3D12VideoRenderer() = default;
    ~D3D12VideoRenderer();
    D3D12VideoRenderer(const D3D12VideoRenderer&) = delete;
    D3D12VideoRenderer& operator=(const D3D12VideoRenderer&) = delete;
    HRESULT Initialize(IDXGIAdapter* adapter) noexcept;
    ID3D12Device* Device() const noexcept { return device_.Get(); }
    ID3D12CommandQueue* Queue() const noexcept { return queue_.Get(); }
    HRESULT DeviceStatus() const noexcept;
    HRESULT PrepareBuffers(IDXGISwapChain4* chain) noexcept;
    // Must be called before PrepareBuffers()/swap-chain creation. 2 = minimum
    // latency/memory, 3 = one extra present overlap. Values outside 2..3 clamp.
    void SetSwapChainBufferCount(UINT count) noexcept;
    UINT SwapChainBufferCount() const noexcept { return bufferCount_; }
    HRESULT ReleaseBuffers() noexcept;
    HRESULT ResetVideo() noexcept;
    // In-memory, per-playback direct-sampling diagnostics for the host's media
    // info view (never written to disk). The renderer hands one-shot notices to
    // this sink; ResetVideo() and ResetDiagnosticNotices() start a fresh
    // playback so the next session records its own notices again.
    using DiagnosticSink = void (*)(void* context, const char* message) noexcept;
    void SetDiagnosticSink(DiagnosticSink sink, void* context) noexcept;
    void ResetDiagnosticNotices() noexcept;
    // Pause-only residency trim: waits for queued work, drops the NVIDIA bridge
    // (its output ring and D3D11 device), scale chains, upload/readback staging
    // and retired overlays, while keeping the visible decoded/software frame.
    void TrimCachesForPause() noexcept;
    bool CanImport(const AVFrame* frame) const noexcept;
    // Same question for the enhancement layer, which is stricter: the packed shader
    // recovers ten-bit codes out of the top of each 16-bit word, so only a P010
    // surface can be read. NV12 imports fine as a base picture and must not be
    // mistaken for a composable layer.
    bool CanImportAuxiliary(const AVFrame* frame) const noexcept;
    HRESULT UploadPicture(std::span<const UploadPlane, ResourceCount> planes,
        const AVFrame* decoded, UINT64& bytes,
        const AVFrame* elDecoded = nullptr, bool directDecodeAllowed = false,
        DXGI_FORMAT cpuBridgeFormat = DXGI_FORMAT_UNKNOWN) noexcept;
    HRESULT UpdateColorResources(std::span<const UploadPlane, ResourceCount> planes) noexcept;
    void InvalidateBackdrop() noexcept { backdropGeneration_ = 0; }
    HRESULT Submit(IDXGISwapChain4* chain, const Picture* picture,
        std::span<const Overlay> overlays) noexcept;
    HRESULT ReadPicture(UINT width, UINT height, DXGI_FORMAT format,
        const Picture* picture, std::span<const Overlay> overlays,
        const D3D12_BOX& region, void* destination, UINT64 capacity) noexcept;
    HRESULT ReadOverlayAlpha(UINT index, UINT64& visible) noexcept;
    HRESULT EnsureTextDevice() noexcept;
    ID3D11Device* TextDevice() const noexcept { return textDevice_.Get(); }
    ID3D11DeviceContext* TextContext() const noexcept { return textContext_.Get(); }
    HRESULT CreateOverlay(UINT index, UINT width, UINT height, DXGI_FORMAT format,
        ID3D11Texture2D** texture) noexcept;
    HRESULT BeginOverlay(UINT index, ID3D11Texture2D* texture) noexcept;
    HRESULT EndOverlay(UINT index, ID3D11Texture2D* texture) noexcept;
    void ReleaseOverlay(UINT index, ID3D11Texture2D* texture) noexcept;
    bool CanAllocateLocal(UINT64 bytes) const noexcept;
    Stats GetStats() noexcept;
    std::pair<UINT64, UINT64> ScaleStats() const noexcept { return {stats_.scalePasses, stats_.scaleCpu100ns}; }
    // Packed direct-sampling telemetry for FFF3FPVideoRenderDiagnostics::reserved:
    // bit 0 = current picture uploaded with a borrowed decoder surface,
    // bit 1 = last draw sampled that surface directly, bits 8..15 = skip reason.
    std::uint32_t DirectTelemetry() const noexcept {
        return directTelemetry_.load(std::memory_order_acquire);
    }

    // NVIDIA VSR / TrueHDR request for the next frame. The actual state is
    // reported only after the bridge's VideoProcessorBlt succeeded.
    void SetNvidiaRequests(const NvidiaD3D12VideoBridge::Request& request) noexcept;
    bool HdrVpEnabled() noexcept;
    bool HdrVpSizeEligible(UINT width, UINT height) noexcept;
    const NvidiaD3D12VideoBridge::Status& NvidiaStatus() const noexcept { return nvidiaStatus_; }
    void ResetNvidiaFailures() noexcept;
    // Clears active/yield/upscale flags for a frame that never entered the
    // bridge (cover/360/non-NV12/rotation), so the host status block cannot keep
    // claiming the previous frame's enhancement.
    void MarkNvidiaBridgeSkipped(
        const char* stage = "frame bypassed the NVIDIA bridge") noexcept;
    // Clears the same fields when the D3D12 submission itself failed, so a
    // rejected present cannot leave the previous frame's VSR/HDR active.
    void MarkNvidiaBridgeFailed(HRESULT hr) noexcept;

private:
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
    struct Texture {
        ComPtr<ID3D12Resource> resource;
        D3D12_RESOURCE_DESC desc{};
        UINT64 bytes = 0;
        HANDLE sharedHandle = nullptr;
        bool sharedHeap = false;
    };
    struct Buffer {
        ComPtr<ID3D12Resource> resource;
        UINT64 size = 0, bytes = 0;
        std::uint8_t* mapped = nullptr;
    };
    struct Slot {
        ComPtr<ID3D12CommandAllocator> allocator;
        Buffer buffer;
        AVBufferRef* decoded = nullptr;
        // Held for the same reason as `decoded`: the decoder may hand the surface
        // back to its pool as soon as the AVFrame dies, while the copy that reads it
        // is still queued. Released once this slot's fence completes.
        AVBufferRef* elDecoded = nullptr;
        UINT64 fence = 0;
        bool timestamp = false;
    };
    struct View {
        ID3D12Resource* resource = nullptr;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT plane = 0;
        UINT arraySlice = 0;
        // D3D12 native decode surfaces are texture arrays. A direct source view
        // selects one DPB slice; ordinary renderer textures keep the 2D view.
        bool textureArray = false;
    };
    struct ViewCacheEntry {
        ID3D12Resource* resource = nullptr;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT plane = 0;
        UINT arraySlice = 0;
        bool textureArray = false;
        bool texture3d = false;
        UINT64 epoch = 0;
    };
    struct ScalePass {
        Texture texture;
        UINT axis = 0;
        // One-way copy out of a decoder array into the chain's 2D intermediate
        // format when the other plane shrinks but this plane keeps its size.
        bool copyExact = false;
    };
    struct RetiredScaleTexture {
        Texture texture;
        UINT64 fence = 0;
    };
    static constexpr UINT MaxScalePasses = 28;
    struct ScaleChain {
        std::array<ScalePass, MaxScalePasses> passes;
        UINT count = 0;
        UINT width = 0, height = 0, destWidth = 0, destHeight = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    static constexpr UINT ReadSlot = MaxBufferCount;
    static constexpr UINT DrawSlots = MaxBufferCount + 1;
    // Three upload slots keep the CPU from waiting on the copy that produced
    // the frame two presents ago. At 4K60 the direct queue is normally still
    // executing that older draw; two slots turned the wait into a multi-ms
    // stall inside UploadPicture(), three gives it a full present interval of
    // slack without changing the GPU-side copy cost.
    static constexpr UINT UploadSlots = 3;
    static constexpr UINT DescriptorsPerDraw = ResourceCount + OverlayCount +
        VideoPlaneCount * MaxScalePasses + ResourceCount + 3;
    static constexpr UINT RtvsPerDraw = VideoPlaneCount * MaxScalePasses + 5;

    HRESULT Wait(UINT64 value) noexcept;
    HRESULT Drain() noexcept;
    HRESULT DrainQueue() noexcept;
    void Reclaim() noexcept;
    void ReclaimRetiredScaleTextures() noexcept;
    void ReleaseRetiredScaleTextures() noexcept;
    HRESULT Begin(Slot& slot) noexcept;
    HRESULT Execute(Slot& slot) noexcept;
    HRESULT EnsureTexture(Texture& texture, const D3D12_RESOURCE_DESC& desc,
        D3D12_RESOURCE_STATES initial, bool shared = false) noexcept;
    void Release(Texture& texture) noexcept;
    HRESULT EnsureBuffer(Buffer& buffer, UINT64 size, D3D12_HEAP_TYPE type) noexcept;
    void Release(Buffer& buffer) noexcept;
    HRESULT Upload(std::span<const UploadPlane, ResourceCount> planes,
        const AVFrame* decoded, bool replacePicture, UINT64& bytes,
        const AVFrame* elDecoded = nullptr, bool directDecodeAllowed = false,
        DXGI_FORMAT cpuBridgeFormat = DXGI_FORMAT_UNKNOWN) noexcept;
    // 零拷贝导入唯一的假设是"拷进来的就是软件路径会看到的那份样本"。
    // FFF3FP_EL_VERIFY=1 时把导入面读回 CPU，与同一帧的 av_hwframe_transfer_data
    // 结果逐字节比对，并在 stderr 上按帧记账；默认关闭，关闭时零成本。
    bool ElVerifyEnabled() noexcept;
    bool FastScaleEnabled(bool requested) noexcept;
    bool SkipPictureEnabled() noexcept;
    bool SkipClearEnabled() noexcept;
    bool DirectDecodeEnabled() noexcept;
    HRESULT RecordDirectFallbackCopy() noexcept;
    void UpdateDirectTelemetry(bool drawUsedDirect) noexcept;
    // True only when the bridge is expected to actually run a video-processor
    // pass for this frame and therefore needs decodedTexture_ populated by
    // Upload's internal copy (as opposed to an out-of-range / non-upscale VSR
    // request that will cleanly skip without reading the bridge input).
    bool BridgeNeedsSourceCopy(UINT width, UINT height, DXGI_FORMAT format) const noexcept;
    bool NeedsNvidiaBridgeSource() const noexcept {
        // The TrueHDR bit only acts on an SDR source; for an HDR10 source the
        // bridge disables it internally, so it must not block direct sampling.
        return nvidiaRequest_.vsrRequested ||
            (nvidiaRequest_.hdrRequested && nvidiaRequest_.sourceSdr) ||
            nvidiaRequest_.hdrRgbRequested;
    }
    HRESULT RecordElReadback() noexcept;
    HRESULT VerifyElImport(const AVFrame* elDecoded) noexcept;
    HRESULT PreparePipelines(DXGI_FORMAT format) noexcept;
    HRESULT CreatePipeline(ID3D12RootSignature* root, D3D12_SHADER_BYTECODE ps,
        DXGI_FORMAT format, bool blend, ID3D12PipelineState** pipeline) noexcept;
    HRESULT EnsurePipeline(std::array<ComPtr<ID3D12PipelineState>, 3>& slot,
        ID3D12RootSignature* root, D3D12_SHADER_BYTECODE ps, DXGI_FORMAT format,
        bool blend) noexcept;
    HRESULT PrepareScale(const Picture& picture, std::array<View, VideoPlaneCount>& inputs,
        bool& runScale) noexcept;
    HRESULT TryNvidiaBridge(const Picture* picture, std::array<View, VideoPlaneCount>& source,
        Picture& bridgePicture, bool& active) noexcept;
    void RecordScale(UINT drawIndex, UINT& viewOffset, UINT& rtvOffset,
        const Picture& picture, std::array<View, VideoPlaneCount>& inputs, bool runScale) noexcept;
    HRESULT PrepareBackdrop(const Picture* picture) noexcept;
    void RecordBackdrop(UINT drawIndex, UINT& viewOffset, UINT& rtvOffset,
        const Picture& picture, UINT videoViews, D3D12_GPU_VIRTUAL_ADDRESS constants,
        D3D12_CPU_DESCRIPTOR_HANDLE output, UINT outputWidth, UINT outputHeight,
        DXGI_FORMAT outputFormat) noexcept;
    HRESULT RecordDraw(UINT index, ID3D12Resource* target, const Picture* picture,
        std::span<const Overlay> overlays, D3D12_RESOURCE_STATES initial,
        D3D12_RESOURCE_STATES final) noexcept;
    HRESULT ReadTexture(ID3D12Resource* image, const D3D12_BOX& region,
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint) noexcept;
    void Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before,
        D3D12_RESOURCE_STATES after) noexcept;
    void WriteView(UINT drawIndex, UINT offset, View view, bool texture3d = false) noexcept;
    D3D12_GPU_DESCRIPTOR_HANDLE ViewHandle(UINT index, UINT offset) const noexcept;
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv(UINT index, UINT offset, ID3D12Resource* resource) noexcept;
    void SetViewport(D3D12_VIEWPORT viewport, UINT width, UINT height) noexcept;

    ComPtr<IDXGIAdapter3> budgetAdapter_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12GraphicsCommandList> commands_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12DescriptorHeap> views_, targets_;
    ComPtr<ID3D12RootSignature> pictureRoot_, overlayRoot_;
    std::array<ComPtr<ID3D12PipelineState>, 3> picturePipelines_, overlayPipelines_, backdropPipelines_,
        elPackedPipelines_, directPipelines_, directPackedPipelines_;
    std::array<ComPtr<ID3D12PipelineState>, 4> scalePipelines_, scaleArrayPipelines_;
    ComPtr<ID3D12PipelineState> blurPipeline_;
    std::array<Slot, DrawSlots> draws_;
    std::array<Slot, UploadSlots> uploads_;
    std::array<ComPtr<ID3D12Resource>, MaxBufferCount> backBuffers_;
    std::array<Texture, ResourceCount> textures_;
    Texture decodedTexture_, readTarget_;
    // Graphics-queue fence value of the last upload into decodedTexture_.
    // Native video processing reads that texture on a different queue, so it
    // must wait for this value before issuing its input barrier and copy.
    UINT64 decodedTextureFenceValue_ = 0;
    // Direct D3D12VA sampling is the default: the decoder's texture array is
    // borrowed for the draw instead of copied into decodedTexture_. Set
    // FFF3FP_D3D12_DIRECT_DECODE=0 to opt out to the internal copy fallback.
    // directFrameRef_ keeps the AVFrame alive until the draw slot signals; the
    // copy fallback uses decodedTexture_ when scaling or a feature needs a 2D
    // source.
    ComPtr<ID3D12Resource> directDecoded_;
    ComPtr<ID3D12Fence> directFence_;
    // Persistent owner of the current direct picture. Never moved out in
    // RecordDraw; every draw that samples directDecoded_ takes its own
    // av_buffer_ref from here onto its draw slot after Wait(slot.fence).
    AVBufferRef* directFrameRef_ = nullptr;
    // Whether decodedTexture_ currently holds pixels of this picture frame
    // (false for pure-direct uploads so the bridge never samples a stale copy).
    bool decodedTextureFresh_ = false;
    std::uint32_t directSkipReason_ = 0;
    bool lastDrawUsedDirect_ = false;
    std::atomic<std::uint32_t> directTelemetry_{0};
    UINT64 directFenceValue_ = 0;
    UINT directSlice_ = 0, directWidth_ = 0, directHeight_ = 0;
    DXGI_FORMAT directFormat_ = DXGI_FORMAT_UNKNOWN;
    bool directDecodeActive_ = false;
    bool directFallbackPending_ = false;
    int directDecodeSetting_ = -1;
    // True when the bound decoder surface carries ALLOW_SIMULTANEOUS_ACCESS.
    // Such a texture has an immutable layout and is implicitly promoted from
    // COMMON on the shader read, so the draw must not put an explicit
    // COMMON <-> PIXEL_SHADER_RESOURCE transition on it.
    bool directSimultaneous_ = false;
    // Host notice sink and the per-playback bitmask of reasons already recorded.
    DiagnosticSink diagnosticSink_ = nullptr;
    void* diagnosticSinkContext_ = nullptr;
    std::atomic<std::uint32_t> noticedDirectBits_{0};
    // Auxiliary layer straight off the decoder's surface (see UploadPicture's
    // elDecoded): a P010 copy of the enhancement slice, sampled as two plane views.
    // `ElPacked_` says the resident picture's layer came in that way, which is what
    // selects the packed pipeline and the plane-slice views at t5/t6.
    Texture elTexture_;
    bool elPacked_ = false;
    // EL straight off its own decoder surface, mirroring the base direct members
    // above. `elDirectFrameRef_` keeps the EL AVFrame alive until the draw slot
    // signals; `elDirectFence_`/`elDirectFenceValue_` gate the draw on the EL
    // decoder fence. The EL slice rides the spare b0 Reserved uint.
    ComPtr<ID3D12Resource> elDirectDecoded_;
    ComPtr<ID3D12Fence> elDirectFence_;
    AVBufferRef* elDirectFrameRef_ = nullptr;
    UINT64 elDirectFenceValue_ = 0;
    UINT elDirectSlice_ = 0, elDirectWidth_ = 0, elDirectHeight_ = 0;
    DXGI_FORMAT elDirectFormat_ = DXGI_FORMAT_UNKNOWN;
    bool elDirectActive_ = false;
    bool elDirectArray_ = false;
    bool elDirectSimultaneous_ = false;
    // 诊断状态（见 ElVerifyEnabled）：读回缓冲与按帧记账。
    struct ElVerify {
        Buffer buffer;
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> footprints{};
        UINT rows[2] = {0, 0};
        UINT64 total = 0;
        UINT64 frames = 0;
        UINT64 mismatchedFrames = 0;
        int enabled = -1;   // -1 = 未查询，0/1 = 环境变量结果
    };
    ElVerify elVerify_;
    int fastScale_ = -1;   // -1 = 未查询，0/1/2 = 强制关/开/自动
    bool lumaScaleOutputActive_ = false;
    UINT lastScaleRequestWidth_ = 0, lastScaleRequestHeight_ = 0;
    int skipPicture_ = -1;
    int skipClear_ = -1;
    int hdrVp_ = -1;
    std::array<ScaleChain, VideoPlaneCount> scales_;
    std::vector<RetiredScaleTexture> retiredScaleTextures_;
    std::array<Texture, 2> backdrop_;
    Buffer readback_;
    std::array<Texture, OverlayCount> overlays_;
    std::array<UINT64, OverlayCount> overlayFences_{};
    // At most one retired surface per slot; it is charged until its fence completes.
    std::array<Texture, OverlayCount> retiredOverlays_;
    std::array<UINT64, OverlayCount> retiredFences_{};
    ComPtr<ID3D11On12Device> on12_;
    ComPtr<ID3D11On12Device2> on12Checkout_;
    ComPtr<ID3D11Device> textDevice_;
    ComPtr<ID3D11DeviceContext> textContext_;
    ComPtr<ID3D12QueryHeap> timestamps_;
    Buffer timestampReadback_;
    std::array<std::array<ViewCacheEntry, DescriptorsPerDraw>, DrawSlots> viewCache_{};
    std::array<std::array<ID3D12Resource*, RtvsPerDraw>, DrawSlots> rtvCache_{};
    std::array<std::array<UINT64, RtvsPerDraw>, DrawSlots> rtvEpoch_{};
    UINT64 descriptorEpoch_ = 1;
    UINT viewStride_ = 0, targetStride_ = 0, uploadIndex_ = 0;
    // Per-command-list viewport/scissor memo (invalidated by Begin()).
    D3D12_VIEWPORT lastViewport_{};
    D3D12_RECT lastScissor_{};
    bool viewportDirty_ = true;
    HANDLE event_ = nullptr;

    // Shared source/ready/consumed fences for the NVIDIA bridge. The source
    // fence is created with the renderer so every upload is visible to a
    // bridge that may be created later (first frame after the host toggles VSR).
    ComPtr<ID3D12Fence> nvidiaSourceFence_;
    HANDLE nvidiaSourceFenceHandle_ = nullptr;
    UINT64 nvidiaSourceFenceValue_ = 0;
    UINT64 nvidiaReadyValue_ = 0;
    std::unique_ptr<NvidiaD3D12VideoBridge> nvidiaBridge_;
    UINT nvidiaBridgeRetryCountdown_ = 0;
    UINT nvidiaBridgeFailures_ = 0;
    bool nvidiaBridgeDisabled_ = false;
    bool nvidiaBridgeVendorChecked_ = false;
    bool nvidiaBridgeVendorNvidia_ = false;
    NvidiaD3D12VideoBridge::Request nvidiaRequest_{};
    NvidiaD3D12VideoBridge::Status nvidiaStatus_{};
    NvidiaD3D12VideoBridge::Stats nvidiaBridgeStats_{};
    bool nvidiaDrawActive_ = false;
    UINT nvidiaOutputSlot_ = UINT_MAX;
    ID3D12Resource* nvidiaOutput_ = nullptr;

    UINT64 value_ = 0, timestampHz_ = 0, backBufferBytes_ = 0;
    UINT bufferCount_ = 2;
    UINT64 pictureGeneration_ = 0, scaledGeneration_ = 0, backdropGeneration_ = 0;
    UINT scaledFilter_ = 0, backdropPasses_ = 0, backdropColorMode_ = UINT_MAX;
    float backdropSigma_ = 0;
    bool decodedActive_ = false;
    HRESULT submissionError_ = S_OK;
    Stats stats_{};
};
