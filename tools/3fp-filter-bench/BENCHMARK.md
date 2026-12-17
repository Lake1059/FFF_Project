# 3FP Lanczos backend microbenchmark

This benchmark isolates the 3FP Balanced video's `SampleLanczos3` filter from
`FFF.Native/3FP/Render/VideoRenderer.cpp`. It compares the same 36-tap FP32
filter on the same deterministic RGBA32F input using:

- `D3D12_PS5.0_baseline`: a fullscreen pixel shader (the existing 3FP shader
  model/path shape);
- `D3D12_CS6.10_no_matrix_ops`: a compute shader using ordinary FP32 loads and
  arithmetic, compiled as `cs_6_10`;
- `CUDA_FP32`: a CUDA-core kernel using FP32 loads and arithmetic.

The HLSL reference preserves the production `SampleLanczos3` math: Lanczos-3
weights, clamped texel loads, normalized weight sum and local bilinear-footprint
clamp. It isolates that sampling operation; it does not include the rest of the
3FP picture shader (YUV conversion, color management, overlays, etc.).
The benchmark runs both 1920x1080 -> 3840x2160 and 3840x2160 -> 1920x1080.
D3D12 gets three warm-up draws/dispatches; CUDA warms up the kernel and replays
the captured three-kernel graph 30 times. Each path then gets seven timestamped
batches of three executions. It reports median batch time, time per filter
execution, effective output MPixels/s, and maximum CPU-reference error over a
distributed 32x32 sample. A sampled error over `1e-3` fails the run.

Build and run serially from PowerShell:

```powershell
cd <repo-root>\tools\3fp-filter-bench
.\build.bat
.\run.ps1
```

The build needs Visual Studio C++ tools, CUDA (`CUDA_PATH`, SM 8.9 target), DXC
with `cs_6_10` support, and Agility SDK 1.621. The SDK runtime directory defaults
to `D:\SM610_Bench\D3D12`; override it with `D3D12_AGILITY_DIR`. Raw output and
GPU state are stored under `results`.

## RTX 4060 Laptop result (2026-12-17)

Three complete serial reruns; the table uses the median of each run's seven-trial
median per-dispatch time. The full range is in `results/summary.csv`.

| Source -> destination | CUDA FP32 | D3D12 PS 5.0 baseline | D3D12 CS 6.10 (no matrix ops) |
|---|---:|---:|---:|
| 1920x1080 -> 3840x2160 | 2.683 ms | **1.976 ms** | 2.002 ms |
| 3840x2160 -> 1920x1080 | 0.831 ms | **0.781 ms** | 0.807 ms |

The pixel-shader baseline is about 1.36x faster than CUDA for the 2x upscale
and about 1.06x faster for downscale in these three-run medians. SM 6.10 compute
without matrix operations is close to the PS path and does not produce a
meaningful gain.

A separate fourth serial validation run is stored in
`results/3fp_filter_20261217_062351.txt`; it is not included in the table or
`summary.csv`. Its per-dispatch medians were 2.663 / 1.975 / 2.093 ms for upscale
and 2.357 / 0.792 / 0.796 ms for downscale (CUDA / PS / CS). This run shows
substantial run-to-run variation for CUDA downscale, so its readings should not
be mixed with the three-run medians above.

## Scope and interpretation

This is a filter-kernel comparison, not an end-to-end playback comparison. Input
upload, output readback, decode, YUV conversion, presentation and CUDA/D3D
interop are outside the timed interval. The test uses resident FP32 RGBA data;
production 3FP can use other decoder formats and performs more work in its
complete picture shader. CUDA therefore must also be measured with the real
frame-import/interop cost before considering it for the shipping renderer.
The CUDA and SM6.10 kernels are benchmark-only implementations; they are not
integrated into the 3FP playback backend.

The `cs_6_10` variant intentionally does **not** issue Wave LinAlg/cooperative
matrix operations: Lanczos sampling is a neighborhood filter, not a GEMM. These
results measure the effect of moving that same filter to a compute shader, not
the Tensor Core speedup from the separate matrix benchmark.
