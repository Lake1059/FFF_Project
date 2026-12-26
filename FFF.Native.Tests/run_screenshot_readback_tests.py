#!/usr/bin/env python3
"""Compile and exercise screenshot readback against the release DLL."""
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


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ffmpeg", default=shutil.which("ffmpeg"))
    args = parser.parse_args()
    if not args.ffmpeg:
        raise SystemExit("--ffmpeg is required")
    root = Path(__file__).resolve().parent.parent
    native = root / "FFF.Native"
    release = native / "x64" / "Release"
    vcpkg = root / "third_party" / "vcpkg_installed" / "x64-windows"
    libjxl = root / "third_party" / "libjxl"
    runtime = [release, root / "third_party/ffmpeg/bin/x64",
               vcpkg / "bin"]
    with tempfile.TemporaryDirectory(prefix="3fp_screenshot_") as folder:
        work = Path(folder)
        media = []
        # FFV1 is lossless, supports 10-bit samples and ships in the LGPL
        # dependency build too: no optional x264/x265 encoder is required.
        for name, depth, hdr in [("sdr8", 8, False), ("sdr10", 10, False), ("hdr10", 10, True)]:
            path = work / (name + ".mkv")
            command = [args.ffmpeg, "-hide_banner", "-loglevel", "error", "-y",
                       "-f", "lavfi", "-i", "color=c=0x808080:s=160x90:r=5:d=3" if hdr
                       else "color=c=0x804020:s=160x90:r=5:d=3",
                       "-vf", "format=yuv420p10le" if depth == 10 else "format=yuv420p",
                       "-c:v", "ffv1", "-level", "3", "-color_primaries", "bt2020" if hdr else "bt709",
                       "-color_trc", "smpte2084" if hdr else "bt709",
                       "-colorspace", "bt2020nc" if hdr else "bt709", str(path)]
            result = subprocess.run(command, cwd=work, capture_output=True, text=True, timeout=60)
            if result.returncode:
                print(result.stdout + result.stderr)
                return result.returncode
            media.append(str(path))
        exe = work / "ScreenshotReadbackTests.exe"
        batch = work / "build.bat"
        batch.write_text(
            "@echo off\r\n"
            f'call "{find_vcvars()}" >nul\r\n'
            f'cl /nologo /std:c++20 /EHsc /W4 /utf-8 /MD /DJXL_STATIC_DEFINE=1 /I"{native}" /I"{libjxl / "include"}" '
            f'"{root / "FFF.Native.Tests/ScreenshotReadbackTests.cpp"}" /Fe:"{exe}" '
            f'/link /LIBPATH:"{release}" /LIBPATH:"{libjxl / "lib/x64"}" /LIBPATH:"{vcpkg / "lib"}" '
            "FFF.Native.lib jxl.lib jxl_cms.lib hwy.lib user32.lib\r\n"
            "exit /b %ERRORLEVEL%\r\n", encoding="utf-8")
        build = subprocess.run(["cmd", "/c", str(batch)], cwd=work, capture_output=True, text=True, timeout=120)
        if build.returncode:
            print(build.stdout + build.stderr)
            return build.returncode
        env = os.environ.copy()
        env["PATH"] = ";".join(map(str, runtime)) + ";" + env.get("PATH", "")
        result = subprocess.run([str(exe), *media, str(work)], cwd=work, env=env,
                                capture_output=True, text=True, timeout=240)
        print(result.stdout)
        if result.returncode:
            print(result.stderr)
        return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
