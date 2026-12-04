#!/usr/bin/env python3
"""The draw engine's colour-feedback and target-set checks
(libs/video/tests/test_color_feedback_engine.c, which compiles rsx_draw_engine.c in through
test_rsx_draw_engine.c): own-target copies, top-left rectangle reads (0045, 0057),
depth-only passes (0058), display-buffer guest writes (0059, 0063), reads of part of another
surface (0063) and their recency guard and counts (0064)."""
import os
from pathlib import Path
import subprocess
import tempfile


def main():
    if os.name == "nt":
        print("SKIP: neutral C fixture requires the POSIX toolchain; run on macOS/Linux")
        return
    root = Path(__file__).resolve().parents[1]
    sources = ["tests/test_color_feedback_engine.c", "rsx_dispatch.c", "rsx_vertex_compact.c",
               "rsx_texture_layout.c", "rsx_vp_decompiler.c", "rsx_fp_decompiler.c"]
    with tempfile.TemporaryDirectory(prefix="rsx-feedback-") as directory:
        binary = Path(directory) / "test_color_feedback_engine"
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu17", "-w", "-Iinclude",
                        "-Ilibs/video", "-Ilibs/video/tests", "-o", str(binary),
                        *["libs/video/" + s for s in sources]], cwd=root, check=True)
        subprocess.run([str(binary)], cwd=root, check=True)


if __name__ == "__main__":
    main()
