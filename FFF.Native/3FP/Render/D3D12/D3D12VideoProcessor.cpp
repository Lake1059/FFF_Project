#include "3FP/Render/D3D12/D3D12VideoProcessor.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace {
constexpr UINT64 VideoWaitMs = 5000;
constexpr DXGI_RATIONAL VideoFrameRate{60, 1};

const char* InputColorSpaceName(const DXGI_COLOR_SPACE_TYPE colorSpace) noexcept {
    switch (colorSpace) {
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601:
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601:
        return "P601";
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709:
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709:
        return "P709";
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020:
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020:
        return "P2020";
    default:
        return "custom";
    }
}

bool IsPowerOfTwo(const UINT value) noexcept {
    return value != 0 && (value & (value - 1)) == 0;
}
}

D3D12VideoProcessor::~D3D12VideoProcessor() {
    if (queue_ && fence_) (void)Drain();
    if (event_ != nullptr) CloseHandle(event_);
}

HRESULT D3D12VideoProcessor::Initialize(ID3D12Device* device, const UINT slots) noexcept {
    if (device == nullptr || slots == 0 || slots > slots_.size()) return E_INVALIDARG;
    if (available_) return S_OK;

    device_ = device;
    slotCount_ = slots;
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&videoDevice_)))) {
        Disable("device does not expose ID3D12VideoDevice");
        return S_FALSE;
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS;
    queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
    queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    queueDesc.NodeMask = 0;
    if (FAILED(device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue_))) ||
        FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)))) {
        Disable("VIDEO_PROCESS queue/fence creation failed");
        return S_FALSE;
    }
    queue_->SetName(L"3FP D3D12 video-process queue");
    fence_->SetName(L"3FP D3D12 video-process fence");
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (event_ == nullptr) {
        Disable("video-process event creation failed");
        return S_FALSE;
    }

    for (UINT i = 0; i < slotCount_; ++i) {
        auto& slot = slots_[i];
        if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS,
                IID_PPV_ARGS(&slot.allocator))) ||
            FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS,
                slot.allocator.Get(), nullptr, IID_PPV_ARGS(&slot.commands))) ||
            FAILED(slot.commands->Close())) {
            Disable("video-process command list creation failed");
            return S_FALSE;
        }
    }

    available_ = true;
    std::fprintf(stderr, "[d3d12vp] VIDEO_PROCESS queue ready, %u slot(s)\n", slotCount_);
    return S_OK;
}

HRESULT D3D12VideoProcessor::QuerySupport(const ProcessorKey& key) noexcept {
    if (!device_) return S_FALSE;
    D3D12_FEATURE_DATA_VIDEO_PROCESS_SUPPORT support{};
    support.NodeIndex = 0;
    support.InputSample.Width = key.sourceWidth;
    support.InputSample.Height = key.sourceHeight;
    support.InputSample.Format.Format = key.inputFormat;
    support.InputSample.Format.ColorSpace = key.inputColorSpace;
    support.InputFieldType = D3D12_VIDEO_FIELD_TYPE_NONE;
    support.InputStereoFormat = D3D12_VIDEO_FRAME_STEREO_FORMAT_NONE;
    support.InputFrameRate = VideoFrameRate;
    support.OutputFormat.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    support.OutputFormat.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    support.OutputStereoFormat = D3D12_VIDEO_FRAME_STEREO_FORMAT_NONE;
    support.OutputFrameRate = VideoFrameRate;

    const auto hr = videoDevice_->CheckFeatureSupport(D3D12_FEATURE_VIDEO_PROCESS_SUPPORT,
        &support, sizeof(support));
    if (FAILED(hr) ||
        (support.SupportFlags & D3D12_VIDEO_PROCESS_SUPPORT_FLAG_SUPPORTED) == 0) {
        if (!supportLogged_) {
            std::fprintf(stderr,
                "[d3d12vp] unsupported: %s %ux%u -> R10G10B10A2 %ux%u (hr=0x%08lx flags=0x%x)\n",
                key.inputFormat == DXGI_FORMAT_NV12 ? "NV12" : "P010",
                key.sourceWidth, key.sourceHeight, key.outputWidth, key.outputHeight,
                static_cast<unsigned long>(hr), static_cast<unsigned>(support.SupportFlags));
            supportLogged_ = true;
        }
        return S_FALSE;
    }

    const auto& range = support.ScaleSupport.OutputSizeRange;
    if (range.MaxWidth != 0 &&
        (key.outputWidth > range.MaxWidth || key.outputHeight > range.MaxHeight ||
         key.outputWidth < range.MinWidth || key.outputHeight < range.MinHeight)) {
        if (!supportLogged_) {
            std::fprintf(stderr, "[d3d12vp] output size %ux%u outside supported range %ux%u..%ux%u\n",
                key.outputWidth, key.outputHeight, range.MinWidth, range.MinHeight,
                range.MaxWidth, range.MaxHeight);
            supportLogged_ = true;
        }
        return S_FALSE;
    }
    if ((support.ScaleSupport.Flags & D3D12_VIDEO_SCALE_SUPPORT_FLAG_POW2_ONLY) != 0 &&
        (!IsPowerOfTwo(key.outputWidth) || !IsPowerOfTwo(key.outputHeight))) {
        if (!supportLogged_) {
            std::fprintf(stderr, "[d3d12vp] driver only supports power-of-two output sizes\n");
            supportLogged_ = true;
        }
        return S_FALSE;
    }
    if ((support.ScaleSupport.Flags & D3D12_VIDEO_SCALE_SUPPORT_FLAG_EVEN_DIMENSIONS_ONLY) != 0 &&
        ((key.outputWidth & 1u) != 0 || (key.outputHeight & 1u) != 0)) {
        if (!supportLogged_) {
            std::fprintf(stderr, "[d3d12vp] driver requires even output dimensions\n");
            supportLogged_ = true;
        }
        return S_FALSE;
    }
    return S_OK;
}

HRESULT D3D12VideoProcessor::EnsureProcessor(const ProcessorKey& key) noexcept {
    if (processorValid_ && processorKey_ == key) return S_OK;
    // A key change (resize, scale, or colorspace) replaces the video processor.
    // The current slot was just waited by Process(), but another slot may still
    // have a ProcessFrames command in flight that references the old object.
    // Drain every VP-queue slot before Reset() so it cannot be destroyed under
    // a command list that is still running.
    for (UINT i = 0; i < slotCount_; ++i) {
        const auto waitHr = WaitSlot(i);
        if (FAILED(waitHr)) return waitHr;
    }
    processor_.Reset();
    processorValid_ = false;
    if (QuerySupport(key) != S_OK) return S_FALSE;

    D3D12_VIDEO_PROCESS_INPUT_STREAM_DESC input{};
    input.Format = key.inputFormat;
    input.ColorSpace = key.inputColorSpace;
    input.SourceAspectRatio = {key.sourceWidth, key.sourceHeight};
    input.DestinationAspectRatio = {key.outputWidth, key.outputHeight};
    input.FrameRate = VideoFrameRate;
    input.SourceSizeRange = {key.sourceWidth, key.sourceHeight, key.sourceWidth, key.sourceHeight};
    input.DestinationSizeRange = {key.outputWidth, key.outputHeight, key.outputWidth, key.outputHeight};
    input.EnableOrientation = FALSE;
    input.FilterFlags = D3D12_VIDEO_PROCESS_FILTER_FLAG_NONE;
    input.StereoFormat = D3D12_VIDEO_FRAME_STEREO_FORMAT_NONE;
    input.FieldType = D3D12_VIDEO_FIELD_TYPE_NONE;
    input.DeinterlaceMode = D3D12_VIDEO_PROCESS_DEINTERLACE_FLAG_NONE;
    input.EnableAlphaBlending = FALSE;
    input.NumPastFrames = 0;
    input.NumFutureFrames = 0;
    input.EnableAutoProcessing = FALSE;

    D3D12_VIDEO_PROCESS_OUTPUT_STREAM_DESC output{};
    output.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    output.ColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    output.AlphaFillMode = D3D12_VIDEO_PROCESS_ALPHA_FILL_MODE_OPAQUE;
    output.AlphaFillModeSourceStreamIndex = 0;
    output.BackgroundColor[0] = 0.0f;
    output.BackgroundColor[1] = 0.0f;
    output.BackgroundColor[2] = 0.0f;
    output.BackgroundColor[3] = 1.0f;
    output.FrameRate = VideoFrameRate;
    output.EnableStereo = FALSE;

    const auto hr = videoDevice_->CreateVideoProcessor(0, &output, 1, &input,
        IID_PPV_ARGS(&processor_));
    if (FAILED(hr)) {
        if (!failureLogged_) {
            std::fprintf(stderr, "[d3d12vp] CreateVideoProcessor failed: hr=0x%08lx %s %ux%u -> %ux%u\n",
                static_cast<unsigned long>(hr),
                key.inputFormat == DXGI_FORMAT_NV12 ? "NV12" : "P010",
                key.sourceWidth, key.sourceHeight, key.outputWidth, key.outputHeight);
            failureLogged_ = true;
        }
        processor_.Reset();
        return S_FALSE;
    }
    processorKey_ = key;
    processorValid_ = true;
    std::fprintf(stderr, "[d3d12vp] processor ready: %s %ux%u -> R10G10B10A2 %ux%u %s\n",
        key.inputFormat == DXGI_FORMAT_NV12 ? "NV12" : "P010",
        key.sourceWidth, key.sourceHeight, key.outputWidth, key.outputHeight,
        InputColorSpaceName(key.inputColorSpace));
    return S_OK;
}

HRESULT D3D12VideoProcessor::WaitSlot(const UINT slot) noexcept {
    if (slot >= slotCount_) return E_INVALIDARG;
    const auto target = slots_[slot].fence;
    if (target == 0 || !fence_ || !event_) return S_OK;
    const auto completed = fence_->GetCompletedValue();
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    if (completed >= target) return S_OK;
    const auto hr = fence_->SetEventOnCompletion(target, event_);
    if (FAILED(hr)) return hr;
    const auto wait = WaitForSingleObject(event_, static_cast<DWORD>(VideoWaitMs));
    if (wait == WAIT_OBJECT_0 && fence_->GetCompletedValue() >= target) return S_OK;
    return wait == WAIT_FAILED ? HRESULT_FROM_WIN32(GetLastError())
                               : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
}

HRESULT D3D12VideoProcessor::Process(const UINT slot, ID3D12Resource* input,
    const DXGI_FORMAT inputFormat, const UINT inputSubresource, const bool inputAllSubresources,
    const UINT sourceWidth, const UINT sourceHeight,
    const UINT outputWidth, const UINT outputHeight,
    const DXGI_COLOR_SPACE_TYPE inputColorSpace,
    ID3D12Fence* inputFence, const UINT64 inputFenceValue,
    ID3D12Fence* outputFence, const UINT64 outputFenceValue,
    ID3D12Resource* output, ID3D12CommandQueue* graphicsQueue) noexcept {
    if (!available_ || !queue_ || !fence_ || !event_ || graphicsQueue == nullptr)
        return S_FALSE;
    if (slot >= slotCount_ || input == nullptr || output == nullptr ||
        sourceWidth == 0 || sourceHeight == 0 || outputWidth == 0 || outputHeight == 0)
        return E_INVALIDARG;
    if (inputFormat != DXGI_FORMAT_NV12 && inputFormat != DXGI_FORMAT_P010)
        return S_FALSE;
    if (inputColorSpace != DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601 &&
        inputColorSpace != DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 &&
        inputColorSpace != DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709 &&
        inputColorSpace != DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 &&
        inputColorSpace != DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020 &&
        inputColorSpace != DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020)
        return S_FALSE;

    auto hr = WaitSlot(slot);
    if (FAILED(hr)) return hr;

    ProcessorKey key{};
    key.inputFormat = inputFormat;
    key.sourceWidth = sourceWidth;
    key.sourceHeight = sourceHeight;
    key.outputWidth = outputWidth;
    key.outputHeight = outputHeight;
    key.inputColorSpace = inputColorSpace;
    hr = EnsureProcessor(key);
    if (hr != S_OK) return hr;

    auto& slotState = slots_[slot];
    hr = slotState.allocator->Reset();
    if (FAILED(hr)) return hr;
    hr = slotState.commands->Reset(slotState.allocator.Get());
    if (FAILED(hr)) return hr;

    // Direct-input frames come from the decoder's own queue/fence. Wait on the
    // video-process queue before reading the decoded surface so the VP never
    // samples a slice that the decoder has not finished writing.
    if (inputFence != nullptr && inputFenceValue != 0) {
        hr = queue_->Wait(inputFence, inputFenceValue);
        if (FAILED(hr)) return hr;
    }

    // The previous graphics draw in this slot may still be sampling the VP
    // output. Keep that wait on the GPU timeline instead of blocking the CPU:
    // the video queue waits for the graphics fence immediately before it
    // starts overwriting the output texture.
    if (outputFence != nullptr && outputFenceValue != 0) {
        hr = queue_->Wait(outputFence, outputFenceValue);
        if (FAILED(hr)) return hr;
    }

    auto transition = [](ID3D12VideoProcessCommandList* list, ID3D12Resource* resource,
        const UINT subresource, const D3D12_RESOURCE_STATES before,
        const D3D12_RESOURCE_STATES after) noexcept {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.pResource = resource;
        barrier.Transition.Subresource = subresource;
        barrier.Transition.StateBefore = before;
        barrier.Transition.StateAfter = after;
        list->ResourceBarrier(1, &barrier);
    };

    transition(slotState.commands.Get(), input,
        inputAllSubresources ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES : inputSubresource,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ);
    transition(slotState.commands.Get(), output, 0,
        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE);

    D3D12_VIDEO_PROCESS_INPUT_STREAM_ARGUMENTS inputArgs{};
    inputArgs.InputStream[0].pTexture2D = input;
    inputArgs.InputStream[0].Subresource = inputSubresource;
    inputArgs.Transform.SourceRectangle = {0, 0, static_cast<LONG>(sourceWidth),
        static_cast<LONG>(sourceHeight)};
    inputArgs.Transform.DestinationRectangle = {0, 0, static_cast<LONG>(outputWidth),
        static_cast<LONG>(outputHeight)};
    inputArgs.Transform.Orientation = D3D12_VIDEO_PROCESS_ORIENTATION_DEFAULT;
    inputArgs.Flags = D3D12_VIDEO_PROCESS_INPUT_STREAM_FLAG_NONE;
    inputArgs.RateInfo = {0, 0};
    inputArgs.AlphaBlending.Enable = FALSE;
    inputArgs.AlphaBlending.Alpha = 0.0f;

    D3D12_VIDEO_PROCESS_OUTPUT_STREAM_ARGUMENTS outputArgs{};
    outputArgs.OutputStream[0].pTexture2D = output;
    outputArgs.OutputStream[0].Subresource = 0;
    outputArgs.TargetRectangle = {0, 0, static_cast<LONG>(outputWidth),
        static_cast<LONG>(outputHeight)};

    slotState.commands->ProcessFrames(processor_.Get(), &outputArgs, 1, &inputArgs);
    transition(slotState.commands.Get(), output, 0,
        D3D12_RESOURCE_STATE_VIDEO_PROCESS_WRITE, D3D12_RESOURCE_STATE_COMMON);
    transition(slotState.commands.Get(), input,
        inputAllSubresources ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES : inputSubresource,
        D3D12_RESOURCE_STATE_VIDEO_PROCESS_READ, D3D12_RESOURCE_STATE_COMMON);

    hr = slotState.commands->Close();
    if (FAILED(hr)) return hr;
    ID3D12CommandList* lists[] = {slotState.commands.Get()};
    queue_->ExecuteCommandLists(1, lists);
    const auto value = ++fenceValue_;
    hr = queue_->Signal(fence_.Get(), value);
    if (FAILED(hr)) return hr;
    slotState.fence = value;

    // The graphics queue may only sample the output after the video-process
    // queue has finished writing it. If the video queue already completed (the
    // common case for small targets), skip the redundant queue wait entirely.
    if (fence_->GetCompletedValue() >= value) return S_OK;
    return graphicsQueue->Wait(fence_.Get(), value);
}

HRESULT D3D12VideoProcessor::Drain() noexcept {
    if (!queue_ || !fence_ || !event_) return S_OK;
    const auto value = ++fenceValue_;
    auto hr = queue_->Signal(fence_.Get(), value);
    if (FAILED(hr)) return hr;
    const auto completed = fence_->GetCompletedValue();
    if (completed >= value) return S_OK;
    if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
    hr = fence_->SetEventOnCompletion(value, event_);
    if (FAILED(hr)) return hr;
    const auto wait = WaitForSingleObject(event_, static_cast<DWORD>(VideoWaitMs));
    if (wait == WAIT_OBJECT_0 && fence_->GetCompletedValue() >= value) return S_OK;
    return wait == WAIT_FAILED ? HRESULT_FROM_WIN32(GetLastError())
                               : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
}

void D3D12VideoProcessor::Disable(const char* reason) noexcept {
    std::fprintf(stderr, "[d3d12vp] unavailable: %s\n", reason != nullptr ? reason : "unknown");
    available_ = false;
    processorValid_ = false;
    processor_.Reset();
    for (auto& slot : slots_) {
        slot.commands.Reset();
        slot.allocator.Reset();
        slot.fence = 0;
    }
    queue_.Reset();
    fence_.Reset();
    videoDevice_.Reset();
    if (event_ != nullptr) {
        CloseHandle(event_);
        event_ = nullptr;
    }
}
