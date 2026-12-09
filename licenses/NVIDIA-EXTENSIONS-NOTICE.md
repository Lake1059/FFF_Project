# NVIDIA 驱动级视频扩展说明

本仓的 `FFF.Native/3FP/Render/NvidiaVideoExtensions.*` 与
`FFF.Native/3FP/Render/D3D12/NvidiaD3D12VideoBridge.*` 只做一件事：
通过 Windows 公开的 D3D11/D3D12 COM 接口，调用显卡驱动已经实现的
RTX Video Super Resolution（VSR）与 RTX Video HDR（TrueHDR）流扩展。

## 边界

- 本仓不包含、不链接 NVIDIA SDK、NVAPI、NGX、NVENC/NVDEC 头文件或静态/动态库。
- 不包含 NVIDIA 的算法实现、模型、着色器或示例源码；VSR/TrueHDR 的实际处理发生在驱动内部。
- 代码中的 GUID、版本号、方法号和 12 字节载荷布局属于互操作所需的接口事实，
  在 Chromium、mpv、VLC、Kodi、MPC Video Renderer 等公开实现中一致出现；
  本仓按这些事实独立实现调用，不复制上述项目的源码。
- 仅使用 `d3d11.lib`、`d3d12.lib`、`dxgi.lib` 等 Windows SDK 导入库。

## 商标

NVIDIA、RTX、G-SYNC 等名称与标识归 NVIDIA Corporation 或其关联方所有。
本仓只在兼容性说明、诊断信息和归属声明中作描述性使用，不表示 NVIDIA 认可、
认证或赞助本项目，也不授予任何商标许可。

本说明是合规边界记录，不是法律意见；如 NVIDIA 驱动许可条款或当地法律另有要求，
以相应条款为准。
