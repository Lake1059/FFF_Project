#include "cuda_filter.h"
#include "d3d12_filter.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

// Agility SDK 1.621 supplies SM 6.10, newer than this machine's inbox runtime.
extern "C" {
__declspec(dllexport) extern const unsigned int D3D12SDKVersion = 621;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}

namespace {
constexpr int kTrials = 7;
constexpr int kRepeats = 3;

float Sinc(float value) {
    value = std::abs(value);
    if (value < 0.00001f) return 1.0f;
    const float angle = 3.14159265359f * value;
    return std::sin(angle) / angle;
}

float Lanczos3Weight(float value) {
    value = std::abs(value);
    return value >= 3.0f ? 0.0f : Sinc(value) * Sinc(value / 3.0f);
}

float4 LoadClamped(const std::vector<float4>& source, const int x, const int y,
    const int width, const int height) {
    const int cx = std::clamp(x, 0, width - 1);
    const int cy = std::clamp(y, 0, height - 1);
    return source[static_cast<size_t>(cy) * width + cx];
}

float4 CpuFilterPixel(const std::vector<float4>& source, const int sourceWidth,
    const int sourceHeight, const int destinationWidth, const int destinationHeight,
    const int outputX, const int outputY) {
    const float uvX = (static_cast<float>(outputX) + 0.5f) / destinationWidth;
    const float uvY = (static_cast<float>(outputY) + 0.5f) / destinationHeight;
    const float positionX = uvX * sourceWidth - 0.5f;
    const float positionY = uvY * sourceHeight - 0.5f;
    const int originX = static_cast<int>(std::floor(positionX));
    const int originY = static_cast<int>(std::floor(positionY));
    const float fractionX = positionX - originX;
    const float fractionY = positionY - originY;
    float4 total = make_float4(0, 0, 0, 0);
    float weightTotal = 0.0f;
    for (int y = -2; y <= 3; ++y) {
        const float wy = Lanczos3Weight(static_cast<float>(y) - fractionY);
        for (int x = -2; x <= 3; ++x) {
            const float weight = wy * Lanczos3Weight(static_cast<float>(x) - fractionX);
            const auto sample = LoadClamped(source, originX + x, originY + y,
                sourceWidth, sourceHeight);
            total.x += sample.x * weight;
            total.y += sample.y * weight;
            total.z += sample.z * weight;
            total.w += sample.w * weight;
            weightTotal += weight;
        }
    }
    const float inverseWeight = 1.0f / std::max(std::abs(weightTotal), 0.000001f);
    const float4 filtered = make_float4(total.x * inverseWeight, total.y * inverseWeight,
        total.z * inverseWeight, total.w * inverseWeight);
    const auto a = LoadClamped(source, originX, originY, sourceWidth, sourceHeight);
    const auto b = LoadClamped(source, originX + 1, originY, sourceWidth, sourceHeight);
    const auto c = LoadClamped(source, originX, originY + 1, sourceWidth, sourceHeight);
    const auto d = LoadClamped(source, originX + 1, originY + 1, sourceWidth, sourceHeight);
    const float4 low = make_float4(std::min({a.x, b.x, c.x, d.x}),
        std::min({a.y, b.y, c.y, d.y}), std::min({a.z, b.z, c.z, d.z}),
        std::min({a.w, b.w, c.w, d.w}));
    const float4 high = make_float4(std::max({a.x, b.x, c.x, d.x}),
        std::max({a.y, b.y, c.y, d.y}), std::max({a.z, b.z, c.z, d.z}),
        std::max({a.w, b.w, c.w, d.w}));
    return make_float4(std::clamp(filtered.x, low.x, high.x),
        std::clamp(filtered.y, low.y, high.y), std::clamp(filtered.z, low.z, high.z),
        std::clamp(filtered.w, low.w, high.w));
}

float MaxSampledError(const std::vector<float4>& source, const std::vector<float4>& output,
    const int sourceWidth, const int sourceHeight,
    const int destinationWidth, const int destinationHeight) {
    float maximum = 0.0f;
    for (int ry = 0; ry < 32; ++ry) {
        const int y = ry * (destinationHeight - 1) / 31;
        for (int rx = 0; rx < 32; ++rx) {
            const int x = rx * (destinationWidth - 1) / 31;
            const auto expected = CpuFilterPixel(source, sourceWidth, sourceHeight,
                destinationWidth, destinationHeight, x, y);
            const auto actual = output[static_cast<size_t>(y) * destinationWidth + x];
            maximum = std::max(maximum, std::abs(actual.x - expected.x));
            maximum = std::max(maximum, std::abs(actual.y - expected.y));
            maximum = std::max(maximum, std::abs(actual.z - expected.z));
            maximum = std::max(maximum, std::abs(actual.w - expected.w));
        }
    }
    return maximum;
}

std::vector<float4> MakeInput(const int width, const int height) {
    std::vector<float4> input(static_cast<size_t>(width) * height);
    std::mt19937 generator(0x3F2026u);
    std::uniform_real_distribution<float> distribution(0.0f, 1.0f);
    for (auto& pixel : input)
        pixel = make_float4(distribution(generator), distribution(generator),
            distribution(generator), 1.0f);
    return input;
}

template<typename T>
double Median(std::vector<T> values) {
    std::sort(values.begin(), values.end());
    return static_cast<double>(values[values.size() / 2]);
}

void PrintResult(const char* backend, const std::vector<double>& batchMs,
    const std::vector<float4>& input, const std::vector<float4>& output,
    const int sourceWidth, const int sourceHeight,
    const int destinationWidth, const int destinationHeight) {
    const double medianBatchMs = Median(batchMs);
    const double averageMs = medianBatchMs / kRepeats;
    const double outputMPixelsPerSecond =
        (static_cast<double>(destinationWidth) * destinationHeight) / (averageMs * 1000.0);
    const float maxError = MaxSampledError(input, output, sourceWidth, sourceHeight,
        destinationWidth, destinationHeight);
    std::printf("[3fp-filter] backend=%s src=%dx%d dst=%dx%d trials=%d repeats=%d "
        "median_batch_ms=%.6f avg_ms=%.6f output_Mpixel_s=%.2f "
        "max_abs_error_sampled_32x32=%.8g\n",
        backend, sourceWidth, sourceHeight, destinationWidth, destinationHeight,
        kTrials, kRepeats, medianBatchMs, averageMs, outputMPixelsPerSecond, maxError);
    if (maxError > 0.001f) throw std::runtime_error("sampled output differs from CPU reference");
}

void RunCase(const int sourceWidth, const int sourceHeight,
    const int destinationWidth, const int destinationHeight,
    const wchar_t* hlslPath, const wchar_t* computeDxilPath) {
    const auto input = MakeInput(sourceWidth, sourceHeight);
    auto cuda = RunCudaLanczos3(input, sourceWidth, sourceHeight,
        destinationWidth, destinationHeight, kTrials, kRepeats);
    std::vector<double> cudaBatch(cuda.batchMs.begin(), cuda.batchMs.end());
    PrintResult("CUDA_FP32", cudaBatch, input, cuda.output,
        sourceWidth, sourceHeight, destinationWidth, destinationHeight);

    std::string gpuName;
    auto baseline = RunD3D12Lanczos3(input, sourceWidth, sourceHeight,
        destinationWidth, destinationHeight, hlslPath, computeDxilPath,
        false, kTrials, kRepeats, gpuName);
    std::printf("[3fp-filter] gpu=%s\n", gpuName.c_str());
    PrintResult("D3D12_PS5.0_baseline", baseline.batchMs, input, baseline.output,
        sourceWidth, sourceHeight, destinationWidth, destinationHeight);

    auto sm610 = RunD3D12Lanczos3(input, sourceWidth, sourceHeight,
        destinationWidth, destinationHeight, hlslPath, computeDxilPath,
        true, kTrials, kRepeats, gpuName);
    PrintResult("D3D12_CS6.10_no_matrix_ops", sm610.batchMs, input, sm610.output,
        sourceWidth, sourceHeight, destinationWidth, destinationHeight);
}
}

int wmain(const int argc, wchar_t** argv) {
    try {
        if (argc != 3) {
            fwprintf(stderr, L"usage: 3fp_filter_bench.exe <lanczos_filter.hlsl> <lanczos_compute.dxil>\n");
            return 2;
        }
        int device = 0;
        cudaDeviceProp properties{};
        cudaGetDevice(&device);
        cudaGetDeviceProperties(&properties, device);
        std::printf("CUDA GPU: %s, compute capability %d.%d\n", properties.name,
            properties.major, properties.minor);
        std::printf("filter=3FP Balanced SampleLanczos3 (36 taps + local-footprint clamp)\n");
        RunCase(1920, 1080, 3840, 2160, argv[1], argv[2]);
        RunCase(3840, 2160, 1920, 1080, argv[1], argv[2]);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "ERROR: %s\n", error.what());
        return 1;
    }
}
