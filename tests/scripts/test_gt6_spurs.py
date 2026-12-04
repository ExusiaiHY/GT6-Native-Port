# SPDX-License-Identifier: GPL-2.0-or-later
"""port/gt6_spurs.cpp: the runtime settings GT6's SPU work needs (D33, D82).

Compiles gt6_spurs.cpp with a stub path header and calls gt6_configure_spurs(), then checks the
environment it leaves: the RSX waits at a semaphore ACQUIRE (GCM_SEMA_ACQUIRE=1, with its
bound) as the hardware does, the walker waits at a self-JUMP park as the RSX does (a hole for
ever, GCM_PARK_HOLE_GRACE_MS=0; other parks 24 h, GCM_PARK_GRACE_MS=86400000; D120), and a
value the caller already set is kept."""
import os
import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]

MAIN = r'''
#include <cstdint>
#include <cstdio>
#include <cstdlib>
extern "C" {
void (*g_spu_job_interp_hook)(uint64_t, uint32_t);
void ps3_msf(const char*, ...) {}
void gt6_configure_spurs(void);
}
int main() {
    gt6_configure_spurs();
    const char* names[] = {"GCM_SEMA_ACQUIRE", "GCM_SEMA_ACQUIRE_MS", "SPU_JOB_INTERP",
                           "GCM_PARK_HOLE_GRACE_MS", "GCM_PARK_GRACE_MS"};
    for (const char* n : names) { const char* v = std::getenv(n); std::printf("%s=%s\n", n, v ? v : "<unset>"); }
    return 0;
}
'''


@pytest.fixture
def configure(tmp_path):
    (tmp_path / "gt6_paths.h").write_text(f'#define GT6_DEFAULT_SPU_MISSED "{tmp_path / "spu-missed"}"\n')
    (tmp_path / "main.cpp").write_text(MAIN)
    exe = tmp_path / "t"
    subprocess.run(["c++", "-std=c++17", "-I", str(tmp_path), "-o", str(exe), str(tmp_path / "main.cpp"),
                    str(REPO / "port" / "gt6_spurs.cpp")], check=True, capture_output=True)

    def run(**env):
        base = {k: v for k, v in os.environ.items() if not k.startswith(("GCM_", "SPU_", "SPURS_"))}
        r = subprocess.run([str(exe)], capture_output=True, text=True, env={**base, **env}, check=True)
        return dict(line.split("=", 1) for line in r.stdout.splitlines() if "=" in line and "[" not in line)

    def boot_line(**env):
        base = {k: v for k, v in os.environ.items() if not k.startswith(("GCM_", "SPU_", "SPURS_"))}
        r = subprocess.run([str(exe)], capture_output=True, text=True, env={**base, **env}, check=True)
        return next(line for line in r.stdout.splitlines() if line.startswith("[boot] SPURS"))
    run.boot_line = boot_line
    return run


@pytest.mark.skipif(shutil.which("c++") is None, reason="no C++ compiler")
def test_rsx_waits_at_semaphore_acquire(configure):
    got = configure()
    assert got["GCM_SEMA_ACQUIRE"] == "1"
    assert got["GCM_SEMA_ACQUIRE_MS"] == "5000"
    assert got["SPU_JOB_INTERP"] == "1"


@pytest.mark.skipif(shutil.which("c++") is None, reason="no C++ compiler")
def test_caller_values_are_kept(configure):
    got = configure(GCM_SEMA_ACQUIRE="0", GCM_SEMA_ACQUIRE_MS="250")
    assert got["GCM_SEMA_ACQUIRE"] == "0"
    assert got["GCM_SEMA_ACQUIRE_MS"] == "250"


@pytest.mark.skipif(shutil.which("c++") is None, reason="no C++ compiler")
def test_boot_line_names_the_effective_setting(configure):
    """Batch 1 review M-1: the boot line says the RSX waits only when it does."""
    assert "the RSX waits at semaphore acquires (5000 ms bound)" in configure.boot_line()
    off = configure.boot_line(GCM_SEMA_ACQUIRE="0")
    assert "does not wait at semaphore acquires (GCM_SEMA_ACQUIRE=0" in off and "RSX waits" not in off


@pytest.mark.skipif(shutil.which("c++") is None, reason="no C++ compiler")
def test_parks_wait_as_on_the_rsx(configure):
    """D120 (batch 22): GT6 patches parks in its command blocks later than the walker's 50 ms
    (and holes later than 5 s) under host load; the resync that followed dropped the GET_REPORT
    SPURS workload 5 waits on, and the race stalled. Parks now wait; a caller's values are kept,
    and the boot line names the settings."""
    got = configure()
    assert got["GCM_PARK_HOLE_GRACE_MS"] == "0" and got["GCM_PARK_GRACE_MS"] == "86400000"
    kept = configure(GCM_PARK_HOLE_GRACE_MS="5000", GCM_PARK_GRACE_MS="50")
    assert kept["GCM_PARK_HOLE_GRACE_MS"] == "5000" and kept["GCM_PARK_GRACE_MS"] == "50"
    assert "command-buffer holes wait for ever, other parks 86400000 ms" in configure.boot_line()
    assert "holes wait up to 5000 ms, other parks 50 ms" in configure.boot_line(
        GCM_PARK_HOLE_GRACE_MS="5000", GCM_PARK_GRACE_MS="50")
