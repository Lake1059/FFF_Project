param(
    [switch]$Test,
    [switch]$Install,
    [string]$Configuration = "Release",
    [string]$OutDir,
    [string]$NativeDependencyRoot = "",
    [string[]]$RuntimeDirs = @()
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$repoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..\..")).Path
$includeRoot = Join-Path $repoRoot "FFF.Native"
. (Join-Path $repoRoot "tools\Resolve-Toolchain.ps1")
. (Join-Path $repoRoot "tools\Resolve-NativeDependencies.ps1")
$nativeDependencyRoot = Get-NativeDependencyRoot -ProjectRoot $repoRoot `
    -DependencyRoot $NativeDependencyRoot
if (-not (Test-Path -LiteralPath $nativeDependencyRoot -PathType Container)) {
    throw "NativeDependencyRoot does not exist: $nativeDependencyRoot"
}
$ffmpegRoot = Join-Path $nativeDependencyRoot "ffmpeg"
$ffmpegInclude = Join-Path $ffmpegRoot "include"
$ffmpegLib = Join-Path $ffmpegRoot "lib\x64"
$ffmpegBin = Join-Path $ffmpegRoot "bin\x64"
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $PSScriptRoot "_out"
}
$outDir = [IO.Path]::GetFullPath($OutDir)
if ($PSBoundParameters.ContainsKey('OutDir') -and
    (Test-Path -LiteralPath $outDir) -and
    @(Get-ChildItem -LiteralPath $outDir -Force).Count -gt 0) {
    throw "指定的隔离输出目录非空，拒绝覆盖：$outDir"
}
$source = Join-Path $PSScriptRoot "LicensedSpatialModule.cpp"
$dll = Join-Path $outDir "FFF.Player.LicensedSpatial.dll"

$vcvars = $null
foreach ($vsDirectory in @(Get-VisualStudioCandidateDirectories)) {
    $candidate = Join-Path $vsDirectory "VC\Auxiliary\Build\vcvars64.bat"
    if (Test-Path -LiteralPath $candidate -PathType Leaf) {
        $vcvars = $candidate
        break
    }
}
if (-not $vcvars) { throw "找不到 vcvars64.bat；请安装 Visual Studio C++ 工具链。" }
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
    "cl /nologo /std:c++20 /EHsc /MD /O2 /LD /D_WINDOWS /DWIN32 /I`"$includeRoot`" /I`"$ffmpegInclude`" `"$source`" /Fo:`"$(Join-Path $outDir 'LicensedSpatialModule.obj')`" /Fd:`"$(Join-Path $outDir 'LicensedSpatialModule.pdb')`" /Fe:`"$dll`" /link /IMPLIB:`"$(Join-Path $outDir 'FFF.Player.LicensedSpatial.lib')`" /PDB:`"$(Join-Path $outDir 'FFF.Player.LicensedSpatial.pdb')`" /LIBPATH:`"$ffmpegLib`" avcodec-63.lib avutil-61.lib swresample-7.lib"
)

# The module is a separate PE and loads FFmpeg from its own directory. avcodec's
# DLL import graph also includes the other FFmpeg components, so stage the whole
# bundled runtime set instead of relying on an older neighboring _out directory.
$runtimeSources = @($ffmpegBin) + $RuntimeDirs + @(
    (Join-Path $nativeDependencyRoot 'vcpkg_installed\x64-windows\bin'))
foreach ($runtimeSource in $runtimeSources) {
    if (-not (Test-Path -LiteralPath $runtimeSource -PathType Container)) { continue }
    foreach ($runtimeDll in Get-ChildItem -LiteralPath $runtimeSource -Filter "*.dll" -File) {
        $target = Join-Path $outDir $runtimeDll.Name
        if (-not (Test-Path -LiteralPath $target)) {
            Copy-Item -LiteralPath $runtimeDll.FullName -Destination $target
        }
    }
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
        "cl /nologo /std:c++20 /EHsc /MD /O2 /LD /D_WINDOWS /DWIN32 `"$authStubSource`" /Fo:`"$(Join-Path $outDir 'AuthModuleStub.obj')`" /Fd:`"$(Join-Path $outDir 'AuthModuleStub.pdb')`" /Fe:`"$authStubDll`" /link /IMPLIB:`"$(Join-Path $outDir 'FFF.LSAuthStub.lib')`" /PDB:`"$(Join-Path $outDir 'FFF.LSAuthStub.pdb')`""
    )

    $testSource = Join-Path $PSScriptRoot "tests\ModuleSelfTest.cpp"
    $testExe = Join-Path $outDir "ModuleSelfTest.exe"
    if (-not (Test-Path -LiteralPath $testSource)) { throw "缺少模块自测源码：$testSource" }
    $testBat = Join-Path $outDir "build-module-test.bat"
    Invoke-CompileBatch -BatchPath $testBat -Lines @(
        "@echo off",
        "call `"$vcvars`" >nul",
        "cl /nologo /std:c++20 /EHsc /MD /O2 /I`"$includeRoot`" /I`"$ffmpegInclude`" `"$testSource`" /Fo:`"$(Join-Path $outDir 'ModuleSelfTest.obj')`" /Fd:`"$(Join-Path $outDir 'ModuleSelfTest.pdb')`" /Fe:`"$testExe`" /link /PDB:`"$(Join-Path $outDir 'ModuleSelfTest.link.pdb')`" /LIBPATH:`"$ffmpegLib`" avcodec-63.lib avutil-61.lib swresample-7.lib"
    )
    $previousPath = $env:PATH
    try {
        $env:PATH = "$ffmpegBin;$outDir;$env:PATH"
        & $testExe $dll $authStubDll
        if ($LASTEXITCODE -ne 0) { throw "模块自测失败，退出码 $LASTEXITCODE" }
    } finally {
        $env:PATH = $previousPath
    }
}

Write-Host "模块输出：$dll"
