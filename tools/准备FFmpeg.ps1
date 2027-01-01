param(
    [Parameter(Mandatory = $false)]
    [string]$RuntimeSource = "",

    [Parameter(Mandatory = $false)]
    [string]$SourceDirectory = "",

    [Parameter(Mandatory = $false)]
    [string]$DownloadUrl = "https://github.com/FFmpeg-Builds/FFmpeg-Builds/releases/download/autobuild-2026-12-15-12-47/ffmpeg-n9.1-36-g6a99270c64-win64-lgpl-shared-9.1.zip",

    [Parameter(Mandatory = $false)]
    [string]$DownloadDirectory = "",

    [Parameter(Mandatory = $false)]
    [string]$DependencyRoot = "",

    [Parameter(Mandatory = $false)]
    [string]$ArchiveSha256 = "4a4ab99b0c347f704b1fbe8da31b162f58c336dfd19e4b1a496f63496cad70a0",

    [switch]$ForceDownload
)

$ErrorActionPreference = "Stop"

# 使用固定的 FFmpeg 9.1 release-branch 构建，与头文件提交和校验和配套。
# 保持 LGPL shared 变体；更换编码变体前应重新核对能力与分发许可。
$ProjectRoot = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot "Resolve-Toolchain.ps1")
. (Join-Path $PSScriptRoot "Resolve-NativeDependencies.ps1")
$DependencyRoot = Get-NativeDependencyRoot -ProjectRoot $ProjectRoot -DependencyRoot $DependencyRoot
$ThirdPartyDirectory = Join-Path $DependencyRoot "ffmpeg"
$SourceDirectory = if ([string]::IsNullOrWhiteSpace($SourceDirectory)) {
    Join-Path $ProjectRoot ".tmp-tests\dependency-work\ffmpeg-source"
} elseif ([IO.Path]::IsPathRooted($SourceDirectory)) {
    [IO.Path]::GetFullPath($SourceDirectory)
} else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $SourceDirectory)) }
$DownloadDirectory = if ([string]::IsNullOrWhiteSpace($DownloadDirectory)) {
    Join-Path $ProjectRoot ".tmp-tests\dependency-work\ffmpeg-download"
} elseif ([IO.Path]::IsPathRooted($DownloadDirectory)) {
    [IO.Path]::GetFullPath($DownloadDirectory)
} else { [IO.Path]::GetFullPath((Join-Path $ProjectRoot $DownloadDirectory)) }
$IncludeDirectory = Join-Path $ThirdPartyDirectory "include"
$LibraryDirectory = Join-Path $ThirdPartyDirectory "lib\x64"
$RuntimeDirectory = Join-Path $ThirdPartyDirectory "bin\x64"
$AvconfigHeader = Join-Path $IncludeDirectory "libavutil\avconfig.h"
$PinnedCommit = "6a99270c64693cc15df80e2fc8ce6b1628a954b5"
$Components = @(Get-FFmpegComponentNames -ProjectRoot $ProjectRoot)
$RuntimeFiles = @($Components | ForEach-Object { "$_.dll" })

function Invoke-Git {
    param(
        [Parameter(Mandatory = $true)] [string]$Executable,
        [Parameter(Mandatory = $true)] [string[]]$Arguments
    )

    & $Executable @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "Git command failed: $Executable $($Arguments -join ' ')"
    }
}

$Git = Get-GitTool

if ([string]::IsNullOrWhiteSpace($RuntimeSource) -and -not $ForceDownload -and
    -not (Get-MissingDependencyFiles -Root $RuntimeDirectory -RelativePaths $RuntimeFiles) -and
    (Test-Path -LiteralPath $AvconfigHeader -PathType Leaf)) {
    $RuntimeSource = $RuntimeDirectory
}
if ([string]::IsNullOrWhiteSpace($RuntimeSource)) {
    New-Item -ItemType Directory -Force -Path $DownloadDirectory | Out-Null
    $archiveName = Split-Path -Leaf ([Uri]$DownloadUrl).AbsolutePath
    if ([string]::IsNullOrWhiteSpace($archiveName)) { $archiveName = "ffmpeg-win64-shared.zip" }
    $archivePath = Join-Path $DownloadDirectory $archiveName
    $extractDirectory = Join-Path $DownloadDirectory "extracted"

    if ($ForceDownload -or -not (Test-Path -LiteralPath $archivePath)) {
        Invoke-WebRequest -Uri $DownloadUrl -OutFile $archivePath
    }
    $actualArchiveSha256 = (Get-FileHash -LiteralPath $archivePath -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($actualArchiveSha256 -ne $ArchiveSha256.ToLowerInvariant()) {
        throw "Unexpected SHA-256 for ${archiveName}: $actualArchiveSha256"
    }
    if ($ForceDownload -and (Test-Path -LiteralPath $extractDirectory)) {
        $downloadRoot = (Resolve-Path -LiteralPath $DownloadDirectory).ProviderPath
        $extractDirectory = (Resolve-Path -LiteralPath $extractDirectory).ProviderPath
        if ($extractDirectory -ne (Join-Path $downloadRoot 'extracted') -or
            (Get-Item -LiteralPath $extractDirectory -Force).Attributes.HasFlag([IO.FileAttributes]::ReparsePoint)) {
            throw "Unexpected FFmpeg extraction path: $extractDirectory"
        }
        Remove-Item -LiteralPath $extractDirectory -Recurse -Force
    }
    if (-not (Test-Path -LiteralPath $extractDirectory)) {
        Expand-Archive -LiteralPath $archivePath -DestinationPath $extractDirectory -Force
    }
    $RuntimeSource = $extractDirectory
}

$RuntimeSource = [IO.Path]::GetFullPath($RuntimeSource)
if (-not (Test-Path -LiteralPath $RuntimeSource -PathType Container)) {
    throw "FFmpeg runtime directory was not found: $RuntimeSource"
}

$sourceAvconfigHeaders = @(Get-ChildItem -LiteralPath $RuntimeSource -Filter "avconfig.h" -File -Recurse |
    Where-Object { $_.FullName -match '[\\/]include[\\/]libavutil[\\/]avconfig\.h$' })
if ($sourceAvconfigHeaders.Count -eq 1) {
    $SourceAvconfigHeader = $sourceAvconfigHeaders[0].FullName
} elseif (Test-Path -LiteralPath $AvconfigHeader -PathType Leaf) {
    # An already-staged runtime directory is a valid source only after this
    # generated public header has been prepared from the matching release ZIP.
    $SourceAvconfigHeader = $AvconfigHeader
} else {
    throw "The pinned FFmpeg release must provide include\libavutil\avconfig.h."
}

$SourceDlls = foreach ($name in $RuntimeFiles) {
    $files = @(Get-ChildItem -LiteralPath $RuntimeSource -Filter $name -File -Recurse)
    if ($files.Count -ne 1) { throw "Expected one $name under $RuntimeSource, found $($files.Count)." }
    $files[0]
}

if (-not (Test-Path -LiteralPath $SourceDirectory)) {
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $SourceDirectory) | Out-Null
    Invoke-Git -Executable $Git -Arguments @("clone", "https://github.com/FFmpeg/FFmpeg.git", $SourceDirectory)
}
$currentCommit = (& $Git -C $SourceDirectory rev-parse HEAD).Trim()
if ($LASTEXITCODE -ne 0) {
    throw "Could not read the FFmpeg source revision in $SourceDirectory"
}
if ($currentCommit -ne $PinnedCommit) {
    Invoke-Git -Executable $Git -Arguments @("-C", $SourceDirectory, "fetch", "origin", $PinnedCommit)
    Invoke-Git -Executable $Git -Arguments @("-C", $SourceDirectory, "checkout", "--detach", $PinnedCommit)
}

New-Item -ItemType Directory -Force -Path $IncludeDirectory, $LibraryDirectory, $RuntimeDirectory | Out-Null
foreach ($component in $Components) {
    $headers = 'lib' + $component.Split('-')[0]
    $Destination = Join-Path $IncludeDirectory $headers
    New-Item -ItemType Directory -Force -Path $Destination | Out-Null
    Get-ChildItem -LiteralPath (Join-Path $SourceDirectory $headers) -Filter "*.h" -File |
        Copy-Item -Destination $Destination -Force
}
if ([IO.Path]::GetFullPath($SourceAvconfigHeader) -ne [IO.Path]::GetFullPath($AvconfigHeader)) {
    Copy-Item -LiteralPath $SourceAvconfigHeader -Destination $AvconfigHeader -Force
}
Copy-Item -LiteralPath (Join-Path $SourceDirectory "COPYING.LGPLv2.1") -Destination $ThirdPartyDirectory -Force
Copy-Item -LiteralPath (Join-Path $SourceDirectory "COPYING.LGPLv3") -Destination $ThirdPartyDirectory -Force

$Dumpbin = Get-VisualCppTool -Name "dumpbin.exe"
$Lib = Get-VisualCppTool -Name "lib.exe"

foreach ($sourceDll in $SourceDlls) {
    $destination = Join-Path $RuntimeDirectory $sourceDll.Name
    if ($sourceDll.FullName -ne $destination) {
        Copy-Item -LiteralPath $sourceDll.FullName -Destination $destination -Force
    }
    $Dump = & $Dumpbin /nologo /exports $sourceDll.FullName
    if ($LASTEXITCODE -ne 0) { throw "Failed to read exports from $($sourceDll.FullName)" }
    $Symbols = $Dump | ForEach-Object {
        if ($_ -match '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]+\s+(\S+)\s*$') { $Matches[1] }
    }
    if (-not $Symbols) {
        throw "No exported symbols were found in $($SourceDll.FullName)"
    }

    $DefFile = Join-Path $LibraryDirectory ($sourceDll.BaseName + ".def")
    @("LIBRARY `"$($sourceDll.BaseName)`"", "EXPORTS") + $Symbols |
        Set-Content -LiteralPath $DefFile -Encoding ASCII
    & $Lib /nologo /machine:x64 "/def:$DefFile" "/out:$(Join-Path $LibraryDirectory ($sourceDll.BaseName + '.lib'))"
    if ($LASTEXITCODE -ne 0) {
        throw "Failed to generate $($sourceDll.BaseName).lib"
    }
}

Write-Host "FFmpeg 9.1 headers, import libraries, and runtime DLLs are ready."
Write-Host "FFmpeg runtime: $RuntimeDirectory"
