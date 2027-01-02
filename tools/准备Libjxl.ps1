# 准备 Libjxl：把 libjxl v0.11.2 编成只含编码所需的静态库，落到 third_party\libjxl，
# 供 FFF.Native 静态链接。这样发布包不再需要 jxl.dll / jxl_cms.dll / jxl_threads.dll /
# hwy.dll / brotlienc.dll / lcms2-2.dll 这 6 个动态闭包 DLL。
#
# 关键配置：
#   - BUILD_SHARED_LIBS=OFF：jxl / jxl_cms / highway 全部静态链接进 FFF.Native.dll。
#   - JPEGXL_ENABLE_SKCMS=ON：CMS 用 libjxl 自带的 skcms，不再依赖 lcms2（省掉 lcms2-2.dll）。
#   - JPEGXL_FORCE_SYSTEM_BROTLI/HWY=OFF：用 libjxl 子模块内置的 highway 源码。
#   - 关闭 tools/viewers/examples/benchmark/manpages/jpegli/sjpeg/openexr/boxes/transcode_jpeg，
#     只保留 JxlEncoder* 编码路径。
#   - 全局 /DJXL_STATIC_DEFINE：公开 C API 不生成 __declspec(dllexport)，否则静态库会把
#     53 个 Jxl* API 全部导出并被链接器强制保留（未引用的 API 及其依赖无法被 /OPT:REF 裁掉）。
#   - 补丁 tools\patches\libjxl-encoder-no-box-brotli.patch：JPEGXL_ENABLE_BOXES=0 时把
#     BrotliCompress 编成失败桩，JPEGXL_ENABLE_TRANSCODE_JPEG=0 时把 EncodeJPEGData 编成失败桩，
#     使 encode.cc / enc_jpeg_data.cc 都不再引用 Brotli 编码器，brotlienc/brotlicommon
#     因此不进入 FFF.Native.dll（截图不使用 box 与 JPEG 重编码）。
#   - CMAKE_INTERPROCEDURAL_OPTIMIZATION=ON + /Gy：配合 FFF.Native 的 /GL 链接裁剪未引用代码。
#   - 动态 CRT（/MD、Debug 为 /MDd）与 FFF.Native 一致。
#
# 产物（third_party\libjxl）：
#   include\jxl\  公共头（源码头 + 生成的 version/export 头）
#   lib\x64\      Release 静态库：jxl.lib jxl_cms.lib hwy.lib
#   lib\x64\debug\ Debug 静态库
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools\准备Libjxl.ps1
#   powershell -ExecutionPolicy Bypass -File tools\准备Libjxl.ps1 -Configuration Debug
#
# 源码固定：libjxl 332feb17d17311c748445f7ee75c4fb55cc38530（v0.11.2），
# 子模块 brotli 36533a86、highway 457c8917、skcms b2e69262。

param(
    [Parameter(Mandatory = $false)]
    [string]$RepoPath = "",

    [Parameter(Mandatory = $false)]
    [string]$CmakeExe = "",

    [Parameter(Mandatory = $false)]
    [string]$PinnedCommit = "332feb17d17311c748445f7ee75c4fb55cc38530",

    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",

    [Parameter(Mandatory = $false)]
    [string]$BuildDirectory = "",

    [ValidateRange(1, 64)]
    [int]$Parallel = [Math]::Max(1, [Math]::Min(16, [Environment]::ProcessorCount)),

    # 可选：传给 highway 的 HWY_DISABLED_TARGETS（如单值 HWY_AVX2），用于裁掉部分 SIMD 目标以缩小静态库。
    [Parameter(Mandatory = $false)]
    [string]$HighwayDisabledTargets = ""
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "Resolve-Toolchain.ps1")

$GitExe = Get-GitTool
if ([string]::IsNullOrWhiteSpace($CmakeExe)) {
    $CmakeExe = Get-CMakeTool
} else {
    $found = Get-Command $CmakeExe -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($null -eq $found) { throw "指定的 CMake 不存在：$CmakeExe" }
    $CmakeExe = $found.Source
}
Write-Host "Git: $GitExe"
Write-Host "CMake: $CmakeExe"

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$StageRoot = Join-Path $ProjectRoot "third_party\libjxl"
$WorkRoot = Join-Path $ProjectRoot "third_party\libjxl-src"
$BuildDir = if ([string]::IsNullOrWhiteSpace($BuildDirectory)) {
    Join-Path $ProjectRoot "third_party\libjxl-build"
} else { [IO.Path]::GetFullPath($BuildDirectory) }

if ([string]::IsNullOrWhiteSpace($RepoPath)) { $RepoPath = $WorkRoot }
if (-not (Test-Path -LiteralPath (Join-Path $RepoPath ".git"))) {
    $parent = Split-Path -Parent $RepoPath
    if (-not (Test-Path -LiteralPath $parent)) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
    Write-Host "clone https://github.com/libjxl/libjxl.git (v0.11.2) -> $RepoPath"
    & $GitExe clone --depth 1 --branch v0.11.2 https://github.com/libjxl/libjxl.git $RepoPath
    if ($LASTEXITCODE -ne 0) { throw "git clone libjxl 失败（rc=$LASTEXITCODE）" }
}
$RepoPath = (Resolve-Path -LiteralPath $RepoPath).ProviderPath

Push-Location $RepoPath
try {
    $head = (& $GitExe rev-parse HEAD).Trim()
    if ($LASTEXITCODE -ne 0) { throw "读取 libjxl HEAD 失败：$RepoPath" }
    if ($head -ne $PinnedCommit) {
        Write-Host "checkout $PinnedCommit（当前 $head）"
        & $GitExe cat-file -e "$PinnedCommit^{commit}" 2>$null
        if ($LASTEXITCODE -ne 0) { & $GitExe fetch --depth 1 origin $PinnedCommit }
        & $GitExe checkout $PinnedCommit
        if ($LASTEXITCODE -ne 0) { throw "checkout libjxl $PinnedCommit 失败" }
    }
    & $GitExe submodule update --init --depth 1 third_party/brotli third_party/highway third_party/skcms
    if ($LASTEXITCODE -ne 0) { throw "初始化 libjxl 子模块失败（rc=$LASTEXITCODE）" }
    $patchPath = Join-Path $PSScriptRoot "patches\libjxl-encoder-no-box-brotli.patch"
    if (-not (Test-Path -LiteralPath $patchPath -PathType Leaf)) { throw "缺少 libjxl 补丁：$patchPath" }
    & $GitExe -c core.autocrlf=false apply --ignore-whitespace --reverse --check $patchPath 2>$null
    if ($LASTEXITCODE -ne 0) {
        Write-Host "apply $(Split-Path -Leaf $patchPath)"
        & $GitExe -c core.autocrlf=false apply --ignore-whitespace $patchPath
        if ($LASTEXITCODE -ne 0) { throw "应用 libjxl 补丁失败：$patchPath" }
    }
} finally { Pop-Location }

$configureArgs = @(
    "-S", $RepoPath,
    "-B", $BuildDir,
    "-A", "x64",
    "-DCMAKE_INSTALL_PREFIX=$StageRoot",
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>DLL',
    "-DCMAKE_INTERPROCEDURAL_OPTIMIZATION=ON",
    "-DCMAKE_C_FLAGS=/DWIN32 /D_WINDOWS /DJXL_STATIC_DEFINE",
    "-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /DJXL_STATIC_DEFINE",
    "-DCMAKE_C_FLAGS_RELEASE=/O2 /Ob2 /Gy /DNDEBUG",
    "-DCMAKE_CXX_FLAGS_RELEASE=/O2 /Ob2 /Gy /DNDEBUG",
    "-DBUILD_SHARED_LIBS=OFF",
    "-DBUILD_TESTING=OFF",
    "-DJPEGXL_ENABLE_TOOLS=OFF",
    "-DJPEGXL_ENABLE_DEVTOOLS=OFF",
    "-DJPEGXL_ENABLE_BENCHMARK=OFF",
    "-DJPEGXL_ENABLE_EXAMPLES=OFF",
    "-DJPEGXL_ENABLE_MANPAGES=OFF",
    "-DJPEGXL_ENABLE_DOXYGEN=OFF",
    "-DJPEGXL_ENABLE_VIEWERS=OFF",
    "-DJPEGXL_ENABLE_JPEGLI=OFF",
    "-DJPEGXL_ENABLE_JPEGLI_LIBJPEG=OFF",
    "-DJPEGXL_ENABLE_SJPEG=OFF",
    "-DJPEGXL_ENABLE_OPENEXR=OFF",
    "-DJPEGXL_ENABLE_SKCMS=ON",
    "-DJPEGXL_FORCE_SYSTEM_BROTLI=OFF",
    "-DJPEGXL_FORCE_SYSTEM_LCMS2=OFF",
    "-DJPEGXL_FORCE_SYSTEM_HWY=OFF",
    "-DJPEGXL_ENABLE_BOXES=OFF",
    "-DJPEGXL_ENABLE_TRANSCODE_JPEG=OFF",
    "-DJPEGXL_ENABLE_FUZZERS=OFF",
    "-DJPEGXL_ENABLE_JNI=OFF",
    "-DJPEGXL_ENABLE_TCMALLOC=OFF"
)
if (-not [string]::IsNullOrWhiteSpace($HighwayDisabledTargets)) {
    $configureArgs += "-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /DJXL_STATIC_DEFINE /DHWY_DISABLED_TARGETS=$HighwayDisabledTargets"
}
Write-Host "configure libjxl（static, skcms, bundled highway, encoder only, no box brotli）"
& $CmakeExe @configureArgs
if ($LASTEXITCODE -ne 0) { throw "libjxl cmake configure 失败（rc=$LASTEXITCODE）" }

Write-Host "build libjxl $Configuration"
& $CmakeExe --build $BuildDir --config $Configuration --target jxl jxl_cms --parallel $Parallel
if ($LASTEXITCODE -ne 0) { throw "libjxl build 失败（rc=$LASTEXITCODE）" }

$includeSource = Join-Path $BuildDir "lib\include\jxl"
$includeTarget = Join-Path $StageRoot "include\jxl"
if (-not (Test-Path -LiteralPath (Join-Path $includeSource "encode.h") -PathType Leaf)) {
    throw "libjxl 生成的头目录不完整：$includeSource"
}
New-Item -ItemType Directory -Force -Path (Split-Path -Parent $includeTarget) | Out-Null
if (Test-Path -LiteralPath $includeTarget) { Remove-Item -LiteralPath $includeTarget -Recurse -Force }
Copy-Item -LiteralPath $includeSource -Destination $includeTarget -Recurse -Force

$libraryTarget = Join-Path $StageRoot "lib\x64"
$librarySources = @(
    @{ Name = "jxl.lib"; Path = Join-Path $BuildDir "lib\$Configuration\jxl.lib" },
    @{ Name = "jxl_cms.lib"; Path = Join-Path $BuildDir "lib\$Configuration\jxl_cms.lib" },
    @{ Name = "hwy.lib"; Path = Join-Path $BuildDir "third_party\highway\$Configuration\hwy.lib" }
)
if ($Configuration -eq "Debug") { $libraryTarget = Join-Path $libraryTarget "debug" }
New-Item -ItemType Directory -Force -Path $libraryTarget | Out-Null
foreach ($library in $librarySources) {
    if (-not (Test-Path -LiteralPath $library.Path -PathType Leaf)) { throw "缺少 libjxl 静态库：$($library.Path)" }
    Copy-Item -LiteralPath $library.Path -Destination (Join-Path $libraryTarget $library.Name) -Force
}
Write-Host "libjxl $Configuration 静态库已就绪：$StageRoot"
