#pragma once

#include <string>

// 在 FFF.Native 进程内配置 FFmpeg 核心目录（由宿主在加载任何 FFmpeg 模块前调用）。
// 目录为空时恢复原有搜索行为。返回 false 表示 FFmpeg 模块已被 delay-load 触及，拒绝中途切换。
bool SetConfiguredFfmpegRuntimeDirectory(const std::wstring& directory);
std::wstring GetConfiguredFfmpegRuntimeDirectory();
std::wstring GetEffectiveFfmpegRuntimeDirectory();
