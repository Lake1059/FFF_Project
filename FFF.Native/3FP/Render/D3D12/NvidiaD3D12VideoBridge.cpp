#include "pch.h"
#include "3FP/Render/D3D12/NvidiaD3D12VideoBridge.h"
#include "3FP/Render/NvidiaVideoExtensions.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3d12.lib")

namespace {
constexpr UINT MiB = 1024 * 1024;

UINT64 Elapsed100ns(const std::chrono::steady_clock::time_point start) noexcept {
    return static_cast<UINT64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count() / 100);
}

bool EvenSize(UINT& width, UINT& height) noexcept {
    if (width == 0 || height == 0) return false;
    width = (width + 1u) & ~1u;
    height = (height + 1u) & ~1u;
    return true;
}

bool IsYuv420(const DXGI_FORMAT format) noexcept {
    return format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010;
}

// A CPU-side fence wait with a timeout. ID3D11DeviceContext4::Wait blocks the
// calling thread with no escape hatch; at shutdown a lost/stopped D3D12 queue
// can then pin the bridge worker forever. Waiting on the fence event keeps the
// same ordering guarantee while letting the worker fail a frame and drain.
bool WaitFenceValue(ID3D11Fence* fence, const UINT64 value, const DWORD timeoutMs) noexcept {
    if (fence == nullptr) return false;
    if (fence->GetCompletedValue() >= value) return true;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event == nullptr) return false;
    const auto set = fence->SetEventOnCompletion(value, event);
    const auto waited = SUCCEEDED(set) ? WaitForSingleObject(event, timeoutMs) : WAIT_FAILED;
    CloseHandle(event);
    return waited == WAIT_OBJECT_0;
}

D3D11_TEXTURE2D_DESC SharedTextureDesc(const UINT width, const UINT height,
    const DXGI_FORMAT format) noexcept {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    return desc;
}
}

NvidiaD3D12VideoBridge::~NvidiaD3D12VideoBridge() {
    StopWorker();
    if (context_) {
        context_->ClearState();
        context_->Flush();
    }
    wchar_t trace[8]{};
    if (GetEnvironmentVariableW(L"FFF3FP_NV_BRIDGE_TRACE", trace, ARRAYSIZE(trace)) > 0 &&
        trace[0] == L'1' && stats_.frames != 0) {
        const auto ms = [](const UINT64 value) {
            return static_cast<double>(value) / 10000.0;
        };
        std::fprintf(stderr,
            "[nvbridge] frames=%llu processMs=%.3f sourceWaitMs=%.3f consumedWaitMs=%.3f "
            "bltCallMs=%.3f readySignalMs=%.3f flushMs=%.3f ringWaits=%llu\n",
            static_cast<unsigned long long>(stats_.frames), ms(stats_.processCpu100ns),
            ms(stats_.sourceWait100ns), ms(stats_.consumedWait100ns),
            ms(stats_.bltCall100ns), ms(stats_.readySignal100ns), ms(stats_.flush100ns),
            static_cast<unsigned long long>(stats_.ringWaits));
    }
    // Wait for the presentation queue before dropping surfaces it may sample.
    // At shutdown a stuck consumer must not keep the process alive forever;
    // after the forced wait the handles are released with the rest of the
    // renderer.
    (void)ReleaseOutputs(true);
    ReleaseProcessor();
    initialized_ = false;
}

NvidiaD3D12VideoBridge::Status NvidiaD3D12VideoBridge::GetStatus() const noexcept {
    std::lock_guard<std::mutex> lock(statusMutex_);
    return workerStatusValid_ && workerSeq_ == plannedSeq_ ? workerStatus_ : status_;
}

NvidiaD3D12VideoBridge::Stats NvidiaD3D12VideoBridge::GetStats() const noexcept {
    std::lock_guard<std::mutex> lock(statsMutex_);
    return stats_;
}

UINT64 NvidiaD3D12VideoBridge::LastSourceConsumedValue() const noexcept {
    return lastSourceConsumedValue_.load(std::memory_order_acquire);
}

HRESULT NvidiaD3D12VideoBridge::WaitSourceConsumed(ID3D12CommandQueue* queue) noexcept {
    if (queue == nullptr || !sourceConsumedFence_) return S_OK;
    const auto value = lastSourceConsumedValue_.load(std::memory_order_acquire);
    if (value == 0 || sourceConsumedFence_->GetCompletedValue() >= value) return S_OK;
    return queue->Wait(sourceConsumedFence_.Get(), value);
}

bool NvidiaD3D12VideoBridge::AsyncRequested() const noexcept {
    static const bool enabled = [] {
        wchar_t value[8]{};
        const auto written = GetEnvironmentVariableW(L"FFF3FP_NV_BRIDGE_ASYNC", value,
            ARRAYSIZE(value));
        return !(written > 0 && value[0] == L'0');
    }();
    return enabled;
}

void NvidiaD3D12VideoBridge::ReleaseProcessor() noexcept {
    inputView_.Reset();
    for (auto& output : outputs_) output.view.Reset();
    processor_.Reset();
    enumerator_.Reset();
    inputTexture_.Reset();
    inputHandle_ = nullptr;
    inputFormat_ = DXGI_FORMAT_UNKNOWN;
    inputWidth_ = inputHeight_ = 0;
    outputWidth_ = outputHeight_ = 0;
    outputFormat_ = DXGI_FORMAT_UNKNOWN;
    processorVsr_ = processorHdr_ = processorHdrRgb_ = false;
}

bool NvidiaD3D12VideoBridge::ReleaseOutputs(const bool force) noexcept {
    if (worker_.joinable()) DrainWorker();
    if (context_) context_->Flush();
    // A resized window can invalidate the ring while a previous draw still
    // samples it. Do not release a slot until its consumer fence has signaled;
    // otherwise the next Process() overwrites a live shared surface (or the
    // renderer draws from a freed D3D12 allocation). When the wait times out,
    // keep the whole ring and let the next frame retry instead of guessing.
    if (consumedFenceD3D11_) {
        const auto completed = consumedFenceD3D11_->GetCompletedValue();
        for (const auto& output : outputs_) {
            if (output.consumed == 0 || completed >= output.consumed) continue;
            HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (event == nullptr) {
                if (!force) return false;
                continue;
            }
            const auto signaled = SUCCEEDED(consumedFenceD3D11_->SetEventOnCompletion(
                output.consumed, event)) &&
                WaitForSingleObject(event, force ? 5000u : 2000u) == WAIT_OBJECT_0;
            CloseHandle(event);
            if (!signaled && !force) return false;
        }
    }
    for (auto& output : outputs_) output = {};
    outputsValid_ = false;
    outputCount_ = 0;
    outputWidthCreated_ = outputHeightCreated_ = 0;
    outputFormatCreated_ = DXGI_FORMAT_UNKNOWN;
    outputSlot_ = 0;
    return true;
}

void NvidiaD3D12VideoBridge::Reset() noexcept {
    StopWorker();
    if (context_) {
        context_->ClearState();
        context_->Flush();
    }
    // A still-busy ring stays valid and is retried by the next Process().
    (void)ReleaseOutputs();
    ReleaseProcessor();
    status_.vsrActive = status_.hdrActive = status_.hdrRgbActive = false;
    status_.vsrYieldedToHdr = false;
    ResetFailures();
    if (initialized_) {
        asyncEnabled_ = AsyncRequested();
        if (asyncEnabled_ && !worker_.joinable()) {
            try {
                worker_ = std::thread([this] { WorkerLoop(); });
            } catch (...) {
                asyncEnabled_ = false;
            }
        }
    }
}

HRESULT NvidiaD3D12VideoBridge::Initialize(ID3D12Device* device, IDXGIAdapter* adapter,
    const HANDLE sourceFenceHandle) noexcept {
    if (initialized_) return S_OK;
    if (device == nullptr || adapter == nullptr || sourceFenceHandle == nullptr) return E_INVALIDARG;

    DXGI_ADAPTER_DESC adapterDescription{};
    if (FAILED(adapter->GetDesc(&adapterDescription)) ||
        adapterDescription.VendorId != FFF3FP::NvidiaVideo::NvidiaVendorId) {
        status_.lastStage = "not an NVIDIA adapter";
        return E_FAIL;
    }
    status_.nvidiaAdapter = true;

    d3d12Device_ = device;
    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    auto hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
        levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (FAILED(hr)) {
        status_.lastStage = "D3D11CreateDevice";
        status_.lastHr = hr;
        return hr;
    }
    if (FAILED(hr = device_.As(&device1_)) || FAILED(hr = context_.As(&context4_)) ||
        FAILED(hr = device_.As(&videoDevice_)) || FAILED(hr = context_.As(&videoContext_))) {
        status_.lastStage = "video interfaces";
        status_.lastHr = hr;
        return hr;
    }
    (void)context_.As(&videoContext1_);
    // The bridge worker and the render thread both touch device objects while
    // a processor/output ring is being prepared; let D3D11 serialize them.
    if (SUCCEEDED(context_.As(&multithread_)) && multithread_)
        multithread_->SetMultithreadProtected(TRUE);
    (void)device_.As(&device5_);
    if (!device5_) {
        status_.lastStage = "ID3D11Device5";
        status_.lastHr = E_NOINTERFACE;
        return E_NOINTERFACE;
    }

    hr = device5_->OpenSharedFence(sourceFenceHandle, IID_PPV_ARGS(&sourceFence_));
    if (FAILED(hr)) {
        status_.lastStage = "OpenSharedFence(source)";
        status_.lastHr = hr;
        return hr;
    }

    // Ready/consumed fences live on the D3D12 side so the render queue can
    // wait/signal them directly; the D3D11 device only opens their handles.
    hr = d3d12Device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&readyFence_));
    if (SUCCEEDED(hr))
        hr = d3d12Device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&consumedFence_));
    if (SUCCEEDED(hr))
        hr = d3d12Device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&sourceConsumedFence_));
    if (FAILED(hr)) {
        status_.lastStage = "CreateFence(D3D12 shared)";
        status_.lastHr = hr;
        return hr;
    }
    HANDLE readyHandle = nullptr;
    HANDLE consumedHandle = nullptr;
    HANDLE sourceConsumedHandle = nullptr;
    hr = d3d12Device_->CreateSharedHandle(readyFence_.Get(), nullptr, GENERIC_ALL, nullptr, &readyHandle);
    if (SUCCEEDED(hr))
        hr = d3d12Device_->CreateSharedHandle(consumedFence_.Get(), nullptr, GENERIC_ALL,
            nullptr, &consumedHandle);
    if (SUCCEEDED(hr))
        hr = d3d12Device_->CreateSharedHandle(sourceConsumedFence_.Get(), nullptr, GENERIC_ALL,
            nullptr, &sourceConsumedHandle);
    if (SUCCEEDED(hr))
        hr = device5_->OpenSharedFence(readyHandle, IID_PPV_ARGS(&readyFenceD3D11_));
    if (SUCCEEDED(hr))
        hr = device5_->OpenSharedFence(consumedHandle, IID_PPV_ARGS(&consumedFenceD3D11_));
    if (SUCCEEDED(hr))
        hr = device5_->OpenSharedFence(sourceConsumedHandle, IID_PPV_ARGS(&sourceConsumedFenceD3D11_));
    if (readyHandle != nullptr) CloseHandle(readyHandle);
    if (consumedHandle != nullptr) CloseHandle(consumedHandle);
    if (sourceConsumedHandle != nullptr) CloseHandle(sourceConsumedHandle);
    if (FAILED(hr)) {
        status_.lastStage = "OpenSharedFence(ready/consumed)";
        status_.lastHr = hr;
        return hr;
    }

    asyncEnabled_ = AsyncRequested();
    if (asyncEnabled_) {
        try {
            worker_ = std::thread([this] { WorkerLoop(); });
        } catch (...) {
            asyncEnabled_ = false;
        }
    }

    initialized_ = true;
    status_.initialized = true;
    status_.nvidiaAdapter = true;
    status_.lastStage = "initialized";
    status_.lastHr = S_OK;
    return S_OK;
}

HRESULT NvidiaD3D12VideoBridge::CreateOutputs(const DXGI_FORMAT format, const UINT width,
    const UINT height, const UINT count) noexcept {
    if (outputsValid_ && outputFormatCreated_ == format &&
        outputWidthCreated_ == width && outputHeightCreated_ == height &&
        outputCount_ == count) return S_OK;
    if (!ReleaseOutputs()) {
        status_.lastStage = "outputs still in use";
        status_.lastHr = HRESULT_FROM_WIN32(ERROR_BUSY);
        return status_.lastHr;
    }
    UINT outputWidth = width;
    UINT outputHeight = height;
    if (!EvenSize(outputWidth, outputHeight) || count < 2 || count > OutputCount)
        return E_INVALIDARG;
    D3D11_TEXTURE2D_DESC desc = SharedTextureDesc(outputWidth, outputHeight, format);
    for (UINT index = 0; index < count; ++index) {
        auto& output = outputs_[index];
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &output.texture))) return E_FAIL;
        ComPtr<IDXGIResource1> resource;
        if (FAILED(output.texture.As(&resource))) return E_FAIL;
        HANDLE handle = nullptr;
        if (FAILED(resource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle))) return E_FAIL;
        const auto opened = d3d12Device_->OpenSharedHandle(handle, IID_PPV_ARGS(&output.d3d12));
        CloseHandle(handle);
        if (FAILED(opened)) return opened;
        output.consumed = 0;
    }
    outputsValid_ = true;
    outputCount_ = count;
    outputWidthCreated_ = outputWidth;
    outputHeightCreated_ = outputHeight;
    outputFormatCreated_ = format;
    return S_OK;
}

HRESULT NvidiaD3D12VideoBridge::CreateOutputViews() noexcept {
    if (!outputsValid_ || !enumerator_ || !videoDevice_) return E_FAIL;
    for (UINT index = 0; index < outputCount_; ++index) {
        auto& output = outputs_[index];
        if (!output.texture) return E_FAIL;
        if (output.view) continue;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(videoDevice_->CreateVideoProcessorOutputView(output.texture.Get(),
                enumerator_.Get(), &view, &output.view))) return E_FAIL;
    }
    return S_OK;
}

HRESULT NvidiaD3D12VideoBridge::OpenSource(ComPtr<ID3D11Texture2D>& texture,
    const HANDLE handle) noexcept {
    texture.Reset();
    if (handle == nullptr) return E_INVALIDARG;
    return device1_->OpenSharedResource1(handle, IID_PPV_ARGS(texture.ReleaseAndGetAddressOf()));
}

HRESULT NvidiaD3D12VideoBridge::RebuildProcessor(ID3D11Texture2D* input,
    const DXGI_FORMAT inputFormat, const UINT sourceWidth, const UINT sourceHeight,
    const UINT outputWidth, const UINT outputHeight,
    const UINT sourceFrameRateNum, const UINT sourceFrameRateDen,
    const DXGI_FORMAT outputFormat, const bool vsr, const bool hdr, const bool hdrRgb) noexcept {
    if (worker_.joinable()) DrainWorker();
    ReleaseProcessor();
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
    content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    // A 120 fps source described as 60/1 was a real correctness bug in the
    // bridge: the driver paced its video-processor work to the wrong cadence.
    // Keep a safe fallback for callers that do not know the source rate.
    const UINT frameRateNum = sourceFrameRateNum != 0 ? sourceFrameRateNum : 60u;
    const UINT frameRateDen = sourceFrameRateDen != 0 ? sourceFrameRateDen : 1u;
    content.InputFrameRate = {frameRateNum, frameRateDen};
    content.InputWidth = sourceWidth;
    content.InputHeight = sourceHeight;
    content.OutputFrameRate = content.InputFrameRate;
    content.OutputWidth = outputWidth;
    content.OutputHeight = outputHeight;
    // P1 A/B: OPTIMAL_SPEED lets the driver trade some TrueHDR/VSR quality for
    // throughput. Quality stays the default; set FFF3FP_NV_BRIDGE_USAGE=speed
    // to measure the ceiling before deciding whether the trade is acceptable.
    static const bool speedUsage = [] {
        wchar_t value[16]{};
        const auto written = GetEnvironmentVariableW(
            L"FFF3FP_NV_BRIDGE_USAGE", value, ARRAYSIZE(value));
        return written > 0 && _wcsicmp(value, L"speed") == 0;
    }();
    content.Usage = speedUsage ? D3D11_VIDEO_USAGE_OPTIMAL_SPEED :
        D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
    if (FAILED(videoDevice_->CreateVideoProcessorEnumerator(&content, &enumerator_))) return E_FAIL;
    if (FAILED(videoDevice_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_))) return E_FAIL;
    UINT inputSupport = 0, outputSupport = 0;
    if (FAILED(enumerator_->CheckVideoProcessorFormat(inputFormat, &inputSupport)) ||
        FAILED(enumerator_->CheckVideoProcessorFormat(outputFormat, &outputSupport)) ||
        (inputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) == 0 ||
        (outputSupport & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) == 0) return E_FAIL;


    videoContext_->VideoProcessorSetStreamFrameFormat(processor_.Get(), 0,
        D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    videoContext_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);
    const RECT source{0, 0, static_cast<LONG>(sourceWidth), static_cast<LONG>(sourceHeight)};
    videoContext_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, &source);
    const RECT target{0, 0, static_cast<LONG>(outputWidth), static_cast<LONG>(outputHeight)};
    videoContext_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &target);

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputViewDescription{};
    inputViewDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    if (FAILED(videoDevice_->CreateVideoProcessorInputView(input, enumerator_.Get(),
            &inputViewDescription, &inputView_))) return E_FAIL;
    if (hdrRgb) {
        if (!videoContext1_) return E_NOINTERFACE;
        videoContext1_->VideoProcessorSetOutputColorSpace1(processor_.Get(),
            DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
        videoContext1_->VideoProcessorSetStreamColorSpace1(processor_.Get(), 0,
            DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020);
    }
    if (hdr) {
        if (!FFF3FP::NvidiaVideo::IsTrueHdrSupported(videoContext_.Get(), processor_.Get()))
            return E_FAIL;
        if (FAILED(FFF3FP::NvidiaVideo::SetTrueHdr(videoContext_.Get(), processor_.Get(), true)))
            return E_FAIL;
    }
    if (vsr && FAILED(FFF3FP::NvidiaVideo::SetSuperResolution(videoContext_.Get(),
            processor_.Get(), true))) return E_FAIL;
    if (!vsr && !hdr && !hdrRgb) {
        // The baseline path consumes the output directly as gamma-encoded RGB.
        // The video processor's default output is studio-range RGB, which makes
        // full-range UI/video highlights look crushed; request full-range
        // BT.709 output and matching studio-range BT.709 input explicitly.
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE outputSpace{};
        outputSpace.Usage = 0;       // playback
        outputSpace.RGB_Range = 0;   // full range
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE inputSpace{};
        inputSpace.Usage = 0;
        inputSpace.YCbCr_Matrix = 1;  // BT.709
        inputSpace.Nominal_Range = 1; // 16-235
        videoContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &outputSpace);
        videoContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &inputSpace);
    }

    inputTexture_ = input;
    inputFormat_ = inputFormat;
    inputWidth_ = sourceWidth;
    inputHeight_ = sourceHeight;
    outputWidth_ = outputWidth;
    outputHeight_ = outputHeight;
    outputFormat_ = outputFormat;
    processorVsr_ = vsr;
    processorHdr_ = hdr;
    processorHdrRgb_ = hdrRgb;
    return S_OK;
}

HRESULT NvidiaD3D12VideoBridge::Process(ID3D12Resource* source, const HANDLE sourceHandle,
    const UINT64 sourceFenceValue, const Request& request, const UINT64 readyValue,
    ID3D12Resource** output, UINT& outputSlot) noexcept {
    if (output == nullptr) return E_POINTER;
    *output = nullptr;
    outputSlot = UINT_MAX;
    UINT64 plannedSeq = 0;
    {
        std::lock_guard<std::mutex> lock(statusMutex_);
        // A previous worker result must not answer for this newer request.
        plannedSeq = ++plannedSeq_;
        workerStatusValid_ = false;
    }
    status_.initialized = initialized_;
    status_.lastHr = S_OK;
    status_.lastStage = "";
    status_.vsrActive = status_.hdrActive = status_.hdrRgbActive = false;
    status_.vsrYieldedToHdr = false;
    status_.vsrNotUpscaling = status_.vsrResolutionOutOfRange = false;
    status_.vsrRejected = vsrRejected_ || workerVsrRejected_.load(std::memory_order_acquire);
    status_.hdrRejected = hdrRejected_ || workerHdrRejected_.load(std::memory_order_acquire);
    status_.hdrRgbRejected = hdrRgbRejected_ || workerHdrRgbRejected_.load(std::memory_order_acquire);
    status_.sourceWidth = request.sourceWidth;
    status_.sourceHeight = request.sourceHeight;
    status_.targetWidth = request.targetWidth;
    status_.targetHeight = request.targetHeight;
    status_.hdrOutputAvailable = request.hdrOutputAvailable;
    status_.sourceSdr = request.sourceSdr;
    if (!initialized_) {
        status_.lastStage = "bridge unavailable";
        return S_FALSE;
    }
    if (source == nullptr || sourceHandle == nullptr) {
        status_.lastStage = "no shared source";
        return S_FALSE;
    }
    const auto sourceDesc = source->GetDesc();
    if (!IsYuv420(sourceDesc.Format)) {
        status_.lastStage = "source format is not NV12/P010";
        return S_FALSE;
    }
    UINT targetWidth = request.targetWidth;
    UINT targetHeight = request.targetHeight;
    if ((request.rotation & 1u) != 0) std::swap(targetWidth, targetHeight);
    if (!EvenSize(targetWidth, targetHeight)) {
        status_.lastStage = "invalid target size";
        return S_FALSE;
    }
    status_.targetWidth = targetWidth;
    status_.targetHeight = targetHeight;

    // TrueHDR's 4K pass is the dominant cost. A request may ask the bridge to
    // process at a smaller intermediate size and let the picture shader do the
    // final upscale; zero keeps the historical target-size behavior.
    UINT processingWidth = request.processingWidth != 0 ? request.processingWidth : targetWidth;
    UINT processingHeight = request.processingHeight != 0 ? request.processingHeight : targetHeight;
    if ((request.rotation & 1u) != 0) std::swap(processingWidth, processingHeight);
    if (!EvenSize(processingWidth, processingHeight)) {
        status_.lastStage = "invalid processing size";
        return S_FALSE;
    }
    status_.processingWidth = processingWidth;
    status_.processingHeight = processingHeight;
    UINT frameRateNum = request.sourceFrameRateNum != 0 ? request.sourceFrameRateNum : 60u;
    UINT frameRateDen = request.sourceFrameRateDen != 0 ? request.sourceFrameRateDen : 1u;
    frameRateNum = std::clamp(frameRateNum, 1u, 1000u);
    frameRateDen = std::clamp(frameRateDen, 1u, 1001u);
    status_.sourceFrameRateNum = frameRateNum;
    status_.sourceFrameRateDen = frameRateDen;

    bool hdr = request.hdrRequested;
    if (hdr && !request.hdrOutputAvailable) {
        hdr = false;
        status_.lastStage = "HDR output path is not active";
    }
    if (hdr && !request.sourceSdr) {
        hdr = false;
        status_.lastStage = "TrueHDR requires an SDR source";
    }
    if (hdr && (hdrRejected_ || workerHdrRejected_.load(std::memory_order_acquire))) {
        hdr = false;
        status_.lastStage = "TrueHDR previously rejected";
    }
    bool vsr = request.vsrRequested;
    if (vsr && (vsrRejected_ || workerVsrRejected_.load(std::memory_order_acquire))) {
        vsr = false;
        status_.lastStage = "VSR previously rejected";
    }
    if (vsr && (request.sourceHeight < 360 || request.sourceHeight > 1440)) {
        vsr = false;
        status_.vsrResolutionOutOfRange = true;
        status_.lastStage = "VSR source resolution out of range";
    } else if (vsr && targetWidth <= request.sourceWidth && targetHeight <= request.sourceHeight) {
        vsr = false;
        status_.vsrNotUpscaling = true;
        status_.lastStage = "VSR target is not an upscale";
    }
    // Baseline RGB conversion is deliberately SDR-only. PQ/HLG sources need
    // the shader's transfer/gamut path; the video processor's RGB output is
    // useful only when the result is ordinary gamma-encoded SDR.
    const bool rgb = request.rgbRequested && request.sourceSdr && !hdr && !vsr;
    const bool hdrRgb = request.hdrRgbRequested && !request.sourceSdr &&
        request.hdrOutputAvailable && !hdr && !vsr &&
        !hdrRgbRejected_ && !workerHdrRgbRejected_.load(std::memory_order_acquire);
    if (request.hdrRgbRequested &&
        (hdrRgbRejected_ || workerHdrRgbRejected_.load(std::memory_order_acquire)))
        status_.lastStage = "HDR RGB previously rejected";
    if (!vsr && !hdr && !rgb && !hdrRgb) {
        status_.vsrActive = false;
        status_.hdrActive = false;
        status_.hdrRgbActive = false;
        return S_FALSE;
    }
    if (request.sourceWidth == 0 || request.sourceHeight == 0) return S_FALSE;

    const auto outputFormat = hdr ? DXGI_FORMAT_R10G10B10A2_UNORM :
        hdrRgb ? DXGI_FORMAT_R16G16B16A16_FLOAT :
        rgb ? (sourceDesc.Format == DXGI_FORMAT_P010 ? DXGI_FORMAT_R10G10B10A2_UNORM :
            DXGI_FORMAT_B8G8R8A8_UNORM) : sourceDesc.Format;
    // Four HDR slots keep the producer from serializing behind the long TrueHDR
    // Blt; the SDR path keeps its historical three-slot ring.
    const UINT outputCount = hdr || hdrRgb ? 4u : 3u;
    auto hr = CreateOutputs(outputFormat, processingWidth, processingHeight, outputCount);
    if (FAILED(hr)) {
        status_.lastHr = hr;
        status_.lastStage = "CreateOutputs";
        return hr;
    }

    const auto sameProcessor = processor_ && inputHandle_ == sourceHandle &&
        inputFormat_ == sourceDesc.Format && inputWidth_ == request.sourceWidth &&
        inputHeight_ == request.sourceHeight && outputWidth_ == processingWidth &&
        outputHeight_ == processingHeight && outputFormat_ == outputFormat &&
        processorFrameRateNum_ == frameRateNum && processorFrameRateDen_ == frameRateDen &&
        processorVsr_ == vsr && processorHdr_ == hdr &&
        processorHdrRgb_ == hdrRgb;
    if (!sameProcessor) {
        // A processor rebuild is not on the per-frame hot path; make sure no
        // in-flight bridge frame can still be reading the old processor state.
        if (FAILED(hr = OpenSource(inputTexture_, sourceHandle))) {
            status_.lastHr = hr;
            status_.lastStage = "OpenSharedResource1(source)";
            return hr;
        }
        // RebuildProcessor() starts by releasing the cached input texture.
        // Keep a local reference alive across that reset: passing
        // inputTexture_.Get() directly leaves RebuildProcessor with a
        // dangling pointer and the driver crashes in its first format query.
        ComPtr<ID3D11Texture2D> sourceTexture = inputTexture_;
        if (FAILED(hr = RebuildProcessor(sourceTexture.Get(), sourceDesc.Format,
                request.sourceWidth, request.sourceHeight, processingWidth, processingHeight,
                frameRateNum, frameRateDen, outputFormat, vsr, hdr, hdrRgb))) {
            status_.lastHr = hr;
            status_.lastStage = hdr ? "RebuildProcessor(TrueHDR)" :
                (rgb ? "RebuildProcessor(RGB)" :
                (hdrRgb ? "RebuildProcessor(HDR RGB)" : "RebuildProcessor(VSR)"));
            if (hdr) { hdrRejected_ = true; status_.hdrRejected = true; }
            if (hdrRgb) { hdrRgbRejected_ = true; status_.hdrRgbRejected = true; }
            if (vsr) { vsrRejected_ = true; status_.vsrRejected = true; }
            ReleaseProcessor();
            return hr;
        }
        inputHandle_ = sourceHandle;
        processorFrameRateNum_ = frameRateNum;
        processorFrameRateDen_ = frameRateDen;
    }
    if (FAILED(hr = CreateOutputViews())) {
        status_.lastHr = hr;
        status_.lastStage = "CreateOutputViews";
        return hr;
    }

    const UINT slot = outputSlot_++ % outputCount_;
    outputSlot = slot;
    auto& destination = outputs_[slot];

    PendingFrame frame;
    frame.source = source;
    frame.sourceHandle = sourceHandle;
    frame.sourceFenceValue = sourceFenceValue;
    frame.sourceConsumedValue = ++sourceConsumedValue_;
    frame.readyValue = readyValue;
    frame.outputSlot = slot;
    frame.request = request;
    frame.outputFormat = outputFormat;
    frame.vsr = vsr;
    frame.hdr = hdr;
    frame.hdrRgb = hdrRgb;
    frame.rgb = rgb;
    frame.plannedSeq = plannedSeq;
    lastSourceConsumedValue_.store(frame.sourceConsumedValue, std::memory_order_release);

    // Publish the planned mode before the worker starts. The D3D12 draw needs
    // to know which output view to sample even though the Blt itself is now
    // asynchronous; the worker replaces this with the authoritative status
    // after it completes.
    status_.vsrActive = vsr && !hdr;
    status_.hdrActive = hdr;
    status_.hdrRgbActive = hdrRgb;
    status_.vsrYieldedToHdr = vsr && hdr;
    status_.vsrSupported = status_.vsrSupported || vsr;
    status_.hdrSupported = status_.hdrSupported || hdr || hdrRgb;
    status_.outputWidth = processingWidth;
    status_.outputHeight = processingHeight;
    status_.outputFormat = outputFormat;
    status_.lastStage = "queued";
    frame.planned = status_;
    *output = destination.d3d12.Get();

    if (asyncEnabled_) {
        const auto queued = QueueFrame(frame);
        if (SUCCEEDED(queued)) {
            // The D3D12 draw samples the shared output immediately after
            // Process() returns. The worker owns the Blt, so wait for this
            // frame's ready signal here rather than handing the renderer an
            // uninitialized ring slot. This keeps the async path a drop-in
            // replacement for the synchronous call; the D3D11 context work
            // still happens on the worker thread.
            if (readyFence_ && readyFence_->GetCompletedValue() < readyValue) {
                HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                if (event == nullptr) return E_FAIL;
                const auto waitHr = readyFence_->SetEventOnCompletion(readyValue, event);
                const auto waited = SUCCEEDED(waitHr)
                    ? WaitForSingleObject(event, 5000u) : WAIT_FAILED;
                CloseHandle(event);
                if (waited != WAIT_OBJECT_0) {
                    status_.lastHr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                    status_.lastStage = "async ready wait timed out";
                    *output = nullptr;
                    return status_.lastHr;
                }
            }
            const auto completed = GetStatus();
            const bool enhancementMissing =
                (hdr && !completed.hdrActive) ||
                (hdrRgb && !completed.hdrRgbActive) ||
                (vsr && !completed.hdrActive && !completed.vsrActive);
            if (FAILED(completed.lastHr) || enhancementMissing) {
                // The worker still signals ready on failure so the producer
                // cannot wedge. Do not let the renderer sample that slot: it
                // contains either an old frame or no valid Blt result.
                *output = nullptr;
                status_.lastHr = FAILED(completed.lastHr) ? completed.lastHr : S_FALSE;
                status_.lastStage = completed.lastStage != nullptr
                    ? completed.lastStage : "async worker rejected frame";
                return status_.lastHr;
            }
            return S_OK;
        }
        // The worker disappeared (shutdown or thread failure); fall back to the
        // synchronous path for this frame rather than dropping it.
        asyncEnabled_ = false;
        status_.lastStage = "async queue unavailable";
        status_.lastHr = S_OK;
        return RunFrame(frame, false);
    }
    return RunFrame(frame, false);
}

HRESULT NvidiaD3D12VideoBridge::RunFrame(PendingFrame& frame, const bool background) noexcept {
    Stats delta{};
    const auto processStart = std::chrono::steady_clock::now();
    ++delta.frames;
    auto& destination = outputs_[frame.outputSlot];
    Status result = frame.planned;
    result.lastHr = S_OK;
    result.lastStage = "queued";

    const auto finish = [&](const HRESULT hr, const char* stage) noexcept {
        result.lastHr = hr;
        result.lastStage = stage;
        if (FAILED(hr)) {
            if (frame.hdr) {
                result.hdrRejected = true;
                workerHdrRejected_.store(true, std::memory_order_release);
            }
            if (frame.hdrRgb) {
                result.hdrRgbRejected = true;
                workerHdrRgbRejected_.store(true, std::memory_order_release);
            }
            if (frame.vsr) {
                result.vsrRejected = true;
                workerVsrRejected_.store(true, std::memory_order_release);
            }
            result.vsrActive = result.hdrActive = result.hdrRgbActive = false;
            result.vsrYieldedToHdr = false;
        }
        // A failed Blt still has to release both waiters; otherwise the D3D12
        // queue waits forever on ready and the next Upload waits on source.
        const auto signalStart = std::chrono::steady_clock::now();
        if (sourceConsumedFenceD3D11_)
            (void)context4_->Signal(sourceConsumedFenceD3D11_.Get(), frame.sourceConsumedValue);
        HRESULT releaseHr = S_OK;
        if (readyFenceD3D11_ && context4_)
            releaseHr = context4_->Signal(readyFenceD3D11_.Get(), frame.readyValue);
        else
            releaseHr = E_FAIL;
        delta.readySignal100ns += Elapsed100ns(signalStart);
        const auto flushStart = std::chrono::steady_clock::now();
        static const bool flushVideo = [] {
            wchar_t value[8]{};
            const auto written = GetEnvironmentVariableW(
                L"FFF3FP_NV_BRIDGE_FLUSH1", value, ARRAYSIZE(value));
            return written > 0 && value[0] == L'1';
        }();
        if (flushVideo && context4_)
            context4_->Flush1(D3D11_CONTEXT_TYPE_VIDEO, nullptr);
        else if (context_)
            context_->Flush();
        delta.flush100ns += Elapsed100ns(flushStart);
        delta.processCpu100ns = Elapsed100ns(processStart);
        HRESULT finalHr = hr;
        if (SUCCEEDED(finalHr) && FAILED(releaseHr)) {
            finalHr = releaseHr;
            result.lastHr = releaseHr;
            result.lastStage = "Signal(ready)";
        }
        {
            std::lock_guard<std::mutex> lock(statsMutex_);
            stats_.frames += delta.frames;
            stats_.sourceWaits += delta.sourceWaits;
            stats_.consumedWaits += delta.consumedWaits;
            stats_.ringWaits += delta.ringWaits;
            stats_.processCpu100ns += delta.processCpu100ns;
            stats_.sourceWait100ns += delta.sourceWait100ns;
            stats_.consumedWait100ns += delta.consumedWait100ns;
            stats_.bltCall100ns += delta.bltCall100ns;
            stats_.readySignal100ns += delta.readySignal100ns;
            stats_.flush100ns += delta.flush100ns;
        }
        if (background) {
            PublishWorkerStatus(result, frame.plannedSeq);
        } else {
            status_ = result;
        }
        return finalHr;
    };

    const auto sourceWaitStart = std::chrono::steady_clock::now();
    ++delta.sourceWaits;
    HRESULT fenceHr = WaitFenceValue(sourceFence_.Get(), frame.sourceFenceValue, 5000) ?
        S_OK : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    delta.sourceWait100ns += Elapsed100ns(sourceWaitStart);
    if (SUCCEEDED(fenceHr) && destination.consumed != 0) {
        ++delta.consumedWaits;
        ++delta.ringWaits;
        const auto consumedWaitStart = std::chrono::steady_clock::now();
        fenceHr = WaitFenceValue(consumedFenceD3D11_.Get(), destination.consumed, 5000) ?
            S_OK : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        delta.consumedWait100ns += Elapsed100ns(consumedWaitStart);
    }
    if (FAILED(fenceHr)) return finish(fenceHr, "D3D11 fence wait");

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.pInputSurface = inputView_.Get();
    const auto bltStart = std::chrono::steady_clock::now();
    const auto blitHr = videoContext_ && processor_ && destination.view ?
        videoContext_->VideoProcessorBlt(processor_.Get(), destination.view.Get(), 0, 1, &stream) :
        E_FAIL;
    delta.bltCall100ns += Elapsed100ns(bltStart);
    if (FAILED(blitHr)) return finish(blitHr, "VideoProcessorBlt");

    result.hdrActive = frame.hdr;
    result.hdrRgbActive = frame.hdrRgb;
    result.vsrActive = frame.vsr && !frame.hdr;
    result.vsrYieldedToHdr = frame.vsr && frame.hdr;
    result.lastStage = frame.hdr ? "TrueHDR blit" :
        (frame.hdrRgb ? "HDR RGB blit" : (frame.rgb ? "RGB blit" : "VSR blit"));
    return finish(S_OK, result.lastStage);
}

HRESULT NvidiaD3D12VideoBridge::QueueFrame(PendingFrame& frame) noexcept {
    std::unique_lock<std::mutex> lock(queueMutex_);
    if (!worker_.joinable()) return E_FAIL;
    spaceCv_.wait(lock, [this] {
        return stopWorker_ || queue_.size() < OutputCount;
    });
    if (stopWorker_) return E_FAIL;
    queue_.push_back(std::move(frame));
    queueCv_.notify_one();
    return S_OK;
}

void NvidiaD3D12VideoBridge::PublishWorkerStatus(const Status& status, const UINT64 seq) noexcept {
    std::lock_guard<std::mutex> lock(statusMutex_);
    workerStatus_ = status;
    workerSeq_ = seq;
    workerStatusValid_ = true;
}

void NvidiaD3D12VideoBridge::WorkerLoop() noexcept {
    for (;;) {
        PendingFrame frame;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            queueCv_.wait(lock, [this] {
                return stopWorker_ || !queue_.empty();
            });
            if (queue_.empty() && stopWorker_) break;
            frame = std::move(queue_.front());
            queue_.pop_front();
            workerBusy_ = true;
        }
        (void)RunFrame(frame, true);
        {
            std::lock_guard<std::mutex> lock(queueMutex_);
            workerBusy_ = false;
            spaceCv_.notify_all();
            if (queue_.empty()) idleCv_.notify_all();
        }
    }
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        workerBusy_ = false;
        idleCv_.notify_all();
        spaceCv_.notify_all();
    }
}

void NvidiaD3D12VideoBridge::StopWorker() noexcept {
    if (!worker_.joinable()) return;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        stopWorker_ = true;
    }
    queueCv_.notify_all();
    spaceCv_.notify_all();
    worker_.join();
    stopWorker_ = false;
    asyncEnabled_ = false;
}

void NvidiaD3D12VideoBridge::DrainWorker() noexcept {
    if (!worker_.joinable()) return;
    std::unique_lock<std::mutex> lock(queueMutex_);
    idleCv_.wait(lock, [this] {
        return queue_.empty() && !workerBusy_;
    });
}

HRESULT NvidiaD3D12VideoBridge::SignalConsumed(ID3D12CommandQueue* queue,
    const UINT outputSlot) noexcept {
    if (!initialized_ || queue == nullptr || outputSlot >= OutputCount) return E_INVALIDARG;
    const auto value = ++consumedValue_;
    const auto hr = queue->Signal(consumedFence_.Get(), value);
    if (SUCCEEDED(hr)) outputs_[outputSlot].consumed = value;
    return hr;
}

void NvidiaD3D12VideoBridge::ResetFailures() noexcept {
    vsrRejected_ = false;
    hdrRejected_ = false;
    hdrRgbRejected_ = false;
    workerVsrRejected_.store(false, std::memory_order_release);
    workerHdrRejected_.store(false, std::memory_order_release);
    workerHdrRgbRejected_.store(false, std::memory_order_release);
    status_.lastStage = "";
    status_.lastHr = S_OK;
}
