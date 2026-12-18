param(
    [string]$Ffmpeg = $env:FFF_FFMPEG_EXE,
    [string]$OutDir = (Join-Path $PSScriptRoot "assets"),
    [switch]$Streaming
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrWhiteSpace($Ffmpeg)) {
    $bundled = Join-Path (Split-Path -Parent $PSScriptRoot) "third_party\ffmpeg\bin\x64\ffmpeg.exe"
    if (Test-Path -LiteralPath $bundled -PathType Leaf) {
        $Ffmpeg = $bundled
    } else {
        $command = Get-Command ffmpeg -CommandType Application -ErrorAction SilentlyContinue |
            Select-Object -First 1
        if ($command) { $Ffmpeg = $command.Source }
    }
}
if ([string]::IsNullOrWhiteSpace($Ffmpeg) -or
    -not (Test-Path -LiteralPath $Ffmpeg -PathType Leaf)) {
    throw "FFmpeg executable not found. Set FFF_FFMPEG_EXE to an FFmpeg build with the libx264 encoder."
}
$Ffmpeg = (Resolve-Path -LiteralPath $Ffmpeg).Path

$encoderOutput = (& $Ffmpeg -hide_banner -encoders 2>&1 | Out-String)
if ($LASTEXITCODE -ne 0 -or $encoderOutput -notmatch "\blibx264\b") {
    throw "FFmpeg must run successfully and include the libx264 H.264 encoder: $Ffmpeg"
}

New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$OutDir = [IO.Path]::GetFullPath($OutDir)

function Test-DecodableFixture {
    param([string]$Path)
    # FFmpeg's DASH relative-URL resolution requires forward slashes even for
    # a local Windows manifest path.
    & $Ffmpeg -hide_banner -loglevel error -xerror -i $Path.Replace('\', '/') -map 0:v:0 -f null -
    if ($LASTEXITCODE -ne 0) { throw "Fixture cannot be fully decoded: $Path (exit $LASTEXITCODE)." }
}

function New-Fixture {
    param([string]$Name, [string[]]$Arguments)

    $destination = Join-Path $OutDir $Name
    if (Test-Path -LiteralPath $destination -PathType Leaf) {
        Test-DecodableFixture $destination
        Write-Host "reuse $destination"
        return
    }

    $temporary = Join-Path $OutDir ([IO.Path]::GetFileNameWithoutExtension($Name) + ".tmp.mp4")
    if (Test-Path -LiteralPath $temporary -PathType Leaf) {
        throw "Refusing to overwrite an existing temporary fixture: $temporary"
    }
    try {
        & $Ffmpeg -hide_banner -loglevel error -y @Arguments $temporary
        if ($LASTEXITCODE -ne 0) { throw "FFmpeg failed to generate $Name (exit $LASTEXITCODE)." }
        if (-not (Test-Path -LiteralPath $temporary -PathType Leaf) -or
            (Get-Item -LiteralPath $temporary).Length -lt 1024) {
            throw "FFmpeg did not produce a valid-sized fixture: $temporary"
        }
        Test-DecodableFixture $temporary
        Move-Item -LiteralPath $temporary -Destination $destination
        Write-Host "generated $destination"
    } catch {
        if (Test-Path -LiteralPath $temporary -PathType Leaf) {
            Remove-Item -LiteralPath $temporary -Force
        }
        throw
    }
}

# General short clip used by API, HTTP, and route tests.
New-Fixture -Name "test.mp4" -Arguments @(
    "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30",
    "-t", "5", "-an", "-c:v", "libx264", "-preset", "ultrafast", "-crf", "32",
    "-g", "30", "-pix_fmt", "yuv420p", "-movflags", "+faststart")

# The render comparison samples x=1/10, y=1/5. Keep that point in a stable red
# bar while retaining adjacent saturated bars to exercise chroma reconstruction.
# 60 seconds also covers the seek/concurrency suites' 5/30/55-second targets.
$bars = "drawbox=x=160:y=0:w=160:h=720:color=yellow:t=fill," +
    "drawbox=x=320:y=0:w=160:h=720:color=cyan:t=fill," +
    "drawbox=x=480:y=0:w=160:h=720:color=green:t=fill," +
    "drawbox=x=640:y=0:w=160:h=720:color=magenta:t=fill," +
    "drawbox=x=800:y=0:w=160:h=720:color=blue:t=fill," +
    "drawbox=x=960:y=0:w=160:h=720:color=white:t=fill," +
    "drawbox=x=1120:y=0:w=160:h=720:color=black:t=fill"
New-Fixture -Name "slow-test.mp4" -Arguments @(
    "-f", "lavfi", "-i", "color=c=red:s=1280x720:r=30",
    "-vf", $bars, "-t", "60", "-an", "-c:v", "libx264", "-preset", "ultrafast", "-crf", "32",
    "-g", "60", "-bf", "2", "-pix_fmt", "yuv420p", "-movflags", "+faststart")

if ($Streaming) {
    # Moving, padded CBR content keeps two HLS segments above the 400 KiB
    # pipeline-test threshold and DASH segments larger than one 64 KiB block.
    New-Fixture -Name "realtime-test.mp4" -Arguments @(
        "-f", "lavfi", "-i", "testsrc2=size=640x360:rate=30",
        "-t", "12", "-an", "-c:v", "libx264", "-preset", "ultrafast",
        "-b:v", "2M", "-minrate", "2M", "-maxrate", "2M", "-bufsize", "4M",
        "-x264-params", "nal-hrd=cbr:force-cfr=1", "-g", "60", "-keyint_min", "60",
        "-sc_threshold", "0", "-pix_fmt", "yuv420p", "-movflags", "+faststart")

    foreach ($kind in @("hls", "dash")) {
        $destination = Join-Path $OutDir "$kind-test"
        $manifest = if ($kind -eq "hls") { "playlist.m3u8" } else { "manifest.mpd" }
        if (Test-Path -LiteralPath $destination) {
            # Never repair or overwrite an existing corpus silently.
            Test-DecodableFixture (Join-Path $destination $manifest)
            Write-Host "reuse $destination"
            continue
        }
        $staging = Join-Path $OutDir ("$kind-fixture-" + [Guid]::NewGuid().ToString("N"))
        New-Item -ItemType Directory -Path $staging | Out-Null
        try {
            $arguments = @("-i", (Join-Path $OutDir "realtime-test.mp4"), "-map", "0:v:0", "-c:v", "copy")
            if ($kind -eq "hls") {
                $arguments += @("-f", "hls", "-hls_time", "2", "-hls_playlist_type", "vod",
                    "-hls_segment_filename", (Join-Path $staging "segment-%03d.ts"))
            } else {
                $arguments += @("-f", "dash", "-seg_duration", "2", "-use_timeline", "1", "-use_template", "1")
            }
            if ($kind -eq "dash") {
                # FFmpeg's DASH muxer resolves segment output names against the
                # working directory, not the MPD's directory.
                Push-Location $staging
                try {
                    & $Ffmpeg -hide_banner -loglevel error -y @arguments $manifest
                } finally {
                    Pop-Location
                }
            } else {
                $temporary = Join-Path $staging $manifest
                & $Ffmpeg -hide_banner -loglevel error -y @arguments $temporary
            }
            if ($LASTEXITCODE -ne 0) { throw "FFmpeg failed to generate $kind (exit $LASTEXITCODE)." }
            $temporary = Join-Path $staging $manifest
            Test-DecodableFixture $temporary
            Move-Item -LiteralPath $staging -Destination $destination
            Write-Host "generated $destination"
        } finally {
            if (Test-Path -LiteralPath $staging) {
                # This unique directory was created by this invocation only.
                Remove-Item -LiteralPath $staging -Recurse -Force
            }
        }
    }
}
