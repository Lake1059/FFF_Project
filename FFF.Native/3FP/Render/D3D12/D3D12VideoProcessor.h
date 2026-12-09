#pragma once

#include <array>
#include <cstdint>
#include <d3d12.h>
#include <d3d12video.h>
#include <windows.h>
#include <wrl/client.h>

// Minimal D3D12 fixed-function video processor owner.
//
// D3D12 splits what ID3D11VideoProcessor did on one immediate context into a
// dedicated VIDEO_PROCESS queue, a video-process command list and explicit
// resource states. This class owns that queue/fence/list set and keeps one
// ID3D12VideoProcessor per source/output geometry. It never owns the input or
// output textures: the renderer keeps them in its own VRAM ledger and hands
// them in per frame.
class D3D12VideoProcessor final {
public:
    D3D12VideoProcessor() = default;
    ~D3D12VideoProcessor();
    D3D12VideoProcessor(const D3D12VideoProcessor&) = delete;
    D3D12VideoProcessor& operator=(const D3D12VideoProcessor&) = delete;

    // Returns S_OK when the queue/fence/command lists exist, S_FALSE when this
    // device or OS has no D3D12 video support. A false result is not fatal:
    // the caller keeps its shader path.
    HRESULT Initialize(ID3D12Device* device, UINT slots) noexcept;

    bool Available() const noexcept { return available_; }

    // NV12/P010 + SDR BT.601/BT.709/BT.2020 limited or full range ->
    // R10G10B10A2_UNORM. The caller passes the DXGI color space selected for
    // the source; the processor must not assume BT.709 for SD material.
    // The output texture must be created in COMMON state and must allow render
    // target usage. Returns S_FALSE when the driver rejects this exact
    // geometry/format, so the caller can fall back without treating a normal
    // unsupported combination as device loss.
    HRESULT Process(UINT slot, ID3D12Resource* input, DXGI_FORMAT inputFormat,
        UINT inputSubresource, bool inputAllSubresources,
        UINT sourceWidth, UINT sourceHeight, UINT outputWidth, UINT outputHeight,
        DXGI_COLOR_SPACE_TYPE inputColorSpace, ID3D12Fence* inputFence,
        UINT64 inputFenceValue, ID3D12Fence* outputFence, UINT64 outputFenceValue,
        ID3D12Resource* output, ID3D12CommandQueue* graphicsQueue) noexcept;

    // Waits for all queued video-process work. Used by teardown and cache trim.
    HRESULT Drain() noexcept;

private:
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;

    struct Slot {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12VideoProcessCommandList> commands;
        UINT64 fence = 0;
    };

    struct ProcessorKey {
        DXGI_FORMAT inputFormat = DXGI_FORMAT_UNKNOWN;
        UINT sourceWidth = 0, sourceHeight = 0;
        UINT outputWidth = 0, outputHeight = 0;
        DXGI_COLOR_SPACE_TYPE inputColorSpace = DXGI_COLOR_SPACE_CUSTOM;
        bool operator==(const ProcessorKey& other) const noexcept {
            return inputFormat == other.inputFormat &&
                sourceWidth == other.sourceWidth && sourceHeight == other.sourceHeight &&
                outputWidth == other.outputWidth && outputHeight == other.outputHeight &&
                inputColorSpace == other.inputColorSpace;
        }
    };

    HRESULT WaitSlot(UINT slot) noexcept;
    HRESULT EnsureProcessor(const ProcessorKey& key) noexcept;
    HRESULT QuerySupport(const ProcessorKey& key) noexcept;
    void Disable(const char* reason) noexcept;

    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12VideoDevice> videoDevice_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12VideoProcessor> processor_;
    HANDLE event_ = nullptr;
    std::array<Slot, 4> slots_{};
    ProcessorKey processorKey_{};
    UINT slotCount_ = 0;
    UINT64 fenceValue_ = 0;
    bool available_ = false;
    bool processorValid_ = false;
    bool supportLogged_ = false;
    bool failureLogged_ = false;
};
