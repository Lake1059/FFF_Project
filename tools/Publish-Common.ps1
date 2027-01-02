# 发布规范：
# - 3FP 发布为单文件：FFF.Player.exe 内嵌托管程序集与全部原生 DLL，输出目录只放这一个 exe。
#   原生 DLL 经 Brotli 压缩后以 EmbeddedResource（NativeRuntime.*.br）编进 FFF.Player.dll，
#   启动时由 原生运行库自解包 解压写到 exe 同目录（FFF.Native 现有搜索序直接加载）。不使用
#   IncludeNativeLibrariesForSelfExtract / IncludeAllContentForSelfExtract，避免 .NET 宿主
#   把文件解到 %TEMP%\.net；也不要设置 DOTNET_BUNDLE_EXTRACT_BASE_DIR 指向用户目录。
# - 运行数据（设置、播放进度、AI 字幕、关键帧索引）写在 exe 同目录，
#   不写 %LOCALAPPDATA% 等用户数据目录。
# - 每次单文件发布都会现算最终 exe 的 SHA-256，写入同目录 <exe>.sha256
#   （`<小写十六进制>  FFF.Player.exe`，sha256sum 格式），并在发布输出中打印。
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
    # The legal NOTICE necessarily names third-party trademarks (Dolby, Dolby
    # Vision, Dolby Atmos, ...). Single-file builds embed NOTICE for the in-app
    # license viewer, so strip that exact notice text before rejecting branding
    # words in host UI/code.
    $noticePath = Join-Path (Split-Path -Parent $PSScriptRoot) 'licenses\NOTICE'
    $noticeLatin = if (Test-Path -LiteralPath $noticePath) {
        [Text.Encoding]::Latin1.GetString([IO.File]::ReadAllBytes($noticePath))
    } else { '' }
    foreach ($name in @('FFF.Player.exe', 'FFF.Player.dll', 'FFF.Native.dll')) {
        $path = Join-Path $Directory $name
        if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { continue }
        $bytes = [IO.File]::ReadAllBytes($path)
        if ($noticeLatin) {
            # Strip by raw bytes before decoding: the notice contains UTF-8
            # Chinese, so a text-level replace misses in ASCII/Unicode views.
            $raw = [Text.Encoding]::Latin1.GetString($bytes).Replace($noticeLatin, '')
            $bytes = [Text.Encoding]::Latin1.GetBytes($raw)
        }
        foreach ($encoding in @([Text.Encoding]::ASCII, [Text.Encoding]::Unicode, [Text.Encoding]::UTF8)) {
            $text = $encoding.GetString($bytes)
            # Match standalone branding words only. Single-file bundles contain
            # third-party metadata identifiers such as Vortice's DolbyAc2 /
            # WAVE_FORMAT_DOLBY_AC3_SPDIF, which are not host UI branding.
            if ([regex]::IsMatch($text,
                    '(?<![A-Za-z0-9_])(Dolby|杜比)(?![A-Za-z0-9_])',
                    [Text.RegularExpressions.RegexOptions]::IgnoreCase)) {
                throw "Host body contains forbidden Dolby branding: $path"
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

    Assert-NoExternalPublishModules -Directory $StagingDirectory
    Assert-NoDolbyHostBranding -Directory $StagingDirectory
    Assert-NoExternalPublishModules -Directory $OutputDirectory
    $entries = @(Get-ChildItem -LiteralPath $StagingDirectory -Force)
    $fileName = "$Product.exe"
    if ($entries.Count -ne 1 -or $entries[0].PSIsContainer -or $entries[0].Name -ne $fileName) {
        throw "Expected only $fileName in ${StagingDirectory}; found: $($entries.Name -join ', ')"
    }
    $pair = @{ OutputDirectory = $OutputDirectory; Product = $Product; Framework = $Framework; AllowMismatch = $AllowFrameworkMismatch }
    if (-not $AllowFrameworkMismatch) { Assert-ProductFrameworkPair @pair -CheckOnly }

    New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
    # The output folder is owned by publish: drop stale product binaries from
    # an older layout, but keep runtime data that lives beside the exe:
    # settings, playback progress, logs, AI subtitle data, etc.
    foreach ($existing in @(Get-ChildItem -LiteralPath $OutputDirectory -File -Force)) {
        if ($existing.Name -ne $fileName -and $existing.Extension -match '^\.(dll|exe)$') {
            Remove-Item -LiteralPath $existing.FullName -Force
        }
    }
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
    # 发布完成后对最终交付的 exe 现算哈希：用 SHA-256（.NET 走系统 CNG/SHA-NI 硬件加速，
    # 与内部原生运行库 manifest 的校验算法一致，Windows certutil/sha256sum/Get-FileHash
    # 都能直接复验），同时落一个 sha256sum 格式的旁路校验文件，发布日志也打印一份。
    $hash = (Get-FileHash -LiteralPath $executable -Algorithm SHA256).Hash.ToLowerInvariant()
    $sidecar = "$executable.sha256"
    [IO.File]::WriteAllText($sidecar, "$hash  $fileName`n", [Text.Encoding]::ASCII)
    Write-Host "Single-file publish completed: $executable ($($entries[0].Length) bytes)"
    Write-Host "SHA-256: $hash"
    Write-Host "SHA-256 file: $sidecar"
}

function Assert-PlayerRawKernel {
    param([string]$ProjectRoot, [string]$Configuration)
    $kernel = Join-Path $ProjectRoot "FFF.Native\x64\$Configuration\FFF.Native.dll"
    $image = [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes($kernel))
    if (-not ($image.Contains('libraw.dll') -and $image.Contains('FFF3FP_GetRawInfo'))) {
        throw "发布中止：内核缺少 RAW 标识（libraw.dll / FFF3FP_GetRawInfo）：$kernel"
    }
}
