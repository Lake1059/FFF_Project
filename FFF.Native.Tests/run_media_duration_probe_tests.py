#!/usr/bin/env python3
"""Build and run the media-duration probe against the release DLL.

The runner creates its own small fixture corpus with ffmpeg, compiles
MediaDurationProbeTests.cpp in a temp directory, and runs the public
FFF3FP_ProbeMediaDuration export. It writes nothing into the repository.
"""
import argparse
import glob
import os
import shutil
import subprocess
import tempfile
from pathlib import Path


def find_vcvars() -> Path:
    patterns = [
        r"C:\Program Files\Microsoft Visual Studio\*\*\VC\Auxiliary\Build\vcvars64.bat",
        r"C:\Program Files (x86)\Microsoft Visual Studio\*\*\VC\Auxiliary\Build\vcvars64.bat",
    ]
    for pattern in patterns:
        hits = sorted(glob.glob(pattern))
        if hits:
            return Path(hits[0])
    raise SystemExit("vcvars64.bat not found under Program Files")


def run(cmd: list[str], cwd: Path) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=cwd, text=True, capture_output=True)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ffmpeg", default=shutil.which("ffmpeg"))
    parser.add_argument("--dll", type=Path)
    args = parser.parse_args()
    if not args.ffmpeg:
        raise SystemExit("--ffmpeg is required")

    root = Path(__file__).resolve().parent.parent
    include_dir = root / "FFF.Native"
    source = Path(__file__).resolve().parent / "MediaDurationProbeTests.cpp"
    release_dir = root / "FFF.Native" / "x64" / "Release"
    dll = args.dll or release_dir / "FFF.Native.dll"
    runtime_dirs = [
        release_dir,
        root / "third_party" / "ffmpeg" / "bin" / "x64",
        root / "third_party" / "vcpkg_installed" / "x64-windows" / "bin",
    ]
    log: list[str] = []

    with tempfile.TemporaryDirectory(prefix="3fp_media_duration_") as folder:
        work = Path(folder)
        media = work / "media"
        media.mkdir()
        ffmpeg = Path(args.ffmpeg)

        def make(name: str, *extra: str) -> None:
            cmd = [str(ffmpeg), "-hide_banner", "-loglevel", "error", "-y", *extra, str(media / name)]
            result = run(cmd, work)
            log.append("$ " + " ".join(cmd) + "\n" + result.stdout + result.stderr)
            if result.returncode != 0:
                raise SystemExit(f"fixture {name} failed: {result.stderr}")

        # A container that declares its duration. mpeg4 / pcm are codecs every LGPL
        # shared build carries, so the runner never depends on an optional
        # encoder being installed on the machine that runs the matrix.
        make("five-seconds.mp4", "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=30,format=yuv420p",
             "-t", "5", "-c:v", "mpeg4", "-q:v", "8")
        make("timed.mp4", "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25,format=yuv420p",
             "-t", "4", "-c:v", "mpeg4", "-q:v", "8")
        # Matroska keeps a declared duration too; the same bytes are copied to
        # the .part name below so the writer-detection branch is exercised.
        make("timed.mkv", "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=25,format=yuv420p",
             "-t", "4", "-c:v", "mpeg4", "-q:v", "8")
        # Audio only: the duration comes from the stream, not a video track.
        make("audio.wav", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
             "-t", "3", "-c:a", "pcm_s16le")
        # ADTS carries no length of its own: the demuxer derives one from the
        # bit rate, which is why it is also a no-divergence case (the session
        # publishes the very same estimate).
        make("tone.aac", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
             "-t", "7", "-c:a", "aac", "-f", "adts")
        # A loop-aware animation plays forever: no total length exists.
        make("loop.gif", "-f", "lavfi", "-i", "testsrc2=size=160x120:rate=10",
             "-t", "2", "-vf", "scale=160:120")
        # A still image has no timeline at all.
        make("still.jpg", "-f", "lavfi", "-i", "testsrc2=size=320x240",
             "-frames:v", "1")
        # Name-only writer detection: identical bytes, matroska inside. The
        # extension is what DoOpen looks at, so the copy keeps the container
        # and takes the incomplete-download name.
        shutil.copyfile(media / "timed.mkv", media / "growing.mkv")
        shutil.copyfile(media / "timed.mkv", media / "growing.part")
        # Non-media inputs.
        (media / "empty.bin").write_bytes(b"")
        (media / "broken.bin").write_bytes(b"\x00" * 4096)
        (media / "text.txt").write_text("this is not a media container\n" * 32)

        exe = work / "MediaDurationProbeTests.exe"
        batch = work / "build.bat"
        batch.write_text(
            "@echo off\r\n"
            'set "PATH=C:\\Windows\\System32;C:\\Windows"\r\n'
            f'call "{find_vcvars()}" >nul\r\n'
            f'cl /nologo /std:c++20 /EHsc /W4 /utf-8 /I"{include_dir}" '
            f'"{source}" /Fe:"{exe}" /link /LIBPATH:"{release_dir}" FFF.Native.lib\r\n'
            "exit /b %ERRORLEVEL%\r\n",
            encoding="ascii")
        build = run(["cmd", "/c", str(batch)], work)
        log.append("$ compile\n" + build.stdout + build.stderr)
        if build.returncode != 0:
            print(build.stdout + build.stderr)
            return build.returncode

        env = os.environ.copy()
        env["PATH"] = ";".join(str(path) for path in runtime_dirs) + ";" + env.get("PATH", "")
        run_result = subprocess.run([str(exe), str(media)], cwd=work, env=env,
                                     text=True, capture_output=True)
        log.append("$ run\n" + run_result.stdout + run_result.stderr)
        print(run_result.stdout)
        if run_result.returncode != 0:
            print(run_result.stderr)
        return run_result.returncode


if __name__ == "__main__":
    raise SystemExit(main())