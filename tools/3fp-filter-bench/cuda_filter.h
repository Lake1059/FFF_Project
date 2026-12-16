#pragma once

#include <cuda_runtime.h>

#include <cstdint>
#include <vector>

struct CudaFilterResult {
    std::vector<float4> output;
    std::vector<float> batchMs;
};

CudaFilterResult RunCudaLanczos3(const std::vector<float4>& input,
    std::uint32_t sourceWidth, std::uint32_t sourceHeight,
    std::uint32_t destinationWidth, std::uint32_t destinationHeight,
    int trials, int repeats);
