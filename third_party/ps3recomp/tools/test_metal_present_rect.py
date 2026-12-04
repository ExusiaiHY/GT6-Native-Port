#!/usr/bin/env python3
"""The Metal backend's present_rect: a display buffer smaller than the surface at
its address presents exactly that top-left rectangle."""
import pathlib
import platform
import subprocess
import tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
if platform.system() != "Darwin":
    print("SKIP: Metal requires macOS")
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix="metal-present-rect-") as tmp:
    binary = pathlib.Path(tmp) / "test"
    subprocess.run(["clang", "-fobjc-arc", "-Iinclude", "-Ilibs/video",
                    "libs/video/tests/test_metal_present_rect.m",
                    "libs/video/rsx_texture_layout.c", "libs/video/rsx_pipeline_cache.c", "libs/video/rsx_shader_msl.cpp",
                    "-lc++", "-Wl,-dead_strip",
                    "-framework", "Metal", "-framework", "Cocoa",
                    "-framework", "QuartzCore", "-o", str(binary)],
                   cwd=ROOT, check=True, timeout=120)
    subprocess.run([str(binary)], check=True, timeout=30)
