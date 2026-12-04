#!/usr/bin/env python3
"""Border textures and wide swizzled texels in the RSX texture layout.

A texture whose SET_TEXTURE_FORMAT bit 3 is clear (BORDER_TEXTURE) stores a
ring of border texels round every face and level: swizzled at next_pow2(w + 8)
x next_pow2(h + 8) with the image at (4, 4), linear with one texel more each
side. A swizzled texel wider than 4 bytes is stored as 32-bit words swizzled as
texels of a wider image. Read as a plain texture, Gran Turismo 6's 8x8 FP16
ambient cube took its faces from the padding (NaN and huge halves, the car and
road drawn in saturated colour blocks). libs/video/tests/test_texture_border.c
checks the sizes, the cube stride (0x3000 for GT6's cube) and the decode.

Needs a host C compiler (under CI=1 a missing one fails instead of skipping).

Usage:
    python3 tools/test_texture_border.py
"""

import os
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
SOURCES = [os.path.join(ROOT, "libs", "video", "tests", "test_texture_border.c"),
           os.path.join(ROOT, "libs", "video", "rsx_texture_layout.c")]


def _cc():
    return (shutil.which(os.environ.get("CC", "cc")) or shutil.which("clang")
            or shutil.which("gcc"))


def main():
    cc = _cc()
    if cc is None:
        if os.environ.get("CI"):
            print("FAIL: no C compiler found")
            return 1
        print("skip test_texture_border.c: no C compiler")
        return 0
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "test_texture_border")
        r = subprocess.run([cc, "-std=gnu17", "-w", "-I" + os.path.join(ROOT, "include"),
                            "-I" + os.path.join(ROOT, "libs", "video"), "-o", exe] + SOURCES,
                           capture_output=True, text=True)
        if r.returncode != 0:
            print("FAIL: fixture did not build")
            print((r.stdout + r.stderr)[-4000:])
            return 1
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        print(r.stdout)
        return r.returncode


if __name__ == "__main__":
    sys.exit(main())
