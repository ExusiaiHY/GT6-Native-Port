#!/usr/bin/env python3
"""Check the Metal backend's color_target_write (D85): a rectangle written into a colour
target reads back exactly and the pixels around it are kept."""
import pathlib
import platform
import subprocess
import tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
if platform.system() != "Darwin":
    print("SKIP: Metal requires macOS")
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix="metal-color-target-write-") as tmp:
    binary = pathlib.Path(tmp) / "test"
    subprocess.run(["clang", "-fobjc-arc", "-Iinclude", "-Ilibs/video",
                    "libs/video/tests/test_metal_color_target_write.m",
                    "libs/video/rsx_texture_layout.c", "libs/video/rsx_pipeline_cache.c", "libs/video/rsx_shader_msl.cpp",
                    "-lc++", "-Wl,-dead_strip",
                    "-framework", "Metal", "-framework", "Cocoa",
                    "-framework", "QuartzCore", "-o", str(binary)],
                   cwd=ROOT, check=True, timeout=120)
    subprocess.run([str(binary)], check=True, timeout=30)
