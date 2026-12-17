# 准备 Libiamf：把 IAMF 参考解码器落到本地依赖根下，供 FFF.Native 链接。
#
# 为什么需要这个脚本：内核用 libiamf 渲染 IAMF 空间音频（FFmpeg 只能给出子流，混不成目标
# 布局），而 .deps\native\ 被 .gitignore 排除，与其他私有依赖相同 —— 所以新克隆必须
# 先跑本脚本，否则 FFF.Native.vcxproj 找不到 iamf.lib/oar.lib。
#
# 关键：必须带 -DIAMF_ENABLE_BINAURALIZER=ON。不带它 libiamf 只产 iamf.lib + oar.lib，
# 而 FFF.Native 的 IAMF 路径要 obr_create/obr_add_audio_element/obr_process（双耳）与
# opus/FLAC/fdk-aac 的 multistream 解码器（iamf.lib 内部引用它们），照“只产 iamf+oar”的取库
# Upstream's own copy omits the binauralizer switch, so following its README and then applying this bucket guarantees LNK2019 (29 unresolved externals).
#
# 产物（Release 在 lib\x64，Debug 在 lib\x64\debug）：
#   .deps\native\libiamf\include\        IAMF_decoder.h IAMF_defines.h vlogging_tool_sr.h
#   .deps\native\libiamf\oar\include\    oar.h oar_base.h oar_metadata.h animation.h
#   .deps\native\libiamf\lib\x64\        iamf.lib oar.lib obr.lib obr_capi.lib pffft.lib FLAC.lib opus.lib fdk-aac.lib
#                                      （fdk-aac.lib 仅是 libiamf 构建缓存；公开 3FP 本体不链接它，
#                                        AAC-in-IAMF 由 FFF.Native/3FP/Audio/FdkAacStub.cpp 拒绝）
#   .deps\native\libiamf\lib\x64\absl\   工程引用的 Abseil 静态库
#   .deps\native\libiamf\LICENSE.libiamf.txt
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools\准备Libiamf.ps1
#   powershell -ExecutionPolicy Bypass -File tools\准备Libiamf.ps1 -RepoPath .tmp-tests\libiamf-src   # 已 clone 好的仓库；缺省用 .tmp-tests\dependency-work\libiamf\repo
#   Git/CMake 优先使用环境配置，缺失时自动查找 Visual Studio（含 Build Tools/Preview）自带工具。
#   也可用 -CmakeExe <路径> 显式指定 CMake；无需提前打开 VS 开发者命令行。
#   构建 Debug 依赖：tools\准备Libiamf.ps1 -Configuration Debug
#   -BuildDirectory 可指定持久缓存目录；-Parallel 控制并行度（默认最多 8）。
#
# -RepoPath 指向一个已经 clone 好的 libiamf（跳过联网 clone）。两条路径产出的文件集合一致，
# 已有源码仍会进行增量构建；缺少的提交、子模块和 CMake 外部依赖仍需联网获取。

param(
    [Parameter(Mandatory = $false)]
    [string]$RepoPath = "",

    [Parameter(Mandatory = $false)]
    [string]$CmakeExe = "",

    # 本机验证过的那一版；libiamf 的头与 ABI 在 main 上会动，所以钉住。
    [Parameter(Mandatory = $false)]
    [string]$PinnedCommit = "67eaf127c78e4ca02f84c187a1511e731a459ad4",

    [string]$DependencyRoot = "",

    [string]$WorkRoot = "",

    [string]$BuildDirectory = "",

    # 3FP's element tap + FLAC read fix. Applied after checkout so a fresh clone
    # reproduces the same iamf.lib the kernel links against.
    [string]$PatchPath = "",

    [ValidateSet("Debug", "Release")]
    [string]$Configuration = "Release",

    [ValidateRange(1, 64)]
    [int]$Parallel = [Math]::Max(1, [Math]::Min(8, [Environment]::ProcessorCount))
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "Resolve-Toolchain.ps1")

# 与发布脚本共用工具发现逻辑；在 clone/fetch 之前检查，避免下载后才发现缺工具。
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
if ([string]::IsNullOrWhiteSpace($PatchPath)) {
    $PatchPath = Join-Path $PSScriptRoot "libiamf-3fp.patch"
} elseif (-not [IO.Path]::IsPathRooted($PatchPath)) {
    $PatchPath = [IO.Path]::GetFullPath((Join-Path $ProjectRoot $PatchPath))
}
$DependencyRoot = if ([string]::IsNullOrWhiteSpace($DependencyRoot)) {
    Join-Path $ProjectRoot ".deps\native"
} elseif ([IO.Path]::IsPathRooted($DependencyRoot)) {
    [IO.Path]::GetFullPath($DependencyRoot)
} else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $DependencyRoot)) }
$StageRoot = Join-Path $DependencyRoot "libiamf"
$WorkRoot = if ([string]::IsNullOrWhiteSpace($WorkRoot)) {
    Join-Path $ProjectRoot ".tmp-tests\dependency-work\libiamf"
} elseif ([IO.Path]::IsPathRooted($WorkRoot)) {
    [IO.Path]::GetFullPath($WorkRoot)
} else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $WorkRoot)) }
New-Item -ItemType Directory -Force -Path $WorkRoot | Out-Null
$BuildDir = if ([string]::IsNullOrWhiteSpace($BuildDirectory)) {
    Join-Path $WorkRoot "build"
} elseif ([IO.Path]::IsPathRooted($BuildDirectory)) {
    [IO.Path]::GetFullPath($BuildDirectory)
} else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $BuildDirectory)) }

if ([string]::IsNullOrWhiteSpace($RepoPath)) {
    $RepoPath = Join-Path $WorkRoot "repo"
    if (-not (Test-Path -LiteralPath (Join-Path $RepoPath ".git"))) {
        New-Item -ItemType Directory -Force -Path $WorkRoot | Out-Null
        Write-Host "clone https://github.com/AOMediaCodec/libiamf -> $RepoPath"
        & $GitExe clone https://github.com/AOMediaCodec/libiamf $RepoPath
        if ($LASTEXITCODE -ne 0) { throw "git clone 失败（rc=$LASTEXITCODE）" }
    }
} elseif (-not [IO.Path]::IsPathRooted($RepoPath)) {
    $RepoPath = [IO.Path]::GetFullPath((Join-Path $ProjectRoot $RepoPath))
}
if (-not (Test-Path -LiteralPath $RepoPath)) { throw "仓库路径不存在：$RepoPath" }
$RepoPath = (Resolve-Path -LiteralPath $RepoPath).ProviderPath

Push-Location $RepoPath
try {
    $head = & $GitExe rev-parse HEAD
    if ($LASTEXITCODE -ne 0) { throw "读取仓库 HEAD 失败：$RepoPath" }
    $head = $head.Trim()
    if ($head -ne $PinnedCommit) {
        Write-Host "checkout $PinnedCommit（当前 $head）"
        & $GitExe cat-file -e "$PinnedCommit^{commit}" 2>$null
        if ($LASTEXITCODE -ne 0) {
            & $GitExe fetch origin $PinnedCommit
            if ($LASTEXITCODE -ne 0) { throw "fetch 钉住的提交失败：$PinnedCommit" }
        }
        & $GitExe checkout $PinnedCommit
        if ($LASTEXITCODE -ne 0) { throw "checkout 失败：$PinnedCommit" }
    }
    & $GitExe submodule update --init --recursive
    if ($LASTEXITCODE -ne 0) { throw "初始化 libiamf 子模块失败（rc=$LASTEXITCODE）" }

    if (Test-Path -LiteralPath $PatchPath) {
        $patchFull = (Resolve-Path -LiteralPath $PatchPath).ProviderPath
        & $GitExe apply --reverse --check $patchFull 2>$null
        if ($LASTEXITCODE -eq 0) {
            Write-Host "3FP libiamf patch already applied: $patchFull"
        } else {
            & $GitExe apply --check $patchFull
            if ($LASTEXITCODE -ne 0) { throw "libiamf 补丁无法应用：$patchFull" }
            & $GitExe apply $patchFull
            if ($LASTEXITCODE -ne 0) { throw "应用 libiamf 补丁失败：$patchFull" }
            Write-Host "Applied 3FP libiamf patch: $patchFull"
        }
    } elseif ($PatchPath) {
        throw "libiamf 补丁不存在：$PatchPath"
    }
} finally { Pop-Location }

# 动态 CRT 是硬要求：Release /MD、Debug /MDd，与 FFF.Native 配置一致。用 /MT 会报
# __imp_realloc / __imp_fmax / __imp__localtime64 等未解析外部符号。
# /DNDEBUG 显式注入（2026-11-07，docs/139 §欠账2）：上游 code\CMakeLists.txt 会向
# CMAKE_C_FLAGS 追加全局旗标（`set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O3")`），为防未来
# 上游改写 per-config 旗标让断言代码回归成品（docs/110 §三 实测过断言串进出货件），
# 这里把 Release 的 C/C++ 旗标显式写死（与 CMake 默认值等价，仅显式化）；Debug 不动，
# 保留 /RTC1 与断言语义。产物串实测：11-6 构建（默认旗标已含 NDEBUG）断言串已为 0。
Write-Host "configure（iamf + oar + OBR 双耳链）"
& $CmakeExe -S (Join-Path $RepoPath "code") -B $BuildDir -A x64 '-DCMAKE_CONFIGURATION_TYPES=Debug;Release' `
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded$<$<CONFIG:Debug>:Debug>DLL' -DBUILD_SHARED_LIBS=OFF `
    -DBUILD_TESTING=OFF -DEIGEN_BUILD_TESTING=OFF -DIAMF_TEST_TOOL=OFF `
    -DIAMF_BUILD_SHARED_LIB=OFF -DIAMF_ENABLE_BINAURALIZER=ON `
    '-DCMAKE_C_FLAGS_RELEASE=/O2 /Ob2 /DNDEBUG' '-DCMAKE_CXX_FLAGS_RELEASE=/O2 /Ob2 /DNDEBUG'
if ($LASTEXITCODE -ne 0) { throw "cmake configure 失败（rc=$LASTEXITCODE）" }
& $CmakeExe --build $BuildDir --config $Configuration --target iamf --parallel $Parallel
if ($LASTEXITCODE -ne 0) { throw "cmake build 失败（rc=$LASTEXITCODE）" }

function Copy-Stage {
    param([Parameter(Mandatory = $true)][string]$SourceDir,
          [Parameter(Mandatory = $true)][string]$TargetDir,
          [Parameter(Mandatory = $true)][string[]]$Names)
    New-Item -ItemType Directory -Force -Path $TargetDir | Out-Null
    foreach ($name in $Names) {
        $src = Join-Path $SourceDir $name
        if (-not (Test-Path -LiteralPath $src)) { throw "缺少 $src（构建产物不完整）" }
        Copy-Item -LiteralPath $src -Destination $TargetDir -Force
    }
}

$includeDir = Join-Path $RepoPath "code\include"
$oarInclude = Join-Path $RepoPath "code\dep_external\src\oar\include"
. (Join-Path $PSScriptRoot "Resolve-NativeDependencies.ps1")

# 从内核工程读取链接清单，按构建配置定位 CMake 及其依赖的产物。
$configurationLibraries = @(Get-ChildItem -LiteralPath $BuildDir -Recurse -File -Filter *.lib |
    Where-Object { $_.Directory.Name -eq $Configuration })
$requiredLibraries = @(Get-LibiamfRequiredFiles -ProjectRoot $ProjectRoot -Configuration $Configuration |
    Where-Object { $_ -like '*.lib' })
$artifacts = foreach ($relative in $requiredLibraries) {
    $name = Split-Path -Leaf $relative
    $hits = @($configurationLibraries | Where-Object { $_.Name -eq $name })
    if ($hits.Count -ne 1) {
        throw "Expected one $Configuration library for $name, found $($hits.Count): $($hits.FullName -join ', ')"
    }
    $source = $hits[0].FullName
    $destination = Join-Path $StageRoot $relative
    if ($Configuration -eq 'Debug') {
        # 链接器可从静态库所在目录读取同一次构建生成的 PDB。
        $pdb = [IO.Path]::ChangeExtension($source, '.pdb')
        if (-not (Test-Path -LiteralPath $pdb -PathType Leaf)) { throw "Missing compiler PDB for ${name}: $pdb" }
        @{ Source = $pdb; Destination = [IO.Path]::ChangeExtension($destination, '.pdb') }
    }
    @{ Source = $source; Destination = $destination }
}

Copy-Stage -SourceDir $includeDir -TargetDir (Join-Path $StageRoot "include") `
    -Names @("IAMF_decoder.h", "IAMF_defines.h", "vlogging_tool_sr.h")
Copy-Stage -SourceDir $oarInclude -TargetDir (Join-Path $StageRoot "oar\include") `
    -Names @("oar.h", "oar_base.h", "oar_metadata.h", "animation.h")
foreach ($directory in @($artifacts | ForEach-Object { Split-Path -Parent $_.Destination } | Sort-Object -Unique)) {
    New-Item -ItemType Directory -Force -Path $directory | Out-Null
}
foreach ($artifact in $artifacts) {
    Copy-Item -LiteralPath $artifact.Source -Destination $artifact.Destination -Force
}
Copy-Item -LiteralPath (Join-Path $RepoPath "LICENSE") -Destination (Join-Path $StageRoot "LICENSE.libiamf.txt") -Force
Assert-LibiamfReady -ProjectRoot $ProjectRoot -DependencyRoot $DependencyRoot `
    -Configuration $Configuration -IncludeDebugSymbols

Write-Host ""
Write-Host "已落地 $StageRoot"
Get-ChildItem -LiteralPath $StageRoot -Recurse -File | ForEach-Object {
    Write-Host ("  {0,10}  {1}" -f $_.Length, $_.FullName.Substring($StageRoot.Length + 1))
}
Write-Host "接着：tools\构建3FP.ps1 -Configuration $Configuration"
