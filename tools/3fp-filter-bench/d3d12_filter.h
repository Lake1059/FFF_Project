#pragma once

#include <cuda_runtime.h>

#include <cstdint>
#include <string>
#include <vector>

struct D3D12FilterResult {
    std::vector<float4> output;
    std::vector<double> batchMs;
};

D3D12FilterResult RunD3D12Lanczos3(const std::vector<float4>& input,
    std::uint32_t sourceWidth, std::uint32_t sourceHeight,
    std::uint32_t destinationWidth, std::uint32_t destinationHeight,
    const wchar_t* hlslPath, const wchar_t* computeDxilPath,
    bool compute, int trials, int repeats, std::string& gpuName);
