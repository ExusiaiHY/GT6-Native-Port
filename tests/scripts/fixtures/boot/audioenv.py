#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Records the audio variables it was given and answers like cellAudio (patch 0082): "host
# output: null" when PS3_AUDIO_OUT=null, "device" otherwise; then flips and presents a frame.
import os, sys, time
sys.path.insert(0, os.path.dirname(__file__))
import _common
f = _common.open_log()
for k in ("PS3_AUDIO_OUT", "SDL_AUDIODRIVER", "PS3_NO_AUDIO", "PS3_MUTE"):
    print(k + "=" + os.environ.get(k, "<unset>"), flush=True)
print("[cellAudio] Init()", flush=True)
print("[cellAudio] host output: "
      + ("null" if os.environ.get("PS3_AUDIO_OUT") == "null" else "device"), flush=True)
_common.key(f, 0, "boot:start")
_common.key(f, 1, "gcm:flip")
d = os.path.join(os.environ["PS3RECOMP_METAL_FRAME_DIR"], "frame_000001.ppm")
open(d, "wb").write(b"P6\n1 1\n255\n\xff\xff\xff")
time.sleep(3600)
