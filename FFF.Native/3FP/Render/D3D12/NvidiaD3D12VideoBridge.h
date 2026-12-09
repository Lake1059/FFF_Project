#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <mutex>
#include <thread>
#include <wrl/client.h>

// Bridges NVIDIA's D3D11-only video-processor extensions (RTX VSR and RTX
// Video HDR) into the D3D12 presentation path. The D3D12 renderer keeps its
// own D3D12VA decode and shared decode target; this class owns an independent
// D3D11 video device and a ring of shared D3D11 output surfaces.
class NvidiaD3D12VideoBridge final {
public:
    struct Request {
        bool vsrRequested = false;
        bool hdrRequested = false;
        // Baseline YUV->RGB conversion through the video processor, used when
        // the D3D12 shader path is fill-bound and the source is SDR NV12/P010.
        bool rgbRequested = false;
        // HDR10 P010 -> linear scRGB through the standard video processor. This
        // is separate from the NVIDIA TrueHDR extension: it needs HDR output to
        // be active and produces R16G16B16A16_FLOAT for the picture shader.
        bool hdrRgbRequested = false;
        // True only when the D3D12 renderer is actually presenting through its
        // scRGB/HDR chain (actualMode == MapToHdr && swapHdr).
        bool hdrOutputAvailable = false;
        bool sourceSdr = true;
        UINT sourceWidth = 0, sourceHeight = 0;
        UINT targetWidth = 0, targetHeight = 0;
        // Output size of the video-processor pass. Zero means targetWidth/Height.
        // TrueHDR is the dominant 4K cost, so a caller may process at a lower
        // resolution and let the picture shader do the final upscale.
        UINT processingWidth = 0, processingHeight = 0;
        // Frame rate handed to the video processor. The old path hard-coded
        // 60/1, which misdescribed 120 fps sources and could make the driver
        // pace its processing to the wrong cadence.
        UINT sourceFrameRateNum = 60, sourceFrameRateDen = 1;
        UINT rotation = 0;
    };

    struct Status {
        bool initialized = false;
        bool nvidiaAdapter = false;
        bool vsrSupported = false;
        bool hdrSupported = false;
        bool vsrActive = false;
        bool hdrActive = false;
        bool hdrRgbActive = false;
        bool vsrYieldedToHdr = false;
        bool vsrNotUpscaling = false;
        bool vsrResolutionOutOfRange = false;
        bool vsrRejected = false;
        bool hdrRejected = false;
        bool hdrRgbRejected = false;
        bool hdrOutputAvailable = false;
        bool sourceSdr = true;
        HRESULT lastHr = S_OK;
        const char* lastStage = "";
        UINT sourceWidth = 0, sourceHeight = 0;
        UINT targetWidth = 0, targetHeight = 0;
        UINT outputWidth = 0, outputHeight = 0;
        UINT processingWidth = 0, processingHeight = 0;
        UINT sourceFrameRateNum = 60, sourceFrameRateDen = 1;
        DXGI_FORMAT outputFormat = DXGI_FORMAT_UNKNOWN;
    };

    // Cumulative bridge costs. These are deliberately split by stage: a 23 fps
    // TrueHDR frame can be dominated by the driver's Blt, by waiting on the
    // decoder fence, by waiting for the previous output slot, or by Flush.
    // Without the split the next optimization is a guess.
    struct Stats {
        UINT64 frames = 0;
        UINT64 sourceWaits = 0;
        UINT64 consumedWaits = 0;
        UINT64 ringWaits = 0;
        UINT64 processCpu100ns = 0;
        UINT64 sourceWait100ns = 0;
        UINT64 consumedWait100ns = 0;
        UINT64 bltCall100ns = 0;
        UINT64 readySignal100ns = 0;
        UINT64 flush100ns = 0;
    };

    // Maximum output ring. HDR/HDR RGB use four slots: TrueHDR's GPU pass is
    // long enough that two slots serialize the producer behind the consumer.
    // SDR keeps three because its RGB conversion already overlaps well.
    static constexpr UINT OutputCount = 4;

    NvidiaD3D12VideoBridge() = default;
    ~NvidiaD3D12VideoBridge();
    NvidiaD3D12VideoBridge(const NvidiaD3D12VideoBridge&) = delete;
    NvidiaD3D12VideoBridge& operator=(const NvidiaD3D12VideoBridge&) = delete;

    HRESULT Initialize(ID3D12Device* device, IDXGIAdapter* adapter,
        HANDLE sourceFenceHandle) noexcept;

    // Records the D3D11 waits and VideoProcessorBlt, then signals readyFence.
    // The caller must wait its D3D12 queue on readyFence/readyValue before
    // recording the draw that samples *output.
    HRESULT Process(ID3D12Resource* source, HANDLE sourceHandle,
        UINT64 sourceFenceValue, const Request& request, UINT64 readyValue,
        ID3D12Resource** output, UINT& outputSlot) noexcept;

    // Called after the D3D12 queue has consumed a bridge output slot.
    HRESULT SignalConsumed(ID3D12CommandQueue* queue, UINT outputSlot) noexcept;

    ID3D12Fence* ReadyFence() const noexcept { return readyFence_.Get(); }
    ID3D12Fence* ConsumedFence() const noexcept { return consumedFence_.Get(); }
    Status GetStatus() const noexcept;
    Stats GetStats() const noexcept;
    // Inserts a queue wait for the most recent source-consumed value. Upload()
    // calls this before overwriting the single decoded texture, so an async
    // bridge Blt cannot still be reading the previous frame.
    HRESULT WaitSourceConsumed(ID3D12CommandQueue* queue) noexcept;
    UINT64 LastSourceConsumedValue() const noexcept;
    bool AsyncEnabled() const noexcept { return asyncEnabled_; }
    void ResetFailures() noexcept;
    // Drops the cached input/processor and retires output surfaces. Called
    // after the renderer has drained its queue. Outputs that are still being
    // sampled are kept alive and retried on the next frame.
    void Reset() noexcept;

private:
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    struct Output {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11VideoProcessorOutputView> view;
        ComPtr<ID3D12Resource> d3d12;
        UINT64 consumed = 0;
    };

    struct PendingFrame {
        ComPtr<ID3D12Resource> source;
        HANDLE sourceHandle = nullptr;
        UINT64 sourceFenceValue = 0;
        UINT64 sourceConsumedValue = 0;
        UINT64 readyValue = 0;
        UINT outputSlot = 0;
        Request request{};
        Status planned{};
        UINT64 plannedSeq = 0;
        DXGI_FORMAT outputFormat = DXGI_FORMAT_UNKNOWN;
        bool vsr = false;
        bool hdr = false;
        bool hdrRgb = false;
        bool rgb = false;
    };

    HRESULT CreateOutputs(DXGI_FORMAT format, UINT width, UINT height, UINT count) noexcept;
    HRESULT CreateOutputViews() noexcept;
    bool ReleaseOutputs(bool force = false) noexcept;
    HRESULT RebuildProcessor(ID3D11Texture2D* input, DXGI_FORMAT inputFormat,
        UINT sourceWidth, UINT sourceHeight, UINT outputWidth, UINT outputHeight,
        UINT sourceFrameRateNum, UINT sourceFrameRateDen,
        DXGI_FORMAT outputFormat, bool vsr, bool hdr, bool hdrRgb) noexcept;
    void ReleaseProcessor() noexcept;
    HRESULT OpenSource(ComPtr<ID3D11Texture2D>& texture, HANDLE handle) noexcept;
    HRESULT RunFrame(PendingFrame& frame, bool background) noexcept;
    HRESULT QueueFrame(PendingFrame& frame) noexcept;
    void WorkerLoop() noexcept;
    void StopWorker() noexcept;
    void DrainWorker() noexcept;
    void PublishWorkerStatus(const Status& status, UINT64 seq) noexcept;
    bool AsyncRequested() const noexcept;

    ComPtr<ID3D12Device> d3d12Device_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11Device1> device1_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoContext1> videoContext1_;
    ComPtr<ID3D11Multithread> multithread_;

    ComPtr<ID3D11Fence> sourceFence_;
    ComPtr<ID3D11Fence> readyFenceD3D11_;
    ComPtr<ID3D11Fence> consumedFenceD3D11_;
    ComPtr<ID3D11Fence> sourceConsumedFenceD3D11_;
    ComPtr<ID3D12Fence> readyFence_;
    ComPtr<ID3D12Fence> consumedFence_;
    ComPtr<ID3D12Fence> sourceConsumedFence_;
    UINT64 consumedValue_ = 0;
    std::atomic<UINT64> lastSourceConsumedValue_{0};
    UINT64 sourceConsumedValue_ = 0;

    ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
    ComPtr<ID3D11VideoProcessor> processor_;
    ComPtr<ID3D11Texture2D> inputTexture_;
    ComPtr<ID3D11VideoProcessorInputView> inputView_;
    HANDLE inputHandle_ = nullptr;
    DXGI_FORMAT inputFormat_ = DXGI_FORMAT_UNKNOWN;
    UINT inputWidth_ = 0, inputHeight_ = 0;
    UINT outputWidth_ = 0, outputHeight_ = 0;
    DXGI_FORMAT outputFormat_ = DXGI_FORMAT_UNKNOWN;
    UINT processorFrameRateNum_ = 60, processorFrameRateDen_ = 1;
    bool processorVsr_ = false;
    bool processorHdr_ = false;
    bool processorHdrRgb_ = false;

    std::array<Output, OutputCount> outputs_;
    bool outputsValid_ = false;
    UINT outputCount_ = 0;
    UINT outputWidthCreated_ = 0, outputHeightCreated_ = 0;
    DXGI_FORMAT outputFormatCreated_ = DXGI_FORMAT_UNKNOWN;
    UINT outputSlot_ = 0;

    bool vsrRejected_ = false;
    bool hdrRejected_ = false;
    bool hdrRgbRejected_ = false;
    std::atomic<bool> workerVsrRejected_{false};
    std::atomic<bool> workerHdrRejected_{false};
    std::atomic<bool> workerHdrRgbRejected_{false};
    Status status_{};
    Stats stats_{};
    mutable std::mutex statusMutex_;
    mutable std::mutex statsMutex_;
    Status workerStatus_{};
    bool workerStatusValid_ = false;
    UINT64 plannedSeq_ = 0;
    UINT64 workerSeq_ = 0;
    std::mutex queueMutex_;
    std::condition_variable queueCv_;
    std::condition_variable spaceCv_;
    std::condition_variable idleCv_;
    std::deque<PendingFrame> queue_;
    std::thread worker_;
    bool stopWorker_ = false;
    bool workerBusy_ = false;
    std::atomic<bool> asyncEnabled_{false};
    bool initialized_ = false;
};
