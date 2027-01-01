#!/usr/bin/env python3
"""P0 dynamic-pool regression: the single-route opening seed must not pin the
presentation queue at three frames once real pictures arrive.

Drives the windowed ``pool_probe.exe`` host against the release native DLL and
parses its ``[pool]`` trace lines. The checked scenario is a windowed single
route, 1080p60 AVC, software decode, profile 0 -- the same configuration the
original P0 evidence (``probe_1080p60_avc_p0.log``) was recorded under.

CI applicability
-----------------
This check is NOT headless-CI ready: ``pool_probe.exe`` creates a visible popup
window and presents through the renderer, so it needs an interactive desktop
session (and a CPU/GPU that can open the decoder). It is kept as a standalone,
exit-code-driven script that a desktop manual run or a desktop CI job can call.
There is no native headless assertion for the admission limit because the limit
is derived from the live queue and arbiter grant, which only exist with a real
open session and window.

The default steady-state floor (``--min-limit``) is 8 for 1080p60 AVC. The
trace ``cap=`` field is the time-based look-ahead cap (11), but the single-route
frame tier for a ~3.0 MiB NV12 picture caps admission at 8
(``SingleRouteFrameCap``); the known-good healthy sample ``pool_rep1.log``
reads ``cap=11 limit=8``. The seed defect to catch is ``limit=3`` stuck with
``starved=1.00``; a healthy run settles at the tiered cap, not at 11.

Exit code 0 = assertions passed, 1 = failed, 2 = setup/environment error.
"""
import argparse
import os
import re
import subprocess
import sys
from pathlib import Path


POOL_LINE = re.compile(
    r"cap=(?P<cap>\d+) limit=(?P<limit>\d+) queued=(?P<queued>\d+) "
    r"frame=(?P<frame>\d+) grant=(?P<grant>[\d.]+)MiB fps=(?P<fps>[\d.]+) "
    r"bound=(?P<bound>[\d.]+) starved=(?P<starved>[\d.]+) dropped=(?P<dropped>\d+)"
)


def run_probe(probe: Path, media: Path, release_dir: Path, seconds: int,
              single_route: bool, log_path: Path, native_root: Path) -> tuple[int, list[dict]]:
    eval_dir = probe.parent
    ffmpeg_bin = native_root / "ffmpeg" / "bin" / "x64"
    vcpkg_bin = native_root / "vcpkg_installed" / "x64-windows" / "bin"
    env = os.environ.copy()
    env["PATH"] = ";".join(str(p) for p in (release_dir, ffmpeg_bin, vcpkg_bin, eval_dir) if p.exists()) \
        + ";" + env.get("PATH", "")
    env["FFF_POOL_TRACE"] = "1"
    env["FFF3FP_SINGLE_ROUTE"] = "1" if single_route else "0"

    args = [str(probe), "0", "1920", "1080", "0", str(media), str(seconds), "cpu", "0"]
    result = subprocess.run(args, cwd=eval_dir, env=env, text=True,
                            capture_output=True)
    combined = result.stdout + result.stderr
    log_path.write_text(combined, encoding="utf-8")
    samples = []
    for line in combined.splitlines():
        match = POOL_LINE.search(line)
        if match:
            samples.append({k: (float(v) if k in ("grant", "fps", "bound", "starved")
                                else int(v))
                            for k, v in match.groupdict().items()})
    return result.returncode, samples


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--release-dir", type=Path,
                        help="FFF.Native x64/Release directory (DLL + lib)")
    parser.add_argument("--probe", type=Path, help="pool_probe.exe path")
    parser.add_argument("--media", type=Path, help="1080p60 AVC mp4")
    parser.add_argument("--native-dependency-root", type=Path,
                        help="native dependency root (defaults to .deps/native in the 3FP worktree)")
    parser.add_argument("--seconds", type=int, default=8)
    parser.add_argument("--min-limit", type=int, default=8,
                        help="steady-state admission floor for this tier (see docstring)")
    parser.add_argument("--max-starved", type=float, default=0.5)
    parser.add_argument("--control-nosingle", action="store_true",
                        help="also run the single-route-off control: limit must equal cap")
    args = parser.parse_args()

    root = Path(__file__).resolve().parent.parent
    native_root = args.native_dependency_root or (root / ".deps" / "native")
    if not native_root.is_absolute():
        native_root = root / native_root
    native_root = native_root.resolve()
    if native_root != root.resolve() and root.resolve() not in native_root.parents:
        parser.error(f"--native-dependency-root must stay inside the 3FP worktree: {native_root}")
    release_dir = args.release_dir or root / "FFF.Native" / "x64" / "Release"
    eval_dir = root / ".tmp-tests" / "dynamic-pool-eval"
    probe = args.probe or eval_dir / "pool_probe.exe"
    media = args.media or eval_dir / "media" / "1080p60_avc_l51.mp4"
    if not media.exists():
        media = eval_dir / "media" / "1080p60_avc_l42.mp4"

    if not (release_dir / "FFF.Native.dll").exists():
        print(f"FAIL: release DLL not found: {release_dir / 'FFF.Native.dll'}")
        return 2
    if not probe.exists():
        print(f"FAIL: probe not found (build build_pool_probe.bat first): {probe}")
        return 2
    if not media.exists():
        print(f"FAIL: media not found: {media}")
        return 2

    log_dir = eval_dir / "p0fix-20261205"
    log_dir.mkdir(parents=True, exist_ok=True)

    code, samples = run_probe(probe, media, release_dir, args.seconds, True,
                              log_dir / "p0_regression_single.log", native_root)
    if code != 0:
        print(f"FAIL: probe exited {code}")
        return 1
    if len(samples) < 2:
        print(f"FAIL: only {len(samples)} [pool] sample(s); need steady-state samples")
        return 1

    # First trace line is the opening/seed sample; steady state is the rest.
    warmup, steady = samples[0], samples[1:]
    limits = [s["limit"] for s in steady]
    starved = [s["starved"] for s in steady]
    failures = []

    if min(limits) < args.min_limit:
        failures.append(f"steady limit {limits} below floor {args.min_limit}")
    if any(s["limit"] == 3 for s in steady):
        failures.append(f"seeded 3-frame limit persisted into steady state: {steady}")
    if sum(starved) / len(starved) >= args.max_starved:
        failures.append(f"mean starved {sum(starved) / len(starved):.2f} >= {args.max_starved}")
    if all(s["starved"] >= 0.99 for s in steady):
        failures.append("steady samples all starved=1.00 (queue never fed)")

    print(f"single-route warmup: cap={warmup['cap']} limit={warmup['limit']} "
          f"queued={warmup['queued']} starved={warmup['starved']:.2f}")
    for sample in steady:
        print(f"single-route steady: cap={sample['cap']} limit={sample['limit']} "
              f"queued={sample['queued']} starved={sample['starved']:.2f} "
              f"dropped={sample['dropped']}")

    if args.control_nosingle:
        ctl_code, ctl = run_probe(probe, media, release_dir, args.seconds, False,
                                  log_dir / "p0_regression_nosingle.log", native_root)
        if ctl_code != 0 or not ctl:
            failures.append(f"nosingle control did not run (exit={ctl_code}, samples={len(ctl)})")
        else:
            for sample in ctl[1:]:
                if sample["limit"] != sample["cap"]:
                    failures.append(
                        f"nosingle control limit={sample['limit']} != cap={sample['cap']}")
                print(f"nosingle control: cap={sample['cap']} limit={sample['limit']} "
                      f"queued={sample['queued']} starved={sample['starved']:.2f}")

    if failures:
        for failure in failures:
            print(f"FAIL: {failure}")
        return 1
    print("P0 dynamic-pool regression: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
