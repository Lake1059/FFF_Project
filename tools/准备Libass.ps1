param(
    [Parameter(Mandatory = $false)]
    [string]$VisualStudioDirectory = "",

    [Parameter(Mandatory = $false)]
    [ValidateSet("x64-windows")]
    [string]$Triplet = "x64-windows",

    [string]$DependencyRoot = "",
    [string]$WorkRoot = "",
    [string]$VcpkgExe = "",
    [string]$VcpkgRoot = ""
)

$ErrorActionPreference = "Stop"
$ProjectRoot = Split-Path -Parent $PSScriptRoot
$Manifest = Join-Path $ProjectRoot "vcpkg.json"
$DependencyRoot = if ([string]::IsNullOrWhiteSpace($DependencyRoot)) {
    Join-Path $ProjectRoot ".deps\native"
} elseif ([IO.Path]::IsPathRooted($DependencyRoot)) {
    [IO.Path]::GetFullPath($DependencyRoot)
} else {
    [IO.Path]::GetFullPath((Join-Path $ProjectRoot $DependencyRoot))
}
$InstallRoot = Join-Path $DependencyRoot "vcpkg_installed"
. (Join-Path $PSScriptRoot "Resolve-Toolchain.ps1")

function Add-ProcessPath {
    param([Parameter(Mandatory = $true)] [string]$Directory)

    if (-not (Test-Path -LiteralPath $Directory -PathType Container)) { return }
    $fullDirectory = [IO.Path]::GetFullPath($Directory).TrimEnd('\')
    $present = @($env:PATH -split ';' | Where-Object {
        -not [string]::IsNullOrWhiteSpace($_) -and
        [string]::Equals($_.Trim().Trim('"').TrimEnd('\'), $fullDirectory,
            [StringComparison]::OrdinalIgnoreCase)
    }).Count -ne 0
    if (-not $present) { $env:PATH = "$fullDirectory;$env:PATH" }
}

if (-not (Test-Path -LiteralPath $Manifest -PathType Leaf)) {
    throw "The vcpkg manifest was not found: $Manifest"
}

$preferredVsDirectory = if ([string]::IsNullOrWhiteSpace($VisualStudioDirectory)) {
    ""
} else {
    Get-VisualStudioInstallation -PreferredDirectory $VisualStudioDirectory
}
$visualStudioDirectory = Get-VisualStudioInstallation -PreferredDirectory $preferredVsDirectory
$vsDevCmd = Join-Path $visualStudioDirectory 'Common7\Tools\VsDevCmd.bat'
if (-not (Test-Path -LiteralPath $vsDevCmd -PathType Leaf)) {
    throw "Visual Studio developer command prompt was not found: $vsDevCmd"
}
$originalPath = $env:PATH
$originalForceSystemBinaries = $env:VCPKG_FORCE_SYSTEM_BINARIES
$originalVcpkgRoot = $env:VCPKG_ROOT
$originalVcpkgDownloads = $env:VCPKG_DOWNLOADS
$originalVcpkgBinarySources = $env:VCPKG_BINARY_SOURCES
try {
    if ($VcpkgRoot) {
        $env:VCPKG_ROOT = if ([IO.Path]::IsPathRooted($VcpkgRoot)) {
            [IO.Path]::GetFullPath($VcpkgRoot)
        } else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $VcpkgRoot)) }
    }
    $requestedVcpkgExe = if ([string]::IsNullOrWhiteSpace($VcpkgExe)) {
        ""
    } elseif ([IO.Path]::IsPathRooted($VcpkgExe)) {
        [IO.Path]::GetFullPath($VcpkgExe)
    } else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $VcpkgExe)) }
    $WorkRoot = if ([string]::IsNullOrWhiteSpace($WorkRoot)) {
        Join-Path $ProjectRoot '.tmp-tests\dependency-work\vcpkg'
    } elseif ([IO.Path]::IsPathRooted($WorkRoot)) {
        [IO.Path]::GetFullPath($WorkRoot)
    } else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $WorkRoot)) }
    $env:VCPKG_DOWNLOADS = Join-Path $WorkRoot "downloads"
    New-Item -ItemType Directory -Force -Path $env:VCPKG_DOWNLOADS | Out-Null
    # CMake/Ninja's MSVC compiler probe writes debug records through TEMP/TMP.
    # The host temp directory can deny MSBuildTemp creation, which surfaces as
    # cl.exe D8050; keep this child build's temporary files in the isolated work root.
    $vcpkgTempRoot = Join-Path $WorkRoot 'temporary'
    New-Item -ItemType Directory -Force -Path $vcpkgTempRoot | Out-Null
    $env:VCPKG_BINARY_SOURCES = "clear"
    $vcpkg = if ($requestedVcpkgExe) {
        $candidate = ConvertTo-ExistingFilePath $requestedVcpkgExe
        if ($null -eq $candidate) { throw "The specified vcpkg executable does not exist: $requestedVcpkgExe" }
        $candidate
    } else { Get-VcpkgTool -PreferredVisualStudioDirectory $preferredVsDirectory }
    if ([string]::IsNullOrWhiteSpace($VcpkgRoot) -and $requestedVcpkgExe) {
        $detectedRoot = Split-Path -Parent $vcpkg
        if ([IO.Path]::GetFileName($detectedRoot) -ieq 'bin') {
            $detectedRoot = Split-Path -Parent $detectedRoot
        }
        $env:VCPKG_ROOT = [IO.Path]::GetFullPath($detectedRoot)
    }
    $git = Get-GitTool -PreferredVisualStudioDirectory $preferredVsDirectory
    $cmake = Get-CMakeTool -PreferredVisualStudioDirectory $preferredVsDirectory -AllowMissing
    $ninja = Get-NinjaTool -PreferredVisualStudioDirectory $preferredVsDirectory -AllowMissing
    Add-ProcessPath -Directory (Split-Path -Parent $git)
    if ($null -ne $cmake) { Add-ProcessPath -Directory (Split-Path -Parent $cmake) }
    if ($null -ne $ninja) { Add-ProcessPath -Directory (Split-Path -Parent $ninja) }
    $env:VCPKG_FORCE_SYSTEM_BINARIES = "1"

    $gitVersionOutput = @(& $git --version)
    $gitExitCode = $LASTEXITCODE
    $gitVersion = $gitVersionOutput | Select-Object -First 1
    if ($gitExitCode -ne 0 -or [string]::IsNullOrWhiteSpace($gitVersion)) {
        throw "The selected Git executable could not run: $git"
    }
    $vcpkgGitOutput = @(& $vcpkg fetch git --x-stderr-status)
    $vcpkgGitExitCode = $LASTEXITCODE
    $vcpkgGit = $vcpkgGitOutput | Select-Object -Last 1
    if ($vcpkgGitExitCode -ne 0 -or [string]::IsNullOrWhiteSpace($vcpkgGit)) {
        throw "vcpkg could not resolve Git from the process environment. Git download is disabled."
    }
    $resolvedVcpkgGit = [IO.Path]::GetFullPath($vcpkgGit.Trim())
    if (-not [string]::Equals($resolvedVcpkgGit, [IO.Path]::GetFullPath($git),
        [StringComparison]::OrdinalIgnoreCase)) {
        throw "vcpkg resolved an unexpected Git executable: $resolvedVcpkgGit"
    }

    Write-Host "Using existing Git: $resolvedVcpkgGit ($gitVersion)"
    if ($null -eq $originalForceSystemBinaries) {
        Remove-Item Env:VCPKG_FORCE_SYSTEM_BINARIES -ErrorAction SilentlyContinue
    } else {
        $env:VCPKG_FORCE_SYSTEM_BINARIES = $originalForceSystemBinaries
    }
    New-Item -ItemType Directory -Force -Path $InstallRoot | Out-Null
    $installBatch = Join-Path $WorkRoot ('vcpkg-install-' + [guid]::NewGuid().ToString('N') + '.bat')
    $installToolDirectories = @($git, $cmake, $ninja) |
        Where-Object { -not [string]::IsNullOrWhiteSpace($_) } |
        ForEach-Object { Split-Path -Parent $_ } |
        Select-Object -Unique
    $installLines = @(
        '@echo off',
        ('set "TEMP={0}"' -f $vcpkgTempRoot),
        ('set "TMP={0}"' -f $vcpkgTempRoot),
        'set "PATH=%SystemRoot%\System32;%SystemRoot%;%SystemRoot%\System32\Wbem"',
        ('call "{0}" -no_logo -arch=x64 -host_arch=x64 >nul' -f $vsDevCmd),
        'if errorlevel 1 exit /b %ERRORLEVEL%',
        ('set "TEMP={0}"' -f $vcpkgTempRoot),
        ('set "TMP={0}"' -f $vcpkgTempRoot),
        ('set "PATH=%PATH%;{0}"' -f ($installToolDirectories -join ';')),
        ('set "VCPKG_ROOT={0}"' -f $env:VCPKG_ROOT),
        ('set "VCPKG_DOWNLOADS={0}"' -f $env:VCPKG_DOWNLOADS),
        ('set "VCPKG_BINARY_SOURCES={0}"' -f $env:VCPKG_BINARY_SOURCES),
        ('call "{0}" install "--triplet={1}" "--x-manifest-root={2}" "--x-install-root={3}" "--binarysource=clear"' -f `
            $vcpkg, $Triplet, $ProjectRoot, $InstallRoot),
        'exit /b %ERRORLEVEL%'
    )
    Set-Content -LiteralPath $installBatch -Value $installLines -Encoding ascii
    & $env:ComSpec /d /c ('call "{0}"' -f $installBatch)
    if ($LASTEXITCODE -ne 0) { throw "vcpkg could not prepare the native dependencies (exit code $LASTEXITCODE)." }
}
finally {
    $env:PATH = $originalPath
    if ($null -eq $originalForceSystemBinaries) {
        Remove-Item Env:VCPKG_FORCE_SYSTEM_BINARIES -ErrorAction SilentlyContinue
    } else {
        $env:VCPKG_FORCE_SYSTEM_BINARIES = $originalForceSystemBinaries
    }
    foreach ($entry in @(
        @{ Name = 'VCPKG_ROOT'; Value = $originalVcpkgRoot },
        @{ Name = 'VCPKG_DOWNLOADS'; Value = $originalVcpkgDownloads },
        @{ Name = 'VCPKG_BINARY_SOURCES'; Value = $originalVcpkgBinarySources }
    )) {
        if ($null -eq $entry.Value) { Remove-Item "Env:$($entry.Name)" -ErrorAction SilentlyContinue }
        else { [Environment]::SetEnvironmentVariable($entry.Name, $entry.Value, 'Process') }
    }
}

$TripletRoot = Join-Path $InstallRoot $Triplet
$RequiredFiles = @(
    (Join-Path $TripletRoot "include\ass\ass.h"),
    (Join-Path $TripletRoot "lib\ass.lib"),
    (Join-Path $TripletRoot "debug\lib\ass.lib"),
    (Join-Path $TripletRoot "include\libbluray\bluray.h"),
    (Join-Path $TripletRoot "include\udfread\udfread.h"),
    (Join-Path $TripletRoot "lib\bluray.lib"),
    (Join-Path $TripletRoot "debug\lib\bluray.lib")
)
foreach ($file in $RequiredFiles) {
    if (-not (Test-Path -LiteralPath $file -PathType Leaf)) {
        throw "The libass/disc packages are incomplete: $file"
    }
}

$RuntimeSets = @(
    @{
        Directory = (Join-Path $TripletRoot "bin")
        Files = @("brotlicommon.dll", "brotlidec.dll", "bz2.dll", "freetype.dll",
            "fribidi-0.dll", "harfbuzz.dll", "libpng16.dll", "libz.dll")
    },
    @{
        Directory = (Join-Path $TripletRoot "debug\bin")
        Files = @("brotlicommon.dll", "brotlidec.dll", "bz2d.dll", "freetyped.dll",
            "fribidi-0.dll", "harfbuzz.dll", "libpng16d.dll", "libzd.dll")
    }
)
$discDlls = @("bluray-4.dll", "udfread-3.dll", "libxml2.dll", "iconv-2.dll", "charset-1.dll")
foreach ($runtimeSet in $RuntimeSets) {
    $assRuntime = @(Get-ChildItem -LiteralPath $runtimeSet.Directory -Filter "ass-*.dll" -File)
    if ($assRuntime.Count -ne 1) {
        throw "Expected one versioned libass DLL under $($runtimeSet.Directory), found $($assRuntime.Count)."
    }
    foreach ($runtimeFile in ($runtimeSet.Files + $discDlls)) {
        $runtimePath = Join-Path $runtimeSet.Directory $runtimeFile
        if (-not (Test-Path -LiteralPath $runtimePath -PathType Leaf)) {
            throw "The libass/disc runtime dependency is missing: $runtimePath"
        }
    }
}

Write-Host "libass and disc Debug and Release files are ready under $TripletRoot"
