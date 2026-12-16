#include "cuda_filter.h"

#include <stdexcept>
#include <string>

namespace {
void CheckCuda(const cudaError_t result, const char* operation) {
    if (result != cudaSuccess)
        throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(result));
}

__device__ __forceinline__ float DeviceSinc(float value) {
    value = fabsf(value);
    if (value < 0.00001f) return 1.0f;
    const float angle = 3.14159265359f * value;
    return __sinf(angle) / angle;
}

__device__ __forceinline__ float DeviceLanczos3Weight(float value) {
    value = fabsf(value);
    return value >= 3.0f ? 0.0f : DeviceSinc(value) * DeviceSinc(value / 3.0f);
}

__device__ __forceinline__ float4 LoadClamped(const cudaTextureObject_t source,
    int x, int y, int width, int height) {
    x = max(0, min(x, width - 1));
    y = max(0, min(y, height - 1));
    return tex2D<float4>(source, static_cast<float>(x) + 0.5f,
        static_cast<float>(y) + 0.5f);
}

__device__ __forceinline__ float4 AddWeighted(const float4 a, const float4 b,
    const float weight) {
    return make_float4(a.x + b.x * weight, a.y + b.y * weight,
        a.z + b.z * weight, a.w + b.w * weight);
}

__global__ void Lanczos3Kernel(const cudaTextureObject_t source,
    float4* __restrict__ destination, const int sourceWidth, const int sourceHeight,
    const int destinationWidth, const int destinationHeight) {
    const int outputX = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int outputY = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (outputX >= destinationWidth || outputY >= destinationHeight) return;

    const float uvX = (static_cast<float>(outputX) + 0.5f) / destinationWidth;
    const float uvY = (static_cast<float>(outputY) + 0.5f) / destinationHeight;
    const float positionX = uvX * sourceWidth - 0.5f;
    const float positionY = uvY * sourceHeight - 0.5f;
    const int originX = static_cast<int>(floorf(positionX));
    const int originY = static_cast<int>(floorf(positionY));
    const float fractionX = positionX - originX;
    const float fractionY = positionY - originY;
    float xWeights[6];
    float yWeights[6];
    #pragma unroll
    for (int i = 0; i < 6; ++i) {
        xWeights[i] = DeviceLanczos3Weight(static_cast<float>(i - 2) - fractionX);
        yWeights[i] = DeviceLanczos3Weight(static_cast<float>(i - 2) - fractionY);
    }

    float4 total = make_float4(0, 0, 0, 0);
    float weightTotal = 0.0f;
    #pragma unroll
    for (int yi = 0; yi < 6; ++yi) {
        #pragma unroll
        for (int xi = 0; xi < 6; ++xi) {
            const float weight = yWeights[yi] * xWeights[xi];
            total = AddWeighted(total, LoadClamped(source, originX + xi - 2,
                originY + yi - 2, sourceWidth, sourceHeight), weight);
            weightTotal += weight;
        }
    }
    const float inverseWeight = 1.0f / fmaxf(fabsf(weightTotal), 0.000001f);
    const float4 filtered = make_float4(total.x * inverseWeight, total.y * inverseWeight,
        total.z * inverseWeight, total.w * inverseWeight);
    const float4 a = LoadClamped(source, originX, originY, sourceWidth, sourceHeight);
    const float4 b = LoadClamped(source, originX + 1, originY, sourceWidth, sourceHeight);
    const float4 c = LoadClamped(source, originX, originY + 1, sourceWidth, sourceHeight);
    const float4 d = LoadClamped(source, originX + 1, originY + 1, sourceWidth, sourceHeight);
    const float4 low = make_float4(fminf(fminf(a.x, b.x), fminf(c.x, d.x)),
        fminf(fminf(a.y, b.y), fminf(c.y, d.y)),
        fminf(fminf(a.z, b.z), fminf(c.z, d.z)),
        fminf(fminf(a.w, b.w), fminf(c.w, d.w)));
    const float4 high = make_float4(fmaxf(fmaxf(a.x, b.x), fmaxf(c.x, d.x)),
        fmaxf(fmaxf(a.y, b.y), fmaxf(c.y, d.y)),
        fmaxf(fmaxf(a.z, b.z), fmaxf(c.z, d.z)),
        fmaxf(fmaxf(a.w, b.w), fmaxf(c.w, d.w)));
    destination[static_cast<size_t>(outputY) * destinationWidth + outputX] = make_float4(
        fminf(fmaxf(filtered.x, low.x), high.x),
        fminf(fmaxf(filtered.y, low.y), high.y),
        fminf(fmaxf(filtered.z, low.z), high.z),
        fminf(fmaxf(filtered.w, low.w), high.w));
}
}

CudaFilterResult RunCudaLanczos3(const std::vector<float4>& input,
    const std::uint32_t sourceWidth, const std::uint32_t sourceHeight,
    const std::uint32_t destinationWidth, const std::uint32_t destinationHeight,
    const int trials, const int repeats) {
    if (input.size() != static_cast<size_t>(sourceWidth) * sourceHeight ||
        destinationWidth == 0 || destinationHeight == 0 || trials < 1 || repeats < 1)
        throw std::invalid_argument("invalid CUDA filter dimensions or iteration counts");

    const size_t destinationCount = static_cast<size_t>(destinationWidth) * destinationHeight;
    const size_t destinationBytes = destinationCount * sizeof(float4);
    float4* deviceDestination = nullptr;
    cudaArray_t sourceArray = nullptr;
    cudaTextureObject_t sourceTexture = 0;
    cudaStream_t stream = nullptr;
    cudaGraph_t graph = nullptr;
    cudaGraphExec_t graphExec = nullptr;
    cudaEvent_t start = nullptr;
    cudaEvent_t stop = nullptr;
    const auto cleanup = [&] {
        if (stop) cudaEventDestroy(stop);
        if (start) cudaEventDestroy(start);
        if (graphExec) cudaGraphExecDestroy(graphExec);
        if (graph) cudaGraphDestroy(graph);
        if (stream) cudaStreamDestroy(stream);
        if (deviceDestination) cudaFree(deviceDestination);
        if (sourceTexture) cudaDestroyTextureObject(sourceTexture);
        if (sourceArray) cudaFreeArray(sourceArray);
    };
    try {
        CheckCuda(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking), "create stream");
        const auto channel = cudaCreateChannelDesc<float4>();
        CheckCuda(cudaMallocArray(&sourceArray, &channel, sourceWidth, sourceHeight),
            "allocate CUDA source array");
        CheckCuda(cudaMalloc(&deviceDestination, destinationBytes), "allocate CUDA output");
        CheckCuda(cudaMemcpy2DToArrayAsync(sourceArray, 0, 0, input.data(),
            static_cast<size_t>(sourceWidth) * sizeof(float4),
            static_cast<size_t>(sourceWidth) * sizeof(float4), sourceHeight,
            cudaMemcpyHostToDevice, stream), "upload CUDA source array");
        cudaResourceDesc resource{};
        resource.resType = cudaResourceTypeArray;
        resource.res.array.array = sourceArray;
        cudaTextureDesc texture{};
        texture.addressMode[0] = cudaAddressModeClamp;
        texture.addressMode[1] = cudaAddressModeClamp;
        texture.filterMode = cudaFilterModePoint;
        texture.readMode = cudaReadModeElementType;
        texture.normalizedCoords = 0;
        CheckCuda(cudaCreateTextureObject(&sourceTexture, &resource, &texture, nullptr),
            "create CUDA source texture");

        const dim3 block(16, 16, 1);
        const dim3 grid((destinationWidth + block.x - 1) / block.x,
            (destinationHeight + block.y - 1) / block.y, 1);
        Lanczos3Kernel<<<grid, block, 0, stream>>>(sourceTexture, deviceDestination,
            static_cast<int>(sourceWidth), static_cast<int>(sourceHeight),
            static_cast<int>(destinationWidth), static_cast<int>(destinationHeight));
        CheckCuda(cudaGetLastError(), "CUDA warmup launch");
        CheckCuda(cudaStreamSynchronize(stream), "CUDA warmup synchronize");

        CheckCuda(cudaStreamBeginCapture(stream, cudaStreamCaptureModeThreadLocal),
            "begin CUDA graph capture");
        for (int repeat = 0; repeat < repeats; ++repeat) {
            Lanczos3Kernel<<<grid, block, 0, stream>>>(sourceTexture, deviceDestination,
                static_cast<int>(sourceWidth), static_cast<int>(sourceHeight),
                static_cast<int>(destinationWidth), static_cast<int>(destinationHeight));
        }
        CheckCuda(cudaGetLastError(), "CUDA graph kernel launch");
        CheckCuda(cudaStreamEndCapture(stream, &graph), "end CUDA graph capture");
        CheckCuda(cudaGraphInstantiate(&graphExec, graph, 0), "instantiate CUDA graph");
        for (int warm = 0; warm < 30; ++warm)
            CheckCuda(cudaGraphLaunch(graphExec, stream), "CUDA graph warmup");
        CheckCuda(cudaStreamSynchronize(stream), "CUDA graph warmup synchronize");
        CheckCuda(cudaEventCreate(&start), "create start event");
        CheckCuda(cudaEventCreate(&stop), "create stop event");

        CudaFilterResult result;
        result.batchMs.resize(static_cast<size_t>(trials));
        for (int trial = 0; trial < trials; ++trial) {
            CheckCuda(cudaEventRecord(start, stream), "record start event");
            CheckCuda(cudaGraphLaunch(graphExec, stream), "launch timed CUDA graph");
            CheckCuda(cudaEventRecord(stop, stream), "record stop event");
            CheckCuda(cudaEventSynchronize(stop), "synchronize stop event");
            CheckCuda(cudaEventElapsedTime(&result.batchMs[static_cast<size_t>(trial)], start, stop),
                "read CUDA event time");
        }
        result.output.resize(destinationCount);
        CheckCuda(cudaMemcpyAsync(result.output.data(), deviceDestination, destinationBytes,
            cudaMemcpyDeviceToHost, stream), "read CUDA output");
        CheckCuda(cudaStreamSynchronize(stream), "readback CUDA synchronize");
        cleanup();
        return result;
    } catch (...) {
        cleanup();
        throw;
    }
}
