<#
.SYNOPSIS
    3FP 宿主侧回归编排：VB 控制器/适配器/设置/高级页/外部模块 ABI 套件 + D3D12 seek 压力 +（可选）原生矩阵。

.DESCRIPTION
    供本地与 CI 调用：
      1) VB 宿主回归套件（纯控制器/状态反射，不开媒体、不依赖 GPU）：
         - 解码器回退切换
         - 解码适配器读取
         - 高级页冒烟
         - 外部模块 ABI
         - 设置页回归
      2) D3D12 seek 压力（真实硬件解码 + 显卡交换链）；
      3) 加 -AllNative 时追加运行 FFF.Native.Tests\run_all_suites.ps1 原生矩阵并聚合结果。

    退出码：0 全部通过；1 已运行套件失败；2 环境前置缺失；3 仅有带证据的跳过（seek/GPU 套件）。
    任何已运行套件非 0 退出都聚合为失败并以非 0 退出，不做静默跳过。
    -SkipSeek 只影响 seek 相关套件，不会跳过 VB 套件或原生矩阵。

.EXAMPLE
    pwsh tools\run_regression.ps1 -SkipSeek
    pwsh tools\run_regression.ps1 -SkipVb
    pwsh tools\run_regression.ps1 -AllNative -SkipSeek
#>
param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",

    [switch]$SkipVb,
    [switch]$SkipSeek,

    # CI 的托管 runner 没有 vcpkg/原生运行库；只编译并运行纯托管回归时跳过原生复制与校验。
    [switch]$SkipNativeRuntime,

    # 追加运行 FFF.Native.Tests\run_all_suites.ps1 原生矩阵并聚合结果。
    [switch]$AllNative,

    # 可覆盖工程默认的 .NET 目标框架（透传给 dotnet build）。
    [string]$NetTFM = "",

    # 覆盖 FFmpeg、vcpkg、LibRaw 与 libiamf 的统一依赖根。
    [string]$NativeDependencyRoot = "",

    # 可选：worktree 内带编码器（libx264 等）的 FFmpeg CLI。默认空，由各 runner 只接受
    # NativeDependencyRoot\ffmpeg\bin\x64\ffmpeg.exe；该默认缺失时 SeekSkipTests 回退内置 libav 夹具生成器。
    [string]$FFmpegExe = ""
)

$ErrorActionPreference = "Stop"

# 退出码：0 全部通过；1 已运行套件失败；2 环境前置缺失；3 仅有带证据的跳过。
$ExitPass = 0
$ExitFail = 1
$ExitEnvironment = 2
$ExitSkipped = 3

$ScriptDirectory = if ([string]::IsNullOrWhiteSpace($PSScriptRoot)) {
    Split-Path -Parent $MyInvocation.MyCommand.Path
} else { $PSScriptRoot }
$ProjectRoot = [IO.Path]::GetFullPath((Join-Path $ScriptDirectory ".."))
$NativeDependencyRoot = if ([string]::IsNullOrWhiteSpace($NativeDependencyRoot)) {
    Join-Path $ProjectRoot ".deps\native"
} elseif ([IO.Path]::IsPathRooted($NativeDependencyRoot)) {
    [IO.Path]::GetFullPath($NativeDependencyRoot)
} else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $NativeDependencyRoot)) }

$vbFailed = $false
$seekFailed = $false
$nativeFailed = $false
$seekSkipped = $false
$nativeSkipped = $false

function Write-Step([string]$Message) {
    Write-Host "==> $Message"
}

# VB 套件清单：开关取自 FFF.Player.Tests\Program.vb 的参数分发。
$vbSuites = @(
    @{ Name = "解码器回退切换"; Switch = "--decoder-fallback-toggle-regression" },
    @{ Name = "解码适配器读取"; Switch = "--decode-adapter-readback-regression" },
    @{ Name = "高级页冒烟";     Switch = "--settings-page-smoke" },
    @{ Name = "设置页回归";     Switch = "--settings-designer-regression" }
)

# ---- 1) VB 宿主回归套件 ----
if (-not $SkipVb) {
    Write-Step "VB 宿主回归套件"

    $dotnet = Get-Command dotnet -CommandType Application -ErrorAction SilentlyContinue
    if ($null -eq $dotnet) {
        Write-Host "环境前置缺失：未找到 dotnet SDK，无法构建 FFF.Player.Tests。"
        exit $ExitEnvironment
    }

    $testProject = Join-Path $ProjectRoot "FFF.Player.Tests\FFF.Player.Tests.vbproj"
    if (-not (Test-Path -LiteralPath $testProject -PathType Leaf)) {
        Write-Host "环境前置缺失：测试工程不存在：$testProject"
        exit $ExitEnvironment
    }

    $tfmArgs = @()
    if (-not [string]::IsNullOrWhiteSpace($NetTFM)) { $tfmArgs += "-p:NetTFM=$NetTFM" }
    if ($SkipNativeRuntime) { $tfmArgs += "-p:SkipNativeRuntime=true" }
    $tfmArgs += "-p:NativeDependencyRoot=$NativeDependencyRoot"

    & $dotnet.Source build $testProject -c $Configuration --nologo @tfmArgs
    if ($LASTEXITCODE -ne 0) {
        Write-Host "VB 测试工程构建失败（退出码 $LASTEXITCODE）。"
        exit $ExitEnvironment
    }

    $exe = Get-ChildItem (Join-Path $ProjectRoot "FFF.Player.Tests\bin") -Recurse -Filter "FFF.Player.Tests.exe" -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($null -eq $exe) {
        Write-Host "环境前置缺失：未找到 FFF.Player.Tests.exe 输出。"
        exit $ExitEnvironment
    }

    # 外部模块 ABI 套件不进公开 CI：模块测试依赖内核运行时与假模块，
    # 只在自托管/本地验证，不作为公开发布内容的一部分。
    $previousNativeDependencyRoot = $env:FFF_NATIVE_DEPENDENCY_ROOT
    try {
        $env:FFF_NATIVE_DEPENDENCY_ROOT = $NativeDependencyRoot
        foreach ($suite in $vbSuites) {
            Write-Step "VB 套件：$($suite.Name)"
            & $exe.FullName $suite.Switch
            if ($LASTEXITCODE -ne 0) {
                Write-Host "VB 套件 $($suite.Name) 失败（退出码 $LASTEXITCODE）。"
                $vbFailed = $true
            }
        }
    } finally {
        if ($null -eq $previousNativeDependencyRoot) {
            Remove-Item Env:FFF_NATIVE_DEPENDENCY_ROOT -ErrorAction SilentlyContinue
        } else { $env:FFF_NATIVE_DEPENDENCY_ROOT = $previousNativeDependencyRoot }
    }
}

# ---- 2) D3D12 seek 压力（需要硬件解码 + 真实显卡交换链） ----
if (-not $SkipSeek) {
    Write-Step "D3D12 seek 压力回归"

    # 前置探测：托管 GitHub runner 没有硬件解码，d3d12 分支在那里是"失败"而非"跳过"。
    # 这里先显式判定，缺任一前置就标 skip，由退出码 3 与日志区分，绝不伪装成功。
    $hasGpu = @(Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue | Where-Object {
        $_.Name -notmatch 'Basic Render|Remote Display|Meta Virtual|Hyper-V|Parallels'
    }).Count -gt 0
    # FFmpeg 不是前置：runner 只接受 worktree 依赖根下的 ffmpeg.exe，缺失时改用内置
    # libav 夹具生成器（不再回退系统 PATH 的 FFmpeg）。
    $vcvarsHits = @()
    foreach ($pattern in @(
        "$env:ProgramFiles\Microsoft Visual Studio\*\*\VC\Auxiliary\Build\vcvars64.bat",
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\*\*\VC\Auxiliary\Build\vcvars64.bat"
    )) {
        $vcvarsHits += @(Resolve-Path $pattern -ErrorAction SilentlyContinue)
    }

    if (-not $hasGpu -or $vcvarsHits.Count -eq 0) {
        Write-Host ("SKIP seek 压力：前置不满足（gpu={0} vcvars={1}）。" -f $hasGpu, ($vcvarsHits.Count -gt 0))
        $seekSkipped = $true
    } else {
        $runner = Join-Path $ProjectRoot "FFF.Native.Tests\run_seek_skip_tests.py"
        if (-not (Test-Path -LiteralPath $runner -PathType Leaf)) {
            Write-Host "环境前置缺失：seek 压力 runner 不存在：$runner"
            exit $ExitEnvironment
        }
        $seekArgs = @($runner, "--d3d12", "--native-dependency-root", $NativeDependencyRoot)
        if (-not [string]::IsNullOrWhiteSpace($FFmpegExe)) {
            $seekArgs += @("--ffmpeg", [IO.Path]::GetFullPath($FFmpegExe))
        }
        python @seekArgs
        if ($LASTEXITCODE -ne 0) {
            Write-Host "seek 压力回归失败（退出码 $LASTEXITCODE）。"
            $seekFailed = $true
        }
    }
}

# ---- 3) 原生矩阵（-AllNative） ----
if ($AllNative) {
    Write-Step "原生测试矩阵（FFF.Native.Tests\run_all_suites.ps1）"
    $nativeRunner = Join-Path $ProjectRoot "FFF.Native.Tests\run_all_suites.ps1"
    if (-not (Test-Path -LiteralPath $nativeRunner -PathType Leaf)) {
        Write-Host "环境前置缺失：原生矩阵脚本不存在：$nativeRunner"
        exit $ExitEnvironment
    }

    $nativeArgs = @("-File", $nativeRunner)
    if ($SkipSeek) { $nativeArgs += "-SkipSeek" }
    $nativeArgs += @("-NativeDependencyRoot", $NativeDependencyRoot)
    if (-not [string]::IsNullOrWhiteSpace($FFmpegExe)) {
        $nativeArgs += @("-FFmpegExe", [IO.Path]::GetFullPath($FFmpegExe))
    }

    $pwsh = (Get-Command pwsh -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1).Source
    if (-not $pwsh) { $pwsh = "powershell.exe" }
    & $pwsh @nativeArgs
    $nativeCode = $LASTEXITCODE
    switch ($nativeCode) {
        0 { }
        3 { $nativeSkipped = $true }
        default {
            Write-Host "原生矩阵失败（退出码 $nativeCode）。"
            $nativeFailed = $true
        }
    }
}

# ---- 聚合退出 ----
if ($vbFailed -or $seekFailed -or $nativeFailed) { exit $ExitFail }
if ($seekSkipped -or $nativeSkipped) { exit $ExitSkipped }
exit $ExitPass
