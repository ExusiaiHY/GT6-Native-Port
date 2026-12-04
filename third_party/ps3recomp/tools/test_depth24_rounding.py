#!/usr/bin/env python3
"""Depth targets stored to guest memory and read back as textures (D115).

Builds libs/video/tests/test_depth24_rounding.c (which compiles the draw engine in through
test_rsx_draw_engine.c) and runs it: DEPTH24_D8 and DEPTH16 values are stored big-endian
with literal expected bytes, the cache refreshes on a new depth write, and a depth texture
whose SET_TEXTURE_FORMAT bit 3 is clear (BORDER_TEXTURE) keeps the depth paths.

Usage:
    python3 tools/test_depth24_rounding.py
"""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    if os.name == "nt":
        print("SKIP: neutral C fixture requires the POSIX toolchain; run on macOS/Linux")
        return 0
    root = Path(__file__).resolve().parents[1]
    sources = ["tests/test_depth24_rounding.c", "rsx_draw_engine.c", "rsx_dispatch.c", "rsx_vertex_compact.c",
               "rsx_texture_layout.c", "rsx_vp_decompiler.c", "rsx_fp_decompiler.c"]
    with tempfile.TemporaryDirectory(prefix="rsx-depth24-") as directory:
        binary = Path(directory) / "test_depth24_rounding"
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-w", "-Iinclude",
                        "-Ilibs/video", "-Ilibs/video/tests", "-o", str(binary),
                        *["libs/video/" + s for s in sources], "-lm"], cwd=root, check=True)
        r = subprocess.run([str(binary)], cwd=root, capture_output=True, text=True)
        print("\n".join(l for l in r.stdout.splitlines() if not l.startswith("[rsx")))
        return r.returncode


if __name__ == "__main__":
    raise SystemExit(main())
