#!/usr/bin/env python3
"""Build and run the seek-skip regression against the release DLL.

The runner creates the exact testsrc2/codec/GOP corpus with ffmpeg or a
standalone libav generator, validates it, then exercises the public API.
Use --work-dir to retain all outputs in a new isolated directory.
"""
import argparse
import glob
import os
import subprocess
import sys
from pathlib import Path

# Importing the shared runner must not create bytecode beside the test sources.
sys.dont_write_bytecode = True
from run_security_regression import (fixture_tool, generate_or_verify,
                                     native_dependency_root, runtime_env,
                                     work_directory, worktree_path)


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


def run(cmd: list[str], cwd: Path, env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=cwd, env=env, text=True, capture_output=True)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--ffmpeg", type=Path, default=None,
                        help="ffmpeg CLI inside the 3FP worktree (defaults to NativeDependencyRoot/ffmpeg/bin/x64/ffmpeg.exe; when absent the standalone libav generator is used instead of a system PATH ffmpeg)")
    parser.add_argument("--dll", type=Path)
    parser.add_argument("--fixture-generator", type=Path, help="standalone FixtureGenerator.exe (built automatically if omitted)")
    parser.add_argument("--media-dir", type=Path, help="existing fixtures; strictly decoded/validated before use")
    parser.add_argument("--work-dir", type=Path, help="new/empty directory retaining build, media and run logs")
    parser.add_argument("--runtime-dir", type=Path, action="append", default=[], help="additional runtime dependencies (repeatable; selected Native DLL has priority)")
    parser.add_argument("--native-dependency-root", type=Path,
                        help="native dependency root (defaults to .deps/native in the 3FP worktree)")
    parser.add_argument("--d3d12", action="store_true",
                        help="also exercise the real D3D12VA decoder and renderer")
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    native_root = native_dependency_root(root, args.native_dependency_root)
    if args.ffmpeg is None:
        candidate = native_root / "ffmpeg/bin/x64/ffmpeg.exe"
        args.ffmpeg = candidate if candidate.is_file() else None
    if args.ffmpeg and not Path(args.ffmpeg).is_file():
        parser.error(f"--ffmpeg does not exist: {args.ffmpeg}; omit it to use the standalone libav generator")
    include_dir = root / "FFF.Native"
    source = Path(__file__).resolve().parent / "SeekSkipTests.cpp"
    if args.ffmpeg and root.resolve() not in Path(args.ffmpeg).resolve().parents:
        parser.error(f"--ffmpeg must stay inside the 3FP worktree: {args.ffmpeg}")
    dll = (args.dll or root / "FFF.Native/x64/Release/FFF.Native.dll").resolve()
    if root.resolve() not in dll.parents:
        parser.error(f"--dll must stay inside the 3FP worktree: {dll}")
    release_dir = dll.parent
    import_lib = dll.with_suffix(".lib")
    if not dll.is_file() or not import_lib.is_file():
        parser.error(f"selected DLL and matching import library are required: {dll}, {import_lib}")
    log: list[str] = []

    runtime_dirs = [worktree_path(root, path, "--runtime-dir") for path in args.runtime_dir]
    with work_directory(args.work_dir, "seek-skip-", root) as work:
        env = runtime_env(root, dll, runtime_dirs, native_root)
        tool = fixture_tool(root, work, dll,
                            worktree_path(root, args.fixture_generator, "--fixture-generator")
                            if args.fixture_generator else None, runtime_dirs=runtime_dirs,
                            native_root=native_root)
        env["PATH"] = str(tool.parent) + os.pathsep + env["PATH"]
        media = worktree_path(root, args.media_dir, "--media-dir") if args.media_dir else work / "media"
        if args.media_dir and not media.is_dir():
            parser.error(f"--media-dir is not a directory: {media}")
        if args.media_dir and media == work.resolve():
            parser.error("--media-dir must not be the writable --work-dir")
        if not args.media_dir:
            media.mkdir()

        def make(name: str, *extra: str) -> None:
            cmd = [str(args.ffmpeg), "-hide_banner", "-loglevel", "error", *extra, str(media / name)]
            result = run(cmd, work, env)
            log.append("$ " + " ".join(cmd) + "\n" + result.stdout + result.stderr)
            if result.returncode != 0:
                raise SystemExit(f"fixture {name} failed")

        if args.media_dir:
            generate_or_verify(tool, "seek-skip", media, work, env, False)
        elif not args.ffmpeg:
            generate_or_verify(tool, "seek-skip", media, work, env, True)
        else:
            make("h264.mp4", "-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=30,format=yuv420p",
             "-t", "60", "-c:v", "libx264", "-preset", "ultrafast", "-crf", "32",
             "-g", "60", "-bf", "2", "-x264-params", "scenecut=0")
            make("interlaced.mp4", "-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=30,format=yuv420p",
             "-t", "10", "-flags", "+ildct+ilme", "-c:v", "libx264", "-preset", "ultrafast",
             "-crf", "32", "-g", "60", "-bf", "2", "-x264-params", "tff=1")
            make("hevc_open.mp4", "-f", "lavfi", "-i", "testsrc2=size=3840x2160:rate=30,format=yuv420p",
             "-t", "10", "-c:v", "libx265", "-preset", "ultrafast", "-crf", "32",
              "-x265-params", "open-gop=1:keyint=60:min-keyint=60:scenecut=0")
            generate_or_verify(tool, "seek-skip", media, work, env, False)

        exe = work / "SeekSkipTests.exe"
        batch = work / "build.bat"
        batch.write_text(
            "@echo off\r\n"
            'set "PATH=C:\\Windows\\System32;C:\\Windows"\r\n'
            f'call "{find_vcvars()}" >nul\r\n'
            f'cl /nologo /std:c++20 /EHsc /utf-8 /W3 /I"{include_dir}" '
            f'"{source}" /Fo:"{work / "SeekSkipTests.obj"}" /Fe:"{exe}" /link "{import_lib}"\r\n'
            "exit /b %ERRORLEVEL%\r\n",
            encoding="ascii")
        build = run(["cmd", "/c", str(batch)], work)
        log.append("$ compile\n" + build.stdout + build.stderr)
        if build.returncode != 0:
            (work / "seek_skip_tests.log").write_text("\n".join(log), encoding="utf-8")
            print(build.stdout + build.stderr)
            return build.returncode

        run_args = [str(exe), str(media)]
        if args.d3d12:
            run_args.append("--d3d12")
        run_result = subprocess.run(run_args, cwd=work, env=env,
                                    text=True, capture_output=True)
        log.append("$ run\n" + run_result.stdout + run_result.stderr)
        (work / "seek_skip_tests.log").write_text("\n".join(log), encoding="utf-8")
        print(run_result.stdout)
        if run_result.returncode != 0:
            print(run_result.stderr)
        return run_result.returncode


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except RuntimeError as error:
        print(error)
        raise SystemExit(getattr(error, "returncode", 1))
