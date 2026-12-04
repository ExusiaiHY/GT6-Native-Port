#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Flips, then quits cleanly after FAKE_QUIT_AFTER seconds, as when the owner closes the window.
import os, sys, time
sys.path.insert(0, os.path.dirname(__file__))
import _common
f = _common.open_log()
_common.key(f, 0, "boot:start")
_common.key(f, 1, "gcm:flip")
f.flush()
time.sleep(float(os.environ.get("FAKE_QUIT_AFTER", "3")))
sys.exit(0)
