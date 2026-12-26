# 第三方组件、许可与来源声明 / Third-Party Notices

适用范围：`FFF.Player`（3FP）、`FFF.Native.dll`、随包运行库与 AI 字幕扩展包。
本文件是**事实与分发边界清单**，不是法律意见；许可条款以各组件原文为准。
最后核对：2026-12-22。

文件位置：仓库内 `LICENSE.txt` 位于根目录，`NOTICE`、`LICENSING.md`、`THIRD-PARTY-NOTICES.md`、`ASSETS.md` 位于 `licenses/`。散装发布包会把后四者复制到包根，并保留 `licenses/` 子树；下文对这些文件的引用在仓库与发布包两种布局中均按同名文件解析。

## 0. 本仓自身

| 项 | 声明 |
|---|---|
| 项目 | FFF Project / 3FP |
| 版权人 | Copyright (c) 2026 1059 Studio |
| 许可 | MIT，全文见根目录 `LICENSE.txt` |
| 文件级标识 | 新增第一方源码建议使用 `SPDX-FileCopyrightText: 2026 1059 Studio` + `SPDX-License-Identifier: MIT`；历史文件不批量改写，避免制造无意义 diff |
| Windows 版本资源 | `FFF.Native.rc` 的 `LegalCopyright` 与 `LICENSE.txt` 一致 |
| 归属声明 | `licenses/NOTICE`（发布包根目录同名）；第三方清单为本文件；文件级许可说明见 `licenses/LICENSING.md`；许可原文在 `licenses/` |
| 美术资产 | 本仓界面背景、按钮图标与应用图标为 1059 Studio 自绘；来源清单见 `licenses/ASSETS.md`（发布包根目录同名） |

`third_party/` 下的上游代码、头文件、静态库和运行时**不适用**本仓 MIT；它们保留各自版权与许可，只按各自条款使用。

## 1. 分发形态与 FFmpeg 边界

- **3FP 本体包**：`FFF.Player.exe`、`FFF.Native.dll`、`libraw.dll`、本仓第一方代码、libass 字幕栈与 .NET 运行依赖。**本体不内嵌、不随包 FFmpeg**；FFmpeg 是用户自备或另行分发的**外部/独立运行时**。
- **完整运行时包（可选）**：仅在显式使用 `发布3FP.ps1 -IncludeExternalRuntime` 时，才会检查并复制 `avcodec-*` / `avformat-*` / `avutil-*` / `avfilter-*` / `swresample-*` / `swscale-*` 六个 DLL；该模式是“外部运行时打包”，不是 3FP 本体的一部分。
- 默认 `发布3FP.ps1` 生成本体包，并在暂存目录校验 FFmpeg 的 `av*.dll` 和 `sw*.dll`；不得把开发输出目录 `bin` 直接当发布包分发。
- 单文件形态（`tools/发布3FP单文件.ps1`）按项目分发策略只产出 `FFF.Player.exe`。AI 字幕扩展包所需的许可文本随资源内嵌。程序“关于”页提供本仓主页链接（<https://github.com/Lake1059/FFF_Project>），许可入口以仓库主页与 `licenses/LICENSING.md` 为准。散装本体包仍按上一款保留上述文件。
- 开发用 FFmpeg DLL 位于 `third_party/ffmpeg/bin/x64/`。完整运行时包以实际 DLL 的构建选项为准，发布脚本会检查 `--enable-nonfree`。`third_party/ffmpeg/` 有 `COPYING.LGPLv2.1`、`COPYING.LGPLv3`；GPLv2/GPLv3 原文已补到 `licenses/GPL-2.0-only.txt`、`licenses/GPL-3.0-only.txt`（完整运行时包适用）。
- 因此：**本体包不得出现 FFmpeg DLL**；若另行分发完整运行时包，必须补齐对应 GPL/LGPL 文本、源码获取方式，并按 `--enable-nonfree` 构建的实际条件处理。`FFF_ALLOW_NONFREE=1` 只能作为显式承担后果的放行，不是正常公开 Release 开关。
- FFmpeg 许可说明：<https://ffmpeg.org/legal.html>。

## 2. libass 字幕栈（vcpkg 传递依赖，随完整包 12 个 DLL）

证据源：`third_party/vcpkg_installed/x64-windows/share/<port>/vcpkg.spdx.json` 的 `licenseConcluded` 与 `copyright` 文件。

| port | 许可 | 随包件 |
|---|---|---|
| libass | ISC | `ass-9.dll` |
| libbluray | LGPL-2.1-or-later | `bluray-3.dll` |
| libudfread | LGPL-2.1-or-later | `udfread-3.dll` |
| libiconv | LGPL（其 `COPYING.LIB` 自述） | `iconv-2.dll`、`charset-1.dll` |
| fribidi | LGPL-2.1-or-later | `fribidi-0.dll` |
| freetype | FTL OR GPL-2.0-or-later | `freetype.dll` |
| harfbuzz | MIT-Modern-Variant | `harfbuzz.dll` |
| brotli | MIT | `brotlicommon.dll`、`brotlidec.dll` |
| bzip2 | bzip2-1.0.6 | `bz2.dll` |
| libpng | libpng-2.0 | `libpng16.dll` |
| zlib | Zlib | `z.dll` |
| libxml2 | MIT | `libxml2.dll` |

LGPL 组件如随完整包分发，应保留许可文本，并提供对应源码/可重新链接的获取方式。**已补齐**：`licenses/LGPL-2.1-only.txt`、`licenses/LGPL-CREDITS.md` 与 `licenses/LIBASS-SOURCE-OFFER.md`；后者列明上游源码、动态 DLL 替换方式和三年书面提供承诺，前者保留 libbluray/libudfread/libiconv/fribidi 的版权归属。vcpkg 的 `libbluray`、`libudfread`、`libiconv`、`libxml2` 共享目录 `copyright` 在本机为 0 字节，本仓已用上游 `COPYING` / `Copyright` 回退文本补齐到 `licenses/vcpkg-*.txt`，发布脚本按回退件收集，避免 0 字节缺件。

## 2.2 JPEG XL 截图编码器（静态链入 FFF.Native.dll）

`FFF.Native.dll` 静态链接 `third_party\libjxl` 中只含编码路径的静态库（由 `tools\准备Libjxl.ps1` 从 libjxl v0.11.2 构建：`BUILD_SHARED_LIBS=OFF`、`JPEGXL_ENABLE_SKCMS=ON`、内置 highway、剔除 brotli 盒压缩路径，关闭 decoder boxes/transcode_jpeg/tools 等）。发布包不再包含 `jxl.dll`、`jxl_cms.dll`、`jxl_threads.dll`、`hwy.dll`、`brotlienc.dll`、`lcms2-2.dll`：

| 组件 | 许可 | 链接方式 |
|---|---|---|
| libjxl 0.11.2 | BSD-3-Clause | 静态（`jxl.lib`、`jxl_cms.lib`） |
| skcms | BSD-3-Clause | 静态编入 `jxl_cms.lib`（替代 lcms2） |
| highway | Apache-2.0 OR BSD-3-Clause（上游随包版权文本含两份许可） | 静态（`hwy.lib`） |

libjxl 的 brotli 盒压缩路径不启用，`FFF.Native.dll` 不再静态链接 brotli 编码器（`brotlienc.lib`/`brotlicommon.lib`）；libass 仍需动态 `brotlidec.dll`/`brotlicommon.dll`（见 2.1 前表），其许可原文仍在包内。

对应原文保存在 `licenses/vcpkg-libjxl.txt`、`licenses/vcpkg-highway.txt`、`licenses/vcpkg-brotli.txt`、`licenses/skcms-LICENSE.txt`；许可原文随包分发。`tools\Resolve-NativeDependencies.ps1` 在缺少 `third_party\libjxl` 时调用 `tools\准备Libjxl.ps1` 重新构建。

## 2.1 LibRaw（libraw.dll，动态链接）

| 项 | 记录 |
|---|---|
| 组件/版本 | LibRaw 0.22.3 |
| 许可 | LGPL-2.1-only 或 CDDL-1.0（双许可，任选其一） |
| 分发方式 | 动态链接 `libraw.dll`；`FFF.Native` 通过导入库 `libraw.lib` + delay-load 使用，不与第一方代码静态合并 |
| 版权 | Copyright (C) 2008-2025 LibRaw LLC；`COPYRIGHT` 另列 dcraw、DCB/FBDD（BSD-3-Clause）、X3F（BSD-style）、Adobe DNG SDK（MIT）等内置代码 |
| 源码 | <https://www.libraw.org/data/LibRaw-0.22.3.zip>；SHA-256 `114CA5CF9F774114CB99CE7ACBB521AF5F6895E76372098EA4BEF5741BD089AC`（`tools/准备LibRaw.ps1` 固定） |
| 许可原文 | `licenses/libraw-LICENSE.LGPL.txt`、`licenses/libraw-LICENSE.CDDL.txt`、`licenses/libraw-COPYRIGHT.txt` |

LibRaw 以 DLL 形式独立分发，用户可用同版本或兼容构建替换；源码归档地址与哈希由 `tools/准备LibRaw.ps1` 固定，发布包保留上述三份原文。

## 3. 静态链进 FFF.Native.dll 的 libiamf 一族

`FFF.Native.vcxproj` 的 `HaveLibiamf` 分支链入 `iamf.lib; oar.lib; obr_capi.lib; obr.lib; pffft.lib; FLAC.lib; opus.lib` + 59 个 `absl_*.lib`。

| 组件 | 许可/状态 | 原文位置 |
|---|---|---|
| libiamf | BSD-3-Clause Clear（AOM，2022） | `licenses/libiamf-LICENSE.txt`、`licenses/libiamf-PATENTS.txt` |
| OAR | BSD-3-Clause Clear（AOM，2022） | `licenses/oar-LICENSE.txt`、`licenses/oar-LICENSE-main-branch.txt` |
| OBR | 作为 OAR 仓子目录，按 OAR 的 BSD-3-Clause Clear（AOM，2022）分发；上游无独立 LICENSE | `licenses/OBR-NOTICE.txt`（说明）+ `licenses/OBR-LICENSE.txt`（OAR 许可副本） |
| FLAC | BSD-3-Clause（Xiph）；免版税公开授权 | `licenses/FLAC-BSD-3-Clause.txt` |
| opus | BSD-3-Clause（Xiph）；免版税公开授权；含专利许可说明 | `licenses/opus-BSD-3-Clause.txt` |
| pffft | FFTPACK/UCAR 条款（Julien Pommier 2013 + Hayati Ayguen 2020 修改） | `licenses/pffft-license-header.txt` |
| abseil-cpp（59 件） | Apache-2.0 | `licenses/abseil-cpp-LICENSE` |
| fdk-aac | 未链接。2026-11-30 起 `FFF.Native.vcxproj` 删除 `fdk-aac.lib`，AAC-in-IAMF 由本仓 `FdkAacStub.cpp` 拒绝；成品 `FFF.Native.dll` 对 fdk 符号零引用 | `licenses/fdk-aac-NOTICE.txt`（说明，不是许可文本） |

`iamf.lib` 的 AAC 适配对象仍存在，但不再拉入 fdk-aac 实现；公开本体不支持 AAC-in-IAMF，Opus/FLAC/PCM IAMF 不受影响。若未来重新引入 AAC，必须先取得并随包附上上游许可原文，重新评估分发条件。

## 4. LakeUI

- 3FP 和 3FR 通过项目引用使用同级仓库 `../LakeUI` 中的 LakeUI 源码。3FR 另通过 NuGet 引用 `LakeUI.Notifications`。
- 上游 `LICENSE.txt` 为 **GPL-3.0-only**，README 说明公开产品使用需取得许可。
- 项目权利人已确认**已取得上游商业授权**，覆盖 `FFF.Player`、`FFF.Recorder`、`LakeUI.Notifications` 与当前分发方式；授权凭证由权利人另行归档，不随公开仓库发布。记录见 `licenses/LakeUI-COMMERCIAL-AUTHORIZATION-NOTICE.md`。
- 许可原文：`licenses/LakeUI-GPL-3.0.txt`（由发布脚本从 `third_party/LakeUI/LICENSE.txt` 收集）；商业授权记录用于说明实际分发依据，不替代授权合同。

## 4.1 NVIDIA 驱动级视频扩展

3FP 的 RTX VSR / TrueHDR 路径只通过公开的 D3D11/D3D12 COM 接口调用驱动私有流扩展，
不包含或链接 NVIDIA SDK、NVAPI、NGX、NVENC/NVDEC 代码，也不复制公开播放器项目的源码。
GUID、结构布局与调用参数是互操作所需的接口事实；商标仅作描述性使用。
完整边界见 `licenses/NVIDIA-EXTENSIONS-NOTICE.md`。

## 5. NuGet 直接引用与传递依赖

| 包 | 许可 |
|---|---|
| `Svg 3.4.8` | MS-PL |
| `Vortice.Mathematics 2.1.0` | MIT |
| `Vortice.Direct2D1 / Direct3D11 / DirectComposition / DirectX / DXGI 3.8.3` | MIT ×5 |
| `ExCSS 4.2.3`（Svg 传递依赖） | MIT |
| `SharpGen.Runtime 2.4.2-beta`、`SharpGen.Runtime.COM 2.4.2-beta`（Vortice 传递依赖） | MIT ×2 |

NuGet 包的完整许可文本按其 `.nuspec`/包内 LICENSE 保留；汇总与许可全文见 `licenses/NUGET-NOTICES.md`、`licenses/MS-PL.txt`、`licenses/MIT.txt`，发布包随附。

## 6. AI 字幕（宿主内建 + 运行期第三方包）

AI 字幕的宿主侧集成代码（控制器、菜单、设置页、worker 启动与状态机）是第一方代码，按本仓 MIT 随本体分发；第三方模型与运行时由 `FFF.Player` 的下载器按用户选择从公开官方源组装，不随本体 exe 固定分发。组件与许可见 `FFF.Player/AI字幕/Worker/AI字幕包声明.txt`，许可原文在 `licenses/ai/`。这组许可均为宽松许可，允许嵌入/复制/再分发，但必须保留版权、许可、NOTICE 与来源说明。

| 组件 | 许可 | 来源 |
|---|---|---|
| Qwen3-ASR-0.6B（GGUF Q8_0 / ONNX int8） | Apache-2.0 | `https://huggingface.co/ggml-org/Qwen3-ASR-0.6B-GGUF`；`https://huggingface.co/csukuangfj2/sherpa-onnx-qwen3-asr-0.6B-int8-2026-03-25` |
| llama.cpp | MIT | `https://github.com/ggml-org/llama.cpp` |
| sherpa-onnx | Apache-2.0 | `https://github.com/k2-fsa/sherpa-onnx` |
| OpenVINO | Apache-2.0 | `https://github.com/openvinotoolkit/openvino` |
| Python 3.12 embeddable | PSF-2.0 | `https://www.python.org/` |
| NumPy | BSD-3-Clause | `https://numpy.org/` |
| ONNX Runtime | MIT | `https://github.com/microsoft/onnxruntime` |
| openvino_telemetry | Apache-2.0 | OpenVINO 包内组件 |

- 宽松许可不等于免通知：MIT/BSD/PSF/Apache 均要求保留版权、许可和 NOTICE（如有）。下载器**已实现**把 `AI字幕包声明.txt`、包根 `LICENSE.txt`（3FP 自有 worker/适配代码 MIT）与 `licenses/ai/` 随包复制，manifest 写入 `notice`/`license`；缺声明、许可目录或许可全文时下载器返回“安装不完整”。
- 模型权重与代码许可分开：Qwen3-ASR 代码/权重按模型卡 Apache-2.0 记录；若目标模型卡另有条款，以模型卡原文为准，不能仅用本表替代。AI 包内 `licenses/ai/NOTICE.txt` 已列来源与版权。
- OpenVINO 遥测：`openvino_telemetry` 存在匿名使用统计；`Ai字幕管道.vb` 已在 worker 启动前**仅在 consent 文件不存在时写入 `0`（拒绝）**，尊重用户已有的 `1`（同意）选择；写入失败时静默，不阻断字幕。
- AI 生成字幕的界面标识与本地处理声明见设置页提示与 `FFF.Player/AI字幕/Worker/AI字幕包声明.txt`；AI 生成内容标识按《人工智能生成合成内容标识办法》按场景评估。

## 7. 许可文本目录与发布门禁

- `licenses/`：本仓第一方收集的第三方许可原文（abseil、libiamf、OAR/OBR、pffft、FLAC、opus、LibRaw 双许可、GPLv2/GPLv3、LGPL-2.1、LGPL 版权归属、LakeUI GPL-3.0、vcpkg 回退文本（含 JPEG XL 静态库组件许可）、NuGet 汇总等）。
- `licenses/ai/`：AI 扩展包用的 Apache-2.0、MIT、BSD-3-Clause、PSF-2.0 与 AI NOTICE。
- `tools/发布3FP.ps1` **已实现**在打包时收集 `ASSETS.md`、`NOTICE`、本文件、`LICENSING.md`、`licenses/`（含 `LIBASS-SOURCE-OFFER.md`、`NUGET-NOTICES.md`、`LakeUI-COMMERCIAL-AUTHORIZATION-NOTICE.md`、`libraw-*`）与 vcpkg/LakeUI 文本；缺件默认中止，`FFF_ALLOW_MISSING_LICENSES=1` 只能显式放行。
- 默认 `发布3FP.ps1` 生成本体包。`-IncludeExternalRuntime` 检查并复制 FFmpeg 运行库，生成完整运行时包。
