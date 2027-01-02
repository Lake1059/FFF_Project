#!/usr/bin/env python3
"""Regenerate 3FP/Render/ShaderBytecode.h from the HLSL sources embedded in
VideoRenderer.cpp.

Why this exists
---------------
The playback pixel shaders are consumed as **precompiled DXBC** (ShaderBytecode.h)
so nothing compiles HLSL at runtime. That also means editing the HLSL string in
VideoRenderer.cpp has no effect until this script is run. In particular the P3
gamut switch (ResolveSourceGamut -> Gamut == 2 -> P3To709) only becomes live
after a regeneration: an old array paired with a tri-state resolver silently
routes P3 through the Rec.2020 matrix.

Usage
-----
    python tools/generate_shader_bytecode.py                  # auto-detect fxc
    python tools/generate_shader_bytecode.py --fxc <path>     # explicit compiler
    python tools/generate_shader_bytecode.py --dry-run        # list what it would do
    python tools/generate_shader_bytecode.py --sdr-specializations # SDR layout variants
    python tools/generate_shader_bytecode.py --d3d12-backdrop     # native cover blur

Requirements: the Windows SDK HLSL compiler (fxc.exe). It ships with
"Windows Kits\\10\\bin\\<version>\\x64\\fxc.exe"; the script probes the newest
installed version if --fxc is omitted.

The generated file is written next to the source header and must be reviewed
like any other generated artefact: the kernel links ShaderBytecode.h directly,
so a wrong array silently changes what every frame looks like.
"""

from __future__ import annotations

import argparse
import glob
import hashlib
import os
import re
import subprocess
import sys
import tempfile

# Paths are resolved relative to this file so the generator lives inside the kernel
# repository: ShaderBytecode.h is a 1.1 MB generated artefact that the kernel links
# directly, so "how was this produced" has to be answerable from a clean checkout.
TREE_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SOURCE_CPP = os.path.join(
    TREE_ROOT, "FFF.Native", "3FP", "Render", "VideoRenderer.cpp"
)
OUTPUT_HEADER = os.path.join(
    TREE_ROOT, "FFF.Native", "3FP", "Render", "ShaderBytecode.h"
)

# (HLSL constant in VideoRenderer.cpp, generated array name, shader profile,
#  optional #defines prepended before compilation)
SHADERS = [
    ("VertexShaderSource", "FFFVertexShaderBytecode", "vs_5_0"),
    ("PixelShaderSource", "FFFPixelShaderBytecode", "ps_5_0"),
    # D3D12 native-decode path: sample the decoder's texture-array slice directly.
    # Kept as a separate permutation so every existing 2D-source pipeline remains
    # bit-identical and the direct path can be gated by an environment variable.
    ("PixelShaderSource", "FFFDirectPixelShaderBytecode", "ps_5_0", "#define FFF_D3D12_SOURCE_ARRAY 1\n"),
    # Same HLSL, one compile-time switch: the auxiliary layer arrives as a hardware
    # P010 surface (chroma interleaved in one R16G16 view) instead of three CPU
    # uploads. Kept as a separate array so the planar bytecode stays bit-identical
    # for every stream that has no auxiliary layer.
    ("PixelShaderSource", "FFFPixelPackedShaderBytecode", "ps_5_0", "#define FFF_EL_PACKED 1\n"),
    # Combined permutation: native array base source AND packed hardware auxiliary
    # layer. The base planes stay Texture2DArray (t0/t1/t2) and the EL planes stay
    # the packed float pair (t5/t6), so a layered frame can sample both decoder
    # surfaces without a GPU-to-GPU copy. b0/b2/b3 layout and the t5/t6/t7 slot
    # contract are unchanged; the EL slice rides the spare b0 Reserved uint.
    ("PixelShaderSource", "FFFPixelDirectPackedShaderBytecode", "ps_5_0",
        "#define FFF_D3D12_SOURCE_ARRAY 1\n#define FFF_EL_PACKED 1\n"),
    ("ScalePixelShaderSource", "FFFScalePixelShaderBytecode", "ps_5_0"),
    # D3D12 first-pass separable scale over a borrowed decoder texture array.
    # Kept separate so D3D11's 2D scale bytecode and root signature stay unchanged.
    ("ScalePixelShaderSource", "FFFScaleArrayPixelShaderBytecode", "ps_5_0",
        "#define FFF_SCALE_SOURCE_ARRAY 1\n"),
    ("CoverBackdropPixelShaderSource", "FFFCoverBackdropPixelShaderBytecode", "ps_5_0"),
    ("TimedTextPixelShaderSource", "FFFTimedTextPixelShaderBytecode", "ps_5_0"),
    ("TimedTextSpriteVertexShaderSource", "FFFTimedTextSpriteVertexShaderBytecode", "vs_5_0"),
    ("TimedTextSpritePixelShaderSource", "FFFTimedTextSpritePixelShaderBytecode", "ps_5_0"),
]

DECLARATION = re.compile(
    r'constexpr\s+const\s+char\*\s+' + r'(\w+)' + r'\s*=\s*R"\((.*?)\)";',
    re.DOTALL,
)


def extract_sources(cpp_text: str) -> dict[str, str]:
    found = {name: body for name, body in DECLARATION.findall(cpp_text)}
    missing = [entry[0] for entry in SHADERS if entry[0] not in found]
    if missing:
        raise SystemExit(
            "VideoRenderer.cpp does not declare: " + ", ".join(missing)
            + "\n(the raw-string declarations changed; update SHADERS/DECLARATION)"
        )
    return found


def find_fxc() -> str:
    pattern = r"C:\Program Files (x86)\Windows Kits\10\bin\*\x64\fxc.exe"
    candidates = sorted(glob.glob(pattern))
    if not candidates:
        raise SystemExit(
            "fxc.exe not found under Windows Kits\\10\\bin. Pass --fxc <path> "
            "(the Windows SDK HLSL compiler is required)."
        )
    return candidates[-1]  # newest SDK version sorts last


def compile_shader(fxc: str, hlsl: str, profile: str, workdir: str) -> bytes:
    source_path = os.path.join(workdir, "shader.hlsl")
    object_path = os.path.join(workdir, "shader.cso")
    with open(source_path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(hlsl)
    command = [
        fxc,
        "/nologo",
        "/T", profile,
        "/O3",
        "/Fo", object_path,
        source_path,
    ]
    result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0 or not os.path.exists(object_path):
        raise SystemExit(
            f"fxc failed for {profile}:\n{result.stdout}\n{result.stderr}"
        )
    with open(object_path, "rb") as handle:
        return handle.read()


def effective_shaders(shaders, sources, sdr_specializations: bool):
    result = []
    for index, entry in enumerate(shaders):
        name, array, profile = entry[0], entry[1], entry[2]
        defines = entry[3] if len(entry) > 3 else ""
        if sdr_specializations:
            hlsl = f"#define FFF_SDR_LAYOUT {index}\n" + sources[name]
        else:
            hlsl = defines + sources[name]
        result.append((name, array, profile, hlsl))
    return result


def source_fingerprint(effective) -> str:
    """Hash every effective HLSL string and compile target, not the VCS metadata.

    The fingerprint is stored next to the bytecode arrays so a build can refuse
    a header whose HLSL source changed without regenerating it (the stale
    bytecode would otherwise keep running the previous shader silently).
    """
    digest = hashlib.sha256()
    for name, array, profile, hlsl in effective:
        for part in (name, array, profile, hlsl):
            digest.update(part.encode("utf-8"))
            digest.update(b"\0")
    return digest.hexdigest()


def format_array(name: str, blob: bytes) -> str:
    # Reproduce the committed layout exactly: six values per line, the first column
    # right-aligned in width 7, the rest in width 4, a comma after every value except
    # the array's last one, and one trailing space on every line that is followed by
    # another. The ragged widths are why this is spelled out instead of a single
    # format string. Getting it wrong rewrites all 24k lines of the header for a
    # one-shader change, which makes the generated blob unreviewable in a patch.
    lines = [f"inline const BYTE {name}[] =", "{"]
    last = len(blob) - 1
    for offset in range(0, len(blob), 6):
        parts = []
        for index, byte in enumerate(blob[offset:offset + 6]):
            position = offset + index
            parts.append(f"{byte:{7 if position % 6 == 0 else 4}d}")
            if position != last:
                parts.append(",")
        line = "".join(parts)
        if position != last:
            line += " "
        lines.append(line)
    lines.append("};")
    return "\n".join(lines)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fxc", help="path to fxc.exe (auto-detected by default)")
    parser.add_argument("--dry-run", action="store_true",
                        help="only report what would be regenerated")
    parser.add_argument("--verify-source", action="store_true",
                        help="fail if the generated header's source fingerprint is stale")
    parser.add_argument("--source", default=SOURCE_CPP)
    parser.add_argument("--output", default=OUTPUT_HEADER)
    targets = parser.add_mutually_exclusive_group()
    targets.add_argument("--sdr-specializations", action="store_true",
                        help="generate equivalent SDR layout shaders into SdrShaderBytecode.h")
    targets.add_argument("--d3d12-backdrop", action="store_true",
                         help="generate D3D12/BackdropBlurBytecode.h")
    args = parser.parse_args()

    shaders = SHADERS
    if args.d3d12_backdrop:
        directory = os.path.join(os.path.dirname(OUTPUT_HEADER), "D3D12")
        source = os.path.join(directory, "BackdropBlur.hlsl") if args.source == SOURCE_CPP else args.source
        with open(source, "r", encoding="utf-8") as handle:
            sources = {"BackdropBlur.hlsl": handle.read()}
        shaders = [("BackdropBlur.hlsl", "FFFBackdropBlurBytecode", "ps_5_0")]
        if args.output == OUTPUT_HEADER:
            args.output = os.path.join(directory, "BackdropBlurBytecode.h")
    else:
        with open(args.source, "r", encoding="utf-8") as handle:
            sources = extract_sources(handle.read())

    if args.sdr_specializations:
        shaders = [("PixelShaderSource", name, "ps_5_0") for name in
                   ("FFFSdrRgbShaderBytecode", "FFFSdrPlanarShaderBytecode",
                    "FFFSdrSemiPlanarShaderBytecode")]
        if args.output == OUTPUT_HEADER:
            args.output = os.path.join(os.path.dirname(OUTPUT_HEADER), "SdrShaderBytecode.h")
    effective = effective_shaders(shaders, sources, args.sdr_specializations)
    fingerprint = source_fingerprint(effective)
    if args.verify_source:
        if not os.path.exists(args.output):
            print(f"{args.output} is missing; run tools/generate_shader_bytecode.py", file=sys.stderr)
            return 1
        with open(args.output, "r", encoding="utf-8") as handle:
            header_text = handle.read()
        match = re.search(r"// Source-SHA256: ([0-9a-f]{64})", header_text)
        if not match or match.group(1) != fingerprint:
            recorded = match.group(1) if match else "none"
            print(f"{args.output} is stale (source {fingerprint}, header {recorded}); "
                  "run tools/generate_shader_bytecode.py and rebuild", file=sys.stderr)
            return 1
        print(f"{os.path.basename(args.output)} matches HLSL source ({fingerprint[:12]})")
        return 0
    if args.dry_run:
        for entry in shaders:
            name, array, profile = entry[0], entry[1], entry[2]
            print(f"{name} -> {array} ({profile}), {len(sources[name])} bytes of HLSL")
        print(f"source sha256: {fingerprint}")
        return 0

    fxc = args.fxc or find_fxc()
    print(f"fxc: {fxc}")

    blocks = []
    with tempfile.TemporaryDirectory() as workdir:
        for name, array, profile, hlsl in effective:
            blob = compile_shader(fxc, hlsl, profile, workdir)
            print(f"{array}: {len(blob)} bytes ({profile})")
            block = format_array(array, blob)
            if args.sdr_specializations or args.d3d12_backdrop or name.startswith("TimedTextSprite"):
                block = "\n".join(line.rstrip() for line in block.splitlines())
            blocks.append(block)

    header = "#pragma once\n\n#include <d3d11.h>\n\n"
    header += (
        "// Generated at build preparation time with the Windows SDK HLSL compiler.\n"
        "// Keep these arrays in the Native binary so playback never compiles HLSL at runtime.\n"
    )
    if args.d3d12_backdrop:
        header += "// Regenerate with tools/generate_shader_bytecode.py --d3d12-backdrop.\n\n"
    else:
        header += ("// Regenerate with tools/generate_shader_bytecode.py after editing the HLSL in\n"
                   "// VideoRenderer.cpp.\n\n")
    if args.sdr_specializations:
        header += "// Use --sdr-specializations to regenerate this header.\n\n"
    header += f"// Source-SHA256: {fingerprint}\n"
    header += "\n\n".join(blocks) + "\n"

    with open(args.output, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(header)
    print(f"wrote {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
