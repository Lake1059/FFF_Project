"""Run native regressions; no ffmpeg CLI is needed with the libav fixture tool.

--work-dir retains all generated media/build/run logs in a fresh directory.
--media-dir accepts existing fixtures only after decoding and contract validation.
"""
import argparse
from contextlib import contextmanager
import ctypes
import glob
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import hashlib


def native_dependency_root(root, requested=None):
    root = root.resolve()
    candidate = requested or (root / ".deps" / "native")
    if not candidate.is_absolute():
        candidate = root / candidate
    resolved = candidate.resolve()
    if resolved != root and root not in resolved.parents:
        raise RuntimeError(f"--native-dependency-root must stay inside the 3FP worktree: {resolved}")
    return resolved


def runtime_env(root, dll, extra=(), native_root=None):
    env = os.environ.copy()
    native_root = native_root or native_dependency_root(root)
    paths = [dll.parent, *extra, native_root / "ffmpeg/bin/x64",
             native_root / "vcpkg_installed/x64-windows/bin"]
    env["PATH"] = os.pathsep.join(str(p) for p in paths if p.is_dir()) + os.pathsep + env.get("PATH", "")
    return env


def logged_run(command, work, env, log_name, timeout=180):
    result = subprocess.run([str(x) for x in command], cwd=work, env=env,
                            capture_output=True, text=True, errors="replace", timeout=timeout)
    text = ("$ " + subprocess.list2cmdline([str(x) for x in command]) + "\n" + result.stdout + result.stderr
            + f"\nEXIT={result.returncode} (0x{result.returncode & 0xffffffff:08x})\n")
    (work / log_name).write_text(text, encoding="utf-8")
    print(result.stdout, end="")
    if result.returncode:
        print(result.stderr, end="")
        raise CommandFailure(result.returncode, f"{log_name}: exit {result.returncode}; see {work / log_name}")
    return result


class CommandFailure(RuntimeError):
    def __init__(self, returncode, message):
        super().__init__(message)
        self.returncode = returncode


def find_vcvars():
    for base in (r"C:\Program Files", r"C:\Program Files (x86)"):
        hits = sorted(glob.glob(base + r"\Microsoft Visual Studio\*\*\VC\Auxiliary\Build\vcvars64.bat"))
        if hits:
            return Path(hits[-1])
    raise RuntimeError("vcvars64.bat is required to build the standalone fixture tool")


@contextmanager
def work_directory(requested, prefix, root):
    media_root = root / ".tmp-tests/native-regressions"
    if requested:
        work = requested.resolve()
        if root.resolve() not in work.parents:
            raise RuntimeError(f"--work-dir must be inside the 3FP worktree; got {work}")
        if work.exists() and any(work.iterdir()):
            raise RuntimeError(f"--work-dir must be new or empty; refusing to overwrite {work}")
        work.mkdir(parents=True, exist_ok=True)
        yield work
    else:
        media_root.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=prefix, dir=media_root) as folder:
            yield Path(folder)


def worktree_path(root, path, option):
    resolved = path.resolve(strict=True)
    if root.resolve() not in resolved.parents:
        raise RuntimeError(f"{option} must stay inside the 3FP worktree: {resolved}")
    return resolved


def selected_generator(root, path):
    return worktree_path(root, path, "--fixture-generator") if path else None


def fixture_tool(root, work, dll, supplied=None, mock=None, runtime_dirs=(), native_root=None):
    """Build or stage a real standalone libav program, never an ffmpeg impostor."""
    native_root = native_root or native_dependency_root(root)
    tools = work / "fixture-tool"
    tools.mkdir()
    exe = tools / "FixtureGenerator.exe"
    if supplied:
        supplied = supplied.resolve(strict=True)
        shutil.copy2(supplied, exe)
        # A prebuilt fixture tool may have app-local libav dependencies. Carry
        # those alongside the copy, but never reuse its Native DLL or mock.
        for dependency in supplied.parent.glob("*.dll"):
            if dependency.name.lower() not in ("fff.native.dll", "spatialmockmodule.dll"):
                shutil.copy2(dependency, tools / dependency.name)
    else:
        source = root / "FFF.Native.Tests/FixtureGenerator.cpp"
        include = native_root / "ffmpeg/include"
        lib_dir = native_root / "ffmpeg/lib/x64"
        libraries = []
        for name in ("avfilter", "avformat", "avcodec", "avutil"):
            hits = sorted(lib_dir.glob(name + "-*.lib"))
            if len(hits) != 1:
                raise RuntimeError(f"expected exactly one {name} import library under {lib_dir}")
            libraries.append(hits[0])
        batch = tools / "build.bat"
        batch.write_text(
            '@echo off\r\n' + f'call "{find_vcvars()}" >nul\r\n'
            f'cl /nologo /std:c++20 /EHsc /MD /O2 /utf-8 /I"{include}" "{source}" '
            f'/Fo:"{tools / "FixtureGenerator.obj"}" /Fe:"{exe}" /link '
            + " ".join(f'"{p}"' for p in libraries) + '\r\nexit /b %ERRORLEVEL%\r\n', encoding="utf-8")
        logged_run(["cmd", "/d", "/c", batch], work, runtime_env(root, dll, native_root=native_root), "fixture-tool-build.log")
    # The regression resolves its mock next to the executable, not the Python
    # interpreter. Copy only selected-runtime files into this isolated host.
    default_runtime_dirs = [native_root / "ffmpeg/bin/x64",
                            native_root / "vcpkg_installed/x64-windows/bin"]
    for runtime in [*default_runtime_dirs, *runtime_dirs]:
        for dependency in runtime.glob("*.dll"):
            if dependency.name.lower() not in ("fff.native.dll", "spatialmockmodule.dll"):
                destination = tools / dependency.name
                if destination.exists() and hashlib.sha256(destination.read_bytes()).digest() != hashlib.sha256(dependency.read_bytes()).digest():
                    raise RuntimeError(f"runtime DLL name collision with different contents: {dependency.name}")
                if not destination.exists():
                    shutil.copy2(dependency, destination)
    for dependency in dll.parent.glob("*.dll"):
        shutil.copy2(dependency, tools / dependency.name)
    if mock:
        shutil.copy2(worktree_path(root, mock, "--mock-module"), tools / "SpatialMockModule.dll")
    return exe


def generate_or_verify(tool, suite, media, work, env, generate):
    logged_run([tool, "generate" if generate else "verify", suite, media], work, env,
               f"fixtures-{suite}-{'generate' if generate else 'verify'}.log", timeout=600)


def verify_bmps(media):
    for name, width, height in (("small.bmp", 64, 64), ("4k.bmp", 3840, 2160), ("8k.bmp", 7680, 4320)):
        path = media / name
        with path.open("rb") as stream:
            header = stream.read(54)
        expected = 54 + ((width * 3 + 3) & ~3) * height
        if (len(header) != 54 or header[:2] != b"BM" or
                struct.unpack_from("<iiHHI", header, 18) != (width, height, 1, 24, 0) or
                path.stat().st_size != expected):
            raise RuntimeError(f"BMP fixture contract mismatch: {path}")


def bmp(path, width, height):
    stride = (width * 3 + 3) & ~3
    size = stride * height
    with path.open("wb") as stream:
        stream.write(struct.pack("<2sIHHI", b"BM", 54 + size, 0, 0, 54))
        stream.write(struct.pack("<IiiHHIIiiII", 40, width, height, 1, 24, 0, size, 2835, 2835, 0, 0))
        row = bytes(stride)
        for _ in range(height):
            stream.write(row)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--ffmpeg", type=Path, default=None,
                        help="ffmpeg CLI inside the 3FP worktree (defaults to NativeDependencyRoot/ffmpeg/bin/x64/ffmpeg.exe; when absent the standalone libav generator is used instead of a system PATH ffmpeg)")
    parser.add_argument("--dll", type=Path)
    parser.add_argument("--fixture-generator", type=Path, help="standalone FixtureGenerator.exe (built automatically if omitted)")
    parser.add_argument("--media-dir", type=Path, help="existing fixtures; validated without modification")
    parser.add_argument("--work-dir", type=Path, help="new/empty directory retaining build, media and run logs")
    parser.add_argument("--mock-module", type=Path, help="SpatialMockModule.dll for the isolated regression host (defaults to sibling of --dll)")
    parser.add_argument("--runtime-dir", type=Path, action="append", default=[], help="additional runtime dependencies (repeatable; never substitutes the selected Native DLL)")
    parser.add_argument("--native-dependency-root", type=Path,
                        help="native dependency root (defaults to .deps/native in the 3FP worktree)")
    focused = parser.add_mutually_exclusive_group()
    focused.add_argument("--input-pause-only", action="store_true")
    focused.add_argument("--audio-pool-only", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    native_root = native_dependency_root(root, args.native_dependency_root)
    if args.ffmpeg is None:
        candidate = native_root / "ffmpeg/bin/x64/ffmpeg.exe"
        args.ffmpeg = candidate if candidate.is_file() else None
    dll = (args.dll or root / "FFF.Native/x64/Release/FFF.Native.dll").resolve()
    if root.resolve() not in dll.parents:
        parser.error(f"--dll must stay inside the 3FP worktree: {dll}")
    if not dll.is_file():
        parser.error(f"Native DLL is missing: {dll}")
    if args.ffmpeg and not Path(args.ffmpeg).is_file():
        parser.error(f"--ffmpeg does not exist: {args.ffmpeg}; omit it to use the standalone libav generator")
    if args.ffmpeg and root.resolve() not in Path(args.ffmpeg).resolve().parents:
        parser.error(f"--ffmpeg must stay inside the 3FP worktree: {args.ffmpeg}")
    runtime_dirs = [worktree_path(root, path, "--runtime-dir") for path in args.runtime_dir]
    directories = [native_root / "ffmpeg/bin/x64", native_root / "vcpkg_installed/x64-windows/bin", dll.parent, *runtime_dirs]
    handles = [os.add_dll_directory(str(path)) for path in directories if path.is_dir()]
    os.environ["FFF3FP_PREFETCH_HOST"] = "0"
    try:
        if args.input_pause_only:
            native = ctypes.CDLL(str(dll))
            run = native.FFF3FP_RunInputPauseRegression
            run.argtypes = []
            run.restype = ctypes.c_int
            return run()

        with work_directory(args.work_dir, "security-", root) as work:
            env = runtime_env(root, dll, runtime_dirs, native_root)
            env["FFF3FP_PREFETCH_HOST"] = "0"
            tool = fixture_tool(root, work, dll, selected_generator(root, args.fixture_generator),
                                args.mock_module, runtime_dirs, native_root)
            env["PATH"] = str(tool.parent) + os.pathsep + env["PATH"]
            if args.audio_pool_only:
                logged_run([tool, "--run-regression", tool.parent / dll.name, "FFF3FP_RunAudioPoolRegression"],
                           work, env, "audio-pool-regression.log")
                return 0
            media = worktree_path(root, args.media_dir, "--media-dir") if args.media_dir else work / "media"
            if args.media_dir and not media.is_dir():
                parser.error(f"--media-dir is not a directory: {media}")
            if args.media_dir and media == work.resolve():
                parser.error("--media-dir must not be the writable --work-dir")
            if args.media_dir:
                verify_bmps(media)
                generate_or_verify(tool, "security", media, work, env, False)
            else:
                media.mkdir()
                make_security_media(args.ffmpeg, tool, media, work, env)
            result = logged_run([tool, "--run-regression", tool.parent / dll.name,
                                 "FFF3FP_RunSecurityRegression", media], work, env, "security-regression.log")
        return result.returncode
    finally:
        for handle in handles:
            handle.close()


def make_security_media(ffmpeg, tool, media, work, env):
    for name, w, h in [("small.bmp", 64, 64), ("4k.bmp", 3840, 2160), ("8k.bmp", 7680, 4320)]:
        bmp(media / name, w, h)
    if not ffmpeg:
        generate_or_verify(tool, "security", media, work, env, True)
        verify_bmps(media)
        return
    for name, codec in [("small.png", "png"), ("small.jpg", "mjpeg"), ("small.webp", "libwebp"),
                        ("small.tiff", "tiff"), ("small.avif", "libaom-av1")]:
        logged_run([ffmpeg, "-hide_banner", "-loglevel", "error", "-i", str(media / "small.bmp"),
                    "-frames:v", "1", "-c:v", codec, str(media / name)], work, env, name + ".generate.log", 30)
    logged_run([ffmpeg, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i",
                "testsrc2=size=64x64:rate=25", "-t", "1", "-c:v", "libx264", "-g", "25",
                "-pix_fmt", "yuv420p", str(media / "seek.mp4")], work, env, "seek.generate.log", 30)
    verify_bmps(media)
    generate_or_verify(tool, "security", media, work, env, False)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except CommandFailure as error:
        print(error)
        raise SystemExit(error.returncode)
