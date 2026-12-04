#!/usr/bin/env python3
"""Check the Metal backend's depth_as_color against the store through guest memory:
Z24S8 read as A8R8G8B8 (depth bytes and the stencil byte) and Z16 read as DEPTH16."""
import pathlib
import platform
import subprocess
import tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
if platform.system() != "Darwin":
    print("SKIP: Metal requires macOS")
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix="metal-depth-as-color-") as tmp:
    binary = pathlib.Path(tmp) / "test"
    subprocess.run(["clang", "-fobjc-arc", "-Iinclude", "-Ilibs/video",
                    "libs/video/tests/test_metal_depth_as_color.m",
                    "libs/video/rsx_texture_layout.c", "libs/video/rsx_pipeline_cache.c", "libs/video/rsx_shader_msl.cpp",
                    "-lc++", "-Wl,-dead_strip",
                    "-framework", "Metal", "-framework", "Cocoa",
                    "-framework", "QuartzCore", "-o", str(binary)],
                   cwd=ROOT, check=True, timeout=120)
    subprocess.run([str(binary)], check=True, timeout=30)
