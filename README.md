## FFF Project

3F 项目 或称 1059 的 3F 帝国，是以 FFmpeg 的 Shared 库制作的软件系列。始祖项目是 [FFmpegFreeUI](https://github.com/Lake1059/FFmpegFreeUI)（3FUI）但由于该产品直接使用 FFmpeg 的最终形态而不包含在本项目内。FFF Project 最大的特色是允许用户自己更换核心，就像 3FUI 一样，这样无需对交互软件进行更改即可享受到最新 FFmpeg 的改进。

要使用本项目中的任何产品，你需要下载 [Shared FFmpeg](https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-gpl-shared.zip) 而不是完全独立的三 EXE 版本，因为这些产品实际上需要的是 `avcodec` 等那一堆 dll 而不是 ffmpeg 的 exe，并与产品程序放在同目录，当然更推荐加入环境变量。如果有实力的话也可以自己单独编译那些 dll，在 `tools` 目录已经有全自动构建脚本，需要环境变量中的 C++ 编译工具，另外这些 dll 必须配套不得混用，擅自混用导致的任何后果均自行承担。

编译 `FFF.Native` 还需要 `tools` 里的准备脚本把外部依赖落到被 `.gitignore` 排除的 `third_party`：`准备FFmpeg.ps1`、`准备Libass.ps1`，`准备LibRaw.ps1` 和 IAMF 空间音频用的 `准备Libiamf.ps1`（它构建并暂存 `iamf.lib`/`oar.lib` 与头文件；这两个库必须按动态 CRT `/MD` 构建，否则链接时报 `__imp_realloc` 等未解析符号）。FFmpeg 的头文件、导入库和 DLL 分别位于 `third_party/ffmpeg/include`、`third_party/ffmpeg/lib/x64` 与 `third_party/ffmpeg/bin/x64`。没有跑过 `准备Libiamf.ps1` 时，`FFF.Native.vcxproj` 会因为找不到 `iamf.lib` 而链接失败。

这些产品的收费政策均和 3FUI 一样：所有生产力功能免费 + 个性化功能收费，无验证无广告。每个产品都需要单独购买，解锁授权不互通，与 3FUI 也不互通，而且价格不低，毕竟咱不能真做慈善来了。


> [!TIP]
> 本项目中的产品均采用不含运行时的单文件发布<br>需要自行安装 .NET 10 运行库

> 所有 AI 禁止更改此文件！此 README 必须人工维护！

## FFF.Recorder / 3FR

3FR 是一款简单明确的单源录屏软件，它不对标市面上任何产品，而是一条全新的赛道：3FR 将常规录屏软件的简单快速和近似 OBS 的专业控制进行了融合，可谓是又简单又专业。

- 最低系统要求 Windows 10 1803，推荐 Windows 10 2004+
- 只使用 WGC 进行窗口捕获 + 显示器捕获，反作弊安全
- 收录 AV1/HEVC/AVC 的软件编码器和红绿蓝三家硬件编码器
- 自由使用 CRF/CQ/QP/自定义参数 来进行质量控制
- 支持 CFR/VFR 自由切换
- 支持 420/422/444 采样，支持 8bit/10bit
- 支持 HDR PQ，可调节 SDR 亮度和 HDR 最大亮度
- 音频收录 AAC/NMR/FDK，无损支持 WAV 24bit/32bit 和 FLAC
- MKV 直出，无混流合成步骤，被中断仍可正常播放

## FFF.Player / 3FP

3FP 是一款独特路线的本地视频播放器，也支持单独的音频和图片。自主 D3D11 渲染引擎，由 avcodec 等 dll 解码后直接送到自己的渲染逻辑中，没有任何第三方插手，全 GPU 渲染链路 + 真实高亮 HDR 支持，占用极低，功能极简，可完全取代普通人的日常本地播放需求。

私有协议：3FP 作为 3FUI 的全新可视化剪辑区间交互软件，当 3FP 切换至剪辑区间模式时键盘方向键变为帧级精确操作以及提供帧级时间戳显示，可一键送入 3FUI 的参数面板。

- 过老的 Win10 版本不兼容，至少 Windows 10 22H2
- 界面类 PotPlayer 设计，更易于上手，但功能有较大差别
- 共享式打开文件，不占用文件，播放中仍可移动和重命名
- 理论上支持 ffmpeg 的全部编码，工程上需要逐步适配
- 宿主当前不提供 http/https/rtsp/rtmp 等网络地址输入框，仅通过本地文件打开
- 自研 HLS/DASH 源已入库、尚未接入生产路径；生产解复用走 FFmpeg 原生链路
- scRGB FP16 超高精度输出 + 全球顶级色彩精准 + 可选 DX12 引擎
- WASAPI 音频输出，支持独占模式、源码直通、响度标准化
- SRT / ASS / SSA / SUP 字幕 + MKA 外挂音轨
- LRC 滚动歌词 + 音乐封面 + 毛玻璃背景
- 支持哔哩哔哩规范的弹幕
- 三挡 HDR 模式，适配不同的屏幕和场景
  - 映射 SDR：映射到 SDR 色域，适合普通屏幕观看
  - 原始 HDR 灰：仍是 SDR 所以呈现发灰，特殊需求
  - 真实 HDR 高亮：按源 HDR 规格映射到实际亮度范围，需要 HDR 屏幕
- HDR 10 / 10+ / HLG / Vivid / DoVi -> 10+
- 呈现策略自动优先使用 NVIDIA 驱动确认的 G-SYNC/G-SYNC Compatible，其次使用 Windows 已明确开启的通用 VRR，证据不足时回退垂直同步
- RAW 图像支持
- 蓝牙延迟补偿
- AI 字幕 + 自动中文翻译
