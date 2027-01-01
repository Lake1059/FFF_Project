param(
    # 默认只验原生内核；-Configuration Debug 可切调试构建。
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",

    # 默认验证音频路由、空间渲染和耳机试听。
    [string[]]$Suite = @(
        "LicensedFallbackTests",
        "SpatialAudioTests",
        "SpatialEngineTests",
        "HrtfPreviewTests",
        "MonitorSessionTests"
    ),

    [string]$OutDir = "FFF.Native.Tests\_out-fix1",
    [int]$TimeoutSec = 180,
    [string]$NativeDependencyRoot = "",

    # 已构建过、只想重跑回归时加这个开关。
    [switch]$SkipBuild
)

$ErrorActionPreference = "Stop"
$ScriptDirectory = if ([string]::IsNullOrWhiteSpace($PSScriptRoot)) {
    Split-Path -Parent $MyInvocation.MyCommand.Path
} else { $PSScriptRoot }
$ProjectRoot = [IO.Path]::GetFullPath((Join-Path $ScriptDirectory ".."))

. (Join-Path $ScriptDirectory "Resolve-Toolchain.ps1")
. (Join-Path $ScriptDirectory "Resolve-NativeDependencies.ps1")
$NativeDependencyRoot = Get-NativeDependencyRoot -ProjectRoot $ProjectRoot `
    -DependencyRoot $NativeDependencyRoot

# 运行器需要 FFmpeg 的 DLL 目录在 PATH 里，否则测试进程会以
# -1073741515 (DLL_NOT_FOUND) 直接退出。两个候选路径都补上，缺哪个跳哪个。
$ffmpegCandidates = @(
    "C:\PLAN\FFmpeg",
    (Join-Path $NativeDependencyRoot "ffmpeg\bin\x64")
)
$pathParts = @()
foreach ($candidate in $ffmpegCandidates) {
    if (Test-Path -LiteralPath $candidate -PathType Container) { $pathParts += $candidate }
}
if ($pathParts.Count -gt 0) {
    $env:PATH = ($pathParts -join ";") + ";" + $env:PATH
}

if (-not $SkipBuild) {
    Write-Host "== 构建 FFF.Native $Configuration ==" -ForegroundColor Cyan
    $msbuild = Get-MSBuildTool
    Invoke-ProductNativeBuild -MSBuild $msbuild -ProjectRoot $ProjectRoot `
        -Configuration $Configuration -DependencyRoot $NativeDependencyRoot
    Write-Host "构建通过。" -ForegroundColor Green
} else {
    Write-Host "== 跳过构建（-SkipBuild）==" -ForegroundColor Yellow
}

$runner = Join-Path $ProjectRoot "FFF.Native.Tests\run_all_suites.ps1"
if (-not (Test-Path -LiteralPath $runner -PathType Leaf)) {
    throw "找不到测试运行器：$runner"
}

$pwsh = (Get-Command pwsh -ErrorAction SilentlyContinue | Select-Object -First 1).Source
if ([string]::IsNullOrWhiteSpace($pwsh)) {
    $pwsh = (Get-Command powershell -ErrorAction SilentlyContinue | Select-Object -First 1).Source
}
if ([string]::IsNullOrWhiteSpace($pwsh)) {
    throw "找不到 pwsh 或 powershell，无法启动测试运行器。"
}

$results = @()
foreach ($name in $Suite) {
    Write-Host "== $name ==" -ForegroundColor Cyan
    & $pwsh -NoProfile -File $runner -Suite $name -OutDir $OutDir -TimeoutSec $TimeoutSec `
        -NativeDependencyRoot $NativeDependencyRoot
    $code = $LASTEXITCODE
    # 运行器约定：0 通过、3 跳过（缺夹具/缺模块）、其它为失败。
    $state = switch ($code) {
        0 { "PASS" }
        3 { "SKIP" }
        default { "FAIL($code)" }
    }
    $results += [pscustomobject]@{ Suite = $name; State = $state; ExitCode = $code }
    Write-Host ("  -> " + $state) -ForegroundColor $(if ($code -eq 0) { "Green" } elseif ($code -eq 3) { "Yellow" } else { "Red" })
}

Write-Host ""
Write-Host "== 汇总 ==" -ForegroundColor Cyan
$results | Format-Table -AutoSize | Out-String | Write-Host

$failed = @($results | Where-Object { $_.State -like "FAIL*" })
if ($failed.Count -gt 0) {
    Write-Host ("失败套件：" + (($failed | ForEach-Object { $_.Suite }) -join ", ")) -ForegroundColor Red
    exit 1
}

Write-Host "全部通过（或按约定跳过）。" -ForegroundColor Green
exit 0
