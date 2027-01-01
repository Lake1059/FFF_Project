# Shared preflight for build and publish entry points. Inspect actual files rather
# than a marker left by an earlier (possibly incomplete) preparation run.
$ErrorActionPreference = 'Stop'

function Get-NativeDependencyRoot {
    param([Parameter(Mandatory = $true)][string]$ProjectRoot, [string]$DependencyRoot = '')

    if ([string]::IsNullOrWhiteSpace($DependencyRoot)) {
        return [IO.Path]::GetFullPath((Join-Path $ProjectRoot '.deps\native'))
    }
    if (-not [IO.Path]::IsPathRooted($DependencyRoot)) {
        $DependencyRoot = Join-Path $ProjectRoot $DependencyRoot
    }
    return [IO.Path]::GetFullPath($DependencyRoot)
}

function Get-FFmpegComponentNames {
    param([Parameter(Mandatory = $true)][string]$ProjectRoot)
    [xml]$manifest = [IO.File]::ReadAllText((Join-Path $ProjectRoot 'third_party\FFmpegRuntime.props'))
    $manifest.Project.ItemGroup.FFmpegComponent.Include.Split(';')
}

function Invoke-ProductNativeBuild {
    param([string]$MSBuild, [string]$ProjectRoot, [string]$Configuration,
        [string]$DependencyRoot = '', [switch]$SkipIamf)
    $iamfProperty = if ($SkipIamf) { '/p:HaveLibiamf=false' } else { '/p:FFF_FORCE_LIBIAMF=true' }
    $dependencyProperty = '/p:NativeDependencyRoot=' + (Get-NativeDependencyRoot `
        -ProjectRoot $ProjectRoot -DependencyRoot $DependencyRoot)
    & $MSBuild (Join-Path $ProjectRoot 'FFF.Native\FFF.Native.vcxproj') `
        /p:Configuration=$Configuration /p:Platform=x64 $iamfProperty $dependencyProperty /m /v:minimal /nologo
    if ($LASTEXITCODE -ne 0) { throw "FFF.Native x64 $Configuration build failed." }
}

function Get-LibiamfRequiredFiles {
    param([Parameter(Mandatory = $true)][string]$ProjectRoot,
        [string]$Configuration = 'Release', [switch]$IncludeDebugSymbols)

    @('include\IAMF_decoder.h', 'include\IAMF_defines.h', 'include\vlogging_tool_sr.h',
      'oar\include\oar.h', 'oar\include\oar_base.h', 'oar\include\oar_metadata.h',
      'oar\include\animation.h')
    $libPrefix = if ($Configuration -eq 'Debug') { 'lib\x64\debug\' } else { 'lib\x64\' }
    [xml]$project = [IO.File]::ReadAllText((Join-Path $ProjectRoot 'FFF.Native\FFF.Native.vcxproj'))
    foreach ($group in $project.Project.ItemDefinitionGroup) {
        if ($group.Condition -notlike '*HaveLibiamf*') { continue }
        foreach ($library in ([string]$group.Link.AdditionalDependencies).Split(';')) {
            if ($library.EndsWith('.lib')) {
                $relative = $libPrefix + $library
                $relative
                if ($Configuration -eq 'Debug' -and $IncludeDebugSymbols) {
                    [IO.Path]::ChangeExtension($relative, '.pdb')
                }
            }
        }
    }
}

function Get-MissingDependencyFiles {
    param([string]$Root, [string[]]$RelativePaths)
    foreach ($relative in $RelativePaths) {
        $path = Join-Path $Root $relative
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { $path }
    }
}

function Assert-LibiamfReady {
    param([Parameter(Mandatory = $true)][string]$ProjectRoot,
        [string]$DependencyRoot = '', [string]$Configuration = 'Release', [switch]$IncludeDebugSymbols)
    $libiamfRoot = Join-Path (Get-NativeDependencyRoot -ProjectRoot $ProjectRoot `
        -DependencyRoot $DependencyRoot) 'libiamf'
    $missing = @(Get-MissingDependencyFiles -Root $libiamfRoot `
        -RelativePaths @(Get-LibiamfRequiredFiles -ProjectRoot $ProjectRoot -Configuration $Configuration `
            -IncludeDebugSymbols:$IncludeDebugSymbols))
    if ($missing.Count) { throw "Incomplete IAMF dependencies. Run tools/准备Libiamf.ps1. Missing: $($missing -join ', ')" }
}

function Get-HrtfRequiredFiles {
    param([ValidateSet('Debug', 'Release')][string]$Configuration = 'Release')
    $libraryDirectory = if ($Configuration -eq 'Debug') { 'lib\x64\debug' } else { 'lib\x64' }
    $zlibLibrary = if ($Configuration -eq 'Debug') { 'libzsd.lib' } else { 'libzs.lib' }
    @('include\mysofa.h', 'include\mysofa_export.h',
      "$libraryDirectory\mysofa.lib", "$libraryDirectory\$zlibLibrary",
      'licenses\libmysofa-copyright.txt', 'licenses\zlib-copyright.txt')
}

function Assert-HrtfReady {
    param([Parameter(Mandatory = $true)][string]$ProjectRoot,
        [string]$DependencyRoot = '', [ValidateSet('Debug', 'Release')][string]$Configuration = 'Release')
    $hrtfRoot = Join-Path (Get-NativeDependencyRoot -ProjectRoot $ProjectRoot `
        -DependencyRoot $DependencyRoot) 'hrtf'
    $missing = @(Get-MissingDependencyFiles -Root $hrtfRoot `
        -RelativePaths @(Get-HrtfRequiredFiles -Configuration $Configuration))
    if ($missing.Count) {
        throw "Incomplete static SOFA dependencies. Run tools/准备Hrtf.ps1. Missing: $($missing -join ', ')"
    }
}

function Initialize-NativeDependencies {
    param(
        [Parameter(Mandatory = $true)][string]$ProjectRoot,
        [string]$DependencyRoot = '',
        [string]$DependencyWorkRoot = '',
        [string]$VcpkgExe = '',
        [string]$VcpkgSourceRoot = '',
        [ValidateSet('Debug', 'Release')][string]$Configuration = 'Release',
        [switch]$SkipPreparation,
        [switch]$SkipIamf,
        [switch]$SkipFfmpegRuntime
    )

    $toolsDirectory = Join-Path $ProjectRoot 'tools'
    $DependencyRoot = Get-NativeDependencyRoot -ProjectRoot $ProjectRoot -DependencyRoot $DependencyRoot
    if (-not [string]::IsNullOrWhiteSpace($DependencyWorkRoot)) {
        if (-not [IO.Path]::IsPathRooted($DependencyWorkRoot)) {
            $DependencyWorkRoot = Join-Path $ProjectRoot $DependencyWorkRoot
        }
        $DependencyWorkRoot = [IO.Path]::GetFullPath($DependencyWorkRoot)
    }
    $ffmpegRoot = Join-Path $DependencyRoot 'ffmpeg'
    $components = @(Get-FFmpegComponentNames -ProjectRoot $ProjectRoot)
    $ffmpegFiles = @('include\libavutil\avconfig.h')
    $ffmpegFiles += @(foreach ($component in $components) {
        $prefix = $component.Split('-')[0]
        "include\lib$prefix\$prefix.h"
        "lib\x64\$component.lib"
        if (-not $SkipFfmpegRuntime) { "bin\x64\$component.dll" }
    })
    $missing = @(Get-MissingDependencyFiles -Root $ffmpegRoot -RelativePaths $ffmpegFiles)
    if ($missing.Count -and -not $SkipPreparation) {
        $prepareArgs = @{ DependencyRoot = $DependencyRoot }
        if ($DependencyWorkRoot) {
            $prepareArgs.SourceDirectory = Join-Path $DependencyWorkRoot 'ffmpeg-source'
            $prepareArgs.DownloadDirectory = Join-Path $DependencyWorkRoot 'ffmpeg-download'
        }
        & (Join-Path $toolsDirectory '准备FFmpeg.ps1') @prepareArgs
        $missing = @(Get-MissingDependencyFiles -Root $ffmpegRoot -RelativePaths $ffmpegFiles)
    }
    if ($missing.Count) { throw "Incomplete FFmpeg dependencies. Run tools/准备FFmpeg.ps1. Missing: $($missing -join ', ')" }

    $librawRoot = Join-Path $DependencyRoot 'libraw'
    $librawFiles = @('include\libraw\libraw.h', 'include\libraw\libraw_alloc.h',
        'include\libraw\libraw_const.h', 'include\libraw\libraw_datastream.h',
        'include\libraw\libraw_internal.h', 'include\libraw\libraw_types.h',
        'include\libraw\libraw_version.h', 'lib\x64\libraw.lib', 'bin\x64\libraw.dll')
    $missing = @(Get-MissingDependencyFiles -Root $librawRoot -RelativePaths $librawFiles)
    if ($missing.Count -and -not $SkipPreparation) {
        $prepareArgs = @{ DependencyRoot = $DependencyRoot }
        if ($DependencyWorkRoot) { $prepareArgs.WorkRoot = Join-Path $DependencyWorkRoot 'libraw' }
        & (Join-Path $toolsDirectory '准备LibRaw.ps1') @prepareArgs
        $missing = @(Get-MissingDependencyFiles -Root $librawRoot -RelativePaths $librawFiles)
    }
    if ($missing.Count) { throw "Incomplete LibRaw dependencies. Run tools/准备LibRaw.ps1. Missing: $($missing -join ', ')" }

    $vcpkgInstallRoot = Join-Path $DependencyRoot 'vcpkg_installed'
    $vcpkgRoot = Join-Path $vcpkgInstallRoot 'x64-windows'
    $libDirectory = if ($Configuration -eq 'Debug') { 'debug\lib' } else { 'lib' }
    $binDirectory = if ($Configuration -eq 'Debug') { 'debug\bin' } else { 'bin' }
    $vcpkgFiles = @('include\ass\ass.h', 'include\libbluray\bluray.h', 'include\udfread\udfread.h',
        "$libDirectory\ass.lib", "$libDirectory\bluray.lib")
    $runtimeNames = @('ass-9.dll', 'bluray-4.dll', 'udfread-3.dll', 'libxml2.dll', 'iconv-2.dll', 'charset-1.dll',
        'brotlicommon.dll', 'brotlidec.dll', 'fribidi-0.dll', 'harfbuzz.dll')
    $runtimeNames += if ($Configuration -eq 'Debug') { @('bz2d.dll', 'freetyped.dll', 'libpng16d.dll', 'libzd.dll') } `
        else { @('bz2.dll', 'freetype.dll', 'libpng16.dll', 'libz.dll') }
    $vcpkgFiles += @($runtimeNames | ForEach-Object { "$binDirectory\$_" })
    $missing = @(Get-MissingDependencyFiles -Root $vcpkgRoot -RelativePaths $vcpkgFiles)
    if ($missing.Count -and -not $SkipPreparation) {
        $prepareArgs = @{ DependencyRoot = $DependencyRoot }
        if ($DependencyWorkRoot) { $prepareArgs.WorkRoot = Join-Path $DependencyWorkRoot 'vcpkg' }
        if ($VcpkgExe) { $prepareArgs.VcpkgExe = $VcpkgExe }
        if ($VcpkgSourceRoot) { $prepareArgs.VcpkgRoot = $VcpkgSourceRoot }
        & (Join-Path $toolsDirectory '准备Libass.ps1') @prepareArgs
        $missing = @(Get-MissingDependencyFiles -Root $vcpkgRoot -RelativePaths $vcpkgFiles)
    }
    if ($missing.Count) { throw "Incomplete libass/disc dependencies. Run tools/准备Libass.ps1. Missing: $($missing -join ', ')" }

    $hrtfRoot = Join-Path $DependencyRoot 'hrtf'
    $missing = @(Get-MissingDependencyFiles -Root $hrtfRoot `
        -RelativePaths @(Get-HrtfRequiredFiles -Configuration $Configuration))
    if ($missing.Count -and -not $SkipPreparation) {
        $prepareArgs = @{ DependencyRoot = $DependencyRoot }
        if ($DependencyWorkRoot) { $prepareArgs.WorkRoot = Join-Path $DependencyWorkRoot 'hrtf' }
        if ($VcpkgExe) { $prepareArgs.VcpkgExe = $VcpkgExe }
        if ($VcpkgSourceRoot) { $prepareArgs.VcpkgRoot = $VcpkgSourceRoot }
        & (Join-Path $toolsDirectory '准备Hrtf.ps1') @prepareArgs
        $missing = @(Get-MissingDependencyFiles -Root $hrtfRoot `
            -RelativePaths @(Get-HrtfRequiredFiles -Configuration $Configuration))
    }
    Assert-HrtfReady -ProjectRoot $ProjectRoot -DependencyRoot $DependencyRoot -Configuration $Configuration

    if (-not $SkipIamf) {
        $libiamfRoot = Join-Path $DependencyRoot 'libiamf'
        $missing = @(Get-MissingDependencyFiles -Root $libiamfRoot `
            -RelativePaths @(Get-LibiamfRequiredFiles -ProjectRoot $ProjectRoot -Configuration $Configuration `
                -IncludeDebugSymbols:(-not $SkipPreparation)))
        if ($missing.Count -and -not $SkipPreparation) {
            $prepareArgs = @{ DependencyRoot = $DependencyRoot; Configuration = $Configuration }
            if ($DependencyWorkRoot) { $prepareArgs.WorkRoot = Join-Path $DependencyWorkRoot 'libiamf' }
            & (Join-Path $toolsDirectory '准备Libiamf.ps1') @prepareArgs
        }
        Assert-LibiamfReady -ProjectRoot $ProjectRoot -DependencyRoot $DependencyRoot `
            -Configuration $Configuration `
            -IncludeDebugSymbols:(-not $SkipPreparation)
    }
}
