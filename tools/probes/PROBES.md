# Probes (developer verification tools)

Standalone console probes used while building and verifying the 3FP kernel.
They are **not built by CI**; each is a single translation unit that talks to the
kernel through `FFF.Player.Api.h` only. The snapshot/API versions they pin
(`configuration.version = 20`, `snapshot.version = FFF3FP_SNAPSHOT_VERSION`) match the current
kernel.

| Probe | Purpose |
|---|---|
| `verify_image_mode` | Open one file, dump decode mode / snapshot / pixel comparison (`--config k=v`, `--compare`, `--pixel-rect`, …). |
| `still_hw_probe` | Paired CPU/GPU measurements of "open one still image", with first-frame presentation timing. |
| `present_pacing_probe` | Presentation pacing per frame (present→screen interval, halves, backlog, GPU timing when the backend exposes it). Fixes the Open lifecycle: waits for Ready/Playing before Play/Seek. |
| `sidedata_ring_probe` | Side-data ring (kind 3) and `--aux-metadata` (dolby/metadata forwarding) checks. |
| `ct_inject_pixel_probe` | Colour-transform (kind 3) injection with band/pixel dumps (BMP export, sRGB transfer). |
| `aux_compose_probe` | Zero-copy EL (auxiliary layer) compose path: decode-surface import → P010 plane views → packed shader compose. |
| `avif_probe_test` | Minimal parser-level tests for `AvifItemProbe`'s `iloc` handling (layered/grid AVIF fixtures). |
| `bake_cost_probe` | Cost of one `analyzeFrame` call on the pump thread (timeline/measurement bakes). |
| `p7_early_probe` | Dual-layer (P7) real-host timing probe. |

Build (MSVC x64; run from a VS developer prompt). The API headers resolve with
the `FFF.Native` directory on the include path:

```
cl /nologo /EHsc /std:c++20 /I FFF.Native tools\probes\present_pacing_probe.cpp
```

`avif_probe_test` additionally needs the FFmpeg headers on the include path
(`/I third_party\ffmpeg\include`). Run the produced exe next to the built
`FFF.Native.dll` (and the FFmpeg DLLs).
