# SPDX-License-Identifier: GPL-2.0-or-later
"""port/gt6_frame_clock.h: how often the frame clock looks at the FIFO, and that this never
changes the guest's clocks (D129).

The frame clock thread drains GT6's command stream. It used to look every 4 ms, so each time
GT6 released a park or moved `put` the walker noticed up to 4 ms late (the RSX reacts in
microseconds). It now looks every GT6_FIFO_POLL_US microseconds (default 500). The vblank and
flip ticks stay on their 16 ms wall-clock grid whatever the poll interval, and the window's
event pump and the boot-time presents keep their old 4 ms cadence."""
import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]

MAIN = r'''
#include <cstdio>
#include <cstdlib>
#include "gt6_frame_clock.h"
int main(int argc, char** argv) {
    const char* cases[] = {"", "4000", "100", "0", "10", "100000", "junk", "250"};
    std::printf("poll(null)=%u\n", gt6_fifo_poll_us(nullptr));
    for (const char* c : cases) std::printf("poll(%s)=%u\n", c, gt6_fifo_poll_us(c));
    /* Ticks fired over 9.99 s of wall time, polled every p microseconds. */
    const unsigned polls[] = {4000, 500, 100, 333};
    for (unsigned p : polls) {
        unsigned long long next = 0, ticks = 0, slow = 0, last_slow = 0;
        for (unsigned long long us = 0; us <= 9990000ull; us += p) {
            unsigned long long now = us / 1000;           /* GetTickCount64: ms */
            ticks += gt6_frame_clock_ticks_due(now, &next);
            slow += gt6_frame_clock_slow_due(now, &last_slow);
        }
        std::printf("ticks(%u)=%llu slow(%u)=%llu\n", p, ticks, p, slow);
    }
    /* Far behind: at most 240 ticks, then the grid restarts at now. */
    unsigned long long next = 0;
    unsigned fired = gt6_frame_clock_ticks_due(100000, &next);
    std::printf("behind=%u next=%llu\n", fired, next);
    return 0;
}
'''


@pytest.fixture(scope="module")
def clock(tmp_path_factory):
    if shutil.which("c++") is None:
        pytest.skip("no C++ compiler")
    tmp = tmp_path_factory.mktemp("frame_clock")
    (tmp / "main.cpp").write_text(MAIN)
    exe = tmp / "t"
    subprocess.run(["c++", "-std=c++17", "-I", str(REPO / "port"), "-o", str(exe), str(tmp / "main.cpp")],
                   check=True, capture_output=True)
    out = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout
    vals = {}
    for line in out.splitlines():
        for part in line.split():
            k, v = part.split("=", 1)
            vals[k] = v
    return vals


def test_fifo_poll_default_and_switch(clock):
    assert clock["poll(null)"] == "500"
    assert clock["poll()"] == "500"
    assert clock["poll(4000)"] == "4000"      # the old cadence, for an A/B
    assert clock["poll(100)"] == "100"
    assert clock["poll(250)"] == "250"
    assert clock["poll(junk)"] == "500"
    assert clock["poll(0)"] == "500"
    assert clock["poll(10)"] == "50"          # floor: a busy loop is not wanted
    assert clock["poll(100000)"] == "4000"    # ceiling: never slower than before


def test_vblank_ticks_do_not_depend_on_the_poll(clock):
    # 9.99 s on a 16 ms grid from t=0: ticks at 0, 16, ..., 9984 ms = 625 ticks, whatever the poll.
    for p in (4000, 500, 100, 333):
        assert clock[f"ticks({p})"] == "625", p


def test_pump_and_boot_presents_keep_the_4ms_cadence(clock):
    # The event pump and the presents before the first flip run at most every 4 ms.
    for p in (500, 100, 333):
        assert int(clock[f"slow({p})"]) <= 9990 // 4, p
    # At the old 4 ms poll every look does it, as before (the first look at t=0 is not due).
    assert int(clock["slow(4000)"]) == 9988 // 4


def test_far_behind_fires_at_most_240_and_resyncs(clock):
    assert clock["behind"] == "240"
    assert clock["next"] == "100000"
