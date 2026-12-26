# 发布规范：禁止写系统缓存目录（%TEMP%\.net、DOTNET_BUNDLE_EXTRACT_BASE_DIR 等）。
# 单文件发布只内嵌托管程序集；所有原生 DLL 必须用 ExcludeFromSingleFile=true 留在 exe 同目录。
# 禁止 IncludeAllContentForSelfExtract / IncludeNativeLibrariesForSelfExtract=true：那会让 .NET 宿主
# 每次启动在系统缓存解压一份哈希目录，卸载后仍残留。
function Get-PublishOutputDirectory {
    param([string]$ProjectRoot, [string]$OutputDirectory, [string]$DefaultDirectory)
    if ([string]::IsNullOrWhiteSpace($OutputDirectory)) { $OutputDirectory = $DefaultDirectory }
    if (-not [IO.Path]::IsPathRooted($OutputDirectory)) { $OutputDirectory = Join-Path $ProjectRoot $OutputDirectory }
    $fullPath = [IO.Path]::GetFullPath($OutputDirectory)
    if ($fullPath -eq [IO.Path]::GetPathRoot($fullPath)) { throw "Publish output cannot be a drive root: $fullPath" }
    $fullPath.TrimEnd('\', '/')
}

function New-PublishStagingDirectory {
    $path = Join-Path ([IO.Path]::GetTempPath()) ('3F-publish-' + [Guid]::NewGuid().ToString('N'))
    (New-Item -ItemType Directory -Path $path).FullName
}

function Remove-PublishStagingDirectory {
    param([string]$Path)
    $directory = Get-Item -LiteralPath $Path -Force
    $tempRoot = (Resolve-Path -LiteralPath ([IO.Path]::GetTempPath())).ProviderPath.TrimEnd('\')
    if ($directory.Parent.FullName -ne $tempRoot -or $directory.Name -notmatch '^3F-publish-[0-9a-f]{32}$' -or
        $directory.Attributes.HasFlag([IO.FileAttributes]::ReparsePoint)) {
        throw "Unexpected publish staging path: $Path"
    }
    Remove-Item -LiteralPath $directory.FullName -Recurse -Force
}

function Assert-NoFdkAacClosure {
    param([string]$DllPath)
    if (-not (Test-Path -LiteralPath $DllPath -PathType Leaf)) {
        throw "Native DLL not found for fdk-aac closure check: $DllPath"
    }
    $bytes = [IO.File]::ReadAllBytes($DllPath)
    foreach ($encoding in @([Text.Encoding]::ASCII, [Text.Encoding]::Unicode)) {
        $text = $encoding.GetString($bytes)
        foreach ($needle in @('fdk-aac', 'aacDecoder_', 'FRANZHOFER')) {
            if ($text.IndexOf($needle, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
                throw "Public body contains fdk-aac closure marker '$needle': $DllPath"
            }
        }
    }
}

function Assert-NoDolbyHostBranding {
    param([string]$Directory)
    foreach ($name in @('FFF.Player.exe', 'FFF.Player.dll', 'FFF.Native.dll')) {
        $path = Join-Path $Directory $name
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { continue }
        $bytes = [IO.File]::ReadAllBytes($path)
        foreach ($encoding in @([Text.Encoding]::ASCII, [Text.Encoding]::Unicode, [Text.Encoding]::UTF8)) {
            $text = $encoding.GetString($bytes)
            foreach ($needle in @('Dolby', '杜比')) {
                if ($text.IndexOf($needle, [StringComparison]::OrdinalIgnoreCase) -ge 0) {
                    throw "Host body contains forbidden Dolby branding '$needle': $path"
                }
            }
        }
    }
}

function Assert-NoExternalPublishModules {
    param([string]$Directory)
    if (-not (Test-Path -LiteralPath $Directory -PathType Container)) { return }

    # A module is a separately licensed artifact, never part of the public 3FP
    # body. Reject the whole directory as well as any stray module/ticket file:
    # a production module can have an arbitrary DLL name and would otherwise
    # slip past the *ExternalModule* / *.Test.dll name checks.
    $forbiddenDirs = @(Get-ChildItem -LiteralPath $Directory -Directory -Recurse -Force |
        Where-Object { $_.Name -eq 'Modules' })
    if ($forbiddenDirs.Count) {
        throw "External module directory found in ${Directory}: $($forbiddenDirs.FullName -join ', ')"
    }

    $forbidden = @(Get-ChildItem -LiteralPath $Directory -File -Recurse -Force |
        Where-Object {
            $_.Name -like '*ExternalModule*.dll' -or
            $_.Name -like '*.Test.dll' -or
            $_.Name -like '*.ticket'
        })
    if ($forbidden.Count) { throw "External module artifacts found in ${Directory}: $($forbidden.FullName -join ', ')" }
}

function Publish-SingleExecutable {
    param([string]$StagingDirectory, [string]$OutputDirectory, [string]$Product,
        [string]$Framework, [switch]$AllowFrameworkMismatch)

    $entries = @(Get-ChildItem -LiteralPath $StagingDirectory -Force)
    $fileName = "$Product.exe"
    if ($entries.Count -ne 1 -or $entries[0].PSIsContainer -or $entries[0].Name -ne $fileName) {
        throw "Expected only $fileName in ${StagingDirectory}; found: $($entries.Name -join ', ')"
    }
    $pair = @{ OutputDirectory = $OutputDirectory; Product = $Product; Framework = $Framework; AllowMismatch = $AllowFrameworkMismatch }
    if (-not $AllowFrameworkMismatch) { Assert-ProductFrameworkPair @pair -CheckOnly }

    New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
    $executable = Join-Path $OutputDirectory $fileName
    $pending = Join-Path $OutputDirectory ("$fileName.new-" + [Guid]::NewGuid().ToString('N'))
    try {
        Copy-Item -LiteralPath $entries[0].FullName -Destination $pending
        if (Test-Path -LiteralPath $executable -PathType Leaf) {
            [IO.File]::Replace($pending, $executable, [NullString]::Value)
        } else {
            Move-Item -LiteralPath $pending -Destination $executable
        }
    }
    finally {
        if (Test-Path -LiteralPath $pending -PathType Leaf) { Remove-Item -LiteralPath $pending -Force }
    }
    Assert-ProductFrameworkPair @pair
    Write-Host "Single-file publish completed: $executable ($($entries[0].Length) bytes)"
}

function Publish-PortableExecutableSet {
    param([string]$StagingDirectory, [string]$OutputDirectory, [string]$Product,
        [string]$Framework, [switch]$AllowFrameworkMismatch)

    $entries = @(Get-ChildItem -LiteralPath $StagingDirectory -Force -File)
    $fileName = "$Product.exe"
    $launcher = @($entries | Where-Object { $_.Name -eq $fileName })
    $native = @($entries | Where-Object { $_.Extension -eq '.dll' })
    if ($launcher.Count -ne 1 -or $native.Count -eq 0) {
        throw "Expected $fileName with side-by-side native DLLs in ${StagingDirectory}; found: $($entries.Name -join ', ')"
    }
    $pair = @{ OutputDirectory = $OutputDirectory; Product = $Product; Framework = $Framework; AllowMismatch = $AllowFrameworkMismatch }
    if (-not $AllowFrameworkMismatch) { Assert-ProductFrameworkPair @pair -CheckOnly }

    New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
    $expected = @{}
    foreach ($entry in $entries) { $expected[$entry.Name] = $true }
    # Remove stale product binaries (for example the old self-extracting single-exe
    # layout or DLLs dropped from the product), but keep runtime data that lives
    # beside the exe: settings, playback progress, logs, AI subtitle data, etc.
    foreach ($existing in @(Get-ChildItem -LiteralPath $OutputDirectory -File -Force)) {
        if (-not $expected.ContainsKey($existing.Name) -and $existing.Extension -match '^\.(dll|exe)$') {
            Remove-Item -LiteralPath $existing.FullName -Force
        }
    }
    $executable = Join-Path $OutputDirectory $fileName
    $pending = Join-Path $OutputDirectory ("$fileName.new-" + [Guid]::NewGuid().ToString('N'))
    try {
        Copy-Item -LiteralPath $launcher[0].FullName -Destination $pending
        if (Test-Path -LiteralPath $executable -PathType Leaf) {
            [IO.File]::Replace($pending, $executable, [NullString]::Value)
        } else {
            Move-Item -LiteralPath $pending -Destination $executable
        }
    }
    finally {
        if (Test-Path -LiteralPath $pending -PathType Leaf) { Remove-Item -LiteralPath $pending -Force }
    }
    foreach ($entry in $entries) {
        if ($entry.Name -eq $fileName) { continue }
        Copy-Item -LiteralPath $entry.FullName -Destination (Join-Path $OutputDirectory $entry.Name) -Force
    }
    Assert-ProductFrameworkPair @pair
    $total = ($entries | Measure-Object -Property Length -Sum).Sum
    Write-Host "Portable publish completed: $OutputDirectory ($($entries.Count) files, $total bytes; native DLLs beside exe, no self-extract cache)"
}

function Assert-PlayerRawKernel {
    param([string]$ProjectRoot, [string]$Configuration)
    $kernel = Join-Path $ProjectRoot "FFF.Native\x64\$Configuration\FFF.Native.dll"
    $image = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($kernel))
    if (-not ($image.Contains('libraw.dll') -and $image.Contains('FFF3FP_GetRawInfo'))) {
        throw "发布中止：内核缺少 RAW 标识（libraw.dll / FFF3FP_GetRawInfo）：$kernel"
    }
}
