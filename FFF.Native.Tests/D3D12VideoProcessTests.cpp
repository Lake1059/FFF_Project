// Hardware probe for the D3D12 fixed-function video processor path.
//
// This suite intentionally does not need media or FFF.Native.lib. It creates a
// real D3D12 device, drives one NV12 frame through
// ID3D12VideoProcessor::ProcessFrames, reads the R10G10B10A2 output back and
// checks that the YCbCr->RGB conversion produced a white pixel. Exit code 3 is
// the matrix's documented skip signal when the adapter/OS has no D3D12 video
// support; all API/validation failures are exit code 1.

#include "3FP/Render/D3D12/D3D12VideoProcessor.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <windows.h>
#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

namespace {
constexpr UINT kWidth = 128;
constexpr UINT kHeight = 128;

HRESULT WaitForFence(ID3D12Fence* fence, HANDLE event, const UINT64 value) noexcept {
    if (fence->GetCompletedValue() >= value) return S_OK;
    const auto hr = fence->SetEventOnCompletion(value, event);
    if (FAILED(hr)) return hr;
    const auto wait = WaitForSingleObject(event, 10000);
    if (wait == WAIT_OBJECT_0 && fence->GetCompletedValue() >= value) return S_OK;
    return wait == WAIT_FAILED ? HRESULT_FROM_WIN32(GetLastError())
                               : HRESULT_FROM_WIN32(ERROR_TIMEOUT);
}

bool PickAdapter(ComPtr<IDXGIAdapter1>& adapter) {
    ComPtr<IDXGIFactory6> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
    SIZE_T bestMemory = 0;
    ComPtr<IDXGIAdapter1> best;
    for (UINT i = 0;; ++i) {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(i, &candidate) == DXGI_ERROR_NOT_FOUND) break;
        if (!candidate) continue;
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(candidate->GetDesc1(&desc))) continue;
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
        if (desc.DedicatedVideoMemory > bestMemory) {
            bestMemory = desc.DedicatedVideoMemory;
            best = candidate;
        }
    }
    if (!best) return false;
    adapter = best;
    return true;
}

D3D12_RESOURCE_DESC Texture2DDesc(const UINT width, const UINT height,
    const DXGI_FORMAT format, const D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) noexcept {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = flags;
    return desc;
}

void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
    const D3D12_RESOURCE_STATES before, const D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    list->ResourceBarrier(1, &barrier);
}
}

int main() {
    ComPtr<IDXGIAdapter1> adapter;
    if (!PickAdapter(adapter)) {
        std::fprintf(stderr, "[d3d12vp-test] SKIP: no hardware DXGI adapter\n");
        return 3;
    }
    DXGI_ADAPTER_DESC1 adapterDesc{};
    adapter->GetDesc1(&adapterDesc);

    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) && debug)
        debug->EnableDebugLayer();

    ComPtr<ID3D12Device> device;
    auto hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
    if (FAILED(hr)) {
        std::fprintf(stderr, "[d3d12vp-test] SKIP: D3D12CreateDevice failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 3;
    }
    std::printf("[d3d12vp-test] adapter: %ls\n", adapterDesc.Description);

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(hr = device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) ||
        FAILED(hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(&allocator))) ||
        FAILED(hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
        FAILED(hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        std::fprintf(stderr, "[d3d12vp-test] graph setup failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!event) return 1;
    if (FAILED(hr = list->Close())) {
        std::fprintf(stderr, "[d3d12vp-test] initial list close failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }

    // Input: one 128x128 NV12 frame, limited-range white (Y=235, UV=128).
    const auto inputDesc = Texture2DDesc(kWidth, kHeight, DXGI_FORMAT_NV12);
    ComPtr<ID3D12Resource> input;
    D3D12_HEAP_PROPERTIES defaultHeap{};
    defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
    defaultHeap.CreationNodeMask = defaultHeap.VisibleNodeMask = 1;
    if (FAILED(hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
            &inputDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&input)))) {
        std::fprintf(stderr, "[d3d12vp-test] input texture failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT inputFootprints[2]{};
    UINT inputRows[2]{};
    UINT64 inputRowBytes[2]{};
    UINT64 inputBytes = 0;
    device->GetCopyableFootprints(&inputDesc, 0, 2, 0, inputFootprints, inputRows,
        inputRowBytes, &inputBytes);
    for (UINT sr = 0; sr < 2; ++sr) {
        std::printf("[d3d12vp-test] input[%u] fmt=%u %ux%u pitch=%u rows=%u rowBytes=%llu off=%llu\n",
            sr, static_cast<unsigned>(inputFootprints[sr].Footprint.Format),
            inputFootprints[sr].Footprint.Width, inputFootprints[sr].Footprint.Height,
            inputFootprints[sr].Footprint.RowPitch, inputRows[sr],
            static_cast<unsigned long long>(inputRowBytes[sr]),
            static_cast<unsigned long long>(inputFootprints[sr].Offset));
    }
    D3D12_RESOURCE_DESC uploadDesc{};
    uploadDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    uploadDesc.Width = inputBytes;
    uploadDesc.Height = 1;
    uploadDesc.DepthOrArraySize = 1;
    uploadDesc.MipLevels = 1;
    uploadDesc.SampleDesc.Count = 1;
    uploadDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES uploadHeap{};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    uploadHeap.CreationNodeMask = uploadHeap.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> upload;
    if (FAILED(hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE,
            &uploadDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))) {
        std::fprintf(stderr, "[d3d12vp-test] upload buffer failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }
    void* mapped = nullptr;
    if (FAILED(hr = upload->Map(0, nullptr, &mapped))) return 1;
    for (UINT sr = 0; sr < 2; ++sr) {
        auto* base = static_cast<std::uint8_t*>(mapped) + inputFootprints[sr].Offset;
        const auto value = sr == 0 ? std::uint8_t(235) : std::uint8_t(128);
        for (UINT y = 0; y < inputRows[sr]; ++y)
            std::memset(base + static_cast<size_t>(y) * inputFootprints[sr].Footprint.RowPitch,
                value, static_cast<size_t>(inputRowBytes[sr]));
    }
    upload->Unmap(0, nullptr);

    hr = list->Reset(allocator.Get(), nullptr);
    if (FAILED(hr)) return 1;
    for (UINT sr = 0; sr < 2; ++sr) {
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = upload.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = inputFootprints[sr];
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = input.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = sr;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    Transition(list.Get(), input.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    if (FAILED(hr = list->Close())) return 1;
    ID3D12CommandList* uploadLists[] = {list.Get()};
    queue->ExecuteCommandLists(1, uploadLists);
    UINT64 fenceValue = 1;
    if (FAILED(hr = queue->Signal(fence.Get(), fenceValue)) ||
        FAILED(hr = WaitForFence(fence.Get(), event, fenceValue))) {
        std::fprintf(stderr, "[d3d12vp-test] input upload sync failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }

    // Output: R10G10B10A2, render-target capable so the renderer can sample it
    // through an SRV and also supports clear/composition in a real path.
    const auto outputDesc = Texture2DDesc(kWidth, kHeight, DXGI_FORMAT_R10G10B10A2_UNORM,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    ComPtr<ID3D12Resource> output;
    if (FAILED(hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
            &outputDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&output)))) {
        std::fprintf(stderr, "[d3d12vp-test] output texture failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }

    D3D12VideoProcessor processor;
    hr = processor.Initialize(device.Get(), 4);
    if (hr != S_OK || !processor.Available()) {
        std::fprintf(stderr, "[d3d12vp-test] SKIP: D3D12 VIDEO_PROCESS unavailable\n");
        return 3;
    }
    hr = processor.Process(0, input.Get(), DXGI_FORMAT_NV12, 0, false, kWidth, kHeight,
        kWidth, kHeight, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, nullptr, 0, nullptr, 0,
        output.Get(), queue.Get());
    if (hr == S_FALSE) {
        std::fprintf(stderr, "[d3d12vp-test] SKIP: driver rejected NV12 %ux%u -> R10G10B10A2\n",
            kWidth, kHeight);
        return 3;
    }
    if (FAILED(hr)) {
        std::fprintf(stderr, "[d3d12vp-test] ProcessFrames submit failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }

    // A different output size changes the processor key. Submit it immediately,
    // while the first slot may still be in flight, so EnsureProcessor() has to
    // drain every slot before replacing the old video processor.
    const auto resizedDesc = Texture2DDesc(kWidth / 2, kHeight / 2,
        DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    ComPtr<ID3D12Resource> resizedOutput;
    if (FAILED(hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
            &resizedDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(&resizedOutput)))) {
        std::fprintf(stderr, "[d3d12vp-test] resized output texture failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }
    hr = processor.Process(1, input.Get(), DXGI_FORMAT_NV12, 0, false, kWidth, kHeight,
        kWidth / 2, kHeight / 2, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709,
        nullptr, 0, nullptr, 0, resizedOutput.Get(), queue.Get());
    if (hr == S_FALSE) {
        std::printf("[d3d12vp-test] resize key change skipped by driver\n");
    } else if (FAILED(hr)) {
        std::fprintf(stderr, "[d3d12vp-test] resized ProcessFrames failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    } else {
        std::printf("[d3d12vp-test] resize key change submitted\n");
    }

    // Wait for the video queue via the graphics queue, then copy the output to
    // a readback buffer and verify the converted white pixel.
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT outputFootprint{};
    UINT outputRows = 0;
    UINT64 outputRowBytes = 0;
    UINT64 outputBytes = 0;
    device->GetCopyableFootprints(&outputDesc, 0, 1, 0, &outputFootprint, &outputRows,
        &outputRowBytes, &outputBytes);
    D3D12_RESOURCE_DESC readbackDesc = uploadDesc;
    readbackDesc.Width = outputBytes;
    D3D12_HEAP_PROPERTIES readbackHeap{};
    readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
    readbackHeap.CreationNodeMask = readbackHeap.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> readback;
    if (FAILED(hr = device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE,
            &readbackDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)))) {
        std::fprintf(stderr, "[d3d12vp-test] readback buffer failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }

    if (FAILED(hr = allocator->Reset()) || FAILED(hr = list->Reset(allocator.Get(), nullptr))) {
        return 1;
    }
    Transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = output.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = readback.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = outputFootprint;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    if (FAILED(hr = list->Close())) return 1;
    ID3D12CommandList* readLists[] = {list.Get()};
    queue->ExecuteCommandLists(1, readLists);
    const auto readFenceValue = fenceValue + 1;
    if (FAILED(hr = queue->Signal(fence.Get(), readFenceValue)) ||
        FAILED(hr = WaitForFence(fence.Get(), event, readFenceValue))) {
        std::fprintf(stderr, "[d3d12vp-test] readback sync failed hr=0x%08lx\n",
            static_cast<unsigned long>(hr));
        return 1;
    }

    D3D12_RANGE readRange{0, static_cast<SIZE_T>(outputBytes)};
    void* readMapped = nullptr;
    if (FAILED(hr = readback->Map(0, &readRange, &readMapped))) return 1;
    const auto* row = static_cast<const std::uint8_t*>(readMapped) +
        static_cast<size_t>(kHeight / 2) * outputFootprint.Footprint.RowPitch;
    const auto pixel = *reinterpret_cast<const std::uint32_t*>(row + (kWidth / 2) * sizeof(std::uint32_t));
    readback->Unmap(0, nullptr);
    const auto r = pixel & 0x3ffu;
    const auto g = (pixel >> 10) & 0x3ffu;
    const auto b = (pixel >> 20) & 0x3ffu;
    const auto a = (pixel >> 30) & 0x3u;
    std::printf("[d3d12vp-test] center RGBA10=%u,%u,%u,%u\n", r, g, b, a);
    (void)processor.Drain();
    CloseHandle(event);
    if (r < 700 || g < 700 || b < 700 || a == 0) {
        std::fprintf(stderr, "[d3d12vp-test] FAIL: expected limited-range white\n");
        return 1;
    }
    std::printf("[d3d12vp-test] PASS: fixed-function NV12 -> R10G10B10A2\n");
    return 0;
}
