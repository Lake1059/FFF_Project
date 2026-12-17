param(
    [string]$DependencyRoot = "",
    [string]$WorkRoot = "",
    [string]$VcpkgExe = "",
    [string]$VcpkgRoot = "",
    [string]$InstalledRoot = ""
)

$ErrorActionPreference = 'Stop'
$ProjectRoot = Split-Path -Parent $PSScriptRoot
$ManifestRoot = Join-Path $PSScriptRoot 'hrtf-vcpkg'
$Triplet = 'x64-windows-static-md'
$DependencyRoot = if ([string]::IsNullOrWhiteSpace($DependencyRoot)) {
    Join-Path $ProjectRoot '.deps\native'
} elseif ([IO.Path]::IsPathRooted($DependencyRoot)) {
    [IO.Path]::GetFullPath($DependencyRoot)
} else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $DependencyRoot)) }
$HrtfRoot = [IO.Path]::GetFullPath((Join-Path $DependencyRoot 'hrtf'))
$WorkRoot = if ([string]::IsNullOrWhiteSpace($WorkRoot)) {
    Join-Path $ProjectRoot '.tmp-tests\dependency-work\hrtf'
} elseif ([IO.Path]::IsPathRooted($WorkRoot)) {
    [IO.Path]::GetFullPath($WorkRoot)
} else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $WorkRoot)) }

if (-not (Test-Path -LiteralPath (Join-Path $ManifestRoot 'vcpkg.json') -PathType Leaf)) {
    throw "Pinned HRTF vcpkg manifest is missing: $ManifestRoot"
}

. (Join-Path $PSScriptRoot 'Resolve-Toolchain.ps1')
$oldPath = $env:PATH
$oldVcpkgRoot = $env:VCPKG_ROOT
$oldVcpkgDownloads = $env:VCPKG_DOWNLOADS
$oldVcpkgBinarySources = $env:VCPKG_BINARY_SOURCES
$oldForceSystemBinaries = $env:VCPKG_FORCE_SYSTEM_BINARIES
try {
    if ($InstalledRoot) {
        $PackageRoot = if ([IO.Path]::IsPathRooted($InstalledRoot)) {
            [IO.Path]::GetFullPath($InstalledRoot)
        } else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $InstalledRoot)) }
    } else {
        if (-not (Test-Path -LiteralPath $WorkRoot -PathType Container)) {
            New-Item -ItemType Directory -Path $WorkRoot | Out-Null
        }
        $tempRoot = Join-Path $WorkRoot 'temporary'
        $downloadRoot = Join-Path $WorkRoot 'downloads'
        New-Item -ItemType Directory -Force -Path $tempRoot,$downloadRoot | Out-Null
        $env:VCPKG_DOWNLOADS = $downloadRoot
        $env:VCPKG_BINARY_SOURCES = 'clear'

        $vcpkg = if ($VcpkgExe) {
            if ([IO.Path]::IsPathRooted($VcpkgExe)) { [IO.Path]::GetFullPath($VcpkgExe) }
            else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $VcpkgExe)) }
        } else { Get-VcpkgTool }
        if (-not (Test-Path -LiteralPath $vcpkg -PathType Leaf)) { throw "vcpkg executable not found: $vcpkg" }
        if ($VcpkgRoot) {
            $env:VCPKG_ROOT = if ([IO.Path]::IsPathRooted($VcpkgRoot)) {
                [IO.Path]::GetFullPath($VcpkgRoot)
            } else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $VcpkgRoot)) }
        } else {
            $detectedRoot = Split-Path -Parent $vcpkg
            if ([IO.Path]::GetFileName($detectedRoot) -ieq 'bin') { $detectedRoot = Split-Path -Parent $detectedRoot }
            $env:VCPKG_ROOT = [IO.Path]::GetFullPath($detectedRoot)
        }

        $git = Get-GitTool
        $cmake = Get-CMakeTool -AllowMissing
        $ninja = Get-NinjaTool -AllowMissing
        $toolDirectories = @($git,$cmake,$ninja) | Where-Object { $_ } |
            ForEach-Object { Split-Path -Parent $_ } | Select-Object -Unique
        $vs = Get-VisualStudioInstallation
        $vsDevCmd = Join-Path $vs 'Common7\Tools\VsDevCmd.bat'
        if (-not (Test-Path -LiteralPath $vsDevCmd -PathType Leaf)) { throw "VsDevCmd.bat not found: $vsDevCmd" }
        $PackageRoot = Join-Path $WorkRoot 'installed'
        $batch = Join-Path $WorkRoot 'install-hrtf.bat'
        $lines = @(
            '@echo off',
            ('set "TEMP={0}"' -f $tempRoot),
            ('set "TMP={0}"' -f $tempRoot),
            'set "PATH=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\Wbem"',
            ('call "{0}" -no_logo -arch=x64 -host_arch=x64 >nul' -f $vsDevCmd),
            'if errorlevel 1 exit /b %ERRORLEVEL%',
            ('set "TEMP={0}"' -f $tempRoot),
            ('set "TMP={0}"' -f $tempRoot),
            ('set "PATH=%PATH%;{0}"' -f ($toolDirectories -join ';')),
            ('set "VCPKG_ROOT={0}"' -f $env:VCPKG_ROOT),
            ('set "VCPKG_DOWNLOADS={0}"' -f $env:VCPKG_DOWNLOADS),
            'set "VCPKG_BINARY_SOURCES=clear"',
            'set "VCPKG_FORCE_SYSTEM_BINARIES="',
            ('call "{0}" install "--triplet={1}" "--x-manifest-root={2}" "--x-install-root={3}" --binarysource=clear' -f `
                $vcpkg,$Triplet,$ManifestRoot,$PackageRoot),
            'exit /b %ERRORLEVEL%'
        )
        Set-Content -LiteralPath $batch -Value $lines -Encoding ascii
        & $env:ComSpec /d /c ('call "{0}"' -f $batch)
        if ($LASTEXITCODE -ne 0) { throw "vcpkg HRTF dependency installation failed with exit code $LASTEXITCODE" }
    }

    $tripletRoot = Join-Path $PackageRoot $Triplet
    $required = @(
        'include\mysofa.h','include\mysofa_export.h',
        'lib\mysofa.lib','lib\libzs.lib','debug\lib\mysofa.lib','debug\lib\libzsd.lib',
        'share\libmysofa\copyright','share\zlib\copyright'
    )
    foreach ($relative in $required) {
        $source = Join-Path $tripletRoot $relative
        if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
            throw "The static SOFA package is incomplete: $source"
        }
    }

    $copies = @(
        @{ Source = 'include\mysofa.h'; Destination = 'include\mysofa.h' },
        @{ Source = 'include\mysofa_export.h'; Destination = 'include\mysofa_export.h' },
        @{ Source = 'lib\mysofa.lib'; Destination = 'lib\x64\mysofa.lib' },
        @{ Source = 'lib\libzs.lib'; Destination = 'lib\x64\libzs.lib' },
        @{ Source = 'debug\lib\mysofa.lib'; Destination = 'lib\x64\debug\mysofa.lib' },
        @{ Source = 'debug\lib\libzsd.lib'; Destination = 'lib\x64\debug\libzsd.lib' },
        @{ Source = 'share\libmysofa\copyright'; Destination = 'licenses\libmysofa-copyright.txt' },
        @{ Source = 'share\zlib\copyright'; Destination = 'licenses\zlib-copyright.txt' }
    )
    foreach ($copy in $copies) {
        $source = Join-Path $tripletRoot $copy.Source
        $destination = Join-Path $HrtfRoot $copy.Destination
        $parent = Split-Path -Parent $destination
        New-Item -ItemType Directory -Force -Path $parent | Out-Null
        if (Test-Path -LiteralPath $destination -PathType Leaf) {
            $before = (Get-FileHash -LiteralPath $destination -Algorithm SHA256).Hash
            $after = (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash
            if ($before -ne $after) { throw "Refusing to replace a different staged HRTF file: $destination" }
        } else {
            Copy-Item -LiteralPath $source -Destination $destination
        }
    }
    Write-Host "Static libmysofa 1.3.5 and zlib are ready under $HrtfRoot"
}
finally {
    $env:PATH = $oldPath
    foreach ($entry in @(
        @{ Name='VCPKG_ROOT'; Value=$oldVcpkgRoot },
        @{ Name='VCPKG_DOWNLOADS'; Value=$oldVcpkgDownloads },
        @{ Name='VCPKG_BINARY_SOURCES'; Value=$oldVcpkgBinarySources },
        @{ Name='VCPKG_FORCE_SYSTEM_BINARIES'; Value=$oldForceSystemBinaries }
    )) {
        if ($null -eq $entry.Value) { Remove-Item "Env:$($entry.Name)" -ErrorAction SilentlyContinue }
        else { [Environment]::SetEnvironmentVariable($entry.Name,$entry.Value,'Process') }
    }
}
