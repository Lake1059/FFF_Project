#include "d3d12_filter.h"

#include <Windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <utility>

using Microsoft::WRL::ComPtr;

namespace {
void Check(const HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        char message[256]{};
        sprintf_s(message, "%s failed with HRESULT 0x%08X", operation,
            static_cast<unsigned>(hr));
        throw std::runtime_error(message);
    }
}

std::vector<std::uint8_t> ReadFile(const wchar_t* path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) throw std::runtime_error("cannot open compiled shader");
    const auto end = file.tellg();
    if (end <= 0) throw std::runtime_error("compiled shader is empty");
    std::vector<std::uint8_t> bytes(static_cast<size_t>(end));
    file.seekg(0);
    file.read(reinterpret_cast<char*>(bytes.data()), end);
    if (!file) throw std::runtime_error("failed to read compiled shader");
    return bytes;
}

ComPtr<ID3DBlob> CompileHlsl(const wchar_t* path, const char* entry, const char* target) {
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> errors;
    const UINT flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
    const auto hr = D3DCompileFromFile(path, nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
        entry, target, flags, 0, &code, &errors);
    if (FAILED(hr)) {
        std::string detail = "D3DCompileFromFile failed";
        if (errors && errors->GetBufferPointer()) {
            detail.append(": ");
            detail.append(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
        }
        throw std::runtime_error(detail);
    }
    return code;
}

D3D12_HEAP_PROPERTIES HeapProperties(const D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES result{};
    result.Type = type;
    result.CreationNodeMask = 1;
    result.VisibleNodeMask = 1;
    return result;
}

ComPtr<ID3D12Resource> CreateBuffer(ID3D12Device* device, const UINT64 size,
    const D3D12_HEAP_TYPE heapType) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = size;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    const auto properties = HeapProperties(heapType);
    ComPtr<ID3D12Resource> result;
    Check(device->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE,
        &desc, heapType == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST :
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&result)), "create buffer");
    return result;
}

D3D12_RESOURCE_DESC TextureDesc(const UINT width, const UINT height, const D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    desc.Flags = flags;
    return desc;
}

ComPtr<ID3D12Resource> CreateTexture(ID3D12Device* device, const UINT width, const UINT height,
    const D3D12_RESOURCE_FLAGS flags, const D3D12_RESOURCE_STATES state) {
    const auto desc = TextureDesc(width, height, flags);
    const auto properties = HeapProperties(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> result;
    Check(device->CreateCommittedResource(&properties,
        D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&result)), "create texture");
    return result;
}

struct DeviceContext {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    HANDLE eventHandle = nullptr;
    UINT64 nextFence = 0;
    UINT64 timestampFrequency = 0;
    std::string name;

    DeviceContext() = default;
    DeviceContext(const DeviceContext&) = delete;
    DeviceContext& operator=(const DeviceContext&) = delete;
    DeviceContext(DeviceContext&& other) noexcept
        : device(std::move(other.device)), queue(std::move(other.queue)),
          fence(std::move(other.fence)), eventHandle(std::exchange(other.eventHandle, nullptr)),
          nextFence(other.nextFence), timestampFrequency(other.timestampFrequency),
          name(std::move(other.name)) {}
    DeviceContext& operator=(DeviceContext&& other) noexcept {
        if (this == &other) return *this;
        if (eventHandle) CloseHandle(eventHandle);
        device = std::move(other.device);
        queue = std::move(other.queue);
        fence = std::move(other.fence);
        eventHandle = std::exchange(other.eventHandle, nullptr);
        nextFence = other.nextFence;
        timestampFrequency = other.timestampFrequency;
        name = std::move(other.name);
        return *this;
    }

    ~DeviceContext() {
        if (eventHandle) CloseHandle(eventHandle);
    }

    void Wait() {
        const UINT64 value = ++nextFence;
        Check(queue->Signal(fence.Get(), value), "signal fence");
        if (fence->GetCompletedValue() < value) {
            Check(fence->SetEventOnCompletion(value, eventHandle), "set fence event");
            if (WaitForSingleObject(eventHandle, INFINITE) != WAIT_OBJECT_0)
                throw std::runtime_error("wait for GPU fence failed");
        }
    }
};

DeviceContext CreateDeviceContext() {
    DeviceContext context;
    ComPtr<IDXGIFactory1> factory;
    Check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "create DXGI factory");
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT index = 0; factory->EnumAdapters1(index, &adapter) != DXGI_ERROR_NOT_FOUND; ++index) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.VendorId == 0x10DE) {
            const int required = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1,
                nullptr, 0, nullptr, nullptr);
            if (required > 0) {
                context.name.resize(static_cast<size_t>(required));
                WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1,
                    context.name.data(), required, nullptr, nullptr);
                if (!context.name.empty() && context.name.back() == '\0') context.name.pop_back();
            }
            break;
        }
        adapter.Reset();
    }
    if (!adapter) throw std::runtime_error("NVIDIA adapter not found");
    Check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
        IID_PPV_ARGS(&context.device)), "create D3D12 device");
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    Check(context.device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&context.queue)),
        "create D3D12 queue");
    Check(context.device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
        IID_PPV_ARGS(&context.fence)), "create fence");
    context.eventHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!context.eventHandle) throw std::runtime_error("create fence event failed");
    Check(context.queue->GetTimestampFrequency(&context.timestampFrequency),
        "get timestamp frequency");
    return context;
}

ComPtr<ID3D12Resource> UploadSource(DeviceContext& context,
    const std::vector<float4>& pixels, const UINT width, const UINT height) {
    const auto desc = TextureDesc(width, height, D3D12_RESOURCE_FLAG_NONE);
    UINT64 totalBytes = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 rowBytes = 0;
    context.device->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, &rows,
        &rowBytes, &totalBytes);
    auto upload = CreateBuffer(context.device.Get(), totalBytes, D3D12_HEAP_TYPE_UPLOAD);
    void* mapped = nullptr;
    D3D12_RANGE noRead{0, 0};
    Check(upload->Map(0, &noRead, &mapped), "map input upload buffer");
    for (UINT y = 0; y < height; ++y) {
        auto* destination = static_cast<std::uint8_t*>(mapped) + footprint.Offset +
            static_cast<size_t>(y) * footprint.Footprint.RowPitch;
        std::memcpy(destination, pixels.data() + static_cast<size_t>(y) * width,
            static_cast<size_t>(width) * sizeof(float4));
    }
    D3D12_RANGE written{0, static_cast<SIZE_T>(totalBytes)};
    upload->Unmap(0, &written);

    auto source = CreateTexture(context.device.Get(), width, height,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12CommandAllocator> allocator;
    Check(context.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(&allocator)), "create upload allocator");
    ComPtr<ID3D12GraphicsCommandList> commands;
    Check(context.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        allocator.Get(), nullptr, IID_PPV_ARGS(&commands)), "create upload list");
    D3D12_TEXTURE_COPY_LOCATION from{};
    from.pResource = upload.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = footprint;
    D3D12_TEXTURE_COPY_LOCATION to{};
    to.pResource = source.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.SubresourceIndex = 0;
    commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = source.Get();
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    commands->ResourceBarrier(1, &barrier);
    Check(commands->Close(), "close upload list");
    ID3D12CommandList* lists[] = {commands.Get()};
    context.queue->ExecuteCommandLists(1, lists);
    context.Wait();
    return source;
}

ComPtr<ID3D12RootSignature> CreateRootSignature(ID3D12Device* device, const bool compute) {
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 1;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].RegisterSpace = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[1].NumDescriptors = 1;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].RegisterSpace = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    std::array<D3D12_ROOT_PARAMETER, 3> parameters{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[0].DescriptorTable.NumDescriptorRanges = 1;
    parameters[0].DescriptorTable.pDescriptorRanges = &ranges[0];
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    UINT parameterCount = 2;
    if (compute) {
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[1].DescriptorTable.NumDescriptorRanges = 1;
        parameters[1].DescriptorTable.pDescriptorRanges = &ranges[1];
        parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameterCount = 3;
    }
    auto& constants = parameters[compute ? 2 : 1];
    constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.Constants.ShaderRegister = 0;
    constants.Constants.RegisterSpace = 0;
    constants.Constants.Num32BitValues = 4;
    constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = parameterCount;
    desc.pParameters = parameters.data();
    desc.Flags = compute ? D3D12_ROOT_SIGNATURE_FLAG_NONE :
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> errors;
    Check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
        &serialized, &errors), "serialize root signature");
    ComPtr<ID3D12RootSignature> result;
    Check(device->CreateRootSignature(0, serialized->GetBufferPointer(),
        serialized->GetBufferSize(), IID_PPV_ARGS(&result)), "create root signature");
    return result;
}

struct ReadbackLayout {
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 rowBytes = 0;
    UINT64 totalBytes = 0;
};

ReadbackLayout GetLayout(ID3D12Device* device, const UINT width, const UINT height) {
    ReadbackLayout layout;
    const auto desc = TextureDesc(width, height, D3D12_RESOURCE_FLAG_NONE);
    device->GetCopyableFootprints(&desc, 0, 1, 0, &layout.footprint, &layout.rows,
        &layout.rowBytes, &layout.totalBytes);
    return layout;
}

void Transition(ID3D12GraphicsCommandList* commands, ID3D12Resource* resource,
    const D3D12_RESOURCE_STATES before, const D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    commands->ResourceBarrier(1, &barrier);
}

D3D12FilterResult RunVariant(DeviceContext& context, ID3D12Resource* source,
    const UINT sourceWidth, const UINT sourceHeight,
    const UINT destinationWidth, const UINT destinationHeight,
    const wchar_t* hlslPath, const wchar_t* computeDxilPath,
    const bool compute, const int trials, const int repeats) {
    const auto initialState = compute ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
        D3D12_RESOURCE_STATE_RENDER_TARGET;
    auto output = CreateTexture(context.device.Get(), destinationWidth, destinationHeight,
        compute ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS :
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, initialState);
    const auto layout = GetLayout(context.device.Get(), destinationWidth, destinationHeight);
    auto outputReadback = CreateBuffer(context.device.Get(), layout.totalBytes,
        D3D12_HEAP_TYPE_READBACK);
    auto queryReadback = CreateBuffer(context.device.Get(),
        static_cast<UINT64>(trials * 2) * sizeof(UINT64), D3D12_HEAP_TYPE_READBACK);
    D3D12_QUERY_HEAP_DESC queryDesc{};
    queryDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    queryDesc.Count = static_cast<UINT>(trials * 2);
    ComPtr<ID3D12QueryHeap> queryHeap;
    Check(context.device->CreateQueryHeap(&queryDesc, IID_PPV_ARGS(&queryHeap)),
        "create timestamp query heap");

    D3D12_DESCRIPTOR_HEAP_DESC descriptorDesc{};
    descriptorDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    descriptorDesc.NumDescriptors = 2;
    descriptorDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> descriptors;
    Check(context.device->CreateDescriptorHeap(&descriptorDesc, IID_PPV_ARGS(&descriptors)),
        "create shader descriptor heap");
    const UINT descriptorStride = context.device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpuHandle = descriptors->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDesc.Texture2D.MipLevels = 1;
    context.device->CreateShaderResourceView(source, &srvDesc, cpuHandle);
    if (compute) {
        cpuHandle.ptr += descriptorStride;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
        uavDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        context.device->CreateUnorderedAccessView(output.Get(), nullptr, &uavDesc, cpuHandle);
    }

    auto root = CreateRootSignature(context.device.Get(), compute);
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12DescriptorHeap> rtvs;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle{};
    if (compute) {
        const auto dxil = ReadFile(computeDxilPath);
        D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = root.Get();
        psoDesc.CS = {dxil.data(), dxil.size()};
        Check(context.device->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&pipeline)),
            "create SM6.10 compute pipeline");
    } else {
        const auto vs = CompileHlsl(hlslPath, "VSMain", "vs_5_0");
        const auto ps = CompileHlsl(hlslPath, "PSMain", "ps_5_0");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC psoDesc{};
        psoDesc.pRootSignature = root.Get();
        psoDesc.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        psoDesc.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        psoDesc.BlendState.AlphaToCoverageEnable = FALSE;
        psoDesc.BlendState.IndependentBlendEnable = FALSE;
        auto& blend = psoDesc.BlendState.RenderTarget[0];
        blend.BlendEnable = FALSE;
        blend.LogicOpEnable = FALSE;
        blend.SrcBlend = D3D12_BLEND_ONE;
        blend.DestBlend = D3D12_BLEND_ZERO;
        blend.BlendOp = D3D12_BLEND_OP_ADD;
        blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        blend.DestBlendAlpha = D3D12_BLEND_ZERO;
        blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        blend.LogicOp = D3D12_LOGIC_OP_NOOP;
        blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        psoDesc.SampleMask = UINT_MAX;
        psoDesc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        psoDesc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        psoDesc.RasterizerState.DepthClipEnable = TRUE;
        psoDesc.DepthStencilState.DepthEnable = FALSE;
        psoDesc.DepthStencilState.StencilEnable = FALSE;
        psoDesc.InputLayout = {nullptr, 0};
        psoDesc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        psoDesc.NumRenderTargets = 1;
        psoDesc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        psoDesc.SampleDesc.Count = 1;
        Check(context.device->CreateGraphicsPipelineState(&psoDesc, IID_PPV_ARGS(&pipeline)),
            "create baseline PS5.0 pipeline");
        D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
        rtvDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvDesc.NumDescriptors = 1;
        Check(context.device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&rtvs)),
            "create RTV heap");
        rtvHandle = rtvs->GetCPUDescriptorHandleForHeapStart();
        context.device->CreateRenderTargetView(output.Get(), nullptr, rtvHandle);
    }

    const UINT constants[4] = {sourceWidth, sourceHeight, destinationWidth, destinationHeight};
    const auto gpuStart = descriptors->GetGPUDescriptorHandleForHeapStart();
    auto gpuOutput = gpuStart;
    gpuOutput.ptr += descriptorStride;
    ComPtr<ID3D12CommandAllocator> allocator;
    Check(context.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(&allocator)), "create benchmark command allocator");
    ComPtr<ID3D12GraphicsCommandList> commands;
    Check(context.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
        allocator.Get(), pipeline.Get(), IID_PPV_ARGS(&commands)), "create benchmark command list");
    ID3D12DescriptorHeap* heapList[] = {descriptors.Get()};
    commands->SetDescriptorHeaps(1, heapList);
    if (compute) {
        commands->SetComputeRootSignature(root.Get());
        commands->SetComputeRootDescriptorTable(0, gpuStart);
        commands->SetComputeRootDescriptorTable(1, gpuOutput);
        commands->SetComputeRoot32BitConstants(2, 4, constants, 0);
        commands->SetPipelineState(pipeline.Get());
    } else {
        commands->SetGraphicsRootSignature(root.Get());
        commands->SetGraphicsRootDescriptorTable(0, gpuStart);
        commands->SetGraphicsRoot32BitConstants(1, 4, constants, 0);
        commands->SetPipelineState(pipeline.Get());
        commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(destinationWidth),
            static_cast<float>(destinationHeight), 0, 1};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(destinationWidth),
            static_cast<LONG>(destinationHeight)};
        commands->RSSetViewports(1, &viewport);
        commands->RSSetScissorRects(1, &scissor);
        commands->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
    }
    const auto dispatchOrDraw = [&] {
        if (compute) {
            commands->Dispatch((destinationWidth + 15) / 16, (destinationHeight + 15) / 16, 1);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            barrier.UAV.pResource = output.Get();
            commands->ResourceBarrier(1, &barrier);
        } else {
            commands->DrawInstanced(3, 1, 0, 0);
        }
    };
    for (int warm = 0; warm < 3; ++warm) dispatchOrDraw();
    Check(commands->Close(), "close warmup command list");
    ID3D12CommandList* list[] = {commands.Get()};
    context.queue->ExecuteCommandLists(1, list);
    context.Wait();

    Check(allocator->Reset(), "reset benchmark allocator");
    Check(commands->Reset(allocator.Get(), pipeline.Get()), "reset benchmark command list");
    commands->SetDescriptorHeaps(1, heapList);
    if (compute) {
        commands->SetComputeRootSignature(root.Get());
        commands->SetComputeRootDescriptorTable(0, gpuStart);
        commands->SetComputeRootDescriptorTable(1, gpuOutput);
        commands->SetComputeRoot32BitConstants(2, 4, constants, 0);
        commands->SetPipelineState(pipeline.Get());
    } else {
        commands->SetGraphicsRootSignature(root.Get());
        commands->SetGraphicsRootDescriptorTable(0, gpuStart);
        commands->SetGraphicsRoot32BitConstants(1, 4, constants, 0);
        commands->SetPipelineState(pipeline.Get());
        commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(destinationWidth),
            static_cast<float>(destinationHeight), 0, 1};
        const D3D12_RECT scissor{0, 0, static_cast<LONG>(destinationWidth),
            static_cast<LONG>(destinationHeight)};
        commands->RSSetViewports(1, &viewport);
        commands->RSSetScissorRects(1, &scissor);
        commands->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
    }
    for (int trial = 0; trial < trials; ++trial) {
        commands->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
            static_cast<UINT>(trial * 2));
        for (int repeat = 0; repeat < repeats; ++repeat) dispatchOrDraw();
        commands->EndQuery(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
            static_cast<UINT>(trial * 2 + 1));
    }
    commands->ResolveQueryData(queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0,
        static_cast<UINT>(trials * 2), queryReadback.Get(), 0);
    Transition(commands.Get(), output.Get(), initialState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION readbackLocation{};
    readbackLocation.pResource = outputReadback.Get();
    readbackLocation.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    readbackLocation.PlacedFootprint = layout.footprint;
    D3D12_TEXTURE_COPY_LOCATION outputLocation{};
    outputLocation.pResource = output.Get();
    outputLocation.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    commands->CopyTextureRegion(&readbackLocation, 0, 0, 0, &outputLocation, nullptr);
    Check(commands->Close(), "close timed command list");
    context.queue->ExecuteCommandLists(1, list);
    context.Wait();

    D3D12FilterResult result;
    result.batchMs.resize(static_cast<size_t>(trials));
    const UINT64* ticks = nullptr;
    D3D12_RANGE timestampRange{0, static_cast<SIZE_T>(trials * 2 * sizeof(UINT64))};
    void* timestampData = nullptr;
    Check(queryReadback->Map(0, &timestampRange, &timestampData), "map timestamp readback");
    ticks = static_cast<const UINT64*>(timestampData);
    for (int trial = 0; trial < trials; ++trial) {
        const UINT64 begin = ticks[trial * 2];
        const UINT64 end = ticks[trial * 2 + 1];
        result.batchMs[static_cast<size_t>(trial)] = end >= begin ?
            1000.0 * static_cast<double>(end - begin) / context.timestampFrequency : 0.0;
    }
    D3D12_RANGE noWrite{0, 0};
    queryReadback->Unmap(0, &noWrite);

    result.output.resize(static_cast<size_t>(destinationWidth) * destinationHeight);
    std::uint8_t* mapped = nullptr;
    D3D12_RANGE outputRange{0, static_cast<SIZE_T>(layout.totalBytes)};
    Check(outputReadback->Map(0, &outputRange, reinterpret_cast<void**>(&mapped)),
        "map output readback");
    for (UINT y = 0; y < destinationHeight; ++y) {
        const auto* row = reinterpret_cast<const float4*>(mapped + layout.footprint.Offset +
            static_cast<size_t>(y) * layout.footprint.Footprint.RowPitch);
        std::memcpy(result.output.data() + static_cast<size_t>(y) * destinationWidth,
            row, static_cast<size_t>(destinationWidth) * sizeof(float4));
    }
    outputReadback->Unmap(0, &noWrite);
    return result;
}
}

D3D12FilterResult RunD3D12Lanczos3(const std::vector<float4>& input,
    const std::uint32_t sourceWidth, const std::uint32_t sourceHeight,
    const std::uint32_t destinationWidth, const std::uint32_t destinationHeight,
    const wchar_t* hlslPath, const wchar_t* computeDxilPath,
    const bool compute, const int trials, const int repeats, std::string& gpuName) {
    if (input.size() != static_cast<size_t>(sourceWidth) * sourceHeight ||
        sourceWidth == 0 || sourceHeight == 0 || destinationWidth == 0 ||
        destinationHeight == 0 || trials < 1 || repeats < 1)
        throw std::invalid_argument("invalid D3D12 filter dimensions or iteration counts");

    auto context = CreateDeviceContext();
    gpuName = context.name;
    D3D12_FEATURE_DATA_SHADER_MODEL model{};
    // The local Windows SDK can predate the 6.10 enum even though the installed
    // Agility runtime and DXC support it. Shader model values encode 6.10 as 0x6A.
    constexpr auto shaderModel610 = static_cast<D3D_SHADER_MODEL>(0x6A);
    model.HighestShaderModel = shaderModel610;
    const HRESULT modelHr = context.device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,
        &model, sizeof(model));
    if (compute && (FAILED(modelHr) || model.HighestShaderModel < shaderModel610))
        throw std::runtime_error("D3D12 SM 6.10 is not supported by this adapter/runtime");
    auto source = UploadSource(context, input, sourceWidth, sourceHeight);
    return RunVariant(context, source.Get(), sourceWidth, sourceHeight,
        destinationWidth, destinationHeight, hlslPath, computeDxilPath,
        compute, trials, repeats);
}
