param(
    [switch]$Test,
    [switch]$Install,
    [string]$Configuration = "Release"
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$includeRoot = Join-Path $repoRoot "FFF.Native"
$ffmpegRoot = Join-Path $repoRoot "third_party\ffmpeg"
$ffmpegInclude = Join-Path $ffmpegRoot "include"
$ffmpegLib = Join-Path $ffmpegRoot "lib\x64"
$ffmpegBin = Join-Path $ffmpegRoot "bin\x64"
$outDir = Join-Path $PSScriptRoot "_out"
$source = Join-Path $PSScriptRoot "LicensedSpatialModule.cpp"
$dll = Join-Path $outDir "FFF.Player.LicensedSpatial.dll"

$vcvars = "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
if (-not (Test-Path -LiteralPath $vcvars -PathType Leaf)) {
    $candidates = @(
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
    )
    $vcvars = $candidates | Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
    if (-not $vcvars) { throw "找不到 vcvars64.bat；请安装 Visual Studio C++ 工具链。" }
}
foreach ($required in @($source, $ffmpegInclude, $ffmpegLib, $ffmpegBin)) {
    if (-not (Test-Path -LiteralPath $required)) { throw "缺少构建依赖：$required" }
}
New-Item -ItemType Directory -Force -Path $outDir > $null

function Invoke-CompileBatch {
    param([string]$BatchPath, [string[]]$Lines)
    Set-Content -LiteralPath $BatchPath -Value $Lines -Encoding ASCII
    # The inherited PATH is ~7 KB in this host; vcvars64 appends more and cmd's
    # per-command line hits its limit before cl ever runs. Give vcvars a minimal
    # PATH, then restore the caller's environment for the test run.
    $previousPath = $env:PATH
    $env:PATH = "$env:SystemRoot\System32;$env:SystemRoot;$env:SystemRoot\System32\Wbem"
    try {
        cmd /d /s /c "`"$BatchPath`""
        if ($LASTEXITCODE -ne 0) { throw "编译失败，退出码 $LASTEXITCODE（$BatchPath）" }
    } finally {
        $env:PATH = $previousPath
    }
}

$moduleBat = Join-Path $outDir "build-module.bat"
Invoke-CompileBatch -BatchPath $moduleBat -Lines @(
    "@echo off",
    "call `"$vcvars`" >nul",
    "cl /nologo /std:c++20 /EHsc /MD /O2 /LD /D_WINDOWS /DWIN32 /I`"$includeRoot`" /I`"$ffmpegInclude`" `"$source`" /Fe:`"$dll`" /link /LIBPATH:`"$ffmpegLib`" avcodec-63.lib avutil-61.lib swresample-7.lib"
)

# The module is a separate PE and loads FFmpeg from its own directory.
foreach ($name in @("avcodec-63.dll", "avutil-61.dll", "swresample-7.dll")) {
    Copy-Item -LiteralPath (Join-Path $ffmpegBin $name) -Destination (Join-Path $outDir $name) -Force
}

if ($Install) {
    $playerBin = Join-Path $repoRoot "FFF.Player\bin\x64\$Configuration\net11.0-windows10.0.19041.0"
    if (Test-Path -LiteralPath $playerBin) {
        Copy-Item -LiteralPath $dll -Destination (Join-Path $playerBin "FFF.Player.LicensedSpatial.dll") -Force
        Write-Host "已安装参考模块到 $playerBin"
    } else {
        throw "播放器输出目录不存在：$playerBin"
    }
}

if ($Test) {
    $authStubSource = Join-Path $PSScriptRoot "tests\AuthModuleStub.cpp"
    $authStubDll = Join-Path $outDir "FFF.LSAuthStub.dll"
    if (-not (Test-Path -LiteralPath $authStubSource)) { throw "缺少授权桩源码：$authStubSource" }
    $stubBat = Join-Path $outDir "build-auth-stub.bat"
    Invoke-CompileBatch -BatchPath $stubBat -Lines @(
        "@echo off",
        "call `"$vcvars`" >nul",
        "cl /nologo /std:c++20 /EHsc /MD /O2 /LD /D_WINDOWS /DWIN32 `"$authStubSource`" /Fe:`"$authStubDll`""
    )

    $testSource = Join-Path $PSScriptRoot "tests\ModuleSelfTest.cpp"
    $testExe = Join-Path $outDir "ModuleSelfTest.exe"
    if (-not (Test-Path -LiteralPath $testSource)) { throw "缺少模块自测源码：$testSource" }
    $testBat = Join-Path $outDir "build-module-test.bat"
    Invoke-CompileBatch -BatchPath $testBat -Lines @(
        "@echo off",
        "call `"$vcvars`" >nul",
        "cl /nologo /std:c++20 /EHsc /MD /O2 /I`"$includeRoot`" /I`"$ffmpegInclude`" `"$testSource`" /Fe:`"$testExe`" /link /LIBPATH:`"$ffmpegLib`" avcodec-63.lib avutil-61.lib swresample-7.lib"
    )
    $env:PATH = "$ffmpegBin;$outDir;$env:PATH"
    & $testExe $dll $authStubDll
    if ($LASTEXITCODE -ne 0) { throw "模块自测失败，退出码 $LASTEXITCODE" }
}

Write-Host "模块输出：$dll"
