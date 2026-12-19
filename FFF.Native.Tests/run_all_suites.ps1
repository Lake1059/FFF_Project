<#
.SYNOPSIS
    自包含、路径相对的 3FP 原生测试矩阵：从干净 checkout 编译并运行 FFF.Native.Tests\*Tests.cpp。

.DESCRIPTION
    - 自动发现 FFF.Native.Tests 下的 *Tests.cpp（不写死清单）；
    - 用统一 MSVC 标志编译，产物输出到 FFF.Native.Tests\_out\；
    - 需要 HTTP 的套件由本脚本自行启动 http_range_server.py（源码硬编码 18865/18866），结束时终止；
    - 退出码判定：0=通过，3=跳过（必须有环境证据并在汇总中单列），其它=失败；
    - 汇总行：PASS=<n> SKIP=<n> FAIL=<n> BUILD_FAIL=<n>，有失败时以非 0 退出。

.PARAMETER Filter
    按源码文件名（不含扩展名）正则过滤，例如 -Filter StepGate。

.PARAMETER SkipSeek
    跳过标记为 seek 相关的套件；只影响这些套件，不会整体跳过其它套件。

.PARAMETER TimeoutSec
    单个套件运行超时（秒）；超时判失败而不是挂死。默认 120。

.PARAMETER BuildTimeoutSec
    单个套件编译超时（秒）；超时判 BUILD_FAIL。默认 180。

.EXAMPLE
    pwsh FFF.Native.Tests\run_all_suites.ps1 -Filter StepGate
    pwsh FFF.Native.Tests\run_all_suites.ps1 -SkipSeek -TimeoutSec 60
#>
param(
    [string]$Filter = "",
    [switch]$SkipSeek,
    [ValidateRange(1, 3600)]
    [int]$TimeoutSec = 120,
    [ValidateRange(1, 3600)]
    [int]$BuildTimeoutSec = 180
)

$ErrorActionPreference = "Stop"

# ---- 路径解析（全部相对仓库根，不写死绝对路径） ----
$ScriptDir = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
$TestsDir  = $ScriptDir
$RepoRoot  = [IO.Path]::GetFullPath((Join-Path $ScriptDir ".."))
$NativeDir = Join-Path $RepoRoot "FFF.Native"
$ReleaseDir = Join-Path $NativeDir "x64\Release"
$LibPath  = Join-Path $ReleaseDir "FFF.Native.lib"
$OutDir   = Join-Path $TestsDir "_out"
$BuildDir = Join-Path $OutDir "build"
$TmpDir   = Join-Path $OutDir "tmp"
$AssetsDir = Join-Path $TestsDir "assets"
$MediaFixtureGenerator = Join-Path $TestsDir "generate_media_fixtures.ps1"
$HttpServer = Join-Path $TestsDir "http_range_server.py"
$SeekSkipRunner = Join-Path $TestsDir "run_seek_skip_tests.py"
# HighRttCommandTests / RttSeekTests both write the latency file named by their
# second argument. Point every latency suite and the HTTP server at the same
# file so the delay the test writes is the delay the origin actually serves.
$LatencyFile = Join-Path $TmpDir "server-latency.txt"
# P3P4AdvancedTests uses the origin's request counter to prove that a DASH
# prefetch is not amplified into one request per 64 KiB block.
$HttpStatsFile = Join-Path $TmpDir "http-server-stats.txt"

$ffmpegInclude = Join-Path $RepoRoot "third_party\ffmpeg\include"
$ffmpegLibDir  = Join-Path $RepoRoot "third_party\ffmpeg\lib\x64"
$ffmpegBin     = Join-Path $RepoRoot "third_party\ffmpeg\bin\x64"
$vcpkgBin      = Join-Path $RepoRoot "third_party\vcpkg_installed\x64-windows\bin"
$FfmpegExe     = $env:FFF_FFMPEG_EXE
if ([string]::IsNullOrWhiteSpace($FfmpegExe)) { $FfmpegExe = Join-Path $ffmpegBin "ffmpeg.exe" }
if (-not (Test-Path $FfmpegExe)) {
    $pathFfmpeg = Get-Command ffmpeg -CommandType Application -ErrorAction SilentlyContinue |
        Select-Object -First 1
    if ($pathFfmpeg) { $FfmpegExe = $pathFfmpeg.Source }
}

foreach ($dir in @($OutDir, $BuildDir, $TmpDir)) {
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
}
# The matrix may run under an account whose inherited TEMP points at
# C:\Windows\TEMP, which is not writable for normal users. Pin all generated
# test files to the repository output tree instead of relying on the caller.
$env:TEMP = $TmpDir
$env:TMP = $TmpDir

# ---- 套件登记表 ----
# Kind: Pure=头文件/纯算法；Native=链接 FFF.Native.lib；Http=需要本地 HTTP 服务；
#       Media=需要本地素材；Fixture=需要生成的夹具目录；Runner=由 Python runner
#       自建夹具并编译运行（脚本名见 Runner 字段）。
# Seek: 是否属于 seek 相关套件（受 -SkipSeek 控制）。
# LinkLib: 是否链接 FFF.Native.lib。
# FfmpegLibs: 链接的 FFmpeg 导入库（相对 third_party\ffmpeg\lib\x64）。
# SysLibs: 链接的系统库（winhttp/psapi 等）。
# Extra: 除主 cpp 外一起编译的源文件（相对 FFF.Native 目录）。
# Args: 命令行参数；占位符 {BaseUrl} {Media} {FixtureDir} {Counter} {Latency} {MediaDir}。
# Runner: Kind=Runner 时执行的 Python runner（相对 FFF.Native.Tests）；缺省沿用
#       run_seek_skip_tests.py。
$Suites = @(
    # ---- Pure：干净 checkout 即可编译运行 ----
    @{ Name = "StepGateTests";          Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "DashParserTests";        Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Stream\DashManifest.cpp"); Args = @() },
    @{ Name = "DashSegmentPlanTests";    Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Stream\DashManifest.cpp"); Args = @() },
    @{ Name = "HlsParserTests";         Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Stream\HlsPlaylist.cpp"); Args = @() },
    @{ Name = "P1SourcesTests";         Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\IO\FileMediaSource.cpp"); Args = @() },
    @{ Name = "PlacementPolicyTests";   Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "PlaybackTimeMathTests";  Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "VrrPolicyTests";         Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "D3D12DirectImportPolicyTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    # CopyFrame on D3D11/D3D12: real 8/10/16-bit output, SDR/HDR, domain-2,
    # text/bitmap overlays, buffer contracts and presentation-state restoration.
    @{ Name = "ScreenshotReadbackTests"; Kind = "Runner"; Seek = $false; TimeoutSec = 360; LinkLib = $true; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("--ffmpeg", "{FFmpeg}"); Runner = "run_screenshot_readback_tests.py" },
    @{ Name = "RouteBudgetTests";       Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "SegmentCacheTests";      Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "PacketCacheTests";       Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avcodec-63.lib", "avutil-61.lib"); SysLibs = @(); Extra = @("3FP\IO\PacketCache.cpp"); Args = @() },
    @{ Name = "IoV2Tests";              Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MembudgetMathTests";     Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    # D3D12DirectImportRenderTests: hardware decode + shader, owned copy vs direct SRV.
    @{ Name = "D3D12DirectImportRenderTests"; Kind = "Media"; Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @("dxgi.lib", "user32.lib"); Extra = @(); Args = @("{Media}\slow-test.mp4") },

    # ---- 需要原生库 / HTTP / 素材 / 夹具 ----
    # ApiProbeTests: 本地夹具 slow-test.mp4（相对 exe 的 ..\assets）；HTTP 用例硬编码 127.0.0.1:9。
    @{ Name = "ApiProbeTests";          Kind = "Media";   Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "ColorTransformPayloadTests"; Kind = "Pure"; Seek = $false; LinkLib = $true; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    # CacheSeekTests: 本地素材路径 argv[1]。
    @{ Name = "CacheSeekTests";         Kind = "Media";   Seek = $true;  LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{Media}\slow-test.mp4") },
    # CommandStormTests: argv[1]=URL，argv[2]=seek 次数，argv[3]=eof/stall 子模式（缺省默认）。
    # 内部 seek 目标 5/30/55s，必须用 60s 的 slow-test.mp4（test.mp4 仅 5s，落点永远到不了 30s）。
    @{ Name = "CommandStormTests";      Kind = "Http";    Seek = $true;  LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{BaseUrl}/slow-test.mp4") },
    @{ Name = "DynamicRouteBudgetTests";Kind = "Http";    Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{BaseUrl}/test.mp4") },
    # HighRttCommandTests: argv[1]=URL，argv[2]=延迟计数文件。
    # HighRttCommandTests deliberately opens through a 30 s origin delay; its
    # own deadline is 180 s, so the generic 120 s matrix budget is too tight.
    @{ Name = "HighRttCommandTests";    Kind = "Http";    Seek = $true;  TimeoutSec = 300; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{BaseUrl}/slow-test.mp4", "{Latency}") },
    # HlsSegmentTests: argv[1]=local byte-exact reference; AES/Loader self-tests
    # fetch the same fixture from hardcoded 127.0.0.1:18865/test.mp4.
    @{ Name = "HlsSegmentTests";        Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avutil-61.lib"); SysLibs = @("winhttp.lib"); Extra = @("3FP\Stream\HlsSegmentLoader.cpp", "3FP\IO\HttpMediaSource.cpp", "Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @("{Media}\test.mp4") },
    # HlsSessionTests: argv[1]=播放列表 URL，argv[2]=LIVE（缺省 VOD）。
    @{ Name = "HlsSessionTests";        Kind = "Http";    Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{BaseUrl}/hls-test/playlist.m3u8") },
    @{ Name = "HttpDemuxTests";         Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avformat-63.lib", "avcodec-63.lib", "avutil-61.lib", "swresample-7.lib"); SysLibs = @("winhttp.lib"); Extra = @("Shared\Ffmpeg\HttpMediaReader.cpp", "Shared\Ffmpeg\SharedFileInput.cpp", "Shared\Ffmpeg\IocpMediaReader.cpp"); Args = @("{BaseUrl}/test.mp4") },
    # HttpExtremeTests: argv[1]=base-url，argv[2]=子模式 truncated/disconnected/no_range/...，argv[3]=本地对照文件。
    @{ Name = "HttpExtremeTests";       Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avutil-61.lib"); SysLibs = @("winhttp.lib"); Extra = @("3FP\IO\HttpMediaSource.cpp", "Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @("{BaseUrl}", "no_range", "{Media}\test.mp4") },
    # HttpMediaReaderTests: argv[1]=URL，argv[2]=本地对照文件。
    @{ Name = "HttpMediaReaderTests";   Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @("winhttp.lib"); Extra = @("Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @("{BaseUrl}/test.mp4", "{Media}\test.mp4") },
    # HttpMediaSourceTests: 硬编码 127.0.0.1:18865/test.mp4，argv[1]=本地对照文件。
    @{ Name = "HttpMediaSourceTests";   Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avutil-61.lib"); SysLibs = @("winhttp.lib"); Extra = @("3FP\IO\HttpMediaSource.cpp", "Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @("{Media}\test.mp4") },
    # HlsDemuxTests: 硬编码 127.0.0.1:18866/hls-test/playlist.m3u8。
    @{ Name = "HlsDemuxTests";          Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avformat-63.lib", "avcodec-63.lib", "avutil-61.lib"); SysLibs = @("winhttp.lib"); Extra = @("Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @() },
    # DashDemuxTests: 硬编码 127.0.0.1:18866/dash-test/manifest.mpd。
    @{ Name = "DashDemuxTests";         Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avformat-63.lib", "avcodec-63.lib", "avutil-61.lib"); SysLibs = @(); Extra = @(); Args = @() },
    # P2ThreadTests: its first seek targets 20 s, so the source must be at least
    # 60 s. The HTTP variant closes and immediately reopens the same origin;
    # this test is about session command threading, so use the local 60 s file
    # and leave network command coverage to CommandStorm/HighRtt.
    @{ Name = "P2ThreadTests";          Kind = "Media";   Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{Media}\slow-test.mp4") },
    # P3P4AdvancedTests: argv[1]=local DASH manifest, argv[2]=local HLS
    # playlist, argv[3]=URL used to resolve DASH segment URLs, argv[4]=request
    # counter. The test reads the manifests from disk; a URL in argv[1] cannot
    # be opened by std::ifstream.
    @{ Name = "P3P4AdvancedTests";      Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avformat-63.lib", "avcodec-63.lib", "avutil-61.lib"); SysLibs = @("winhttp.lib"); Extra = @("3FP\Stream\HlsLiveWindow.cpp", "3FP\Stream\HlsPlaylist.cpp", "3FP\Stream\HlsSegmentLoader.cpp", "3FP\Stream\DashManifest.cpp", "3FP\Stream\DashAvailability.cpp", "3FP\Stream\DashSegmentSource.cpp", "3FP\IO\HttpMediaSource.cpp", "Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @("{Media}\dash-test\manifest.mpd", "{Media}\hls-test\playlist.m3u8", "{BaseUrl}/dash-test/manifest.mpd", "{Counter}") },
    @{ Name = "RealtimeSessionTests";  Kind = "Http";    Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{BaseUrl}/realtime-test.mp4") },
    # RouteAdmissionTests: 内部 OpenLocal 打开本地夹具，无参数。
    @{ Name = "RouteAdmissionTests";    Kind = "Media";   Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    # RouteStressTests: argv[1]=URL，argv[2]=路数，argv[3]=cpu/gpu，argv[4]=播放秒数。
    @{ Name = "RouteStressTests";       Kind = "Http";    Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{BaseUrl}/hls-test/playlist.m3u8", "9", "cpu", "2") },
    # RttSeekTests: argv[1]=URL，argv[2]=延迟文件，argv[3]=延迟秒。
    @{ Name = "RttSeekTests";           Kind = "Http";    Seek = $true;  LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{BaseUrl}/slow-test.mp4", "{Latency}", "0.05") },
    # SingleRoutePauseTests: argv[1]=URL，argv[2]=cpu/gpu，argv[3]=播放秒，argv[4]=暂停秒。
    @{ Name = "SingleRoutePauseTests";  Kind = "Http";    Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{BaseUrl}/hls-test/playlist.m3u8", "cpu", "3", "2") },
    # IccParserTests: 额外编译 IccProfileParser.cpp；argv[1]=夹具目录（由 icc/make_icc_fixtures.py 生成）。
    @{ Name = "IccParserTests";         Kind = "Fixture"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Core\IccProfileParser.cpp"); Args = @("{FixtureDir}") },
    # SeekSkipTests: the fixture corpus is generated by run_seek_skip_tests.py
    # (three clips inside a temporary directory) and the runner compiles and
    # executes SeekSkipTests against the release DLL. This is a Runner suite:
    # it has no prebuilt exe and must not be handed the empty {MediaDir}.
    @{ Name = "SeekSkipTests";          Kind = "Runner";  Seek = $true;  TimeoutSec = 300; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("--ffmpeg", "{FFmpeg}") },
    # InputPacketPumpTests: argv[1]=可被 avformat 打开的本地文件；不链接 FFF.Native.lib。
    @{ Name = "InputPacketPumpTests";   Kind = "Media";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avformat-63.lib", "avcodec-63.lib", "avutil-61.lib"); SysLibs = @(); Extra = @("3FP\IO\InputPacketPump.cpp"); Args = @("{Media}\test.mp4") },
    # ConcurrencyTests: argv[1]=本地素材，argv[2]=base-url，argv[3]=对照夹具；不链接 FFF.Native.lib。
    @{ Name = "ConcurrencyTests";       Kind = "Http";      Seek = $false; LinkLib = $false; FfmpegLibs = @("avformat-63.lib", "avcodec-63.lib", "avutil-61.lib"); SysLibs = @("winhttp.lib"); Extra = @("3FP\IO\InputPacketPump.cpp", "Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @("{Media}\test.mp4", "{BaseUrl}/test.mp4", "{Media}\test.mp4") },
    # MemoryPauseTests: 内部 exe 相对路径打开 assets\slow-test.mp4，无参数；链接原生库 + psapi。
    @{ Name = "MemoryPauseTests";      Kind = "Media";     Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @("psapi.lib"); Extra = @(); Args = @() },
    # MediaDurationProbeTests: runner 用 ffmpeg 自建夹具（mp4/mkv/wav/gif/jpg/坏文件），编译
    # MediaDurationProbeTests.cpp 后对着发布 DLL 跑 FFF3FP_ProbeMediaDuration，并与播放会话
    # 自己发布的时长逐条对照（列表时长城与进度条总量不得分歧）。
    @{ Name = "MediaDurationProbeTests"; Kind = "Runner";  Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("--ffmpeg", "{FFmpeg}"); Runner = "run_media_duration_probe_tests.py" }
)

# ---- 工具发现 ----
function Find-Vcvars {
    $patterns = @(
        "$env:ProgramFiles\Microsoft Visual Studio\*\*\VC\Auxiliary\Build\vcvars64.bat",
        "${env:ProgramFiles(x86)}\Microsoft Visual Studio\*\*\VC\Auxiliary\Build\vcvars64.bat"
    )
    foreach ($p in $patterns) {
        $hits = @(Resolve-Path $p -ErrorAction SilentlyContinue)
        if ($hits.Count -gt 0) { return $hits[0].Path }
    }
    return $null
}

$vcvars = Find-Vcvars
# 解析一次 python 绝对路径，子进程直接用该路径，不依赖子 shell 的 PATH。
$python = $null
$pyCmd = Get-Command python -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
if ($pyCmd) {
    $python = $pyCmd.Source
    if ($python -and -not [IO.Path]::IsPathRooted($python)) {
        $python = (Resolve-Path $python -ErrorAction SilentlyContinue).Path
    }
}
if (-not $python) {
    # A normal per-user Python install is often deliberately absent from PATH
    # in build shells. Discover the installed interpreter without depending on
    # the WindowsApps execution alias or a machine-specific absolute path.
    $pythonRoots = @(
        (Join-Path $env:LOCALAPPDATA "Programs\Python"),
        (Join-Path $env:ProgramFiles "Python*"),
        (Join-Path ${env:ProgramFiles(x86)} "Python*")
    ) | Where-Object { $_ }
    foreach ($root in $pythonRoots) {
        $candidate = $null
        $resolvedRoots = Resolve-Path -Path $root -ErrorAction SilentlyContinue
        foreach ($resolvedRoot in $resolvedRoots) {
            $candidates = @(
                (Join-Path $resolvedRoot.Path "python.exe"),
                (Join-Path $resolvedRoot.Path "*\python.exe")
            )
            $candidate = Get-Item -Path $candidates -ErrorAction SilentlyContinue |
                Where-Object { -not $_.PSIsContainer } |
                Sort-Object FullName -Descending | Select-Object -First 1
            if ($candidate) { break }
        }
        if ($candidate) { $python = $candidate.FullName; break }
    }
}

# ---- HTTP 服务（懒启动，结束统一终止） ----
$script:HttpProcesses = New-Object System.Collections.Generic.List[object]
$script:HttpPort = 0
$script:HttpBaseUrl = ""
$script:HttpUnavailable = $false
$script:HttpFailReason = ""

function Get-HttpLogText {
    param($OutLog, $ErrLog)
    $lines = @()
    foreach ($l in @($OutLog, $ErrLog)) {
        if ($l -and (Test-Path $l)) {
            $t = Get-Content $l -Raw -ErrorAction SilentlyContinue
            if ($t) { $lines += "[$([IO.Path]::GetFileName($l))] $t" }
        }
    }
    if ($lines.Count -eq 0) { return "(无 stdout/stderr 输出)" }
    return ($lines -join "`n")
}

function Test-HttpPortReady {
    param([int]$Port)
    # 先做 TCP 连接探测。
    $tcp = New-Object Net.Sockets.TcpClient
    try {
        $iar = $tcp.BeginConnect("127.0.0.1", $Port, $null, $null)
        if (-not $iar.AsyncWaitHandle.WaitOne(800)) { return $false }
        $tcp.EndConnect($iar)
    } catch { return $false }
    finally { $tcp.Close() }
    # 再做 GET 探测：服务只实现 do_GET，HEAD 会返回 501，不能用 HEAD 判就绪。
    try {
        $resp = Invoke-WebRequest -Uri "http://127.0.0.1:$Port/test.mp4" -Method Get -TimeoutSec 2 -UseBasicParsing
        return ($resp.StatusCode -eq 200 -or $resp.StatusCode -eq 206)
    } catch { return $false }
}

function Start-HttpServer {
    if ($script:HttpUnavailable) { return $false }
    if ($script:HttpProcesses.Count -gt 0) { return $true }
    if (-not (Test-Path $HttpServer)) {
        $script:HttpFailReason = "缺少 HTTP 服务脚本：$HttpServer"
        $script:HttpUnavailable = $true
        Write-Warning $script:HttpFailReason
        return $false
    }
    if (-not $python) {
        $script:HttpFailReason = "未找到 python 解释器，无法启动 http_range_server.py"
        $script:HttpUnavailable = $true
        Write-Warning $script:HttpFailReason
        return $false
    }
    if (-not (Test-Path $AssetsDir)) {
        $script:HttpFailReason = "缺少测试素材目录：$AssetsDir"
        $script:HttpUnavailable = $true
        Write-Warning $script:HttpFailReason
        return $false
    }

    # 源码内硬编码 18865 / 18866 两个端口；argv 驱动的套件用 18865 作为 BaseUrl。
    $ports = @(18865, 18866)
    $script:HttpPort = 18865
    $script:HttpBaseUrl = "http://127.0.0.1:$($script:HttpPort)"
    # The latency suites write their requested delay into this file and the
    # origin reads it on every request. Start at zero so unrelated suites that
    # share port 18865 are not accidentally delayed by a previous test.
    Set-Content -LiteralPath $LatencyFile -Value "0" -Encoding ASCII

    foreach ($port in $ports) {
        # 端口上已有可用服务（残留实例 / 同机并行任务）：直接复用，不再重复启动抢占端口。
        if (Test-HttpPortReady $port) {
            $script:HttpProcesses.Add([pscustomobject]@{ Process = $null; Port = $port; Out = $null; Err = $null })
            continue
        }
        $outLog = Join-Path $TmpDir "http_server-$port.out.log"
        $errLog = Join-Path $TmpDir "http_server-$port.err.log"
        $serverArgs = @("`"$HttpServer`"", "--root", "`"$AssetsDir`"", "--port", "$port")
        if ($port -eq 18865) {
            $serverArgs += @("--latency-file", "`"$LatencyFile`"", "--stats-file", "`"$HttpStatsFile`"")
        }
        $proc = Start-Process -FilePath $python -ArgumentList $serverArgs `
            -RedirectStandardOutput $outLog -RedirectStandardError $errLog -PassThru -WindowStyle Hidden
        $script:HttpProcesses.Add([pscustomobject]@{ Process = $proc; Port = $port; Out = $outLog; Err = $errLog })
    }

    # 就绪探测：TCP 连接 + GET，500ms 间隔，最长 10s，循环重试而非一次判定。
    $ready = $false
    for ($i = 0; $i -lt 20; $i++) {
        Start-Sleep -Milliseconds 500
        $dead = @($script:HttpProcesses | Where-Object { $_.Process -and $_.Process.HasExited })
        if ($dead.Count -gt 0) { break }
        $allReady = $true
        foreach ($entry in $script:HttpProcesses) {
            if (-not (Test-HttpPortReady $entry.Port)) { $allReady = $false; break }
        }
        if ($allReady) { $ready = $true; break }
    }

    if (-not $ready) {
        $logParts = @()
        foreach ($entry in $script:HttpProcesses) {
            if ($entry.Process) {
                $code = if ($entry.Process.HasExited) { "退出码 $($entry.Process.ExitCode)" } else { "仍在运行" }
                $logParts.Add("[$($entry.Port)] $code`n" + (Get-HttpLogText $entry.Out $entry.Err))
            } else {
                $logParts.Add("[$($entry.Port)] 复用既有服务（探测未通过）")
            }
        }
        $logs = $logParts -join "`n---`n"
        $script:HttpFailReason = "HTTP 服务 10s 内未就绪；进程日志：`n$logs"
        foreach ($entry in $script:HttpProcesses) {
            if ($entry.Process -and -not $entry.Process.HasExited) { Stop-Process -Id $entry.Process.Id -Force -ErrorAction SilentlyContinue }
        }
        $script:HttpProcesses.Clear()
        $script:HttpUnavailable = $true
        Write-Warning $script:HttpFailReason
        return $false
    }
    return $true
}

function Stop-HttpServer {
    foreach ($entry in $script:HttpProcesses) {
        if ($entry.Process -and -not $entry.Process.HasExited) {
            Stop-Process -Id $entry.Process.Id -Force -ErrorAction SilentlyContinue
        }
    }
    $script:HttpProcesses.Clear()
}

function Ensure-MediaFixtures {
    param([bool]$Streaming)
    $key = if ($Streaming) { "streaming" } else { "local" }
    if ($script:MediaFixturesReady.ContainsKey($key)) { return $true }
    if (-not (Test-Path -LiteralPath $MediaFixtureGenerator -PathType Leaf)) {
        $script:MediaFixtureFailReason = "缺少媒体夹具生成器：$MediaFixtureGenerator"
        return $false
    }
    try {
        & $MediaFixtureGenerator -Ffmpeg $FfmpegExe -OutDir $AssetsDir -Streaming:$Streaming
        $required = @("test.mp4", "slow-test.mp4")
        if ($Streaming) { $required += @("realtime-test.mp4", "hls-test\playlist.m3u8", "dash-test\manifest.mpd") }
        foreach ($file in $required) {
            if (-not (Test-Path -LiteralPath (Join-Path $AssetsDir $file) -PathType Leaf)) {
                throw "生成器未产出 $file"
            }
        }
        $script:MediaFixturesReady[$key] = $true
        $script:MediaFixturesReady["local"] = $true
        return $true
    } catch {
        $script:MediaFixtureFailReason = $_.Exception.Message
        return $false
    }
}

# ---- 编译 ----
function Invoke-Build {
    param($Suite)

    $stem = $Suite.Name
    $source = Join-Path $TestsDir "$stem.cpp"
    if (-not (Test-Path $source)) { return @{ Ok = $false; Reason = "源码不存在：$stem.cpp" } }

    $exe = Join-Path $OutDir "$stem.exe"
    if (Test-Path $exe) { Remove-Item -LiteralPath $exe -Force -ErrorAction SilentlyContinue }
    $bat = Join-Path $BuildDir "$stem.bat"

    $includes = "/I`"$NativeDir`""
    if (Test-Path $ffmpegInclude) { $includes += " /I`"$ffmpegInclude`"" }

    $sources = "`"$source`""
    foreach ($extra in $Suite.Extra) { $sources += " `"$(Join-Path $NativeDir $extra)`"" }

    $linkParts = New-Object System.Collections.Generic.List[string]
    if ($Suite.LinkLib) {
        if (-not (Test-Path $LibPath)) {
            return @{ Ok = $false; Reason = "缺少 FFF.Native.lib（先在 Release 配置构建 FFF.Native）：$LibPath" }
        }
        $linkParts.Add("/LIBPATH:`"$ReleaseDir`"")
        $linkParts.Add("FFF.Native.lib")
    }
    if ($Suite.FfmpegLibs.Count -gt 0) {
        if (-not (Test-Path $ffmpegLibDir)) {
            return @{ Ok = $false; Reason = "缺少 FFmpeg 导入库目录（先跑 tools\准备FFmpeg.ps1）：$ffmpegLibDir" }
        }
        $linkParts.Add("/LIBPATH:`"$ffmpegLibDir`"")
        foreach ($lib in $Suite.FfmpegLibs) { $linkParts.Add($lib) }
    }
    foreach ($sys in $Suite.SysLibs) { $linkParts.Add($sys) }

    $link = ""
    if ($linkParts.Count -gt 0) { $link = " /link " + ($linkParts -join " ") }

    $clLine = "cl /nologo /std:c++20 /EHsc /W4 /WX- /utf-8 $includes $sources /Fe:`"$exe`"$link"
    $batch = @"
@echo off
set "PATH=C:\Windows\System32;C:\Windows;C:\Windows\System32\Wbem"
call "$vcvars" >nul
$clLine
exit /b %ERRORLEVEL%
"@
    Set-Content -Path $bat -Value $batch -Encoding ASCII

    $buildLog = Join-Path $BuildDir "$stem.build.log"
    # Start-Process -Wait can wait on its job after cmd/cl have already exited.
    # Own the process handle and bound the build separately from suite runtime.
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = "cmd.exe"
    $psi.Arguments = "/d /c `"`"$bat`"`""
    $psi.WorkingDirectory = $BuildDir
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $proc = [System.Diagnostics.Process]::Start($psi)
    $outTask = $proc.StandardOutput.ReadToEndAsync()
    $errTask = $proc.StandardError.ReadToEndAsync()
    $exited = $proc.WaitForExit($BuildTimeoutSec * 1000)
    if (-not $exited) {
        # taskkill /T also terminates cl/link when running on Windows PowerShell
        # versions that do not expose Process.Kill(entireProcessTree).
        & "$env:SystemRoot\System32\taskkill.exe" /PID $proc.Id /T /F 2>&1 | Out-Null
        [void]$proc.WaitForExit(5000)
        return @{ Ok = $false; Reason = "编译超时（>${BuildTimeoutSec}s），已终止编译进程树" }
    }
    Set-Content -LiteralPath $buildLog -Value $outTask.Result -Encoding UTF8
    Set-Content -LiteralPath "$buildLog.err" -Value $errTask.Result -Encoding UTF8
    $buildExitCode = $proc.ExitCode
    if ($null -eq $buildExitCode) {
        return @{ Ok = $false; Reason = "编译进程未返回退出码（不能以 exe 存在代替成功状态）" }
    }
    if ($buildExitCode -ne 0) {
        $detail = ""
        $detail = Get-HttpLogText $buildLog "$buildLog.err"
        return @{ Ok = $false; Reason = "编译失败（cl 退出码 $buildExitCode）：$detail" }
    }
    if (-not (Test-Path $exe)) { return @{ Ok = $false; Reason = "编译未产出 exe：$exe" } }
    return @{ Ok = $true; Exe = $exe }
}

# ---- 参数占位符解析 ----
# Runner 套件各自带一个 Python runner：登记表用 Runner 指明确切脚本名
# （缺省沿用历史唯一的 run_seek_skip_tests.py），否则新增 Runner 套件会
# 被误当成 seek-skip 运行。
function Get-RunnerScript {
    param($Suite)
    if ($Suite.Runner) { return Join-Path $TestsDir $Suite.Runner }
    return $SeekSkipRunner
}

function Resolve-Args {
    param($Suite, [string]$FixtureDir)

    $mediaDir = Join-Path $TmpDir "media"
    $resolved = @()
    foreach ($arg in $Suite.Args) {
        $v = $arg
        $v = $v.Replace("{BaseUrl}", $script:HttpBaseUrl)
        $v = $v.Replace("{Media}", $AssetsDir)
        $v = $v.Replace("{FixtureDir}", $FixtureDir)
        $v = $v.Replace("{Counter}", $HttpStatsFile)
        $v = $v.Replace("{Latency}", $LatencyFile)
        $v = $v.Replace("{MediaDir}", $mediaDir)
        $v = $v.Replace("{FFmpeg}", $FfmpegExe)
        $resolved += $v
    }
    return $resolved
}

# ---- 统计 ----
$pass = 0; $skip = 0; $fail = 0; $buildFail = 0
$skipReasons = New-Object System.Collections.Generic.List[string]
$script:MediaFixtureFailReason = ""
$script:MediaFixturesReady = @{}

# ---- 发现并过滤套件 ----
$discovered = Get-ChildItem $TestsDir -Filter "*Tests.cpp" | ForEach-Object { $_.BaseName }
$registry = @{}
foreach ($s in $Suites) { $registry[$s.Name] = $s }

$planned = New-Object System.Collections.Generic.List[object]
foreach ($name in $discovered) {
    if ($Filter -and ($name -notmatch $Filter)) { continue }
    if ($registry.ContainsKey($name)) {
        $planned.Add($registry[$name])
    } else {
        # 未登记的新套件：默认 Pure、无参数，纳入矩阵并在汇总里可见。
        $planned.Add(@{ Name = $name; Kind = "Pure"; Seek = $false; LinkLib = $false;
            FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() })
    }
}

if ($planned.Count -eq 0) {
    Write-Host "没有匹配的测试套件（Filter='$Filter'）。"
    exit 0
}

# 预检：工具链缺失直接给明确提示，不静默失败。
if (-not $vcvars) {
    Write-Host "BUILD_FAIL: 未找到 vcvars64.bat，无法编译任何套件。"
    foreach ($s in $planned) { $buildFail++ }
    Write-Host ("PASS=0 SKIP=0 FAIL=0 BUILD_FAIL=$buildFail")
    exit 1
}

foreach ($suite in $planned) {
    if ($suite.Seek -and $SkipSeek) {
        $skip++; $skipReasons.Add("$($suite.Name): -SkipSeek 跳过 seek 相关套件")
        Write-Host "==> SKIP $($suite.Name)（-SkipSeek）"
        continue
    }

    if ($suite.Kind -eq "Media" -or $suite.Kind -eq "Http") {
        if (-not (Ensure-MediaFixtures -Streaming ($suite.Kind -eq "Http"))) {
            $fail++
            Write-Host "FAIL $($suite.Name): 媒体夹具准备失败：$script:MediaFixtureFailReason"
            continue
        }
    }

    # 环境前置判定：缺证据则跳过，不伪装通过。
    $skipReason = $null
    switch ($suite.Kind) {
        "Http" {
            # 同一服务不可用时，所有 Http 套件一致判 SKIP（exit 3 语义），不允许一部分 SKIP 一部分 FAIL。
            if (-not (Start-HttpServer)) { $skipReason = if ($script:HttpFailReason) { $script:HttpFailReason } else { "HTTP 服务不可用" } }
        }
        "Media" {
            # Ensure-MediaFixtures above creates the reproducible local H.264 clips.
        }
        "Fixture" {
            $generator = Join-Path $TestsDir "icc\make_icc_fixtures.py"
            if (-not $python) { $skipReason = "缺少 python，无法生成 ICC 夹具" }
            elseif (-not (Test-Path $generator)) { $skipReason = "缺少夹具生成器：$generator" }
        }
        "Runner" {
            $runnerScript = Get-RunnerScript -Suite $suite
            if (-not $python) { $skipReason = "缺少 python，无法运行 $($suite.Name) runner" }
            elseif (-not (Test-Path $runnerScript)) { $skipReason = "缺少 runner：$runnerScript" }
            elseif (-not (Test-Path $FfmpegExe)) { $skipReason = "缺少 ffmpeg：$FfmpegExe" }
        }
    }
    if ($skipReason) {
        $skip++; $skipReasons.Add("$($suite.Name): $skipReason")
        Write-Host "==> SKIP $($suite.Name)（$skipReason）"
        continue
    }

    # Fixture：生成夹具目录。
    $fixtureDir = ""
    if ($suite.Kind -eq "Fixture") {
        $fixtureDir = Join-Path $TmpDir ("fixtures-" + $suite.Name)
        New-Item -ItemType Directory -Force -Path $fixtureDir | Out-Null
        $generator = Join-Path $TestsDir "icc\make_icc_fixtures.py"
        $genProc = Start-Process -FilePath $python -ArgumentList @("`"$generator`"", "--out", "`"$fixtureDir`"") `
            -WorkingDirectory $TestsDir -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $TmpDir "icc-gen.out.log") `
            -RedirectStandardError (Join-Path $TmpDir "icc-gen.err.log")
        $genProc.WaitForExit()
        if ($genProc.ExitCode -ne 0) {
            $skip++; $skipReasons.Add("$($suite.Name): ICC 夹具生成失败（退出码 $($genProc.ExitCode)）")
            Write-Host "==> SKIP $($suite.Name)（夹具生成失败）"
            continue
        }
    }

    # Runner 套件没有可预先编译的矩阵 exe；runner 自己生成夹具、编译测试并运行。
    if ($suite.Kind -eq "Runner") {
        $runnerScript = Get-RunnerScript -Suite $suite
        $runnerArgs = Resolve-Args -Suite $suite -FixtureDir $fixtureDir
        $runLog = Join-Path $TmpDir ($suite.Name + ".run.log")
        Write-Host "==> RUN   $($suite.Name) (runner) $($runnerArgs -join ' ')"
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $python
        $psi.WorkingDirectory = $TestsDir
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.Arguments = ((@($runnerScript) + $runnerArgs | ForEach-Object { '"' + $_ + '"' }) -join ' ')
        $proc = [System.Diagnostics.Process]::Start($psi)
        $outTask = $proc.StandardOutput.ReadToEndAsync()
        $errTask = $proc.StandardError.ReadToEndAsync()
        $suiteTimeout = if ($suite.TimeoutSec) { [int]$suite.TimeoutSec } else { $TimeoutSec }
        $exited = $proc.WaitForExit($suiteTimeout * 1000)
        if (-not $exited) {
            try { $proc.Kill() } catch { }
            $proc.WaitForExit()
            $fail++
            Write-Host "FAIL $($suite.Name): 超时（>${suiteTimeout}s），已终止"
            Set-Content -LiteralPath $LatencyFile -Value "0" -Encoding ASCII
        } else {
            $runnerOut = $outTask.Result
            $runnerErr = $errTask.Result
            if ($null -eq $runnerOut) { $runnerOut = "" }
            if ($null -eq $runnerErr) { $runnerErr = "" }
            Set-Content -LiteralPath $runLog -Value $runnerOut -Encoding UTF8
            Set-Content -LiteralPath "$runLog.err" -Value $runnerErr -Encoding UTF8
            $code = $proc.ExitCode
            if ($code -eq 0) {
                $pass++
                Write-Host "PASS $($suite.Name)"
            } elseif ($code -eq 3) {
                $skip++; $skipReasons.Add("$($suite.Name): 套件自报跳过（退出码 3）")
                Write-Host "SKIP $($suite.Name)（套件退出码 3）"
            } else {
                $fail++
                $detail = ""
                if (Test-Path $runLog) { $detail = (Get-Content $runLog -Raw -ErrorAction SilentlyContinue) }
                Write-Host "FAIL $($suite.Name): 退出码 $code`n$detail"
            }
            Set-Content -LiteralPath $LatencyFile -Value "0" -Encoding ASCII
            continue
        }
        continue
    }

    Write-Host "==> BUILD $($suite.Name)"
    $build = Invoke-Build -Suite $suite
    if (-not $build.Ok) {
        $buildFail++
        Write-Host "BUILD_FAIL $($suite.Name): $($build.Reason)"
        continue
    }

    $exe = $build.Exe
    $testArgs = Resolve-Args -Suite $suite -FixtureDir $fixtureDir

    # 运行时 PATH：Release DLL / FFmpeg / vcpkg 运行库优先。
    # Keep the repo's matching FFmpeg DLLs ahead of auxiliary directories, but
    # also expose the selected executable's private runtime DLLs (e.g. libc++).
    $ffmpegExecutableDir = if ($FfmpegExe) { Split-Path -Parent $FfmpegExe } else { $null }
    $runtimePath = @($ReleaseDir, $ffmpegBin, $vcpkgBin, $ffmpegExecutableDir) |
        Where-Object { $_ -and (Test-Path $_) } | Select-Object -Unique
    $env:PATH = ($runtimePath -join ";") + ";" + $env:PATH

    $runLog = Join-Path $TmpDir ($suite.Name + ".run.log")
    Write-Host "==> RUN   $($suite.Name) $($testArgs -join ' ')"
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $exe
    $psi.WorkingDirectory = $OutDir
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    if ($testArgs.Count -gt 0) {
        $psi.Arguments = (($testArgs | ForEach-Object { '"' + $_ + '"' }) -join ' ')
    }
    $proc = [System.Diagnostics.Process]::Start($psi)
    $outTask = $proc.StandardOutput.ReadToEndAsync()
    $errTask = $proc.StandardError.ReadToEndAsync()
    $suiteTimeout = if ($suite.TimeoutSec) { [int]$suite.TimeoutSec } else { $TimeoutSec }
    $exited = $proc.WaitForExit($suiteTimeout * 1000)
    if (-not $exited) {
        try { $proc.Kill() } catch { }
        $proc.WaitForExit()
        $fail++
        Write-Host "FAIL $($suite.Name): 超时（>${suiteTimeout}s），已终止"
        Set-Content -LiteralPath $LatencyFile -Value "0" -Encoding ASCII
        continue
    }

    $runOutput = $outTask.Result
    $runError = $errTask.Result
    if ($null -eq $runOutput) { $runOutput = "" }
    if ($null -eq $runError) { $runError = "" }
    Set-Content -LiteralPath $runLog -Value $runOutput -Encoding UTF8
    Set-Content -LiteralPath "$runLog.err" -Value $runError -Encoding UTF8
    $code = $proc.ExitCode
    if ($code -eq 0 -and $suite.Name -eq "D3D12DirectImportRenderTests") {
        $evidence = Get-Content -LiteralPath "$runLog.err" -Raw -ErrorAction SilentlyContinue
        if ($evidence -notmatch '\[d3d12\] direct decoder-surface sampling active') {
            $code = 1
            $runError += "`nRequired D3D12 direct-import execution marker was not observed."
            Set-Content -LiteralPath "$runLog.err" -Value $runError -Encoding UTF8
        }
    }
    switch ($code) {
        0  { $pass++; Write-Host "PASS $($suite.Name)" }
        3  { $skip++; $skipReasons.Add("$($suite.Name): 套件自报跳过（退出码 3）")
             Write-Host "SKIP $($suite.Name)（套件退出码 3）" }
        default {
            $fail++
            $detail = ""
            if (Test-Path $runLog) { $detail = (Get-Content $runLog -Raw -ErrorAction SilentlyContinue) }
            Write-Host "FAIL $($suite.Name): 退出码 $code`n$detail"
        }
    }
    # A latency suite leaves its delay active in the shared origin. Return the
    # origin to zero before the next suite uses the same port.
    Set-Content -LiteralPath $LatencyFile -Value "0" -Encoding ASCII
}

Stop-HttpServer

# ---- 汇总 ----
Write-Host ""
Write-Host "PASS=$pass SKIP=$skip FAIL=$fail BUILD_FAIL=$buildFail"
if ($skipReasons.Count -gt 0) {
    Write-Host "跳过明细："
    foreach ($r in $skipReasons) { Write-Host "  - $r" }
}

if ($fail -gt 0 -or $buildFail -gt 0) { exit 1 }
if ($skip -gt 0) { exit 3 }
exit 0
