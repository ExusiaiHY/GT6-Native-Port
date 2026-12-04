#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# A child that keeps a trace ring (PS3_FIBER_TRACE) and writes it on SIGUSR1, as cellFiber does (D80).
import os, signal, sys, time
sys.path.insert(0, os.path.dirname(__file__))
import _common
f = _common.open_log()
_common.key(f, 0, "boot:start")


def dump(sig, frame):
    sys.stderr.write("[cellFiber] trace begin: last 1 of 1 events\n[cellFiber] #1 Run\n"
                     "[cellFiber] trace end: 1 events\n")
    sys.stderr.flush()


if os.environ.get("PS3_FIBER_TRACE"):
    signal.signal(signal.SIGUSR1, dump)
time.sleep(3600)
