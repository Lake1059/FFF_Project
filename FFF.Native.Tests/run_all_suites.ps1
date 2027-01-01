<#
.SYNOPSIS
    自包含、路径相对的 3FP 原生测试矩阵：从干净 checkout 编译并运行 FFF.Native.Tests\*Tests.cpp。

.DESCRIPTION
    - 自动发现 FFF.Native.Tests 下的 *Tests.cpp（不写死清单）；
    - 默认在 _out 下新建唯一运行目录；显式 OutDir 必须为空，不覆盖已有产物；
    - argv 驱动的 HTTP 套件共享 OS 分配端口；五个旧硬编码套件每例使用独立 OS 端口；
    - 只终止本次启动的 HTTP 进程，异常路径也执行清理；
    - 退出码判定：0=通过，3=跳过（必须有环境证据并在汇总中单列），其它=失败；
    - 汇总行：PASS=<n> SKIP=<n> FAIL=<n> BUILD_FAIL=<n>，有失败时以非 0 退出。

.PARAMETER Filter
    按源码文件名（不含扩展名）正则过滤，例如 -Filter StepGate。

.PARAMETER Suite
    按不含扩展名的完整套件名精确选择；可传入多个名称，并与 Filter 取交集。

.PARAMETER List
    只列出选中套件及依赖，不创建目录、编译或运行测试。

.PARAMETER OutDir
    本轮独占输出目录，必须为空；bin 与 assets 相邻以支持 exe-relative 夹具。

.PARAMETER NativeReleaseDir
    本轮 Native DLL 与导入库所在目录，避免隐式使用旧 Release。

.PARAMETER AssetsDir
    只读素材源目录，复制到本轮 OutDir\assets 后执行。

.PARAMETER RuntimeDirs
    额外只读 DLL 来源目录；优先级低于 NativeReleaseDir，高于默认 FFmpeg/vcpkg。

.PARAMETER PythonExe
    HTTP、ICC 和 Python runner 使用的解释器完整路径。

.PARAMETER HttpPort
    argv HTTP 套件端口，0 由 OS 原子分配；显式端口被占用时 FAIL。硬编码套件仍要求原端口。

.PARAMETER SkipSeek
    跳过标记为 seek 相关的套件；只影响这些套件，不会整体跳过其它套件。

.PARAMETER TimeoutSec
    单个套件运行超时（秒）；超时判失败而不是挂死。默认 120。

.EXAMPLE
    pwsh FFF.Native.Tests\run_all_suites.ps1 -Filter StepGate
    pwsh FFF.Native.Tests\run_all_suites.ps1 -SkipSeek -TimeoutSec 60
#>
param(
    [string]$Filter = "",
    [string[]]$Suite = @(),
    [switch]$List,
    [switch]$SkipSeek,
    [ValidateRange(1, 3600)][int]$TimeoutSec = 120,
    [string]$OutDir = "",
    [string]$NativeReleaseDir = "",
    [string]$NativeDependencyRoot = "",
    [string]$AssetsDir = "",
    [string[]]$RuntimeDirs = @(),
    [string]$PythonExe = "",
    [string]$FFmpegExe = "",
    [string]$FixtureGenerator = "",
    [ValidateRange(0, 65535)][int]$HttpPort = 0
)

$ErrorActionPreference = "Stop"

# ---- 路径解析（全部相对仓库根，不写死绝对路径） ----
$ScriptDir = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
$TestsDir  = $ScriptDir
$RepoRoot  = [IO.Path]::GetFullPath((Join-Path $ScriptDir ".."))
$NativeDependencyRoot = if ($NativeDependencyRoot) {
    if ([IO.Path]::IsPathRooted($NativeDependencyRoot)) {
        [IO.Path]::GetFullPath($NativeDependencyRoot)
    } else { [IO.Path]::GetFullPath((Join-Path $RepoRoot $NativeDependencyRoot)) }
} else { Join-Path $RepoRoot ".deps\native" }
$NativeDir = Join-Path $RepoRoot "FFF.Native"
$ReleaseDir = if ($NativeReleaseDir) { [IO.Path]::GetFullPath($NativeReleaseDir) } else { Join-Path $NativeDir "x64\Release" }
$LibPath  = Join-Path $ReleaseDir "FFF.Native.lib"
$OutDir = if ($OutDir) { [IO.Path]::GetFullPath($OutDir) } else {
    Join-Path $TestsDir ("_out\run-" + (Get-Date -Format "yyyyMMdd-HHmmss") + "-" + [guid]::NewGuid().ToString('N').Substring(0, 8))
}
$BinDir = Join-Path $OutDir "bin"
$BuildDir = Join-Path $OutDir "build"
$TmpDir   = Join-Path $OutDir "tmp"
$AssetsSourceDir = if ($AssetsDir) { [IO.Path]::GetFullPath($AssetsDir) } else { Join-Path $TestsDir "assets" }
# Exe-relative tests use ..\assets; keep a complete run-local copy beside bin.
$AssetsDir = Join-Path $OutDir "assets"
$HttpServer = Join-Path $TestsDir "http_range_server.py"
$SeekSkipRunner = Join-Path $TestsDir "run_seek_skip_tests.py"
# HighRttCommandTests / RttSeekTests both write the latency file named by their
# second argument. Point every latency suite and the HTTP server at the same
# file so the delay the test writes is the delay the origin actually serves.
$LatencyFile = Join-Path $TmpDir "server-latency.txt"
# P3P4AdvancedTests uses the origin's request counter to prove that a DASH
# prefetch is not amplified into one request per 64 KiB block.
$HttpStatsFile = Join-Path $TmpDir "http-server-stats.txt"

$ffmpegInclude = Join-Path $NativeDependencyRoot "ffmpeg\include"
$ffmpegLibDir  = Join-Path $NativeDependencyRoot "ffmpeg\lib\x64"
$ffmpegBin     = Join-Path $NativeDependencyRoot "ffmpeg\bin\x64"
$vcpkgBin      = Join-Path $NativeDependencyRoot "vcpkg_installed\x64-windows\bin"
$hrtfRoot      = Join-Path $NativeDependencyRoot "hrtf"
$hrtfInclude   = Join-Path $hrtfRoot "include"
$hrtfLibDir    = Join-Path $hrtfRoot "lib\x64"
$libiamfRoot   = Join-Path $NativeDependencyRoot "libiamf"
$libiamfInclude = Join-Path $libiamfRoot "include"
$libiamfLibDir = Join-Path $libiamfRoot "lib\x64"
# FFmpeg 只接受 worktree 内的统一依赖根（NativeDependencyRoot\ffmpeg\bin\x64\ffmpeg.exe）；
# 缺失时不回退系统 PATH，SeekSkipTests 改用内置 libav 夹具生成器（不传 --ffmpeg）。
$FfmpegExe = if ($FFmpegExe) { [IO.Path]::GetFullPath($FFmpegExe) } else { Join-Path $ffmpegBin "ffmpeg.exe" }
if (-not (Test-Path -LiteralPath $FfmpegExe -PathType Leaf)) {
    Write-Warning "未找到 worktree 内 FFmpeg：$FfmpegExe；SeekSkipTests 将使用内置 libav 夹具生成器。"
}

# ---- 套件登记表 ----
# Kind: Pure=头文件/纯算法；Native=链接 FFF.Native.lib；Http=需要本地 HTTP 服务；
#       Media=需要本地素材；Fixture=需要生成的夹具目录；Runner=由 Python runner
#       自建夹具并编译运行（当前仅 SeekSkipTests）。
# Seek: 是否属于 seek 相关套件（受 -SkipSeek 控制）。
# LinkLib: 是否链接 FFF.Native.lib。
# FfmpegLibs: 链接的 FFmpeg 导入库（相对 NativeDependencyRoot\ffmpeg\lib\x64）。
# SysLibs: 链接的系统库（winhttp/psapi 等）。
# Libiamf: 直接编译 IAMF 解码器；启用现有 libiamf 及其完整静态依赖，不链接 fdk-aac。
# Defines: 直接源码编译所需的额外 /D 定义。
# Extra: 除主 cpp 外一起编译的源文件（相对 FFF.Native 目录）。
# Args: 命令行参数；占位符 {BaseUrl} {Media} {FixtureDir} {Counter} {Latency} {MediaDir}。
$Suites = @(
    # ---- Pure：干净 checkout 即可编译运行 ----
    @{ Name = "StepGateTests";          Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "DashParserTests";        Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Stream\DashManifest.cpp"); Args = @() },
    @{ Name = "DashSegmentPlanTests";    Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Stream\DashManifest.cpp"); Args = @() },
    @{ Name = "HlsParserTests";         Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Stream\HlsPlaylist.cpp"); Args = @() },
    @{ Name = "P1SourcesTests";         Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\IO\FileMediaSource.cpp"); Args = @() },
    @{ Name = "PlacementPolicyTests";   Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "PlaybackTimeMathTests";  Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "RouteBudgetTests";       Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "SegmentCacheTests";      Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "PacketCacheTests";       Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avcodec-63.lib", "avutil-61.lib"); SysLibs = @(); Extra = @("3FP\IO\PacketCache.cpp"); Args = @() },
    @{ Name = "AvifTileGridTests";       Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avformat-63.lib", "avcodec-63.lib", "avutil-61.lib", "swscale-10.lib"); SysLibs = @(); Extra = @("3FP\Core\AvifTileGridComposer.cpp"); Args = @() },
    @{ Name = "IoV2Tests";              Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MembudgetMathTests";     Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MonitorLoudnessTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Spatial\SpatialTypes.cpp", "3FP\Spatial\LoudnessMeter.cpp"); Args = @() },
    @{ Name = "MonitorAnalysisTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MonitorAnalyzerTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MonitorSessionTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Audio\MonitorSession.cpp"); Args = @() },
    # Dynamically load this build even when an earlier player is on PATH.
    @{ Name = "MonitorSessionApiTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @((Join-Path $BinDir "FFF.Native.dll")) },
    @{ Name = "SoundscapeSessionAcceptanceTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @((Join-Path $BinDir "FFF.Native.dll")) },
    @{ Name = "SoundscapeIamfAcceptanceTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @((Join-Path $BinDir "FFF.Native.dll")) },
    @{ Name = "ProgrammeAcceptanceTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MonitorScanTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; Libiamf = $true; Defines = @("FFFNATIVE_EXPORTS"); FfmpegLibs = @("avformat-63.lib", "avcodec-63.lib", "avutil-61.lib", "swresample-7.lib"); SysLibs = @(); Extra = @("3FP\Audio\MonitorScan.cpp", "3FP\Audio\IamfAudioDecoder.cpp", "3FP\Audio\FdkAacStub.cpp", "3FP\Spatial\SpatialTypes.cpp", "3FP\Spatial\LoudnessMeter.cpp", "3FP\Spatial\SpatialEngine.cpp", "3FP\Spatial\SofaRenderer.cpp", "3FP\Audio\MonitorFir.cpp"); Args = @() },
    @{ Name = "MonitorProgrammeHistoryTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MonitorPlaybackClockTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MonitorPlaybackSubmissionTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MonitorOutputStageTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "MonitorProcessorTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Audio\MonitorProcessor.cpp", "3FP\Audio\MonitorFir.cpp"); Args = @() },
    @{ Name = "MonitorDevicePipelineTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Audio\MonitorProcessor.cpp", "3FP\Audio\MonitorFir.cpp"); Args = @() },
    @{ Name = "MonitorAcousticsControlTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Audio\MonitorAcousticsControl.cpp"); Args = @() },
    @{ Name = "MonitorFirTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Audio\MonitorFir.cpp"); Args = @() },
    @{ Name = "SofaRendererTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Spatial\SpatialTypes.cpp", "3FP\Spatial\SofaRenderer.cpp", "3FP\Audio\MonitorFir.cpp"); Args = @() },
    # SpatialAudioTests: codec boundary + ABI headers + passthrough lane state.
    # LinkLib supplies the exported layout probe; AudioPassthrough.cpp supplies
    # the non-exported lane class the state test exercises.
    @{ Name = "SpatialAudioTests";      Kind = "Pure";    Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Audio\AudioPassthrough.cpp"); Args = @() },
    # LicensedFallbackTests: generates an AC-3 fixture, then proves the kernel's
    # module gate. No module => NeedsModule/NotInstalled and the track is stopped;
    # reference module => route opens; deny hook => NeedsModule/NotAuthorized.
    @{ Name = "LicensedFallbackTests";  Kind = "Native";  Seek = $false; LinkLib = $true;  FfmpegLibs = @("avcodec-63.lib", "avutil-61.lib"); SysLibs = @(); Extra = @(); Args = @() },
    # SpatialEngineTests: unified SpatialFrame / BedPolicy / object / snapshot.
    @{ Name = "SpatialEngineTests";     Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Spatial\SpatialTypes.cpp", "3FP\Spatial\SpatialEngine.cpp", "3FP\Spatial\LoudnessMeter.cpp", "3FP\Spatial\SofaRenderer.cpp", "3FP\Audio\MonitorFir.cpp"); Args = @() },
    @{ Name = "HrtfPreviewTests";       Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Spatial\SpatialTypes.cpp", "3FP\Spatial\SpatialEngine.cpp", "3FP\Spatial\LoudnessMeter.cpp", "3FP\Spatial\SofaRenderer.cpp", "3FP\Audio\MonitorFir.cpp"); Args = @() },
    # SpatialBridgeTests: AVFrame 5.1 -> SpatialFrame -> engine -> AVFrame.
    @{ Name = "SpatialBridgeTests";     Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avutil-61.lib", "swresample-7.lib"); SysLibs = @(); Extra = @("3FP\Audio\SpatialAudioBridge.cpp", "3FP\Spatial\SpatialTypes.cpp", "3FP\Spatial\SpatialEngine.cpp", "3FP\Spatial\LoudnessMeter.cpp", "3FP\Spatial\SofaRenderer.cpp", "3FP\Audio\MonitorFir.cpp"); Args = @() },
    # AudioPipelineAvFrameTests: real FFmpeg AVFrames through the source-tap handoff.
    @{ Name = "AudioPipelineAvFrameTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @("avutil-61.lib"); SysLibs = @(); Extra = @("3FP\Audio\AsrAudioTap.cpp"); Args = @() },
    # LicensedSpatialHostTests: mock module DLL is built by build_spatial_mock.ps1.
    @{ Name = "LicensedSpatialHostTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Audio\LicensedSpatialHost.cpp"); Args = @("SpatialMockModule.dll") },
    # SpatialInputHostTests: same test DLL, v2 input-only element contract.
    @{ Name = "SpatialInputHostTests"; Kind = "Pure"; Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @(); Extra = @("3FP\Audio\SpatialInputHost.cpp"); Args = @("SpatialMockModule.dll") },
    # D3D12VideoProcessTests: real D3D12 hardware probe; no media or FFF.Native.lib.
    @{ Name = "D3D12VideoProcessTests"; Kind = "Pure";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @("d3d12.lib", "dxgi.lib"); Extra = @("3FP\Render\D3D12\D3D12VideoProcessor.cpp"); Args = @() },
    # D3D12NativeVpRenderTests: native player A/B, shader vs fixed-function VP.
    @{ Name = "D3D12NativeVpRenderTests"; Kind = "Media"; Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @("dxgi.lib", "user32.lib"); Extra = @(); Args = @("{Media}\slow-test.mp4") },

    # ---- 需要原生库 / HTTP / 素材 / 夹具 ----
    # ApiProbeTests: 本地夹具 slow-test.mp4（相对 exe 的 ..\assets）；HTTP 用例硬编码 127.0.0.1:9。
    @{ Name = "ApiProbeTests";          Kind = "Media";   Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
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
    # HlsSegmentTests: 无参数分支内含 AES/Loader 自检；硬编码 127.0.0.1:18865/test.mp4。
    @{ Name = "HlsSegmentTests";        Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avutil-61.lib"); SysLibs = @("winhttp.lib"); Extra = @("3FP\Stream\HlsSegmentLoader.cpp", "3FP\IO\HttpMediaSource.cpp", "Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @() },
    # HlsSessionTests: argv[1]=播放列表 URL，argv[2]=LIVE（缺省 VOD）。
    @{ Name = "HlsSessionTests";        Kind = "Http";    Seek = $false; LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @("{BaseUrl}/hls-test/playlist.m3u8") },
    @{ Name = "HttpDemuxTests";         Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avformat-63.lib", "avcodec-63.lib", "avutil-61.lib", "swresample-7.lib"); SysLibs = @("winhttp.lib"); Extra = @("Shared\Ffmpeg\HttpMediaReader.cpp", "Shared\Ffmpeg\SharedFileInput.cpp", "Shared\Ffmpeg\IocpMediaReader.cpp"); Args = @("{BaseUrl}/test.mp4") },
    # HttpExtremeTests: argv[1]=base-url，argv[2]=子模式 truncated/disconnected/no_range/...。
    @{ Name = "HttpExtremeTests";       Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avutil-61.lib"); SysLibs = @("winhttp.lib"); Extra = @("3FP\IO\HttpMediaSource.cpp", "Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @("{BaseUrl}", "no_range") },
    # HttpMediaReaderTests: argv[1]=URL，argv[2]=本地对照文件。
    @{ Name = "HttpMediaReaderTests";   Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @(); SysLibs = @("winhttp.lib"); Extra = @("Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @("{BaseUrl}/test.mp4", "{Media}\test.mp4") },
    # HttpMediaSourceTests: 硬编码 127.0.0.1:18865/test.mp4，无参数。
    @{ Name = "HttpMediaSourceTests";   Kind = "Http";    Seek = $false; LinkLib = $false; FfmpegLibs = @("avutil-61.lib"); SysLibs = @("winhttp.lib"); Extra = @("3FP\IO\HttpMediaSource.cpp", "Shared\Ffmpeg\HttpMediaReader.cpp"); Args = @() },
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
    # AudioDelaySeekTests generates a pure-audio PCM fixture and exercises the
    # public API; it needs the native library but no checked-in media asset.
    @{ Name = "AudioDelaySeekTests";   Kind = "Native";    Seek = $true;  LinkLib = $true;  FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() },
    @{ Name = "SnapshotCompatibilityTests"; Kind = "Native"; Seek = $false; LinkLib = $true; FfmpegLibs = @(); SysLibs = @(); Extra = @(); Args = @() }
)

# Tap uses private implementation objects; Session uses the public Native API.
$Suites += @(
     @{ Name = 'IamfElementTapTests'; Kind = 'Native'; Seek = $false; LinkLib = $false; Libiamf = $true;
       Defines = @('FFF_WITH_LIBIAMF=1','FFFNATIVE_EXPORTS'); FfmpegLibs = @('avformat-63.lib','avcodec-63.lib','avutil-61.lib','swresample-7.lib');
       SysLibs = @('ole32.lib','user32.lib','shell32.lib','advapi32.lib'); Args = @();
       Extra = @('3FP\Audio\IamfAudioDecoder.cpp','3FP\Audio\FdkAacStub.cpp','3FP\Spatial\LoudnessMeter.cpp','3FP\Audio\SpatialAudioBridge.cpp','3FP\Spatial\SpatialEngine.cpp','3FP\Spatial\SpatialTypes.cpp','3FP\Spatial\SofaRenderer.cpp','3FP\Audio\MonitorFir.cpp') },
    @{ Name = 'IamfPlayerSessionTests'; Kind = 'Native'; Seek = $false; LinkLib = $true; FfmpegLibs = @(); SysLibs = @('ole32.lib'); Extra = @(); Args = @() }
)

# ---- 工具发现 ----
. (Join-Path $RepoRoot "tools\Resolve-Toolchain.ps1")
. (Join-Path $RepoRoot "tools\Resolve-NativeDependencies.ps1")
function Find-Vcvars {
    foreach ($vsDirectory in @(Get-VisualStudioCandidateDirectories)) {
        $candidate = Join-Path $vsDirectory "VC\Auxiliary\Build\vcvars64.bat"
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
    }
    return $null
}

# -List only inspects suite metadata; discover the compiler after that early exit.
$vcvars = $null
# 解析一次 python 绝对路径，子进程直接用该路径，不依赖子 shell 的 PATH。
$python = if ($PythonExe) { [IO.Path]::GetFullPath($PythonExe) } else { $null }
$pyCmd = if (-not $python) { Get-Command python -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1 }
if ($pyCmd -and -not $python) {
    $python = $pyCmd.Source
    if ($python -and -not [IO.Path]::IsPathRooted($python)) {
        $python = (Resolve-Path $python -ErrorAction SilentlyContinue).Path
    }
}

# ---- HTTP 服务（懒启动，结束统一终止） ----
$script:HttpProcesses = New-Object System.Collections.Generic.List[object]
$script:DedicatedHttpSuites = @('DashDemuxTests', 'HlsDemuxTests', 'HlsSegmentTests', 'HttpMediaSourceTests', 'P3P4AdvancedTests')
$RequestedHttpPort = $HttpPort
$script:HttpBaseUrl = ""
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

function Start-HttpServer {
    param([int]$Port = 0, [switch]$Fresh, [string]$SuiteName = '')
    $existing = if ($Fresh) { $null } else {
        $script:HttpProcesses | Where-Object { $_.RequestedPort -eq $Port -and -not $_.Process.HasExited } | Select-Object -First 1
    }
    if ($existing) { $script:HttpBaseUrl = "http://127.0.0.1:$($existing.Port)"; return $true }
    $runId = [guid]::NewGuid().ToString('N')
    $outLog = Join-Path $TmpDir "http_server-$runId.out.log"
    $errLog = Join-Path $TmpDir "http_server-$runId.err.log"
    $readyFile = Join-Path $TmpDir "http_server-$runId.ready.json"
    Set-Content -LiteralPath $LatencyFile -Value "0" -Encoding ASCII
    $serverArgs = @("`"$HttpServer`"", "--root", "`"$AssetsDir`"", "--port", "$Port",
        "--latency-file", "`"$LatencyFile`"", "--stats-file", "`"$HttpStatsFile`"",
        "--ready-file", "`"$readyFile`"", "--run-id", $runId)
    $proc = Start-Process -FilePath $python -ArgumentList $serverArgs -WorkingDirectory $TmpDir `
        -RedirectStandardOutput $outLog -RedirectStandardError $errLog -PassThru -WindowStyle Hidden
    $entry = [pscustomobject]@{ Process = $proc; RequestedPort = $Port; Port = $Port; SuiteName = $SuiteName; Out = $outLog; Err = $errLog }
    # Register ownership before any readiness probe; finally only kills these handles.
    $script:HttpProcesses.Add($entry)
    for ($i = 0; $i -lt 40; $i++) {
        if ($proc.HasExited) { break }
        if (Test-Path -LiteralPath $readyFile) {
            try {
                $state = Get-Content -LiteralPath $readyFile -Raw | ConvertFrom-Json
                if ($state.pid -eq $proc.Id -and $state.runId -eq $runId) {
                    $resp = Invoke-WebRequest -Uri "http://127.0.0.1:$($state.port)/__fff_test_ready" -TimeoutSec 1 -UseBasicParsing
                    if ($resp.Content.Trim() -eq $runId) {
                        $entry.Port = [int]$state.port
                        $script:HttpBaseUrl = "http://127.0.0.1:$($entry.Port)"
                        $suiteLabel = if ($SuiteName) { $SuiteName } else { 'shared' }
                        Write-Host "HTTP_OWNED suite=$suiteLabel requested=$Port port=$($entry.Port) pid=$($proc.Id) runId=$runId"
                        return $true
                    }
                }
            } catch { }
        }
        Start-Sleep -Milliseconds 100
    }
    $script:HttpFailReason = "HTTP origin failed (requested port=$Port; conflict/bind/readiness error); no existing listener was reused or stopped.`n" + (Get-HttpLogText $outLog $errLog)
    if (-not $proc.HasExited) { $proc.Kill(); $proc.WaitForExit() }
    $null = $script:HttpProcesses.Remove($entry)
    return $false
}

function Stop-HttpServer {
    foreach ($entry in $script:HttpProcesses) {
        if ($entry.Process -and -not $entry.Process.HasExited) {
            $entry.Process.Kill()
            $entry.Process.WaitForExit()
        }
    }
    $script:HttpProcesses.Clear()
}

function Initialize-RunDirectory {
    if ((Test-Path -LiteralPath $OutDir) -and @(Get-ChildItem -LiteralPath $OutDir -Force).Count) {
        throw "Refusing to overwrite nonempty OutDir: $OutDir. Choose a fresh directory."
    }
    if ($OutDir.StartsWith($AssetsSourceDir.TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar, [StringComparison]::OrdinalIgnoreCase) -or
        $OutDir.Equals($AssetsSourceDir, [StringComparison]::OrdinalIgnoreCase)) {
        throw "OutDir must not be inside AssetsDir: $AssetsSourceDir"
    }
    foreach ($dir in @($OutDir, $BinDir, $BuildDir, $TmpDir, $AssetsDir)) {
        New-Item -ItemType Directory -Path $dir -Force | Out-Null
    }
    if (Test-Path -LiteralPath $AssetsSourceDir -PathType Container) {
        foreach ($item in Get-ChildItem -LiteralPath $AssetsSourceDir -Force) {
            Copy-Item -LiteralPath $item.FullName -Destination $AssetsDir -Recurse
        }
    }
    # App-local loading includes indirect FFmpeg dependencies. Explicit build and
    # runtime directories win; never copy a stale DLL over the chosen build.
    $runtimeSources = @($ReleaseDir) + $RuntimeDirs + @($ffmpegBin, $vcpkgBin)
    $manifest = [System.Collections.Generic.List[object]]::new()
    foreach ($dir in $runtimeSources) {
        if (-not (Test-Path -LiteralPath $dir -PathType Container)) { continue }
        foreach ($dll in Get-ChildItem -LiteralPath $dir -Filter '*.dll' -File) {
            $target = Join-Path $BinDir $dll.Name
            if (-not (Test-Path -LiteralPath $target)) {
                Copy-Item -LiteralPath $dll.FullName -Destination $target
                $manifest.Add([pscustomobject]@{Source=$dll.FullName; Destination=$target})
            }
        }
    }
    $manifest | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $OutDir 'runtime-manifest.json') -Encoding UTF8
    if (Test-Path -LiteralPath $LibPath -PathType Leaf) { Copy-Item -LiteralPath $LibPath -Destination (Join-Path $BinDir 'FFF.Native.lib') }
    $env:TEMP = $TmpDir; $env:TMP = $TmpDir
    $env:PATH = $BinDir + ';' + $env:PATH
    Set-Content -LiteralPath $LatencyFile -Value '0' -Encoding ASCII
}

function Build-SpatialMock {
    if ($script:MockBuildResult) { return $script:MockBuildResult }
    $source = Join-Path $TestsDir 'SpatialMockModule.cpp'
    $dll = Join-Path $BinDir 'SpatialMockModule.dll'
    $bat = Join-Path $BuildDir 'SpatialMockModule.bat'
    $log = Join-Path $BuildDir 'SpatialMockModule.build.log'
    @"
@echo off
call "$vcvars" >nul
cl /nologo /std:c++20 /EHsc /MD /LD /I"$NativeDir" "$source" /Fe:"$dll" /link /IMPLIB:"$BuildDir\SpatialMockModule.lib"
exit /b %ERRORLEVEL%
"@ | Set-Content -LiteralPath $bat -Encoding ASCII
    Push-Location $BuildDir
    try { & cmd.exe /d /c "`"$bat`"" *> $log; $code = $LASTEXITCODE }
    finally { Pop-Location }
    $script:MockBuildResult = @{Ok=($code -eq 0 -and (Test-Path -LiteralPath $dll)); Reason="SpatialMockModule build exit=$code; log=$log"}
    return $script:MockBuildResult
}

function Build-ReferenceModule {
    $moduleDir = Join-Path $OutDir 'modules\reference'
    $builder = Join-Path $RepoRoot 'FFF.Modules\LicensedSpatialReference\build.ps1'
    $log = Join-Path $BuildDir 'LicensedSpatialReference.build.log'
    # -File cannot marshal a string[] from native argv. A quoted wrapper keeps
    # every runtime directory as a separate literal PowerShell array element.
    $wrapper = Join-Path $BuildDir 'Build-ReferenceModule.ps1'
    $quotedBuilder = "'" + $builder.Replace("'", "''") + "'"
    $quotedOutput = "'" + $moduleDir.Replace("'", "''") + "'"
    $quotedDependencyRoot = "'" + $NativeDependencyRoot.Replace("'", "''") + "'"
    $quotedRuntime = (@($RuntimeDirs | ForEach-Object { "'" + $_.Replace("'", "''") + "'" }) -join ',')
    Set-Content -LiteralPath $wrapper -Encoding UTF8 -Value ("& $quotedBuilder -Test -OutDir $quotedOutput -NativeDependencyRoot $quotedDependencyRoot -RuntimeDirs @($quotedRuntime)`nexit `$LASTEXITCODE")
    $pwshCommand = Get-Command pwsh.exe -CommandType Application -ErrorAction Stop |
        Select-Object -First 1
    & $pwshCommand.Path -NoProfile -File $wrapper *> $log
    $code = $LASTEXITCODE
    $module = Join-Path $moduleDir 'FFF.Player.LicensedSpatial.dll'
    $auth = Join-Path $moduleDir 'FFF.LSAuthStub.dll'
    return @{Ok=($code -eq 0 -and (Test-Path -LiteralPath $module) -and (Test-Path -LiteralPath $auth)); Module=$module; Auth=$auth; Reason="Reference module build/self-test exit=$code; log=$log"}
}

# ---- 编译 ----
function Invoke-Build {
    param($Suite)

    $stem = $Suite.Name
    $source = Join-Path $TestsDir "$stem.cpp"
    if (-not (Test-Path $source)) { return @{ Ok = $false; Reason = "源码不存在：$stem.cpp" } }

    $exe = Join-Path $BinDir "$stem.exe"
    if (Test-Path $exe) { return @{ Ok = $false; Reason = "拒绝覆盖既有测试产物：$exe" } }
    $bat = Join-Path $BuildDir "$stem.bat"

    $includes = "/I`"$NativeDir`""
    if (Test-Path $ffmpegInclude) { $includes += " /I`"$ffmpegInclude`"" }
    $compileOptions = @()
    foreach ($define in $Suite.Defines) { $compileOptions += "/D$define" }
    $iamfLibraries = @()
    $usesSofa = $Suite.Extra -contains "3FP\Spatial\SofaRenderer.cpp"
    $sofaLibraries = @()
    if ($usesSofa) {
        foreach ($required in @(
            (Join-Path $hrtfInclude "mysofa.h"),
            (Join-Path $hrtfInclude "mysofa_export.h"),
            (Join-Path $hrtfLibDir "mysofa.lib"),
            (Join-Path $hrtfLibDir "libzs.lib")
        )) {
            if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
                return @{ Ok = $false; Reason = "缺少静态 SOFA 依赖（先跑 tools\准备Hrtf.ps1）：$required" }
            }
        }
        $includes += " /I`"$hrtfInclude`""
        $compileOptions += @("/MD", "/DMYSOFA_STATIC_DEFINE")
        $sofaLibraries = @((Join-Path $hrtfLibDir "mysofa.lib"), (Join-Path $hrtfLibDir "libzs.lib"))
    }
    if ($Suite.Libiamf) {
        foreach ($required in @(
            (Join-Path $libiamfInclude "IAMF_decoder.h"),
            (Join-Path $libiamfRoot "oar\include\oar.h"),
            (Join-Path $libiamfLibDir "iamf.lib"),
            (Join-Path $libiamfLibDir "oar.lib")
        )) {
            if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
                return @{ Ok = $false; Reason = "缺少 IAMF 依赖（先跑 tools\准备Libiamf.ps1）：$required" }
            }
        }
        $includes += " /I`"$libiamfInclude`" /I`"$(Join-Path $libiamfRoot 'oar\include')`""
        # Vendor libraries use the shared release CRT. FdkAacStub.cpp owns the
        # unlicensed AAC entry points, so never link the bundled fdk-aac.lib.
        $compileOptions += @("/MD", "/DFFF_WITH_LIBIAMF=1")
        # Read the exact Release link list: recursive discovery also picks up
        # lib\x64\debug and mixes /MDd objects into this /MD test executable.
        foreach ($relative in @(Get-LibiamfRequiredFiles -ProjectRoot $RepoRoot -Configuration Release)) {
            if (-not $relative.EndsWith('.lib')) { continue }
            $libraryPath = Join-Path $libiamfRoot $relative
            if (-not (Test-Path -LiteralPath $libraryPath -PathType Leaf)) {
                return @{ Ok = $false; Reason = "缺少 IAMF Release 静态库：$libraryPath" }
            }
            $iamfLibraries += Get-Item -LiteralPath $libraryPath
        }
    }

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
    foreach ($library in $iamfLibraries) { $linkParts.Add('"' + $library.FullName + '"') }
    foreach ($library in $sofaLibraries) { $linkParts.Add('"' + $library + '"') }
    foreach ($sys in $Suite.SysLibs) { $linkParts.Add($sys) }

    $link = ""
    if ($linkParts.Count -gt 0) { $link = " /link " + ($linkParts -join " ") }

    $clLine = "cl /nologo /std:c++20 /EHsc /W4 /WX- /utf-8 $($compileOptions -join ' ') $includes $sources /Fe:`"$exe`"$link"
    $batch = @"
@echo off
set "PATH=C:\Windows\System32;C:\Windows;C:\Windows\System32\Wbem"
call "$vcvars" >nul
$clLine
exit /b %ERRORLEVEL%
"@
    Set-Content -Path $bat -Value $batch -Encoding ASCII

    $buildLog = Join-Path $BuildDir "$stem.build.log"
    # 同步调用：Start-Process -Wait 在重定向输出时偶发等待已退出子进程不返回。
    Push-Location $BuildDir
    try {
        & cmd.exe /c "`"$bat`"" *> $buildLog
        $buildExitCode = $LASTEXITCODE
    } finally {
        Pop-Location
    }
    if ($null -eq $buildExitCode) { $buildExitCode = if (Test-Path $exe) { 0 } else { 1 } }
    if ($buildExitCode -ne 0) {
        $detail = ""
        if (Test-Path $buildLog) { $detail = (Get-Content $buildLog -Raw -ErrorAction SilentlyContinue) }
        return @{ Ok = $false; Reason = "编译失败（cl 退出码 $buildExitCode）：$detail" }
    }
    if (-not (Test-Path $exe)) { return @{ Ok = $false; Reason = "编译未产出 exe：$exe" } }
    return @{ Ok = $true; Exe = $exe }
}

# ---- 参数占位符解析 ----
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

# ---- 发现并过滤套件 ----
$discovered = Get-ChildItem $TestsDir -Filter "*Tests.cpp" | ForEach-Object { $_.BaseName }
$registry = @{}
foreach ($s in $Suites) { $registry[$s.Name] = $s }

$requested = @($Suite | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ } | Select-Object -Unique)
$unknown = @($requested | Where-Object { $_ -notin $discovered })
if ($unknown.Count -gt 0) {
    Write-Error ("未知测试套件：" + ($unknown -join ", "))
    exit 1
}
$planned = New-Object System.Collections.Generic.List[object]
foreach ($name in $discovered) {
    if ($requested.Count -gt 0 -and $name -notin $requested) { continue }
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
    Write-Host "没有匹配的测试套件（Filter='$Filter'；Suite='$($requested -join ',')'）。"
    exit 0
}

if ($List) {
    foreach ($entry in $planned) {
        $nativeDependency = if ($entry.LinkLib) { "FFF.Native.lib" } else { "source-only" }
        $ffmpegDependency = if ($entry.FfmpegLibs.Count) { $entry.FfmpegLibs -join "," } else { "none" }
        $iamfDependency = if ($entry.Libiamf) { "libiamf + vendor static libs (no fdk-aac)" } else { "none" }
        $systemDependency = if ($entry.SysLibs.Count) { $entry.SysLibs -join "," } else { "none" }
        $extraSources = if ($entry.Extra.Count) { $entry.Extra -join "," } else { "none" }
        Write-Output "$($entry.Name) | Kind=$($entry.Kind) | Native=$nativeDependency | FFmpeg=$ffmpegDependency | IAMF=$iamfDependency | System=$systemDependency | Extra=$extraSources"
    }
    exit 0
}

$savedEnvironment = @{ PATH=$env:PATH; TEMP=$env:TEMP; TMP=$env:TMP }
try {
Initialize-RunDirectory
Write-Host "RUN_OUT=$OutDir NATIVE_RELEASE=$ReleaseDir ASSETS_SOURCE=$AssetsSourceDir"

# 预检：工具链缺失直接给明确提示，不静默失败。
$vcvars = Find-Vcvars
if (-not $vcvars) {
    Write-Host "BUILD_FAIL: 未找到 vcvars64.bat，无法编译任何套件。"
    foreach ($s in $planned) { $buildFail++ }
    Write-Host ("PASS=0 SKIP=0 FAIL=0 BUILD_FAIL=$buildFail")
    exit 1
}

foreach ($suiteEntry in $planned) {
    if ($suiteEntry.Seek -and $SkipSeek) {
        $skip++; $skipReasons.Add("$($suiteEntry.Name): -SkipSeek 跳过 seek 相关套件")
        Write-Host "==> SKIP $($suiteEntry.Name)（-SkipSeek）"
        continue
    }

    # 环境前置判定：缺证据则跳过，不伪装通过。
    $skipReason = $null
    $failureReason = $null
    switch ($suiteEntry.Kind) {
        "Http" {
            # Each legacy URL test receives a fresh OS-assigned origin for this
            # case; its process handle stays in HttpProcesses for final cleanup.
            $dedicatedOrigin = $suiteEntry.Name -in $script:DedicatedHttpSuites
            $port = if ($dedicatedOrigin) { 0 } else { $RequestedHttpPort }
            if (-not $python -or -not (Test-Path -LiteralPath $python -PathType Leaf)) { $skipReason = 'Python interpreter missing for HTTP fixture' }
            elseif (-not (Test-Path -LiteralPath $HttpServer -PathType Leaf)) { $failureReason = "HTTP fixture script missing: $HttpServer" }
            elseif (-not (Start-HttpServer -Port $port -Fresh:$dedicatedOrigin -SuiteName $suiteEntry.Name)) { $failureReason = $script:HttpFailReason }
        }
        "Media" {
            if (-not (Test-Path -LiteralPath $AssetsSourceDir -PathType Container)) { $skipReason = "缺少本地素材目录：$AssetsSourceDir" }
        }
        "Fixture" {
            $generator = Join-Path $TestsDir "icc\make_icc_fixtures.py"
            if (-not $python) { $skipReason = "缺少 python，无法生成 ICC 夹具" }
            elseif (-not (Test-Path $generator)) { $skipReason = "缺少夹具生成器：$generator" }
        }
        "Runner" {
            if (-not $python) { $skipReason = "缺少 python，无法运行 $($suiteEntry.Name) runner" }
            elseif (-not (Test-Path $SeekSkipRunner)) { $skipReason = "缺少 runner：$SeekSkipRunner" }
            elseif (-not (Test-Path -LiteralPath (Join-Path $BinDir 'FFF.Native.dll'))) { $skipReason = "缺少 Native DLL：$ReleaseDir" }
        }
    }
    if ($failureReason) {
        $fail++
        Set-Content -LiteralPath (Join-Path $TmpDir ($suiteEntry.Name + '.run.log.err')) -Value $failureReason -Encoding UTF8
        Write-Host "FAIL $($suiteEntry.Name): $failureReason"
        continue
    }
    if ($skipReason) {
        $skip++; $skipReasons.Add("$($suiteEntry.Name): $skipReason")
        Write-Host "==> SKIP $($suiteEntry.Name)（$skipReason）"
        continue
    }

    # Fixture：生成夹具目录。
    $fixtureDir = ""
    if ($suiteEntry.Kind -eq "Fixture") {
        $fixtureDir = Join-Path $TmpDir ("fixtures-" + $suiteEntry.Name)
        New-Item -ItemType Directory -Force -Path $fixtureDir | Out-Null
        $generator = Join-Path $TestsDir "icc\make_icc_fixtures.py"
        $genProc = Start-Process -FilePath $python -ArgumentList @("`"$generator`"", "--out", "`"$fixtureDir`"") `
            -WorkingDirectory $TestsDir -NoNewWindow -PassThru -RedirectStandardOutput (Join-Path $TmpDir "icc-gen.out.log") `
            -RedirectStandardError (Join-Path $TmpDir "icc-gen.err.log")
        $genProc.WaitForExit()
        if ($genProc.ExitCode -ne 0) {
            $fail++
            Write-Host "FAIL $($suiteEntry.Name): ICC fixture generator exit=$($genProc.ExitCode)"
            continue
        }
    }

    # Runner 套件没有可预先编译的矩阵 exe；runner 自己生成夹具、编译测试并运行。
    if ($suiteEntry.Kind -eq "Runner") {
        $runnerArgs = @('--dll', (Join-Path $BinDir 'FFF.Native.dll'), '--work-dir', (Join-Path $TmpDir 'SeekSkipTests-work'),
            '--native-dependency-root', $NativeDependencyRoot)
        if (Test-Path -LiteralPath $FfmpegExe -PathType Leaf) { $runnerArgs += @('--ffmpeg', $FfmpegExe) }
        if ($FixtureGenerator) { $runnerArgs += @('--fixture-generator', [IO.Path]::GetFullPath($FixtureGenerator)) }
        $runLog = Join-Path $TmpDir ($suiteEntry.Name + ".run.log")
        Write-Host "==> RUN   $($suiteEntry.Name) (runner) $($runnerArgs -join ' ')"
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $python
        $psi.WorkingDirectory = $TmpDir
        $psi.UseShellExecute = $false
        $psi.CreateNoWindow = $true
        $psi.RedirectStandardOutput = $true
        $psi.RedirectStandardError = $true
        $psi.Arguments = ((@($SeekSkipRunner) + $runnerArgs | ForEach-Object { '"' + $_ + '"' }) -join ' ')
        $proc = [System.Diagnostics.Process]::Start($psi)
        $outTask = $proc.StandardOutput.ReadToEndAsync()
        $errTask = $proc.StandardError.ReadToEndAsync()
        $suiteTimeout = if ($suiteEntry.TimeoutSec) { [int]$suiteEntry.TimeoutSec } else { $TimeoutSec }
        $exited = $proc.WaitForExit($suiteTimeout * 1000)
        if (-not $exited) {
            try { $proc.Kill() } catch { }
            $proc.WaitForExit()
            $fail++
            Write-Host "FAIL $($suiteEntry.Name): 超时（>${suiteTimeout}s），已终止"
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
                Write-Host "PASS $($suiteEntry.Name)"
            } elseif ($code -eq 3) {
                $skip++; $skipReasons.Add("$($suiteEntry.Name): 套件自报跳过（退出码 3）")
                Write-Host "SKIP $($suiteEntry.Name)（套件退出码 3）"
            } else {
                $fail++
                $detail = ""
                if (Test-Path $runLog) { $detail = (Get-Content $runLog -Raw -ErrorAction SilentlyContinue) }
                Write-Host "FAIL $($suiteEntry.Name): 退出码 $code`n$detail"
            }
            Set-Content -LiteralPath $LatencyFile -Value "0" -Encoding ASCII
            continue
        }
        continue
    }

    Write-Host "==> BUILD $($suiteEntry.Name)"
    if ($suiteEntry.Name -in @('LicensedSpatialHostTests','SpatialInputHostTests')) {
        $mock = Build-SpatialMock
        if (-not $mock.Ok) { $buildFail++; Write-Host "BUILD_FAIL $($suiteEntry.Name): $($mock.Reason)"; continue }
    }
    if ($suiteEntry.Name -eq 'LicensedFallbackTests') {
        $reference = Build-ReferenceModule
        if (-not $reference.Ok) { $buildFail++; Write-Host "BUILD_FAIL $($suiteEntry.Name): $($reference.Reason)"; continue }
        $suiteEntry.Args = @($reference.Module, $reference.Auth)
    }
    $build = Invoke-Build -Suite $suiteEntry
    if (-not $build.Ok) {
        $buildFail++
        Write-Host "BUILD_FAIL $($suiteEntry.Name): $($build.Reason)"
        continue
    }

    $exe = $build.Exe
    $testArgs = Resolve-Args -Suite $suiteEntry -FixtureDir $fixtureDir

    $runLog = Join-Path $TmpDir ($suiteEntry.Name + ".run.log")
    Write-Host "==> RUN   $($suiteEntry.Name) $($testArgs -join ' ')"
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $exe
    $psi.WorkingDirectory = $BinDir
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    if ($testArgs.Count -gt 0) {
        $psi.Arguments = (($testArgs | ForEach-Object { '"' + $_ + '"' }) -join ' ')
    }
    if ($suiteEntry.Name -in $script:DedicatedHttpSuites) {
        $psi.EnvironmentVariables['FFF_TEST_BASE_URL'] = $script:HttpBaseUrl
    }
    $proc = [System.Diagnostics.Process]::Start($psi)
    if ($suiteEntry.Name -in $script:DedicatedHttpSuites) {
        $commandLine = '"' + $exe + '"'
        if ($testArgs.Count -gt 0) { $commandLine += ' ' + (($testArgs | ForEach-Object { '"' + $_ + '"' }) -join ' ') }
        $origin = $script:HttpProcesses | Where-Object { $_.SuiteName -eq $suiteEntry.Name -and $_.Port -gt 0 } | Select-Object -Last 1
        Write-Host "CASE_PROCESS suite=$($suiteEntry.Name) pid=$($proc.Id) origin_pid=$($origin.Process.Id) port=$($origin.Port) command=$commandLine"
    }
    $outTask = $proc.StandardOutput.ReadToEndAsync()
    $errTask = $proc.StandardError.ReadToEndAsync()
    $suiteTimeout = if ($suiteEntry.TimeoutSec) { [int]$suiteEntry.TimeoutSec } else { $TimeoutSec }
    $exited = $proc.WaitForExit($suiteTimeout * 1000)
    if (-not $exited) {
        try { $proc.Kill() } catch { }
        $proc.WaitForExit()
        $fail++
        Write-Host "FAIL $($suiteEntry.Name): 超时（>${suiteTimeout}s），已终止"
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
    switch ($code) {
        0  { $pass++; Write-Host "PASS $($suiteEntry.Name)" }
        3  { $skip++; $skipReasons.Add("$($suiteEntry.Name): 套件自报跳过（退出码 3）")
             Write-Host "SKIP $($suiteEntry.Name)（套件退出码 3）" }
        default {
            $fail++
            $detail = ""
            if (Test-Path $runLog) { $detail = (Get-Content $runLog -Raw -ErrorAction SilentlyContinue) }
            Write-Host "FAIL $($suiteEntry.Name): 退出码 $code`n$detail"
        }
    }
    # A latency suite leaves its delay active in the shared origin. Return the
    # origin to zero before the next suite uses the same port.
    Set-Content -LiteralPath $LatencyFile -Value "0" -Encoding ASCII
}

Stop-HttpServer
} finally {
    Stop-HttpServer
    $env:PATH = $savedEnvironment.PATH
    $env:TEMP = $savedEnvironment.TEMP
    $env:TMP = $savedEnvironment.TMP
}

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
