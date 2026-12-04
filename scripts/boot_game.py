#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the native gt6 binary unattended and record how far it got (dev-only).

Usage:
    .venv/bin/python scripts/boot_game.py <tree> [--gt6 PATH] [--seconds N] [--idle N] [--window]
        [--until {flip,time,presents}] [--frame-every N] [--frame-max N] [--png] [--prune]
        [--press [IMAGE@]SECONDS:BUTTON ...] [--hold ...] [--stick ...] [--pad-clock CLOCK]
        [--recipe PATH] [--clone [--clone-from play-SUFFIX] [--keep-clone]]
        [--until presents --presents N] [--no-perf]

<tree> is the player's game folder ($GT6_TREE). It needs the play folder from
prepare_play.py and the decrypted EMAIN.SELF.elf. The binary defaults to
<tree>/port-build/port/gt6 and is run as `gt6 <EMAIN.SELF.elf>`; the port sets the guest
argv and the file roots itself, so only the log, headless and frame-dump variables are set here.

Each run writes <tree>/runs/<UTC yyyymmdd-HHMMSS>/ with stdout.log, stderr.log,
milestones.log, draw_stats.txt, frames/, report.json and summary.md. Nothing is written
inside a git work tree. The run stops when:
- with --until flip (the default), the first guest flip (milestone key gcm:flip) appeared
  5 s ago: outcome first_frame if at least one frame was dumped, otherwise flip_no_frame;
  with --until time a flip does not stop the run, and a run that reaches --seconds without
  crashing is timeout, its frames kept (one that ends by itself first is exited);
- the process exits on its own (exited, or crashed if a signal ended it);
- stdout, stderr and the milestone log all stopped growing for --idle seconds: hung
  (ps3recomp logs only the first occurrence of each key, so growth of any of the three counts);
- --seconds elapsed: timeout.
The whole process group is killed on every way out, and the harness waits for it. Windows
stay hidden (PS3RECOMP_METAL_HEADLESS=1) unless --window is given.
Frames (patch 0010, D35): the renderer dumps presented frame 1 and every --frame-every-th
after it (default 60) as frames/frame_<presented>.ppm, at most --frame-max (default 300),
and writes one "<presented> <draw calls> <clears>" line per present to draw_stats.txt. The
harness stops the dumps (a STOP file in frames/, which the renderer checks before each
dump) once frames/ holds more than 2 GB or the disk has less than 20 GB free, and records
why in report.json "dump_stopped". report.json "frames_list" gives each dump's draw calls,
clears and share of non-black pixels; a frame is "drawn" when it had at least one draw call
and more than 1% non-black pixels. --png converts the dumps to frames_png/*.png with sips;
--prune then deletes all but the newest 10 runs.
A process that exits by itself after a flip with no frame dumped is flip_no_frame too.
When the game exit-spawns itself (D41) the port re-executes in the same process, so the run
goes on; the new image's milestone log, frames and draw statistics go to
milestones.log.spawn<n>, frames/spawn<n>/ and draw_stats.txt.spawn<n>, and report.json
"spawns" (and summary.md) describe each image after the first.
--press [N@]S:BUTTON (repeatable; D40) presses a pad button S seconds after image N (default 1,
the first; 2 is the first exit-spawned image, D41) first polls the pad, through ps3recomp's
PAD_SCRIPT (cellPad: held for 40 polls, about 0.4 s at GT6's rate). Each image gets only its
own presses: the port hands image N the script in GT6_PAD_SCRIPT_IMAGE<N> and clears
PAD_SCRIPT when there is none. BUTTON is a CELL_PAD_CTRL_* name: cross, circle, triangle,
square, start, select, up, down, left, right, l1, l2, l3, r1, r2, r3. report.json records
them in "presses".
--hold [N@]START+DURATION:BUTTON[@PRESSURE] and --stick [N@]START+DURATION:LX,LY,RX,RY
(repeatable; D79) hold a button (with pressure 0-255 on a pressure button) or the sticks for
that window, through PAD_SCRIPT ("<t>+<dur>:<mask>[@<p>]") and PAD_STICK (";"-separated
"lx,ly,rx,ry,start,end" segments; 128 outside them), per image as --press (the port moves
GT6_PAD_STICK_IMAGE<N> into PAD_STICK). --pad-clock {seconds,flips} (default seconds) is what
the times count (PAD_CLOCK). report.json records "holds", "sticks" and "pad_clock".
Every FPS_EVERY (5) s the run counts the presents so far (draw_stats lines, every image):
report.json "fps_samples" ([elapsed_s, presents]) and "fps" (fps_report: median, p10, max
presents a second over the windows with a present), and a summary.md line (D79).
--osk-text TEXT (repeatable; D75) answers the game's on-screen keyboards in order (ps3recomp's
PS3_OSK_TEXT); without it each keyboard is confirmed with its initial text. report.json
records them in "osk_text".
Host controllers (a pad paired with the Mac) are ignored unless --host-pad is given (D65):
cellPad is told PAD_NO_HOST=1, so only --press, --hold and --stick drive the game's pad.
Runs are silent unless --sound is given (D118, D119): cellAudio is told PS3_AUDIO_OUT=null
(patch 0082: no host audio device is opened, the game's audio blocks are still consumed at
the console's 187.5 a second) and SDL_AUDIODRIVER=dummy, whatever the shell exports; every
5 s the harness checks macOS reports no audio output for the game and stops the run if it
does. --audio-ab sdl-dummy runs cellAudio's device path on SDL's dummy driver instead. report.json records "sound",
"audio_ab", "audio_driver", "audio_guard", "audio_guard_unavailable" (checks pmset could not
make) and the "audio_out" cellAudio reported.
The run is recorded in <tree>/play/prepare.json as "booted": <run> and appended to "boots". A play folder an earlier
run used is not clean (the game's first run changes it): the boot still runs, but warns,
names the earlier run in report.json ("play_reused") and summary.md, and says it is a clone
of an installed folder (expected; make a new clone for a clean start), never "--force" (D78).
<tree>/runs stays under 40 GB (D78): before a run, .ppm frames that have a .png copy and then the
oldest unprotected runs are deleted (never a run named in the docs, holding verdict.json or
named in a play folder's prepare.json); if only protected runs remain over the cap the boot
refuses to start; the same runs after it. Runs cited only by a doc lose their .ppm frames
first (PNGs, reports and logs stay); .superpowers/ is not read. report.json has "runs_cap". --prune keeps protected runs.
Milestone 5 measurement (D123): --recipe PATH loads a run script as data
(scripts/recipes/*.json); --clone runs on a fresh APFS clone of its clone_from (play-m5-*,
deleted after unless --keep-clone; never the owner's folders, ruling M48); --until presents
--presents N stops cleanly (SIGTERM) at present N, outcome presents. Each run sets
PS3RECOMP_FRAME_TIMES (frame_times.bin) and PS3RECOMP_PERF=1 (patch 0086) unless --no-perf,
and report.json gets fps_windows, frame_times, hitches (causes from the [perf] events),
auto_samples (hitch-<present>.txt) and perf (per window); logs over 10 MB are gzipped after
the report (read_log reads .log or .log.gz).
Exit status: 0 on first_frame or presents (with --until time also on a timeout after a flip
with at least one frame kept), otherwise 1.
"""
import argparse
import hashlib
import datetime
import json
import math
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import map_game  # noqa: E402
from translate_game import in_git_work_tree  # noqa: E402

ELF_REL = Path("decrypted") / map_game.TITLE_USRDIR / "EMAIN.SELF.elf"
GT6_REL = Path("port-build") / "port" / "gt6"
OUTCOMES = ("first_frame", "flip_no_frame", "exited", "crashed", "hung", "timeout", "presents")
FLIP_KEY = "gcm:flip"
FLIP_GRACE = 5.0        # seconds to keep running after the first flip so frames get dumped
POLL = 0.2
# ps3recomp prints both "[hle] UNRESOLVED NID 0x... -> faking" and the dispatcher's
# "[hle] unresolved NID 0x..." (stderr, first 40 only); the milestone log has every one.
UNRESOLVED_RE = re.compile(r"\[hle\] unresolved NID (0x[0-9A-Fa-f]+)", re.IGNORECASE)
UNRESOLVED_KEY = "hle:unresolved:"
INTERP_KEY = "spu:interp:"     # an SPU image run in the interpreter (D9, D33): key per image
SYSCALL_RE = re.compile(r"lv2_syscall (\d+) \(stub\)")
UNTIL = ("flip", "time", "presents")
FRAME_RE = re.compile(r"frame_(\d{6,})\.ppm")
RUN_RE = re.compile(r"\d{8}-\d{6}")           # a run folder; anything else in runs/ is kept
STATS_NAME = "draw_stats.txt"
SPAWN_RE = re.compile(r"spawn[1-9][0-9]*")   # frames/spawn<n>/: image n+1 after an exit-spawn
STOP_NAME = "STOP"           # in frames/: the renderer stops dumping when it appears (D35)
FRAME_BYTES = 2 * 1024**3    # default cap on frames/ per run
LOG_ALLOWANCE = 1024**3       # room a run's logs may take besides its frames (batch 10 review I-3)
ACTIVE_NAME = "ACTIVE"        # runs/<run>/ACTIVE while a boot runs: "<harness pid> <reserve bytes>"
FREE_FLOOR = 20 * 1024**3    # stop dumping below this much free disk space
DRAWN_SHARE = 0.01           # a drawn frame has more than this share of non-black pixels
PRUNE_KEEP = 10
RUNS_CAP_BYTES = 40 * 10**9     # owner's cap on <tree>/runs: 40 GB as Finder counts (D78, M22)
FPS_EVERY = 5.0              # seconds between frame-rate samples (D79)


def parse_milestones(text):
    """Read a ps3recomp milestone log (v1). A last line without a newline may be half
    written and is ignored."""
    keys, kv, counts, ended = [], {}, {}, False
    lines = text.split("\n")
    lines.pop()                     # text after the final newline: empty, or a partial line
    for line in lines:
        if line == "# end":
            ended = True
        elif line.startswith("count\t"):
            parts = line.split("\t")
            if len(parts) == 3:
                counts[parts[1]] = parts[2]   # the runtime writes a number or a range
        elif line.startswith("#"):
            continue
        elif line.startswith("kv\t"):
            parts = line.split("\t")
            if len(parts) == 3 and re.fullmatch(r"-?\d+", parts[2]):
                kv[parts[1]] = int(parts[2])
        elif "\t" in line:
            keys.append(line.split("\t", 1)[1])
    return {"keys": keys, "kv": kv, "counts": counts, "ended": ended}


def classify(returncode, timed_out, hung, keys, frames, until="flip", reached=False):
    """One of OUTCOMES. returncode is None when the harness killed the process. A first
    frame needs both the flip key and at least one dumped frame. With until="time" a run
    that reached its time limit is timeout whatever it showed (its frames are kept), and one
    that ended by itself before that is exited: the run was meant to last."""
    if returncode is not None and (returncode < 0 or returncode > 128):
        return "crashed"
    if until == "presents" and reached:   # D123: stopped by the harness at present N
        return "presents"
    if until in ("time", "presents"):
        if timed_out:
            return "timeout"
        if returncode is not None:
            return "exited"
    if FLIP_KEY in keys:
        return "first_frame" if frames >= 1 else "flip_no_frame"
    if hung:
        return "hung"
    if timed_out:
        return "timeout"
    return "exited"


# CELL_PAD_CTRL_* as ps3recomp's PAD_SCRIPT packs them: (DIGITAL2 << 8) | DIGITAL1.
PAD_BUTTONS = {
    "select": 0x0001, "l3": 0x0002, "r3": 0x0004, "start": 0x0008,
    "up": 0x0010, "right": 0x0020, "down": 0x0040, "left": 0x0080,
    "l2": 0x0100, "r2": 0x0200, "l1": 0x0400, "r1": 0x0800,
    "triangle": 0x1000, "circle": 0x2000, "cross": 0x4000, "square": 0x8000,
}


def parse_press(text):
    """'[<image>@]<seconds>:<button>' -> (seconds, button name, image); ValueError if bad.

    The image is 1 (the first) unless given; 2 is the first exit-spawned image (D41)."""
    image, at, rest = text.partition("@")
    if not at:
        image, rest = "1", text
    if not image.strip().isdigit() or int(image) < 1:
        raise ValueError(f"--press image must be 1 or more, not {image!r}")
    sec, sep, name = rest.partition(":")
    name = name.strip().lower()
    if not sep or name not in PAD_BUTTONS:
        raise ValueError(f"--press wants [IMAGE@]SECONDS:BUTTON with BUTTON one of "
                         f"{', '.join(sorted(PAD_BUTTONS))}, not {text!r}")
    t = float(sec)
    if not (math.isfinite(t) and t >= 0):
        raise ValueError(f"--press time must be a finite 0 or more seconds, not {sec!r}")
    return t, name, int(image)


# Buttons with a pressure word (CELL_PAD_BTN_OFFSET_PRESS_*); --hold BUTTON@P takes these.
PRESSURE_BUTTONS = frozenset(PAD_BUTTONS) - {"start", "select", "l3", "r3"}
PAD_CLOCKS = ("seconds", "flips")


def _image_prefix(text, flag):
    """'[<image>@]<rest>' -> (image, rest); ValueError for an image below 1. Only an '@'
    before the first ':' is an image prefix (a hold's '@<pressure>' comes after it)."""
    image, at, rest = text.partition("@")
    if not at or ":" in image:
        image, rest = "1", text
    if not image.strip().isdigit() or int(image) < 1:
        raise ValueError(f"{flag} image must be 1 or more, not {image!r}")
    return int(image), rest


def _window(span, flag, text):
    """'<start>+<duration>' -> (start, duration): start finite >= 0, duration finite > 0."""
    a, plus, b = span.partition("+")
    try:
        start, dur = float(a), float(b)
    except ValueError:
        raise ValueError(f"{flag} wants START+DURATION in seconds, not {text!r}") from None
    if not plus or not (math.isfinite(start) and start >= 0 and math.isfinite(dur) and dur > 0):
        raise ValueError(f"{flag} wants START+DURATION with START 0 or more and DURATION "
                         f"more than 0, not {text!r}")
    return start, dur


def parse_hold(text):
    """'[<image>@]<start>+<duration>:<button>[@<pressure>]' -> (start, duration, button,
    pressure or None, image); ValueError if bad (D79). The button is held from start for
    duration (seconds, or flips under --pad-clock flips); pressure 0-255 is for buttons that
    have a pressure word (not start, select, l3, r3); without it the press reads 255."""
    image, rest = _image_prefix(text, "--hold")
    span, sep, tail = rest.partition(":")
    if not sep:
        raise ValueError(f"--hold wants [IMAGE@]START+DURATION:BUTTON[@PRESSURE], not {text!r}")
    start, dur = _window(span, "--hold", text)
    name, at, p = tail.partition("@")
    name = name.strip().lower()
    if name not in PAD_BUTTONS:
        raise ValueError(f"--hold BUTTON must be one of {', '.join(sorted(PAD_BUTTONS))}, "
                         f"not {text!r}")
    pressure = None
    if at:
        if not p.strip().isdigit() or int(p) > 255:
            raise ValueError(f"--hold PRESSURE must be 0-255, not {text!r}")
        if name not in PRESSURE_BUTTONS:
            raise ValueError(f"--hold {name} has no pressure (only "
                             f"{', '.join(sorted(PRESSURE_BUTTONS))}): {text!r}")
        pressure = int(p)
    return start, dur, name, pressure, image


def parse_stick(text):
    """'[<image>@]<start>+<duration>:<lx>,<ly>,<rx>,<ry>' -> (start, duration, (lx, ly, rx,
    ry), image); ValueError if bad (D79). Axes 0-255, 128 centred (ly 0 is up); outside every
    segment the sticks read 128."""
    image, rest = _image_prefix(text, "--stick")
    span, sep, tail = rest.partition(":")
    if not sep:
        raise ValueError(f"--stick wants [IMAGE@]START+DURATION:LX,LY,RX,RY, not {text!r}")
    start, dur = _window(span, "--stick", text)
    axes = tail.split(",")
    if len(axes) != 4 or not all(a.strip().isdigit() and int(a) <= 255 for a in axes):
        raise ValueError(f"--stick wants four axes 0-255 (LX,LY,RX,RY), not {text!r}")
    return start, dur, tuple(int(a) for a in axes), image


def osk_env(texts):
    """The environment for --osk-text answers (D75): PS3_OSK_TEXT, one entry per keyboard
    in order. ValueError for a text the list cannot carry (a comma) or that is not ASCII."""
    for t in texts:
        if "," in t or not t.isascii() or not t.isprintable():
            raise ValueError(f"--osk-text wants printable ASCII without commas, not {t!r}")
    return {"PS3_OSK_TEXT": ",".join(texts)} if texts else {}


def pad_script(presses):
    """ps3recomp's PAD_SCRIPT value for [(seconds, button), ...], in time order."""
    return ",".join(f"{t:g}:0x{PAD_BUTTONS[b]:04X}" for t, b in sorted(presses))


# cellPad's tables (libs/input/cellPad.c): PAD_SCRIPT keeps 256 events, PAD_STICK 64
# segments; past them it ignores the rest with a log line only, so the harness refuses.
PAD_SCRIPT_MAX = 256
PAD_STICK_MAX = 64


def press_env(presses, holds=(), sticks=()):
    """The environment for presses [(seconds, button, image)], holds [(start, duration,
    button, pressure, image)] and sticks [(start, duration, axes, image)] (D40, D79): for
    image 1 PAD_SCRIPT (presses "<t>:<mask>" and holds "<t>+<dur>:<mask>[@<p>]", in time
    order) and PAD_STICK (segments "lx,ly,rx,ry,start,end" joined by ';'); for each later
    image with any, GT6_PAD_SCRIPT_IMAGE<n> and GT6_PAD_STICK_IMAGE<n> (the port moves them
    into PAD_SCRIPT and PAD_STICK when it re-executes as image n, and clears them otherwise)."""
    env = {}
    for image in sorted({p[-1] for p in [*presses, *holds, *sticks]}):
        items = [(t, f"{t:g}:0x{PAD_BUTTONS[b]:04X}") for t, b, i in presses if i == image]
        items += [(t, f"{t:g}+{d:g}:0x{PAD_BUTTONS[b]:04X}" + ("" if p is None else f"@{p}"))
                  for t, d, b, p, i in holds if i == image]
        if len(items) > PAD_SCRIPT_MAX:
            raise ValueError(f"image {image}: {len(items)} presses and holds; cellPad reads "
                             f"at most {PAD_SCRIPT_MAX} and ignores the rest")
        if items:
            env["PAD_SCRIPT" if image == 1 else f"GT6_PAD_SCRIPT_IMAGE{image}"] = ",".join(
                v for _, v in sorted(items, key=lambda x: x[0]))
        segs = sorted((t, d, a) for t, d, a, i in sticks if i == image)
        if len(segs) > PAD_STICK_MAX:
            raise ValueError(f"image {image}: {len(segs)} stick segments; cellPad reads at "
                             f"most {PAD_STICK_MAX} and ignores the rest")
        if segs:
            env["PAD_STICK" if image == 1 else f"GT6_PAD_STICK_IMAGE{image}"] = ";".join(
                ",".join(str(x) for x in a) + f",{t:g},{t + d:g}" for t, d, a in segs)
    return env


IMAGE_NAME = "gt6.image"   # written by port/CMakeLists.txt beside each binary (D44)
# The port's lines when the play folder's EMAIN.SELF has no build, or only a stale one (D47).
NO_BUILD_RE = re.compile(r"\[image\] no-matching-build sha256=([0-9a-f]{64})")
STALE_RE = re.compile(r"\[image\] stale-build (\S+)")
# One line per ACQUIRE that GCM_SEMA_ACQUIRE_MS's bound ended (D82, patch 0056).
SEMA_GIVEUP_RE = re.compile(r"^\[SEMA\] acquire .* gave up after", re.M)


def sema_giveups(err):
    """How many semaphore ACQUIREs the RSX's wait bound ended in this run (D82)."""
    return len(SEMA_GIVEUP_RE.findall(err))


# The draw engine's running totals of reads of part of another colour surface, one line every
# 600 presents (D87, patch 0064).
SURFACE_READS_RE = re.compile(
    r"^\[rsx engine\] surface reads after (\d+) frames: s (\d+) i (\d+),"
    r" i to guest memory: stale (\d+) in_step (\d+) failed (\d+), cube (\d+)"
    r"(?:, display buffer (\d+) taken (\d+)(?:, stores (\d+) taken (\d+)"
    r"(?:, border (\d+) stored (\d+) bytes (\d+)(?: guest (\d+)|"
    r" clean (\d+) refused (\d+) plain (\d+)))?)?)?$", re.M)


def surface_reads(err):
    """The last of those totals in this run (D87), or None when the engine wrote none:
    {"frames", "s", "i", "i_stale", "i_in_step", "i_failed", "cube", "db", "db_taken",
    "db_stores", "db_stores_taken", "border", "border_stored", "border_bytes", "border_guest"};
    "db" (reads of a display buffer), "db_taken" (with its guest writes taken first, D98) and
    the same for its stores to guest memory are None on a line without them (before 0069);
    the border-texture binds (D115, D116: all, those that stored a surface's rows first, the
    bytes stored; from 0080 the binds whose rows were already stored since the last redraw,
    those whose surface was refused (stale, already stored whole, or no transfer layout) and
    those with no surface at all; 0078's "guest" count, refused surfaces only) are None when
    the line lacks them."""
    found = SURFACE_READS_RE.findall(err)
    if not found:
        return None
    keys = ("frames", "s", "i", "i_stale", "i_in_step", "i_failed", "cube", "db", "db_taken",
            "db_stores", "db_stores_taken", "border", "border_stored", "border_bytes",
            "border_guest", "border_clean", "border_refused", "border_plain")
    return dict(zip(keys, (int(v) if v != "" else None for v in found[-1])))


# The draw engine's running count of copies between overlapping colour surfaces (D126, patch
# 0089), one line every 600 presents.
OVERLAP_COPIES_RE = re.compile(
    r"^\[rsx engine\] overlapping surfaces after (\d+) frames: copies (\d+)$", re.M)


def overlap_copies(err):
    """The last such count in this run, {"frames", "copies"}, or None (D126)."""
    found = OVERLAP_COPIES_RE.findall(err)
    return {"frames": int(found[-1][0]), "copies": int(found[-1][1])} if found else None


MIP_READS_RE = re.compile(
    r"^\[rsx engine\] mipmapped surface reads after (\d+) frames: (\d+)$", re.M)


def mip_reads(err):
    """The last count of mipmapped copies of a surface's levels, {"frames", "reads"}, or None
    (D127, patch 0090)."""
    found = MIP_READS_RE.findall(err)
    return {"frames": int(found[-1][0]), "reads": int(found[-1][1])} if found else None


def mip_summary(rep):
    """summary.md's line for mip_reads, or None (D127)."""
    mr = rep.get("mip_reads")
    if not mr:
        return None
    return f"- Mipmapped reads of a surface's levels after {mr['frames']} frames: {mr['reads']} (D127)"


def overlap_summary(rep):
    """summary.md's line for overlap_copies, or None (D126)."""
    oc = rep.get("overlap_copies")
    if not oc:
        return None
    return (f"- Copies between overlapping colour surfaces after {oc['frames']} frames: "
            f"{oc['copies']} (D126)")


# The draw engine's running totals of the guest draws it drops before the backend, by reason,
# one line every 600 presents (D93, patch 0065).
DRAW_DROPS_KEYS = ("fetch", "mixed", "topology", "empty", "target", "pipeline", "texture")
DRAW_DROPS_RE = re.compile(
    r"^\[rsx engine\] draws dropped after (\d+) frames: "
    + " ".join(rf"{k} (\d+)" for k in DRAW_DROPS_KEYS)
    + r"(?:, pipelines (\d+)(?:, memory (\d+), shared surfaces (\d+)"
    + r"(?:, stale siblings (\d+))?)?)?$", re.M)


def draw_drops(err):
    """The last of those totals in this run (D93), or None when the engine wrote none:
    {"frames", "fetch", "mixed", "topology", "empty", "target", "pipeline", "texture",
    "pipelines", "memory", "shared_surfaces"}; "pipelines" (the engine's pipeline count),
    "memory" (draws dropped for host memory) and "shared_surfaces" (surfaces made beside
    another format's at one address, D94) are None on a line without them (before 0066);
    "stale_siblings" (reads that passed over an older surface of their own format, D95) is
    None before 0067."""
    found = DRAW_DROPS_RE.findall(err)
    if not found:
        return None
    *counts, pipelines, memory, shared, stale = found[-1]
    out = dict(zip(("frames",) + DRAW_DROPS_KEYS, (int(v) for v in counts)))
    out["pipelines"] = int(pipelines) if pipelines else None
    out["memory"] = int(memory) if memory else None
    out["shared_surfaces"] = int(shared) if shared else None
    out["stale_siblings"] = int(stale) if stale else None
    return out


# The walker's running total of NV0039 (memory to memory) copies (D95, patch 0067).
NV0039_RE = re.compile(r"^\[NV0039\] (\d+) copies, (\d+) bytes, (\d+) refused$", re.M)


def nv0039_copies(err):
    """The last NV0039 total of this run, {"copies", "bytes", "refused"}, or None."""
    found = NV0039_RE.findall(err)
    if not found:
        return None
    return dict(zip(("copies", "bytes", "refused"), (int(v) for v in found[-1])))


# A table of the engine or the Metal backend that filled (D93, batch 6 review M-4).
TABLE_FULL_RE = re.compile(r"^\[[^\]]+\] [^\n]*table full[^\n]*$", re.M)


def table_full(err):
    """The distinct "table full" lines of this run, in order."""
    return list(dict.fromkeys(TABLE_FULL_RE.findall(err)))


# The Metal backend's memory line, every 600 presents (patch 0066, batch 6 review M-4).
GPU_MEMORY_RE = re.compile(
    r"^\[metal\] memory after (\d+) presents: device (\d+) MB, footprint (\d+) MB$", re.M)


def gpu_memory(err):
    """The last memory line: {"presents", "device_mb", "footprint_mb"}, or None."""
    found = GPU_MEMORY_RE.findall(err)
    if not found:
        return None
    return dict(zip(("presents", "device_mb", "footprint_mb"), (int(v) for v in found[-1])))


def draw_health_lines(rep):
    """summary.md's lines for dropped draws, full tables and memory: a bold warning for any
    dropped draw or full table (batch 6 review M-4), then the memory line."""
    lines = []
    dd = rep.get("draw_drops") or {}
    dropped = sum(dd.get(k) or 0 for k in DRAW_DROPS_KEYS + ("memory",))
    if dropped:
        lines.append(f"- **Warning: {dropped} guest draws dropped before the backend** (D93; by "
                     "reason above): the picture is missing what they draw")
    if rep.get("table_full"):
        lines.append("- **Warning: a table filled**: " + "; ".join(rep["table_full"]))
    gm = rep.get("gpu_memory")
    if gm:
        lines.append(f"- Memory after {gm['presents']} presents: device {gm['device_mb']} MB, "
                     f"footprint {gm['footprint_mb']} MB")
    return lines


# The harness's own per-run PS3RECOMP_* settings (paths into the run folder, D35, D79, and the
# hidden window unless --window); the
# report keeps every other PS3RECOMP_* variable, the switches an A/B sets.
PORT_ENV_OWN = ("PS3RECOMP_METAL_FRAME_DIR", "PS3RECOMP_METAL_FRAME_EVERY",
                "PS3RECOMP_METAL_FRAME_MAX", "PS3RECOMP_DRAW_STATS", "PS3RECOMP_METAL_HEADLESS")


# The harness's own PS3_* settings (file roots and the milestone log, D49, D50, D77).
PORT_ENV_OWN_PS3 = ("PS3_GAMEDATA_ROOT", "PS3_HDD0_ROOT", "PS3_HDD1_ROOT", "PS3_VFS_ROOT",
                    "PS3_MILESTONE_OUT", "PS3_OSK_TEXT", "PS3_AUDIO_OUT")
# The runtime's diagnostic switches beside PS3RECOMP_* (batch 9 review M-3): PS3_FSLOG,
# FS_READ_ALL, FLOW_FSDBG, PS3_ICALL_*, PS3_PAGE_GUARD, PPU_WWATCH, SPU_DMA_RANGE, ...
PORT_ENV_PREFIXES = ("PS3RECOMP_", "PS3_", "FS_", "FLOW_", "PPU_", "SPU_", "NV3089_",
                     "GCM2D_", "LD_", "RD_", "RSX_")


def port_shell_env(environ=None):
    """The runtime switches in the run's environment (batch 7 review M-1, batch 9 review
    M-3), such as PS3RECOMP_ENG_ALPHA_TO_ONE=0 or PS3_FSLOG=1, so a run folder shows its A/B
    and its traces; the harness's own settings are left out (GCM_* are in gcm_env)."""
    return {k: v for k, v in sorted((environ if environ is not None else os.environ).items())
            if k.startswith(PORT_ENV_PREFIXES) and k not in PORT_ENV_OWN
            and k not in PORT_ENV_OWN_PS3}


def generated_code_edits(gt6, limit=20):
    """Generated sources of the build gt6 changed after their translation (batch 9 review
    M-3): files under the build's GT6_RECOMP (ppu/, spu/, loader/) newer than its
    translate.json, i.e. hand-edited diagnostic code the image stamp (D47, D72) cannot see.
    [] for a clean translation or when the build's recomp folder is not known."""
    cache = Path(gt6).parent.parent / "CMakeCache.txt"
    try:
        m = re.search(r"^GT6_RECOMP:PATH=(.*)$", cache.read_text(errors="replace"), re.M)
        recomp = Path(m.group(1).strip()) if m else None
        stamp = (recomp / "translate.json").stat().st_mtime if recomp else None
    except OSError:
        return []
    if stamp is None:
        return []
    edited = []
    for sub in ("ppu", "spu", "loader"):
        for f in sorted((recomp / sub).rglob("*")):
            try:
                if f.is_file() and f.stat().st_mtime > stamp:
                    edited.append(str(f.relative_to(recomp.parent)))
            except OSError:
                continue
            if len(edited) >= limit:
                return edited
    return edited


def edited_builds(tree, gt6, stdout_text):
    """({build: edited files} for the builds that ran, the same for the other builds) (batch 10
    review M-3). A build ran when it is the one started or the port printed "exec <it> " (an
    image switch to the play folder's EMAIN.SELF, or an exit-spawn)."""
    gt6 = Path(gt6).resolve()
    builds = sorted(Path(tree).glob("port-build*/port/gt6"))
    # The image switch prints "... another executable: exec <bin> <elf>"; an exit-spawn into
    # another binary prints "[exitspawn] ... another executable: <bin> <elf>" (batch 11 M-4).
    ran = {b for b in builds if b.resolve() == gt6
           or any(f"{pre}{x} " in stdout_text for x in (b, b.resolve())
                  for pre in ("exec ", "another executable: "))}
    edits = {b: e for b in builds for e in [generated_code_edits(b)] if e}
    return ({str(b): e for b, e in edits.items() if b in ran},
            {str(b): e for b, e in edits.items() if b not in ran})


def gcm_shell_env(environ=None):
    """The GCM_* variables in the run's environment (D77, D82): the shell's and any the
    harness itself passes. The port keeps a caller's value (GCM_SEMA_ACQUIRE=0 turns the
    RSX's wait off), so the report names them."""
    return {k: v for k, v in sorted((environ if environ is not None else os.environ).items())
            if k.startswith("GCM_")}


from prepare_play import disc_layer_writable, is_owner_play, play_folder   # noqa: E402  (D46, D49, D121)


def image_info(gt6):
    """The gt6.image beside a port binary ({self, self_sha256, elf}), or None."""
    try:
        return json.loads((Path(gt6).parent / IMAGE_NAME).read_text())
    except (OSError, ValueError):
        return None


REPO = Path(__file__).resolve().parents[1]
PATCHES = REPO / "patches" / "ps3recomp"
PS3RECOMP = REPO / "third_party" / "ps3recomp"


def current_patch_set():
    """(ps3recomp commit, patch-set SHA-256) of this checkout, as translate_game.py and
    port/CMakeLists.txt compute them (D28)."""
    from translate_game import patches_hash
    try:
        commit = subprocess.run(["git", "-C", str(PS3RECOMP), "rev-parse", "HEAD"],
                                capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        commit = None
    return commit, patches_hash(PATCHES)


def ps3recomp_tree_hash(sub=None):
    """SHA-256 of the ps3recomp submodule's working tree as port/tree_hash.cmake computes it (the tree stamp, D72)
    in gt6.image ("ps3recomp_tree"): `git diff --no-ext-diff --no-textconv HEAD --binary` (no
    user diff driver can change it, review M-2), then "<path>\n<sha256>\n" for
    each untracked file git lists (--exclude-standard; __pycache__ and .pyc left out). It
    changes with any edit, inside the patch series or not (D47). None without git."""
    sub = Path(sub or PS3RECOMP)
    try:
        diff = subprocess.run(["git", "-C", str(sub), "diff", "--no-ext-diff", "--no-textconv",
                               "HEAD", "--binary"],
                              capture_output=True, check=True).stdout
        others = subprocess.run(["git", "-C", str(sub), "ls-files", "--others",
                                 "--exclude-standard"], capture_output=True, check=True,
                                text=True).stdout.split("\n")
    except (OSError, subprocess.CalledProcessError):
        return None
    # CMake's execute_process drops carriage returns from what it captures, so
    # tree_hash.cmake hashes the diff without them; so does this (CRLF files exist).
    state = bytearray(diff.replace(b"\r", b""))
    for f in others:
        if not f or "/__pycache__/" in "/" + f or f.endswith(".pyc"):
            continue
        h = hashlib.sha256((sub / f).read_bytes()).hexdigest()
        state += f"{f}\n{h}\n".encode()
    return hashlib.sha256(bytes(state)).hexdigest()


IMAGE_FIELDS = ("self_sha256", "elf", "ps3recomp_commit", "ps3recomp_patches", "ps3recomp_tree")


def build_problem(gt6, info, commit, patches, tree_state):
    """Why the build gt6 (its gt6.image info) must not run, or None (D47)."""
    missing = [k for k in IMAGE_FIELDS if not (info or {}).get(k)]
    if tree_state is None and "ps3recomp_tree" in missing:
        missing.remove("ps3recomp_tree")
    if missing:
        return (f"{gt6} has no complete {IMAGE_NAME} (missing {', '.join(missing)}): it was "
                f"built before D47 or its build failed; rebuild it")
    if info.get("ps3recomp_patches") != patches or info.get("ps3recomp_commit") != commit:
        return (f"{gt6} was built from ps3recomp {info.get('ps3recomp_commit')} with patch set "
                f"{info.get('ps3recomp_patches')}; this checkout is {commit} with {patches}")
    if tree_state is not None and info.get("ps3recomp_tree") != tree_state:
        return (f"{gt6} was built from another ps3recomp working tree (tree hash "
                f"{info.get('ps3recomp_tree')}, now {tree_state}): the submodule was edited "
                f"outside the patch series, or this build was not redone after it")
    return None


def check_images(tree, commit=None, patches=None, tree_state=None):
    """Every build under <tree>/port-build*/port: (current, problems).
    current is [(sha, binary, elf)] for the builds made from this checkout's ps3recomp commit,
    patch set and submodule working tree; problems names each build that is not (stale: it
    would silently lack the current fixes, or carry a debug edit the others lack), each binary
    with no complete gt6.image, and each SELF more than one build claims (D47). With commit
    and patches given (tests), the working tree is compared only when tree_state is given."""
    if commit is None and patches is None:
        commit, patches = current_patch_set()
        tree_state = ps3recomp_tree_hash()
    current, problems, seen = [], [], {}
    for gt6 in sorted(Path(tree).glob("port-build*/port/gt6")):
        if not gt6.is_file():
            continue
        info = image_info(gt6)
        problem = build_problem(gt6, info, commit, patches, tree_state)
        if problem:
            problems.append(problem)
            continue
        sha = info["self_sha256"]
        if sha in seen:
            problems.append(f"{gt6} and {seen[sha]} are both builds of the SELF {sha}")
            continue
        seen[sha] = gt6
        current.append((sha, gt6, Path(tree) / info["elf"]))
    return current, problems


def images_env(tree, commit=None, patches=None):
    """GT6_IMAGES for the port (D44): every current build under <tree>/port-build*/port, as
    "<self sha256>=<binary>|<elf>|<patch set>;...", so the port can start the build of whichever
    EMAIN.SELF the play folder holds (the first-run install replaces it). Stale builds are left
    out (boot() refuses to run while there is one)."""
    if commit is None and patches is None:
        commit, patches = current_patch_set()
    current, _ = check_images(tree, commit, patches)
    return ";".join(f"{sha}={gt6}|{elf}|{patches}" for sha, gt6, elf in current)


# D118, D119: a run is silent unless --sound. The variables that choose or mute the host
# audio output are the harness's alone: whatever the shell (or an env override) says,
# PS3_AUDIO_OUT=null (patch 0082: no host device, blocks consumed at the console's rate)
# and SDL_AUDIODRIVER=dummy (a backstop, should anything else start SDL audio) are set.
# --audio-ab sdl-dummy runs cellAudio's device path on SDL's dummy driver instead (also
# silent: it opens no host device). With --sound the variables are removed, so
# the default device plays. PS3_NO_AUDIO (Init fails, the title takes its no-audio path)
# and the WASAPI-only PS3_MUTE are dropped too, so a shell variable cannot change the run's
# audio path. While the game runs, the harness also checks that macOS reports no audio
# output for it (audio_output_held) and stops the run if it does (D119).
AUDIO_ENV = ("PS3_AUDIO_OUT", "SDL_AUDIODRIVER", "PS3_NO_AUDIO", "PS3_MUTE")
SILENT_AUDIO_ENV = {"PS3_AUDIO_OUT": "null", "SDL_AUDIODRIVER": "dummy"}
AUDIO_AB = {"sdl-dummy": {"SDL_AUDIODRIVER": "dummy"}}
AUDIO_GUARD_EVERY = 5.0


def audio_output_held(pid, assertions=None):
    """True when macOS's audio daemon holds an output for process pid: `pmset -g
    assertions` lists one "Created for PID: <pid>." under a coreaudiod assertion for each
    process playing to an output device (a process playing digital silence included; checked
    in batch 21). False when none, None when pmset cannot be read."""
    if assertions is None:
        try:
            assertions = subprocess.run(["pmset", "-g", "assertions"], capture_output=True,
                                        text=True, timeout=10).stdout
        except (OSError, subprocess.SubprocessError):
            return None
    owner = None
    for line in assertions.splitlines():
        m = re.match(r"\s*pid \d+\((\w+)\):", line)
        if m:
            owner = m.group(1)
        elif owner == "coreaudiod" and re.search(rf"Created for PID: {pid}\.", line):
            return True
    return False


def audio_env(e, sound=False, audio_ab=None):
    """Apply D118 to the child environment e (in place) and return it."""
    for k in AUDIO_ENV:
        e.pop(k, None)
    if audio_ab is not None:
        e.update(AUDIO_AB[audio_ab])
    elif not sound:
        e.update(SILENT_AUDIO_ENV)
    return e


AUDIO_OUT_RE = re.compile(r"\[cellAudio\] host output: (\w+)")


def audio_out(text):
    """The host audio output the run's cellAudio reported (patch 0082): "null", "device",
    or None when the game never initialised cellAudio (or the build predates 0082)."""
    found = AUDIO_OUT_RE.findall(text)
    return found[-1] if found else None


def build_env(tree, run, headless, env, frame_every=60, frame_max=300, play=None, host_pad=False,
              sound=False, audio_ab=None):
    e = dict(os.environ)
    # D77: a run's input and file roots are what the report says and nothing else. Pad input
    # left in the shell (PAD_SCRIPT, PAD_STICK, PAD_FILE, PAD_CLOCK, PAD_AUTOPRESS, ...,
    # GT6_PAD_SCRIPT_IMAGE<n>, GT6_PAD_STICK_IMAGE<n>, and cellPad's older YDKJ_INJECT_PAD,
    # YDKJ_PAD_BTN and YDKJ_PAD_DELAY pulse injector) is dropped, so only --press, --hold,
    # --stick and --pad-clock drive the pad; PAD_NO_HOST is set below (D65, D68, D79).
    for k in list(e):
        if ((k.startswith("PAD_") and k != "PAD_NO_HOST") or k.startswith("GT6_PAD_")
                or k == "YDKJ_INJECT_PAD" or k.startswith("YDKJ_PAD_")):
            del e[k]
    # D65: an unattended run reads no host controller. A pad paired with this Mac (the
    # owner's DualSense) reaches the game even with its window in the background, so a
    # run's outcome could depend on what someone did with it; only --press drives the pad.
    if not host_pad:
        e["PAD_NO_HOST"] = "1"
    else:
        # A PAD_NO_HOST exported in the shell would otherwise still hide the pad.
        e.pop("PAD_NO_HOST", None)
    images = images_env(tree)
    if images:
        e["GT6_IMAGES"] = images
    # D50: saves (<root>/dev_hdd0/home/00000001/savedata) and trophies (<root>/trophies) go
    # into the play folder, never the folder the harness was started from.
    play_dir = Path(play) if play is not None else Path(tree) / "play"
    e["PS3_GAMEDATA_ROOT"] = str(play_dir)
    # D49, D77: both file layers always take their roots from the checked play folder (the
    # default one too), so the folder whose prepare.json was checked is the one the game
    # writes to, and the disc layer is <tree>/dev_bdvd, the one D46's read-only check covers;
    # roots left in the shell are overridden.
    e["PS3_HDD0_ROOT"] = str(play_dir / "dev_hdd0")
    e["PS3_HDD1_ROOT"] = str(play_dir / "dev_hdd1")
    e["PS3_VFS_ROOT"] = str(Path(tree) / "dev_bdvd")
    e["PS3_MILESTONE_OUT"] = str(run / "milestones.log")
    # The numbered series (patch 0010) replaces milestone 2's single overwritten dump.
    e.pop("PS3RECOMP_METAL_FRAME_DUMP", None)
    # D75: only --osk-text answers the game's keyboard, never a variable left in the shell.
    for k in ("PS3_OSK_TEXT", "PS3_OSK_CANCEL", "PS3_OSK_DELAY_MS"):
        e.pop(k, None)
    e["PS3RECOMP_METAL_FRAME_DIR"] = str(run / "frames")
    e["PS3RECOMP_METAL_FRAME_EVERY"] = str(frame_every)
    e["PS3RECOMP_METAL_FRAME_MAX"] = str(frame_max)
    e["PS3RECOMP_DRAW_STATS"] = str(run / STATS_NAME)
    if headless:
        e["PS3RECOMP_METAL_HEADLESS"] = "1"
    e.update(env or {})
    return audio_env(e, sound, audio_ab)   # last, so no override can turn sound on (D118)


TRACE_ENV = "PS3_FIBER_TRACE"   # keeps its last n events in memory, written on SIGUSR1 (D80)
TRACE_DUMP_WAIT = 3.0


def wants_trace_dump(env):
    """True when the child keeps a PS3_FIBER_TRACE ring: it needs a SIGUSR1 before the kill."""
    v = (env or {}).get(TRACE_ENV, "")
    return v.strip().isdigit() and int(v) > 0


PAD_POLL_LINE = b"[cellPad] GetData polling begins"


class PadPollWatch:
    """Finds the first image's first pad poll in stdout.log, reading only what is new each time.
    The harness's clock (fps_samples, seconds) starts at the process start; --press, --hold and
    --stick times start at this poll, so report.json's first_pad_poll_s (harness seconds) is the
    offset between them (Task 2 review M-4)."""

    def __init__(self, path):
        self.path, self.pos, self.tail = Path(path), 0, b""

    def seen(self):
        try:
            with open(self.path, "rb") as f:
                f.seek(self.pos)
                chunk = f.read(1 << 20)
        except OSError:
            return False
        self.pos += len(chunk)
        buf = self.tail + chunk
        if PAD_POLL_LINE in buf:
            return True
        self.tail = buf[-len(PAD_POLL_LINE):]
        return False


TERM_WAIT = 5.0


def _term_group(proc, wait=TERM_WAIT):
    """SIGTERM the game's process group and give it `wait` seconds to exit (D123: an
    --until presents stop). The runtime has no SIGTERM handler, so atexit does not run and
    the frame times are not flushed at exit: the 0.3 s wait first lets the writer thread's
    100 ms flush write every record up to the stop (Task 1 review m1)."""
    time.sleep(0.3)   # the frame-time writer flushes every 100 ms
    try:
        os.killpg(proc.pid, signal.SIGTERM)
        proc.wait(timeout=wait)
    except (ProcessLookupError, PermissionError, subprocess.TimeoutExpired):
        pass


def _kill_group(proc, trace_dump=False):
    # A SIGKILL skips the child's exit dump, so a traced run is asked for it first (D80).
    if trace_dump and proc.poll() is None and hasattr(signal, "SIGUSR1"):
        try:
            os.kill(proc.pid, signal.SIGUSR1)
            proc.wait(timeout=TRACE_DUMP_WAIT)
        except (ProcessLookupError, PermissionError, subprocess.TimeoutExpired):
            pass
    try:
        os.killpg(proc.pid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError):
        pass
    try:
        proc.wait(timeout=30)
    except subprocess.TimeoutExpired:
        pass


def _read(path):
    try:
        return Path(path).read_text(errors="replace")
    except OSError:
        return ""


def _sizes(run):
    out = []
    for n in ("milestones.log", "stdout.log", "stderr.log"):
        try:
            out.append((run / n).stat().st_size)
        except OSError:
            out.append(0)
    return tuple(out)


def parse_draw_stats(text):
    """{presented: (draws, clears)} from a PS3RECOMP_DRAW_STATS file. A last line without a
    newline may be half written and is ignored, as are lines that are not three numbers."""
    out = {}
    lines = text.split("\n")
    lines.pop()
    for line in lines:
        parts = line.split()
        if len(parts) == 3 and all(p.isdigit() for p in parts):
            out[int(parts[0])] = (int(parts[1]), int(parts[2]))
    return out


def nonzero_share(data):
    """Share of pixels in a binary PPM (P6, 8-bit) with any non-zero channel, or None if it
    is not one or is cut short."""
    m = re.match(rb"P6(?:\s+|#[^\n]*\n)+(\d+)(?:\s+|#[^\n]*\n)+(\d+)"
                 rb"(?:\s+|#[^\n]*\n)+(\d+)\s", data)
    if not m or int(m.group(3)) != 255:
        return None
    n = int(m.group(1)) * int(m.group(2))
    px = data[m.end():m.end() + 3 * n]
    if n == 0 or len(px) != 3 * n:
        return None
    # Big integers OR the three channels bytewise; a zero byte left is a black pixel.
    ored = (int.from_bytes(px[0::3], "big") | int.from_bytes(px[1::3], "big")
            | int.from_bytes(px[2::3], "big")).to_bytes(n, "big")
    return round(1 - ored.count(0) / n, 6)


def frame_files(frames_dir):
    """The dumped frames in presented order, as (presented, path)."""
    try:
        found = [(int(m.group(1)), p) for p in Path(frames_dir).iterdir()
                 if (m := FRAME_RE.fullmatch(p.name)) and p.is_file()]
    except OSError:
        return []
    return sorted(found)


def frames_report(run, frames_dir=None, stats_file=None):
    """report.json's frames_list, drawn_frames and first_drawn for a finished run (or, with
    frames_dir and stats_file, for one re-executed image of it)."""
    stats = parse_draw_stats(_read(stats_file or run / STATS_NAME))
    rows = []
    for presented, path in frame_files(frames_dir or run / "frames"):
        try:
            share = nonzero_share(path.read_bytes())
        except OSError:
            share = None
        draws, clears = stats.get(presented, (None, None))
        rows.append({"file": path.name, "presented": presented, "draws": draws,
                     "clears": clears, "nonzero_share": share})
    drawn = [r["presented"] for r in rows
             if (r["draws"] or 0) > 0 and (r["nonzero_share"] or 0) > DRAWN_SHARE]
    return rows, len(drawn), (drawn[0] if drawn else None)


def spawn_dirs(frames_dir):
    """frames/spawn<n>/ folders a re-executed game image dumps into (D41), in order."""
    try:
        found = [p for p in Path(frames_dir).iterdir()
                 if SPAWN_RE.fullmatch(p.name) and p.is_dir() and not p.is_symlink()]
    except OSError:
        return []
    return sorted(found, key=lambda p: int(p.name[5:]))


def _frames_bytes(frames_dir):
    total = 0
    for d in [Path(frames_dir)] + spawn_dirs(frames_dir):
        try:
            with os.scandir(d) as it:
                for e in it:
                    try:
                        if e.is_file(follow_symlinks=False):
                            total += e.stat(follow_symlinks=False).st_size
                    except OSError:
                        pass
        except OSError:
            pass
    return total


def _dump_check(frames_dir, frame_bytes):
    """Why the frame dumps must stop now ("bytes" or "disk"), or None."""
    try:
        if shutil.disk_usage(frames_dir).free < FREE_FLOOR:
            return "disk"
    except OSError:
        pass
    if _frames_bytes(frames_dir) > frame_bytes:
        return "bytes"
    return None


def _stop_dumps(frames_dir, reason):
    """Ask the renderer to stop dumping. Never raises: a STOP file that cannot be written
    (disk full, frames/ gone) is reported, and the run goes on to write its report."""
    for d in [Path(frames_dir)] + spawn_dirs(frames_dir):
        try:
            (d / STOP_NAME).write_text(reason + "\n")
        except OSError as e:
            print(f"warning: could not write {d / STOP_NAME} ({e}); "
                  f"the renderer may keep dumping", file=sys.stderr)
    print(f"note: frame dumps stopped ({reason}: "
          + ("frames/ passed its size cap" if reason == "bytes"
             else f"less than {FREE_FLOOR // 1024**3} GB of free disk space") + ")",
          file=sys.stderr)


def to_png(run):
    """Convert run/frames/*.ppm to run/frames_png/*.png with sips (frames/spawn<n>/ to
    frames_png/spawn<n>/); returns how many."""
    out = Path(run) / "frames_png"
    out.mkdir(exist_ok=True)
    todo = [(Path(run) / "frames", out)] + [(d, out / d.name)
                                            for d in spawn_dirs(Path(run) / "frames")]
    n = 0
    for src, dst in todo:
        dst.mkdir(exist_ok=True)
        for _, ppm in frame_files(src):
            if _ppm_to_png(ppm, dst / (ppm.stem + ".png")):
                n += 1
    return n


def _ppm_to_png(ppm, png):
    """Convert one frame with sips (lossless); True when the PNG exists afterwards."""
    r = subprocess.run(["sips", "-s", "format", "png", str(ppm), "--out", str(png)],
                       capture_output=True, text=True)
    if r.returncode == 0 and Path(png).is_file():
        return True
    print(f"warning: sips could not convert {Path(ppm).name}: {r.stderr.strip()}", file=sys.stderr)
    return False


def prune_runs(runs, keep=PRUNE_KEEP, skip=frozenset()):
    """Delete all but the newest `keep` run folders (<UTC yyyymmdd-HHMMSS>) in runs/.
    Anything else there, symlinks, and the names in `skip` (protected runs, D78) are left
    alone (a skipped run still counts among the newest `keep`). Returns the folders removed."""
    try:
        found = sorted(p for p in Path(runs).iterdir()
                       if RUN_RE.fullmatch(p.name) and p.is_dir() and not p.is_symlink())
    except OSError:
        return []
    removed = []
    for p in (found[:-keep] if keep > 0 else found):
        if p.name in skip:
            continue
        try:
            shutil.rmtree(p)
            removed.append(p)
        except OSError as e:
            print(f"warning: could not delete {p}: {e}", file=sys.stderr)
    return removed


def hard_protected_runs(tree):
    """Runs that keep everything, whatever the cap (D78): holding a verdict.json, or named in
    a play folder's prepare.json (the install run and the clones' marks)."""
    tree = Path(tree)
    found = set()
    runs = tree / "runs"
    if runs.is_dir():
        for p in runs.iterdir():
            if RUN_RE.fullmatch(p.name) and (p / "verdict.json").is_file():
                found.add(p.name)
    for prep in tree.glob("play*/prepare.json"):
        found.update(RUN_RE.findall(_read(prep)))
    return found


def protected_runs(tree, repo=REPO):
    """Run names the cap never deletes whole (D78): the hard-protected ones, and those named
    in the committed README.md, CLAUDE.md or docs/**/*.md. (.superpowers/ scratch reports are
    not read: they cite every run.) A run protected only by a doc citation may still lose its
    bulky frame data (enforce_runs_cap, stage 2)."""
    repo = Path(repo)
    found = set(hard_protected_runs(tree))
    files = [repo / "README.md", repo / "CLAUDE.md"]
    if (repo / "docs").is_dir():
        files += sorted((repo / "docs").rglob("*.md"))
    for f in files:
        found.update(RUN_RE.findall(_read(f)))
    return found


def runs_bytes(runs):
    """Allocated bytes under `runs` (st_blocks * 512, so sparse files count what they use);
    symlinks are not followed."""
    total = 0
    stack = [Path(runs)]
    while stack:
        d = stack.pop()
        try:
            total += d.lstat().st_blocks * 512
            if d.is_symlink() or not d.is_dir():
                continue
            stack.extend(d.iterdir())
        except OSError:
            continue
    return total


def active_runs(runs):
    """{run name: reserve bytes} of runs whose boot is still running (batch 10 review I-3): a
    runs/<run>/ACTIVE marker naming a live harness pid. A marker left by a harness that died
    is ignored (its pid is gone), so a crash cannot shield a run from the cap for ever."""
    found = {}
    try:
        dirs = [p for p in Path(runs).iterdir() if RUN_RE.fullmatch(p.name) and p.is_dir()
                and not p.is_symlink()]
    except OSError:
        return found
    for p in dirs:
        try:
            words = (p / ACTIVE_NAME).read_text().split()
            pid, reserve = int(words[0]), int(words[1])
        except (OSError, ValueError, IndexError):
            continue
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            continue
        except OSError:
            pass                    # alive, owned by someone else
        # A pid reused by another process after the harness died does not shield the run
        # (batch 11 review M-3): the marker names its harness's start time too.
        # A `ps` that fails (None) proves nothing: the pid is alive (above), so the marker
        # keeps shielding the run (batch 12 review M-6).
        if len(words) > 2:
            start = _process_start(pid)
            if start is not None and start != " ".join(words[2:]):
                continue
        # What the boot has already written counts in runs/ itself; reserve only the rest.
        found[p.name] = max(0, reserve - runs_bytes(p))
    return found


def _process_start(pid):
    """The start time `ps` gives for pid (one line), or None."""
    try:
        r = subprocess.run(["ps", "-o", "lstart=", "-p", str(pid)], capture_output=True,
                           text=True, timeout=10)
    except (OSError, subprocess.SubprocessError):
        return None
    return " ".join(r.stdout.split()) or None


def _mark_active(run, reserve):
    try:
        start = _process_start(os.getpid()) or ""
        (Path(run) / ACTIVE_NAME).write_text(f"{os.getpid()} {int(reserve)} {start}\n")
    except OSError as e:
        print(f"warning: could not write {Path(run) / ACTIVE_NAME}: {e}", file=sys.stderr)


def _clear_active(run):
    try:
        (Path(run) / ACTIVE_NAME).unlink()
    except OSError:
        pass


def strip_ppm_twins(runs, skip=frozenset()):
    """Delete every frames/**/*.ppm that has a frames_png/ twin (D78 stage 1, all of them, not
    only until under the cap): lossless, the PNG stays. Runs in `skip`, running boots and
    symlinked frame folders are left alone. Returns how many were deleted."""
    skip = set(skip) | set(active_runs(runs))
    n = 0
    try:
        found = sorted(p for p in Path(runs).iterdir()
                       if RUN_RE.fullmatch(p.name) and p.is_dir() and not p.is_symlink())
    except OSError:
        return 0
    for run in found:
        if run.name in skip or _frames_linked(run):
            continue
        for ppm in sorted((run / "frames").rglob("*.ppm")):
            png = run / "frames_png" / ppm.relative_to(run / "frames").with_suffix(".png")
            if not _png_twin(png):
                continue
            try:
                ppm.unlink()
                n += 1
            except OSError as e:
                print(f"warning: could not delete {ppm}: {e}", file=sys.stderr)
    return n


def enforce_runs_cap(tree, cap=RUNS_CAP_BYTES, reserve=0, keep=frozenset(), repo=REPO,
                     whole=frozenset()):
    """Bring <tree>/runs under `cap` (D78), leaving room for `reserve` bytes, oldest run first
    in each stage, stopping as soon as under: (1) delete frames/*.ppm that have a
    frames_png/*.png twin (any run not in `keep`); (2) delete all frames/**/*.ppm of runs
    (each without a PNG twin is first converted to one, lossless; kept if that fails)
    protected only by a doc citation (no verdict.json, not in a prepare.json), keeping
    frames_png/, report.json, summary.md, logs and draw_stats.txt; (3) delete whole unprotected
    runs. Never deletes a protected run whole, nor touches one in `keep`; a run in `whole`
    may lose only its twinned .ppm (stage 1). Running boots (an ACTIVE marker with a live
    harness) are left alone in every stage and their reserves are counted too (batch 10
    review I-3), so two boots side by side cannot push runs/ over the cap."""
    runs = Path(tree) / "runs"
    protected = protected_runs(tree, repo) | set(whole)
    active = active_runs(runs)
    reserve += sum(active.values())
    keep = set(keep) | set(active)
    before = after = runs_bytes(runs)
    removed_ppm, converted_ppm, removed_runs = 0, 0, []
    try:
        found = sorted(p for p in runs.iterdir()
                       if RUN_RE.fullmatch(p.name) and p.is_dir() and not p.is_symlink())
    except OSError:
        found = []
    for run in found:
        if after + reserve <= cap:
            break
        if run.name in keep or _frames_linked(run):
            continue
        for ppm in sorted((run / "frames").rglob("*.ppm")):
            if after + reserve <= cap:
                break
            if not _png_twin(run / "frames_png"
                             / ppm.relative_to(run / "frames").with_suffix(".png")):
                continue
            try:
                size = ppm.lstat().st_blocks * 512
                ppm.unlink()
            except OSError as e:
                print(f"warning: could not delete {ppm}: {e}", file=sys.stderr)
                continue
            removed_ppm += 1
            after -= size
    doc_only = protected - hard_protected_runs(tree)   # stage 2: cited by a doc, nothing else
    for run in found:
        if after + reserve <= cap:
            break
        if (run.name in keep or run.name not in doc_only or run.name in whole
                or _frames_linked(run)):
            continue
        for ppm in sorted((run / "frames").rglob("*.ppm")):
            if after + reserve <= cap:
                break
            png = run / "frames_png" / ppm.relative_to(run / "frames").with_suffix(".png")
            made = 0
            if not _png_twin(png):      # M7: keep a lossless PNG of every frame we drop
                png.parent.mkdir(parents=True, exist_ok=True)
                if not _ppm_to_png(ppm, png):
                    continue            # could not convert: leave the ppm
                converted_ppm += 1
                made = png.lstat().st_blocks * 512
            try:
                size = ppm.lstat().st_blocks * 512 - made
                ppm.unlink()
            except OSError as e:
                print(f"warning: could not delete {ppm}: {e}", file=sys.stderr)
                continue
            removed_ppm += 1
            after -= size
        after = runs_bytes(runs)    # conversions add PNGs: measure before the next run
    for run in found:
        if after + reserve <= cap:
            break
        if run.name in keep or run.name in protected:
            continue
        size = runs_bytes(run)
        try:
            shutil.rmtree(run)
        except OSError as e:
            print(f"warning: could not delete {run}: {e}", file=sys.stderr)
            continue
        removed_runs.append(run.name)
        after -= size
    if removed_ppm or removed_runs:
        after = runs_bytes(runs)
    return {"before": before, "after": after, "removed_ppm": removed_ppm,
            "converted_ppm": converted_ppm,
            "removed_runs": removed_runs, "over_cap": after + reserve > cap}


def _frames_linked(run):
    """True when frames/ or frames_png/ of a run is a symlink: the cap never follows one
    (Task 1 review M-1), so nothing outside runs/ is deleted or written."""
    return (run / "frames").is_symlink() or (run / "frames_png").is_symlink()


def _png_twin(png):
    """A PNG copy that can stand in for its .ppm: a regular, non-empty file (review M-2; a
    zero-byte one is a failed conversion, not a copy)."""
    try:
        return png.is_file() and not png.is_symlink() and png.stat().st_size > 0
    except OSError:
        return False


def cap_refusal(tree, cap, repo=REPO):
    """The SystemExit text when only protected runs keep runs/ over the cap (D78)."""
    runs = Path(tree) / "runs"
    big = sorted(((runs_bytes(runs / n), n) for n in protected_runs(tree, repo)
                  if (runs / n).is_dir()), reverse=True)[:3]
    try:
        others = sum(runs_bytes(p) for p in runs.iterdir()
                     if not (RUN_RE.fullmatch(p.name) and p.is_dir() and not p.is_symlink()))
    except OSError:
        others = 0
    return (f"error: {runs} is over the {cap / 10**9:g} GB cap and every run left is "
            f"protected (named in the docs, holding a verdict.json or a play folder's mark); "
            f"the bulky frame data of the doc-cited ones has been stripped where possible "
            f"(D78). Largest: "
            + ", ".join(f"{n} ({b / 10**9:.1f} GB)" for b, n in big)
            + f"; other files in runs/ (never deleted by the cap): {others / 10**9:.1f} GB"
            + ". Move one out of runs/ yourself, or raise the cap with the owner.")


def reuse_advice(rec):
    """What to do about a play folder an earlier boot used (D78). `rec` is its prepare.json."""
    if rec.get("booted") or rec.get("install"):
        return ("this folder was used before (expected for a clone of an installed folder); "
                "for a clean start make a new clone (README)")
    return "run scripts/prepare_play.py --force for a clean one"


def presents(run):
    """Frames presented so far by every image: the lines of draw_stats.txt and its .spawn<n>
    files (one per present, patch 0010)."""
    n = 0
    for f in [run / STATS_NAME, *run.glob(STATS_NAME + ".spawn*")]:
        try:
            n += f.read_bytes().count(b"\n")
        except OSError:
            pass
    return n


def fps_report(samples):
    """Presents a second over the windows between consecutive [elapsed_s, presents] samples
    that saw at least one present (D79; a window with none is loading or stopped, not a
    frame rate): median, 10th percentile (linear between ranks), max, and the window count.
    All None (windows 0) when there is no such window."""
    rates = sorted((b[1] - a[1]) / (b[0] - a[0]) for a, b in zip(samples, samples[1:])
                   if b[0] > a[0] and b[1] > a[1])
    if not rates:
        return {"median": None, "p10": None, "max": None, "windows": 0}

    def pct(q):
        k = q * (len(rates) - 1)
        lo = math.floor(k)
        hi = min(lo + 1, len(rates) - 1)
        return rates[lo] + (rates[hi] - rates[lo]) * (k - lo)
    return {"median": round(pct(0.5), 2), "p10": round(pct(0.1), 2),
            "max": round(rates[-1], 2), "windows": len(rates)}


def _sample(pid, path):
    try:
        p = subprocess.run(["/usr/bin/sample", str(pid), "3", "-file", str(path)],
                           capture_output=True, text=True, timeout=60)
    except (OSError, subprocess.SubprocessError) as e:
        return f"sample failed: {e}"
    text = _read(path)
    if text.strip():
        return text
    return f"sample produced no output (exit {p.returncode}): {(p.stderr or p.stdout).strip()}"


# ---- milestone 5 measurement (D123): recipes, clones, frame times, hitches, perf ----------

RECIPE_KEYS = frozenset({"_comment", "clone_from", "pad_clock", "presses", "holds", "sticks",
                         "windows", "markers", "stop_after_presents"})


def load_recipe(path):
    """A recipe file (scripts/recipes/*.json, D123) as a dict, checked: unknown keys, a bad
    press/hold/stick or window raise ValueError."""
    try:
        r = json.loads(Path(path).read_text())
    except (OSError, ValueError) as e:
        raise ValueError(f"recipe {path}: {e}") from None
    if not isinstance(r, dict):
        raise ValueError(f"recipe {path}: not a JSON object")
    extra = set(r) - RECIPE_KEYS
    if extra:
        raise ValueError(f"recipe {path}: unknown keys {sorted(extra)}")
    for p in r.get("presses", []):
        parse_press(p)
    for h in r.get("holds", []):
        parse_hold(h)
    for s in r.get("sticks", []):
        parse_stick(s)
    if r.get("pad_clock", "seconds") not in PAD_CLOCKS:
        raise ValueError(f"recipe {path}: pad_clock must be one of {PAD_CLOCKS}")
    for name, w in r.get("windows", {}).items():
        if (not isinstance(w, list) or len(w) != 2 or not isinstance(w[0], int)
                or not (isinstance(w[1], int) or w[1] in r.get("markers", {}))):
            raise ValueError(f"recipe {path}: window {name} wants [first present, last present "
                             f"or a marker name], not {w!r}")
    return r


def merge_recipe(recipe, presses=(), holds=(), sticks=(), pad_clock=None):
    """The recipe's script with command-line flags added: (presses, holds, sticks, pad_clock)
    as the parse_* tuples. A --pad-clock flag overrides the recipe's."""
    recipe = recipe or {}
    return ([parse_press(p) for p in recipe.get("presses", [])] + list(presses),
            [parse_hold(h) for h in recipe.get("holds", [])] + list(holds),
            [parse_stick(s) for s in recipe.get("sticks", [])] + list(sticks),
            pad_clock or recipe.get("pad_clock") or "seconds")


def recipe_windows(recipe):
    """{name: (first, last)} present ranges, marker names resolved (D123)."""
    recipe = recipe or {}
    marks = recipe.get("markers", {})
    return {n: (int(a), int(marks.get(b, b))) for n, (a, b) in recipe.get("windows", {}).items()}


CLONE_PREFIX = "play-m5-"


def clone_source_error(source):
    """Why `source` may not be cloned by --clone, or None (ruling M48: never the owner's
    folders, any case; the owner's saves are cloned only by hand)."""
    if is_owner_play(source) or source.lower().startswith("play-owner"):
        return (f"{source} is the owner's save: --clone never copies it (ruling M48); clone it "
                f"by hand (cp -c -R) when a task says so")
    if not source.startswith("play"):
        return f"--clone wants a play folder name (play-...), not {source!r}"
    return None


def make_clone(tree, source, name):
    """APFS clone of <tree>/<source> as <tree>/<name> (cp -c -R); the new folder's path."""
    err = clone_source_error(source)
    if err:
        raise SystemExit(f"error: {err}")
    src, dst = Path(tree) / source, Path(tree) / name
    if not (src / "prepare.json").is_file():
        raise SystemExit(f"error: {src}/prepare.json is missing: not a play folder")
    if dst.exists():
        raise SystemExit(f"error: {dst} already exists")
    subprocess.run(["cp", "-c", "-R", str(src), str(dst)], check=True)
    return dst


def remove_clone(path):
    """Delete a --clone folder (only ever a play-m5-* one)."""
    path = Path(path)
    if not path.name.startswith(CLONE_PREFIX):
        raise ValueError(f"refusing to delete {path}: not a {CLONE_PREFIX}* clone")
    shutil.rmtree(path, ignore_errors=True)


FRAME_TIMES_NAME = "frame_times.bin"
FRAME_REC = 32          # four little-endian u64 per present (patch 0086)
HITCH_MS = 100.0


def read_frame_times(path):
    """[(present, flip, submit_ns, presented_ns)] of the last image in a frame-time file (a
    later image restarts at present 1; a partial last record is ignored)."""
    import struct
    try:
        data = Path(path).read_bytes()
    except OSError:
        return []
    recs = [struct.unpack_from("<4Q", data, o) for o in range(0, len(data) - FRAME_REC + 1,
                                                               FRAME_REC)]
    start = 0
    for i in range(1, len(recs)):
        if recs[i][0] <= recs[i - 1][0]:
            start = i
    return recs[start:]


def _pct(sorted_vals, q):
    if not sorted_vals:
        return None
    k = q * (len(sorted_vals) - 1)
    lo = math.floor(k)
    hi = min(lo + 1, len(sorted_vals) - 1)
    return sorted_vals[lo] + (sorted_vals[hi] - sorted_vals[lo]) * (k - lo)


def frame_time_window(recs, first, last, sampled=()):
    """Present-interval statistics for presents first..last (D123): the intervals ending at
    each present after the first, by submission time; 5 s rates for fps_median/fps_p10;
    flips_missing (flips a present skipped) and flips_doubled (presents of a flip already
    presented). sampled: the presents whose interval an auto-sample overlapped (`sample`
    suspends the game, Task 1 review I-2): counted in sampled_intervals, and
    without_sampled gives max/p99/over_* with those intervals left out."""
    w = [r for r in recs if first <= r[0] <= last]
    if len(w) < 2:
        return {"presents": len(w)}
    iv = [(b[2] - a[2]) / 1e6 for a, b in zip(w, w[1:])]
    sampled = set(sampled or ())
    kept = sorted(x for x, b in zip(iv, w[1:]) if b[0] not in sampled)
    s = sorted(iv)
    mean = sum(iv) / len(iv)
    rates, t0, n = [], w[0][2], 0
    for r in w[1:]:
        n += 1
        if r[2] - t0 >= 5e9:
            rates.append(n / ((r[2] - t0) / 1e9))
            t0, n = r[2], 0
    rates.sort()
    flips = [b[1] - a[1] for a, b in zip(w, w[1:])]
    return {
        "presents": len(w),
        "first": w[0][0], "last": w[-1][0],
        "seconds": round((w[-1][2] - w[0][2]) / 1e9, 2),
        "median_ms": round(_pct(s, 0.5), 2), "p90_ms": round(_pct(s, 0.9), 2),
        "p99_ms": round(_pct(s, 0.99), 2), "p999_ms": round(_pct(s, 0.999), 2),
        "max_ms": round(s[-1], 2),
        "stdev_ms": round(math.sqrt(sum((x - mean) ** 2 for x in iv) / len(iv)), 2),
        "fps_mean": round((len(w) - 1) / ((w[-1][2] - w[0][2]) / 1e9), 2),
        "fps_median": round(_pct(rates, 0.5), 2) if rates else None,
        "fps_p10": round(_pct(rates, 0.1), 2) if rates else None,
        "fps_windows": len(rates),
        "over_100ms": sum(x > 100 for x in iv), "over_250ms": sum(x > 250 for x in iv),
        "over_1s": sum(x > 1000 for x in iv),
        "flips_missing": sum(d - 1 for d in flips if d > 1),
        "flips_doubled": sum(d == 0 for d in flips),
        "sampled_intervals": len(iv) - len(kept),
        "without_sampled": {
            "max_ms": round(kept[-1], 2) if kept else None,
            "p99_ms": round(_pct(kept, 0.99), 2) if kept else None,
            "over_100ms": sum(x > 100 for x in kept), "over_250ms": sum(x > 250 for x in kept),
            "over_1s": sum(x > 1000 for x in kept),
        },
    }


def sampled_presents(recs, samples):
    """The presents whose interval an auto-sample overlapped: the sample is named by the
    present it waited for, so that interval is the one ending there (Task 1 review I-2)."""
    return {s["present"] for s in samples or ()}


def frame_times_report(recs, windows, samples=()):
    """report.json frame_times: {"windows": {name: frame_time_window}} (D123)."""
    sp = sampled_presents(recs, samples)
    return {"records": len(recs),
            "windows": {n: frame_time_window(recs, a, b, sp) for n, (a, b) in windows.items()}}


def fps_windows(samples, windows):
    """D79's 5 s present rates, kept to the samples inside each window (by present count):
    the frame-rate measure every run has, with or without frame times."""
    out = {}
    for n, (a, b) in windows.items():
        inside = [s for s in samples if a <= s[1] <= b]
        out[n] = fps_report(inside)
    return out


PERF_EVENT_RE = re.compile(
    r"^\[perf\] t=(\d+) (pipeline build|park wait|gpu wait|file read|spu interp) (.*)$", re.M)
PERF_CAUSE = {"pipeline build": "pipeline", "park wait": "park", "gpu wait": "gpu_wait",
              "file read": "file_read", "spu interp": "spu_interp"}


def perf_events(text):
    """[(start_ns, end_ns, cause, line)] from the [perf] event lines (patch 0086)."""
    out = []
    for m in PERF_EVENT_RE.finditer(text):
        end, kind, rest = int(m.group(1)), m.group(2), m.group(3)
        parts = rest.split()
        try:
            ms = float(parts[1] if kind == "spu interp" else parts[0])
        except (IndexError, ValueError):
            continue
        out.append((end - int(ms * 1e6), end, PERF_CAUSE[kind], m.group(0)))
    return out


def window_of(present, windows):
    """The FIRST window (in the recipe's order) that holds present, so a present in both
    "race" and "race_full" is "race" (Task 1 review m5); None outside every window."""
    for n, (a, b) in windows.items():
        if a <= present <= b:
            return n
    return None


def hitch_list(recs, events, windows, samples=(), limit_ms=HITCH_MS):
    """Every present interval over limit_ms (D123), with the longest overlapping event's
    cause (else "unknown") and evidence: that event's line, the overlap per cause, and any
    auto-sample taken during it ({"present", "file"})."""
    out = []
    if not recs:
        return out
    base = recs[0][2]
    by_present = {s["present"]: s for s in samples}
    for a, b in zip(recs, recs[1:]):
        ms = (b[2] - a[2]) / 1e6
        if ms <= limit_ms:
            continue
        best, per = None, {}
        for e0, e1, cause, line in events:
            ov = min(e1, b[2]) - max(e0, a[2])
            if ov <= 0:
                continue
            per[cause] = per.get(cause, 0) + ov
            if best is None or ov > best[0]:
                best = (ov, cause, line)
        ev = {}
        if best:
            ev["event"] = best[2]
        if per:
            ev["overlap_ms"] = {k: round(v / 1e6, 1) for k, v in sorted(per.items())}
        smp = by_present.get(b[0])
        if smp:
            ev["sample"] = smp["file"]
        h = {"present": b[0], "t_s": round((b[2] - base) / 1e9, 2), "ms": round(ms, 1),
             "window": window_of(b[0], windows),
             "cause": best[1] if best else "unknown", "evidence": ev}
        if smp:   # `sample` suspended the game inside this interval (Task 1 review I-2)
            h["sampled"] = True
        out.append(h)
    return out


class AutoSampler:
    """`sample <pid> 1` while presents have stopped for PAUSE_S (D123): at most one per
    EVERY_S and MAX per run. poll() takes the clock, the presents so far and whether the
    current present is in a measured window; start() is what runs sample (replaced in tests).
    Returns the record {"present", "file", "t"} of a sample started, or None."""
    PAUSE_S, EVERY_S, MAX = 0.4, 30.0, 10

    def __init__(self, run, pid, start=None):
        self.run, self.pid, self.taken = Path(run), pid, []
        self.start = start or self._start
        self.last_count, self.last_change, self.last_sample = None, None, None
        self.procs = []

    def _start(self, path):
        try:
            self.procs.append(subprocess.Popen(
                ["/usr/bin/sample", str(self.pid), "1", "-file", str(path)],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        except OSError:
            pass

    def poll(self, now, count, in_window=True):
        if count != self.last_count:
            self.last_count, self.last_change = count, now
            return None
        if (not count or not in_window or len(self.taken) >= self.MAX
                or now - self.last_change < self.PAUSE_S
                or (self.last_sample is not None and now - self.last_sample < self.EVERY_S)
                or (self.taken and self.taken[-1]["present"] == count + 1)):
            return None
        path = self.run / f"hitch-{count + 1}.txt"
        self.start(path)
        self.last_sample = now
        rec = {"present": count + 1, "file": path.name, "t": round(now, 1)}
        self.taken.append(rec)
        return rec

    def finish(self, timeout=15):
        for p in self.procs:
            try:
                p.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                p.kill()


PERF_LINE_RE = re.compile(r"^\[perf\] t=(\d+) dt_ms=([\d.]+) presents=(\d+) (.*)$", re.M)
PERF_THREADS_RE = re.compile(r"^\[perf\] threads t=(\d+)(.*)$", re.M)
PERF_FIELDS = (("cpu", "ppu"), ("cpu", "spu"), ("cpu", "walker"), ("cpu", "metal"),
               ("cpu", "main"), ("cpu", "other"), ("walk", "busy"), ("walk", "put"),
               ("walk", "park"), ("walk", "gpu"))


def parse_perf_line(rest):
    """The fields of one ledger line after presents=: {"cpu": {...}, "walk": {...},
    "gpu_busy", "pipelines", "pipeline_ms", "waits": {reason: (n, ms)}}."""
    out = {"cpu": {}, "walk": {}, "waits": {}}
    section = None
    toks = rest.split()
    for i, tok in enumerate(toks):
        if tok in ("cpu", "walk"):
            section = tok
            continue
        if tok == "waits":
            for w in (toks[i + 1] if i + 1 < len(toks) else "-").split(","):
                k, eq, v = w.partition("=")
                if eq and "/" in v:
                    n, ms = v.split("/")
                    out["waits"][k] = (int(n), float(ms))
            break
        k, eq, v = tok.partition("=")
        if not eq:
            continue
        if k == "pipelines":
            n, ms = v.split("/")
            out["pipelines"], out["pipeline_ms"] = int(n), float(ms)
        elif k == "gpu_busy":
            out["gpu_busy"] = float(v)
        elif section:
            out[section][k] = float(v)
    return out


def perf_lines(text):
    """[(t_ns, dt_ms, presents, fields, threads {name: ms})] of the ledger (patch 0086)."""
    threads = {int(m.group(1)): m.group(2) for m in PERF_THREADS_RE.finditer(text)}
    out = []
    for m in PERF_LINE_RE.finditer(text):
        t = int(m.group(1))
        th = {}
        for tok in threads.get(t, "").split():
            k, eq, v = tok.rpartition("=")
            try:   # the runtime cuts a long threads line at 1023 bytes, mid-token
                th[k] = float(v) if eq else None
            except ValueError:
                pass
        th = {k: v for k, v in th.items() if v is not None}
        out.append((t, float(m.group(2)), int(m.group(3)), parse_perf_line(m.group(4)), th))
    return out


def perf_window_sums(lines, recs, windows):
    """report.json perf (D123): per window, the ledger lines whose 5 s span lies mostly
    inside the window's presents (its middle between the first and last present's
    submission), summed and divided by their presents: ms per frame per group, the walker's
    split, GPU busy, waits by reason, pipelines; plus the ten busiest threads."""
    out = {}
    if not recs:
        return out
    by_present = {r[0]: r[2] for r in recs}
    for name, (a, b) in windows.items():
        t0, t1 = by_present.get(a), by_present.get(b)
        if t0 is None:
            continue
        if t1 is None:
            t1 = recs[-1][2] if recs[-1][0] >= a else None
        if t1 is None:
            continue
        sel = [ln for ln in lines if t0 <= ln[0] - ln[1] * 5e5 <= t1]
        frames = sum(ln[2] for ln in sel)
        if not sel or not frames:
            out[name] = {"lines": len(sel), "presents": frames}
            continue
        tot, waits, th = {}, {}, {}
        for _, _, _, f, threads in sel:
            for sec, k in PERF_FIELDS:
                tot[f"{sec}_{k}" if sec == "walk" else k] = (
                    tot.get(f"{sec}_{k}" if sec == "walk" else k, 0) + f[sec].get(k, 0))
            tot["gpu_busy"] = tot.get("gpu_busy", 0) + f.get("gpu_busy", 0)
            tot["pipeline_ms"] = tot.get("pipeline_ms", 0) + f.get("pipeline_ms", 0)
            tot["pipelines"] = tot.get("pipelines", 0) + f.get("pipelines", 0)
            for r, (n, ms) in f["waits"].items():
                w = waits.setdefault(r, [0, 0.0])
                w[0] += n
                w[1] += ms
            for k, v in threads.items():
                th[k] = th.get(k, 0) + v
        wall = sum(ln[1] for ln in sel)
        out[name] = {
            "lines": len(sel), "presents": frames, "wall_ms_per_frame": round(wall / frames, 2),
            "ms_per_frame": {k: round(v / frames, 2) for k, v in tot.items() if k != "pipelines"},
            "pipelines": int(tot.get("pipelines", 0)),
            "waits": {r: {"per_frame": round(n / frames, 2), "ms_per_frame": round(ms / frames, 2)}
                      for r, (n, ms) in sorted(waits.items())},
            "threads_ms_per_frame": {k: round(v / frames, 2) for k, v in
                                     sorted(th.items(), key=lambda x: -x[1])[:10]},
        }
    return out


def perf_summary_lines(perf, window="race"):
    """summary.md's "where a race frame's time goes" table, five lines (D123)."""
    p = (perf or {}).get(window)
    if not p or "ms_per_frame" not in p:
        return []
    m = p["ms_per_frame"]
    waits = ", ".join(f"{r} {w['per_frame']:g}/frame {w['ms_per_frame']:g} ms"
                      for r, w in p["waits"].items()) or "none"
    return [
        f"- Where a {window} frame's time goes ({p['presents']} presents, "
        f"{p['wall_ms_per_frame']} ms wall a frame), CPU ms a frame:",
        f"  - guest PPU threads {m.get('ppu', 0)}, SPU workers {m.get('spu', 0)}, "
        f"FIFO walker {m.get('walker', 0)}, Metal encode {m.get('metal', 0)}, "
        f"main {m.get('main', 0)}, other {m.get('other', 0)}",
        f"  - walker: busy {m.get('walk_busy', 0)}, waiting for put {m.get('walk_put', 0)}, "
        f"at parks {m.get('walk_park', 0)}, for the GPU {m.get('walk_gpu', 0)}",
        f"  - GPU busy {m.get('gpu_busy', 0)}; GPU waits: {waits}",
        f"  - pipelines built {p['pipelines']} ({m.get('pipeline_ms', 0)} ms a frame)",
    ]


SPURS_DISPATCH_RE = re.compile(r"^\[spurs-job\] dispatch HIT fp=0x([0-9A-Fa-f]+)", re.M)
# The two run modes (Task 1, ruling M53): both job images run in both modes. Mode A (about
# 1.3 M jobs to present 11,000) runs 0xFE031AF6... about three times as often as
# 0xCB9BD0241BB0DE67; mode B (about 145 K) runs 0xFE031AF6... only in its first pass at boot.
# So the mode is told apart by the ratio of the two (Task 2).
MODE_A_FP, MODE_B_FP = "FE031AF6", "CB9BD0241BB0DE67"


def run_mode(text):
    """{"run_mode": "A"|"B"|"unknown", "spu_jobs": dispatches} from the [spurs-job] lines
    (Task 1 review I-1): A when FE031AF6... runs more often than CB9BD024..., B when CB9BD024...
    runs over ten times as often, else unknown (neither, or in between)."""
    fps = SPURS_DISPATCH_RE.findall(text)
    a = sum(1 for f in fps if f.upper().startswith(MODE_A_FP))
    b = sum(1 for f in fps if f.upper() == MODE_B_FP)
    # Both images run in both modes. Mode A runs FE031AF6... about three times as often as
    # CB9BD024... (run 20261113-013342: 235,110 to 78,375); mode B almost never runs it
    # (run 20261113-020108: 9 to 71,141).
    return {"run_mode": "A" if a > b else "B" if b > 10 * a else "unknown",
            "spu_jobs": len(fps)}


def spu_jobs_per_window(text, recs, windows):
    """Per window, SPURS job dispatches a frame (Task 1 review I-1): the dispatch lines
    before each ledger line belong to its 5 s span, and a window takes the spans
    perf_window_sums takes (middle between its first and last present's submission)."""
    spans, last = [], 0
    for m in PERF_LINE_RE.finditer(text):
        jobs = len(SPURS_DISPATCH_RE.findall(text, last, m.start()))
        spans.append((int(m.group(1)), float(m.group(2)), int(m.group(3)), jobs))
        last = m.end()
    out = {}
    if not recs:
        return out
    by_present = {r[0]: r[2] for r in recs}
    for name, (a, b) in windows.items():
        t0, t1 = by_present.get(a), by_present.get(b)
        if t0 is None:
            continue
        if t1 is None:
            t1 = recs[-1][2] if recs[-1][0] >= a else None
        if t1 is None:
            continue
        sel = [sp for sp in spans if t0 <= sp[0] - sp[1] * 5e5 <= t1]
        frames, jobs = sum(sp[2] for sp in sel), sum(sp[3] for sp in sel)
        out[name] = {"spu_jobs": jobs, "presents": frames,
                     "per_frame": round(jobs / frames, 2) if frames else None}
    return out


PCACHE_OPEN_RE = re.compile(r"^\[pipeline-cache\] .*: (\d+) recorded pipelines queued \((\d+) "
                            r"rejected\), read in ([\d.]+) ms; prewarm on (\d+) threads", re.M)
PCACHE_DONE_RE = re.compile(r"^\[pipeline-cache\] prewarm done: (\d+) built, (\d+) failed, "
                            r"(\d+) claimed by draws first, in ([\d.]+) ms", re.M)
PCACHE_LOOK_RE = re.compile(r"^\[pipeline-cache\] lookups (\d+): prewarmed (\d+), waited (\d+), "
                            r"claimed (\d+), not recorded (\d+); recorded this run (\d+)", re.M)


def pipeline_cache_report(text):
    """report.json pipeline_cache (D124) from the "[pipeline-cache]" lines (patch 0088):
    records queued and rejected at boot, the prewarm's result and time, and the last
    lookup tally (every 500 pipelines the walker asked for). None when the cache was off."""
    m = PCACHE_OPEN_RE.search(text)
    if not m:
        return None
    out = {"queued": int(m.group(1)), "rejected": int(m.group(2)),
           "read_ms": float(m.group(3)), "threads": int(m.group(4)), "prewarm": None,
           "lookups": None}
    d = PCACHE_DONE_RE.search(text)
    if d:
        out["prewarm"] = {"built": int(d.group(1)), "failed": int(d.group(2)),
                          "claimed_first": int(d.group(3)), "ms": round(float(d.group(4)))}
    looks = PCACHE_LOOK_RE.findall(text)
    if looks:
        v = [int(x) for x in looks[-1]]
        out["lookups"] = dict(zip(("lookups", "prewarmed", "waited", "claimed", "not_recorded",
                                   "recorded"), v))
    return out


SHADER_CACHE = "shader-cache"
STAMP_DIR_RE = re.compile(r"[0-9a-f]{16}")


def shader_cache_env(tree, info):
    """The persistent shader and pipeline caches for the build being run (D124):
    <tree>/shader-cache/<stamp>/{msl,spirv,pipelines}, <stamp> the first 16 hex digits of
    the image's ps3recomp tree stamp (D72), so a new build never reads an old build's
    translations; another stamp's folder is removed. Game-derived, so refused inside a git
    work tree. {} when the image has no stamp (a test or debug build: no cache)."""
    override = (os.environ.get("GT6_SHADER_CACHE_STAMP") or "").strip().lower()
    stamp = override if STAMP_DIR_RE.fullmatch(override) else ((info or {}).get("ps3recomp_tree") or "")[:16].lower()
    if not STAMP_DIR_RE.fullmatch(stamp):
        return {}
    tree = Path(tree)
    root = tree / SHADER_CACHE
    if in_git_work_tree(root) or in_git_work_tree(tree):
        raise SystemExit(f"error: {root} is inside a git work tree; shader and pipeline caches "
                         f"are built from the game's programs and must live outside it (D124)")
    # Never auto-delete other shader-cache stamp folders: developers and users
    # frequently switch between builds or custom stamps, and losing a warm
    # multi-track cache causes unnecessary shader recompilation hitches.
    out = {}
    for var, sub in (("PS3RECOMP_MSL_CACHE", "msl"), ("PS3RECOMP_SPIRV_CACHE", "spirv"),
                     ("PS3RECOMP_PIPELINE_CACHE", "pipelines")):
        d = root / stamp / sub
        d.mkdir(parents=True, exist_ok=True)
        out[var] = str(d)
    out["PS3RECOMP_CACHE_STAMP"] = stamp
    return out


GZIP_OVER = 10 * 1024**2
LOG_NAMES = ("stderr.log", "stdout.log")


def gzip_logs(run, over=GZIP_OVER):
    """Gzip each stderr.log/stdout.log (and .spawn<n>) over `over` bytes in the run folder,
    losslessly (the .gz is read back and compared before the .log goes; ruling M44's
    method); the names gzipped."""
    import gzip
    done = []
    for f in sorted(Path(run).iterdir()):
        if not (f.name in LOG_NAMES or any(f.name.startswith(n + ".spawn") for n in LOG_NAMES)):
            continue
        if f.suffix == ".gz" or not f.is_file() or f.stat().st_size <= over:
            continue
        gz = f.with_name(f.name + ".gz")
        h = hashlib.sha256()
        with open(f, "rb") as src, gzip.open(gz, "wb", compresslevel=6) as dst:
            for chunk in iter(lambda: src.read(1 << 20), b""):
                h.update(chunk)
                dst.write(chunk)
        back = hashlib.sha256()
        with gzip.open(gz, "rb") as g:
            for chunk in iter(lambda: g.read(1 << 20), b""):
                back.update(chunk)
        if back.digest() != h.digest():
            gz.unlink()
            continue
        f.unlink()
        done.append(f.name)
    return done


def read_log(path):
    """A run log's text, from <name> or, once gzipped, <name>.gz."""
    import gzip
    path = Path(path)
    if path.is_file():
        return _read(path)
    gz = path.with_name(path.name + ".gz")
    try:
        with gzip.open(gz, "rt", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def _summary(rep, tree):
    said = {
        "first_frame": "The game reached its first frame.",
        "flip_no_frame": "The game presented a frame (a guest flip), but no frame was dumped.",
        "exited": "The game ended by itself before drawing a frame.",
        "crashed": "The game crashed before drawing a frame.",
        "hung": "The game stopped making progress and was stopped.",
        "timeout": "The game was still running without a frame when time ran out and was stopped.",
        "presents": (f"The game reached present {rep.get('until_presents')} and was stopped "
                     f"there (--until presents)."),
    }[rep["outcome"]]
    if rep["outcome"] == "crashed" and FLIP_KEY in rep["last_keys"]:
        said = "The game crashed after reaching its first frame."
    if rep["outcome"] == "timeout" and rep["flipped"]:
        said = "The game was still running, presenting frames, when time ran out, and was stopped."
    if rep["outcome"] == "exited" and rep["flipped"]:   # final review M-9: a closed window
        said = ("The game ended by itself after presenting frames (its window was closed, "
                "or it quit).")
    if rep["first_drawn"] is not None:
        drawn = (f"{rep['drawn_frames']} of them drawn (the first at present "
                 f"{rep['first_drawn']})")
    else:
        drawn = "none of them drawn (a draw call and more than 1% non-black pixels)"
    lines = [said, "",
             f"- Ran for {rep['seconds']} s, exit code {rep['returncode']}, "
             f"{rep['frames']} frame dump(s), {drawn}",
             f"- Last milestones: {', '.join(rep['last_keys'][-5:]) or 'none'}",
             f"- Unresolved imports: {len(rep['unresolved_nids'])}; "
             f"unimplemented system calls: {len(rep['unimplemented_syscalls'])}",
             f"- SPU images run in the interpreter (lift them: translate_game.py): "
             f"{len(rep['spu_interpreted'])}",
             f"- Run folder: {rep['run']}",
             "- Host controllers: " + ("read (--host-pad)" if rep.get("host_pad")
                                       else "ignored (D65)"),
             "- Sound: " + ("on (--sound)" if rep.get("sound") else "off (D118)")
             + (f", audio A/B {rep['audio_ab']}" if rep.get("audio_ab") else "")
             + f"; cellAudio host output: {rep.get('audio_out') or 'not reported'}"
             + f", SDL audio driver: {rep.get('audio_driver')}"
             + (f"; AUDIO GUARD {rep['audio_guard']}" if rep.get("audio_guard") else "")
             + (f"; audio check unavailable {rep['audio_guard_unavailable']} time(s) (pmset "
                "unreadable, D119)" if rep.get("audio_guard_unavailable") else "")]
    if rep.get("gcm_env"):
        lines.append("- GCM settings in the run's environment (they override the port's, D82): "
                     + ", ".join(f"{k}={v}" for k, v in rep["gcm_env"].items()))
    if rep.get("port_env"):
        lines.append("- Port switches in the run's environment (an A/B): "
                     + ", ".join(f"{k}={v}" for k, v in rep["port_env"].items()))
    if rep.get("sema_giveups"):
        lines.append(f"- Semaphore waits ended by the bound (D82): {rep['sema_giveups']}")
    if overlap_summary(rep):
        lines.append(overlap_summary(rep))
    if mip_summary(rep):
        lines.append(mip_summary(rep))
    if rep.get("surface_reads"):
        sr = rep["surface_reads"]
        lines.append(f"- Reads of part of another surface after {sr['frames']} frames (D87): "
                     f"top-left copies {sr['s']}, inside copies {sr['i']}; inside reads left to "
                     f"guest memory: stale {sr['i_stale']}, in step {sr['i_in_step']}, "
                     f"failed {sr['i_failed']}; cube maps from six surfaces {sr['cube']}"
                     + (f"; display buffer reads {sr['db']}, with guest writes taken "
                        f"{sr['db_taken']}; stores {sr['db_stores']}, taken "
                        f"{sr['db_stores_taken']} (D98)" if sr.get("db") is not None else "")
                     + (f"; border textures {sr['border']}, surface rows stored first "
                        f"{sr['border_stored']} ({sr['border_bytes']} bytes)"
                        + (f", already stored {sr['border_clean']}, surface refused "
                           f"{sr['border_refused']}, no surface {sr['border_plain']} (D116)"
                           if sr.get("border_clean") is not None
                           else f", surface refused {sr['border_guest']} (D115)")
                        if sr.get("border") is not None else ""))
    if rep.get("draw_drops"):
        dd = rep["draw_drops"]
        lines.append(f"- Guest draws dropped before the backend after {dd['frames']} frames (D93): "
                     + ", ".join(f"{k} {dd[k]}" for k in DRAW_DROPS_KEYS)
                     + (f"; pipelines built {dd['pipelines']}" if dd.get("pipelines") is not None
                        else "")
                     + (f"; for host memory {dd['memory']}" if dd.get("memory") is not None
                        else "")
                     + (f"; surfaces beside another format's (D94) {dd['shared_surfaces']}"
                        if dd.get("shared_surfaces") is not None else "")
                     + (f"; reads past an older same-format surface (D95) {dd['stale_siblings']}"
                        if dd.get("stale_siblings") is not None else ""))
    if rep.get("nv0039"):
        nv = rep["nv0039"]
        lines.append(f"- NV0039 copies (D95): {nv['copies']}, {nv['bytes']} bytes, "
                     f"{nv['refused']} refused")
    lines.extend(draw_health_lines(rep))
    for sha in rep.get("no_matching_build", []):
        lines.append(f"- **No build for the play folder's EMAIN.SELF** (sha256 {sha[:16]}...): "
                     f"the image ran another executable's translation (D44)")
    for b, files in (rep.get("generated_edited") or {}).items():
        lines.append(f"- **Generated code edited after translation** in {b}'s sources "
                     f"({len(files)} file(s), first {files[0]}): a diagnostic build, not the "
                     f"patch set alone")
    for b in rep.get("stale_build", []):
        lines.append(f"- **Refused a stale build**: {b} (another patch set, D47)")
    if rep.get("dump_stopped"):
        lines.append(f"- Frame dumps stopped before the end ({rep['dump_stopped']}: "
                     + {"bytes": "frames/ reached its size cap",
                        "disk": "free disk space fell below the 20 GB floor",
                        "max": "the --frame-max cap was reached"}[rep["dump_stopped"]] + ")")
    for sp in rep.get("spawns", []):
        lines.append(f"- Image {sp['image']} (after an exit-spawn, D41): {sp['frames']} frame "
                     f"dump(s) in frames/spawn{sp['image'] - 1}, {sp['drawn_frames']} drawn; "
                     f"last milestones: {', '.join(sp['last_keys'][-5:]) or 'none'}")
    fps = rep.get("fps")
    if fps and fps["windows"]:
        lines.append(f"- Presents a second: median {fps['median']:g} (10th percentile "
                     f"{fps['p10']:g}; max {fps['max']:g}; {fps['windows']} windows of "
                     f"{FPS_EVERY:g} s with a present)")
    elif fps is not None:
        lines.append("- Presents a second: none measured (no window with a present)")
    for name, fw in (rep.get("fps_windows") or {}).items():   # D123
        if fw.get("windows"):
            lines.append(f"- Window {name}: {fw['median']:g} presents a second (5 s windows: "
                         f"median; 10th percentile {fw['p10']:g}; {fw['windows']} windows)")
    for name, w in ((rep.get("frame_times") or {}).get("windows") or {}).items():
        if w.get("presents", 0) >= 2:
            lines.append(f"- Frame times, {name} (presents {w['first']}-{w['last']}): "
                         f"{w['fps_mean']:g} a second; interval median {w['median_ms']:g} ms, "
                         f"p99 {w['p99_ms']:g}, max {w['max_ms']:g}; over 100 ms "
                         f"{w['over_100ms']}, over 250 ms {w['over_250ms']}, over 1 s "
                         f"{w['over_1s']}; flips missing {w['flips_missing']}, doubled "
                         f"{w['flips_doubled']}")
    if rep.get("hitches") is not None and rep.get("frame_times"):
        causes = {}
        for h in rep["hitches"]:
            causes[h["cause"]] = causes.get(h["cause"], 0) + 1
        worst = max(rep["hitches"], key=lambda h: h["ms"], default=None)
        lines.append(f"- Pauses over 100 ms: {len(rep['hitches'])}"
                     + (" (" + ", ".join(f"{k} {v}" for k, v in sorted(causes.items())) + ")"
                        if causes else "")
                     + (f"; worst {worst['ms']:g} ms at present {worst['present']} "
                        f"({worst['cause']})" if worst else ""))
    lines.extend(perf_summary_lines(rep.get("perf")))
    if rep.get("run_mode") is not None:   # Task 1 review I-1, ruling M53
        per = ", ".join(f"{n} {w['per_frame']:g}" for n, w in
                        (rep.get("spu_jobs_per_frame") or {}).items()
                        if w.get("per_frame") is not None)
        lines.append(f"- Run mode {rep['run_mode']} (ruling M53): {rep.get('spu_jobs', 0)} SPURS "
                     f"jobs" + (f"; a frame: {per}" if per else ""))
    sampled = sum(1 for h in rep.get("hitches") or () if h.get("sampled"))
    if rep.get("auto_samples") or not rep.get("auto_sample", True):
        lines.append(f"- Auto-samples: {len(rep.get('auto_samples') or ())} taken, {sampled} "
                     f"pause(s) lengthened by one (sampled: true)"
                     if rep.get("auto_sample", True) else "- Auto-samples: off (--no-auto-sample)")
    pc = rep.get("pipeline_cache")
    if rep.get("shader_cache") or pc:   # D124
        sc = rep.get("shader_cache") or {}
        fb = sc.get("files_before") or {}
        line = (f"- Shader cache {sc.get('dir', 'off')}: before the run {fb.get('PS3RECOMP_MSL_CACHE', 0)} "
                f"MSL, {fb.get('PS3RECOMP_PIPELINE_CACHE', 0)} pipeline records")
        if pc:
            line += f"; {pc['queued']} queued ({pc['rejected']} rejected)"
            if pc.get("prewarm"):
                pw = pc["prewarm"]
                line += (f", prewarm {pw['built']} built in {pw['ms']} ms on {pc['threads']} "
                         f"threads ({pw['claimed_first']} claimed by draws first)")
            if pc.get("lookups"):
                lk = pc["lookups"]
                line += (f"; lookups {lk['lookups']}: prewarmed {lk['prewarmed']}, waited "
                         f"{lk['waited']}, not recorded {lk['not_recorded']}")
        lines.append(line)
    if rep.get("first_pad_poll_s") is not None:
        lines.append(f"- First pad poll {rep['first_pad_poll_s']:g} s after the start (harness "
                     f"times and fps_samples count from the start; --press, --hold and --stick "
                     f"times from this poll)")
    if rep.get("play_reused"):
        lines.append(f"- Warning: the play folder was already used by run {rep['play_reused']}; "
                     f"{reuse_advice({'booted': rep['play_reused']})}")
    if rep["backtraces"]:
        lines += ["", "Where it was stuck (first lines):", "", "```"]
        lines += rep["backtraces"].splitlines()[:40] + ["```"]
    return "\n".join(lines) + "\n"


def boot(gt6, tree, seconds=300, idle=60, headless=True, env=None, until="flip",
         frame_every=60, frame_max=300, frame_bytes=FRAME_BYTES, play="play", host_pad=False,
         png=False, sound=False, audio_ab=None, owner_session=False, until_presents=None,
         perf=True, windows=None, auto_sample=True, shader_cache=True):
    if until not in UNTIL:
        raise ValueError(f"until must be one of {UNTIL}, not {until!r}")
    if until == "presents" and not (until_presents and until_presents > 0):
        raise ValueError("until='presents' needs until_presents, the present to stop at")
    # Final review M-1: the owner's save is guarded here too, not only in main(), so a Python
    # caller (a test, an agent's script) cannot run the game in it either (D121).
    owner = owner_play_error(play, owner_session, host_pad, not headless)
    if owner:
        raise SystemExit(f"error: {owner}")
    # Night 2 Item 0 (D125): `sample` freezes the game about 1 s; the owner's session of
    # 2026-11-13 took 7. An owner session never auto-samples, here as well as in main().
    if owner_session:
        auto_sample = False
    # Final review M-2: only one game at a time (an owner session, or another agent's run).
    others = running_games()
    if others:
        raise SystemExit("error: a game is already running; close it first (one game at a "
                         "time). Found:\n  " + "\n  ".join(others))
    gt6 = Path(gt6).expanduser().resolve()
    tree = Path(tree).expanduser().resolve()
    if in_git_work_tree(tree):
        raise SystemExit(f"error: {tree} is inside a git work tree; run logs and frame dumps "
                         f"are derived from the game and must live outside it")
    play_dir = play_folder(tree, play)
    if not (play_dir / "prepare.json").is_file():
        raise SystemExit(f"error: {play_dir}/prepare.json is missing: "
                         f"run scripts/prepare_play.py first")
    info = image_info(gt6)
    _, problems = check_images(tree)
    # A --gt6 binary outside <tree>/port-build*/port is checked too (D47): refused when its
    # gt6.image is stale, and run with a loud warning when it has none (a test or debug build).
    unchecked = None
    if gt6.parent.parent.parent != tree or not gt6.parent.parent.name.startswith("port-build"):
        if info is None:
            unchecked = str(gt6)
            print(f"WARNING: {gt6} has no {IMAGE_NAME}, so it cannot be checked against this "
                  f"checkout's ps3recomp patches (D47); it may lack the current fixes",
                  file=sys.stderr)
        else:
            commit, patches = current_patch_set()
            problem = build_problem(gt6, info, commit, patches, ps3recomp_tree_hash())
            if problem:
                problems.append(problem)
    if problems:
        raise SystemExit("error: a port build does not match this checkout's ps3recomp patches, "
                         "so it would run without the current fixes (D47). Re-translate and "
                         "rebuild every image (README steps 2, 4 and 4b):\n  "
                         + "\n  ".join(problems))
    guard = disc_layer_writable(tree)
    if guard:
        raise SystemExit(f"error: {guard} (D46). Make it read-only first: "
                         f"chmod -R a-w \"{tree / 'dev_bdvd'}\"")
    elf = tree / (info["elf"] if info and "elf" in info else ELF_REL)
    if not elf.is_file():
        raise SystemExit(f"error: ELF not found: {elf}")
    if not gt6.is_file():
        raise SystemExit(f"error: gt6 binary not found: {gt6}")
    reused = _mark_booted(play_dir / "prepare.json", None)
    # Room for this run's frames and logs (batch 10 review I-3: 035309's stderr.log was 650 MB).
    reserve = frame_bytes + LOG_ALLOWANCE
    cap_before = enforce_runs_cap(tree, reserve=reserve)
    if cap_before["over_cap"]:
        raise SystemExit(cap_refusal(tree, RUNS_CAP_BYTES))
    run = _new_run(tree / "runs")
    _mark_active(run, reserve)
    try:
        return _boot_run(gt6, tree, run, play_dir, play, info, reused, unchecked, cap_before,
                         seconds, idle, headless, env, until, frame_every, frame_max,
                         frame_bytes, host_pad, png, elf, sound, audio_ab, owner_session,
                         until_presents, perf, windows, auto_sample, shader_cache)
    finally:
        _clear_active(run)


def _boot_run(gt6, tree, run, play_dir, play, info, reused, unchecked, cap_before, seconds,
              idle, headless, env, until, frame_every, frame_max, frame_bytes, host_pad, png,
              elf, sound=False, audio_ab=None, owner_session=False, until_presents=None,
              perf=True, windows=None, auto_sample=True, shader_cache=True):
    # Final review I-3 (D121, amended): an owner session is not written into the play folder's
    # prepare.json, because every run named there is hard-protected (D78) and the owner's
    # sessions would pile up until the cap refused every boot. Its run is an ordinary one: the
    # cap may strip and then delete it, oldest first, like any uncited run.
    if not owner_session:
        _mark_booted(play_dir / "prepare.json", run.name)
    if reused:
        print(f"warning: {play_dir} was already used by run {reused}; the game's first run "
              f"changes it, and {reuse_advice({'booted': reused})}", file=sys.stderr)
    frames_dir = run / "frames"
    frames_dir.mkdir()
    child_env = build_env(tree, run, headless, env, frame_every, frame_max,
                          play=None if play == "play" else play_dir, host_pad=host_pad,
                          sound=sound, audio_ab=audio_ab)
    # D123: per-present frame times and the [perf] ledger and events (patch 0086), on unless
    # perf=False (--no-perf, the overhead A/B); a shell's values never leak into a run.
    for k in ("PS3RECOMP_FRAME_TIMES", "PS3RECOMP_PERF", "PS3RECOMP_PERF_EVERY_MS"):
        child_env.pop(k, None)
    if perf:
        child_env["PS3RECOMP_FRAME_TIMES"] = str(run / FRAME_TIMES_NAME)
        child_env["PS3RECOMP_PERF"] = "1"
    # D124: the shader and pipeline caches of this build, on unless shader_cache=False
    # (--no-shader-cache); a shell's values never leak into a run.
    for k in ("PS3RECOMP_MSL_CACHE", "PS3RECOMP_SPIRV_CACHE", "PS3RECOMP_PIPELINE_CACHE",
              "PS3RECOMP_CACHE_STAMP"):
        child_env.pop(k, None)
    cache_env = shader_cache_env(tree, info) if shader_cache else {}
    child_env.update(cache_env)
    cache_files = {k: sum(1 for f in Path(v).iterdir() if f.is_file())
                   for k, v in cache_env.items() if k != "PS3RECOMP_CACHE_STAMP"}
    windows = dict(windows or {})
    dump_stopped = _dump_check(frames_dir, frame_bytes)
    if dump_stopped:
        _stop_dumps(frames_dir, dump_stopped)
    start = time.monotonic()
    timed_out = hung = reached = False
    backtraces = ""
    returncode = None
    with open(run / "stdout.log", "wb") as so, open(run / "stderr.log", "wb") as se:
        # cwd: anything the runtime still writes relative to its folder lands in the run
        # folder, never the repository (D50).
        proc = subprocess.Popen([str(gt6), str(elf)], stdout=so, stderr=se, env=child_env,
                                stdin=subprocess.DEVNULL, start_new_session=True, cwd=run)
        fps_samples, fps_at = [[0.0, presents(run)]], start
        audio_at, audio_guard, audio_guard_unread = start, None, 0
        first_poll, poll_seen = None, PadPollWatch(run / "stdout.log")
        sampler = AutoSampler(run, proc.pid) if (perf and auto_sample) else None
        try:
            last_sizes, last_growth, flip_at = _sizes(run), start, None
            while True:
                time.sleep(POLL)
                now = time.monotonic()
                count = presents(run) if (until == "presents" or sampler) else None
                if now - fps_at >= FPS_EVERY:   # D79: presents so far, every FPS_EVERY s
                    fps_at = now
                    fps_samples.append([round(now - start, 1),
                                        count if count is not None else presents(run)])
                if until == "presents" and count >= until_presents:   # D123
                    reached = True
                    break
                if sampler and proc.poll() is None:   # D123: a pause in a measured window
                    sampler.poll(now, count, not windows or window_of(count + 1, windows)
                                 is not None)
                if not sound and now - audio_at >= AUDIO_GUARD_EVERY:   # D119
                    audio_at = now
                    held = audio_output_held(proc.pid)
                    if held is None:   # batch 21 review M-5: a check that could not be made
                        audio_guard_unread += 1
                    if held:
                        audio_guard = (f"stopped at {round(now - start, 1)} s: macOS reported "
                                       f"an audio output for the game's process")
                        print(f"error: {audio_guard} (D119)", file=sys.stderr)
                        break
                if first_poll is None and poll_seen.seen():
                    first_poll = round(now - start, 1)   # review M-4: pad time = this + harness
                if proc.poll() is not None:
                    returncode = proc.returncode
                    break
                sizes = _sizes(run)
                if sizes != last_sizes:
                    last_sizes, last_growth = sizes, now
                    if flip_at is None and any(
                            FLIP_KEY in parse_milestones(_read(m))["keys"]
                            for m in [run / "milestones.log"]
                            + sorted(run.glob("milestones.log.spawn*"))):
                        flip_at = now   # a flip by any image (D41) counts
                if dump_stopped is None:
                    dump_stopped = _dump_check(frames_dir, frame_bytes)
                    if dump_stopped:
                        _stop_dumps(frames_dir, dump_stopped)
                else:   # an image started since (D41) must stop too
                    for d in spawn_dirs(frames_dir):
                        if not (d / STOP_NAME).exists():
                            _stop_dumps(d, dump_stopped)
                if until == "flip" and flip_at is not None and now - flip_at >= FLIP_GRACE:
                    break
                # Final review I-5 (D121, amended): an owner session has no time limit. A stop
                # here is a SIGKILL, which could cut a save write; the owner ends the session
                # by closing the window.
                if now - start >= seconds and not owner_session:
                    timed_out = True
                    break
                if flip_at is None and now - last_growth >= idle:
                    hung = True
                    backtraces = _sample(proc.pid, run / "sample.txt")
                    break
        finally:
            if reached:
                _term_group(proc)   # D123: a clean stop, so the frame times are flushed
            _kill_group(proc, wants_trace_dump(child_env))
            if sampler:
                sampler.finish()
    elapsed = round(time.monotonic() - start, 1)
    ms = parse_milestones(_read(run / "milestones.log"))
    keys = ms["keys"]
    err = read_log(run / "stderr.log") + read_log(run / "stdout.log")
    frames_list, drawn, first_drawn = frames_report(run)
    frames = len(frames_list)
    if dump_stopped is None and frame_max >= 0 and frames >= frame_max:
        dump_stopped = "max"
    rep = {
        "outcome": classify(returncode, timed_out, hung, keys, frames, until, reached),
        "until": until,
        "until_presents": until_presents,
        "seconds": elapsed,
        "returncode": returncode,
        "last_keys": keys[-20:],
        "unresolved_nids": _unresolved(err, keys),
        "unimplemented_syscalls": sorted({int(n) for n in SYSCALL_RE.findall(err)}),
        "spu_interpreted": {k[len(INTERP_KEY):]: ms["counts"].get(k, "1")
                            for k in keys if k.startswith(INTERP_KEY)},
        "flipped": FLIP_KEY in keys,
        "frames": frames,
        "frames_list": frames_list,
        "drawn_frames": drawn,
        "first_drawn": first_drawn,
        "dump_stopped": dump_stopped,
        "play": str(play_dir),
        "play_reused": reused,
        "unchecked_build": unchecked,
        "host_pad": bool(host_pad),
        "sound": bool(sound),
        "audio_ab": audio_ab,
        "audio_driver": child_env.get("SDL_AUDIODRIVER", "default"),
        "audio_guard": audio_guard,
        # Checks where pmset could not be read (batch 21 review M-5); 0 when every check ran.
        "audio_guard_unavailable": audio_guard_unread,
        "audio_out": audio_out(err),
        "gcm_env": gcm_shell_env(child_env),
        "port_env": port_shell_env(child_env),
        "nv0039": nv0039_copies(err),
        "sema_giveups": sema_giveups(err),
        "surface_reads": surface_reads(err),
        "overlap_copies": overlap_copies(err),
        "mip_reads": mip_reads(err),
        "draw_drops": draw_drops(err),
        "table_full": table_full(err),
        "gpu_memory": gpu_memory(err),
        "backtraces": backtraces,
        "fps_samples": fps_samples,
        "first_pad_poll_s": first_poll,
        "fps": fps_report(fps_samples),
        "pid": proc.pid,
        "run": str(run),
    }
    # D123: frame times, hitches with causes, the perf ledger per window.
    recs = read_frame_times(run / FRAME_TIMES_NAME) if perf else []
    rep["perf_on"] = bool(perf)
    rep["windows"] = {n: [a, b] for n, (a, b) in windows.items()}
    rep["fps_windows"] = fps_windows(fps_samples, windows)
    rep["auto_samples"] = sampler.taken if sampler else []
    rep["auto_sample"] = bool(perf and auto_sample)
    rep["frame_times"] = frame_times_report(recs, windows, rep["auto_samples"]) if recs else None
    rep["hitches"] = (hitch_list(recs, perf_events(err), windows, rep["auto_samples"])
                      if recs else None)
    rep["perf"] = perf_window_sums(perf_lines(err), recs, windows) if recs else None
    # Task 1 review I-1 (ruling M53): which run mode, and SPURS jobs a frame per window.
    rep.update(run_mode(err))
    rep["spu_jobs_per_frame"] = spu_jobs_per_window(err, recs, windows) if recs else None
    # D124: the cache folder, its files before the run, and the prewarm's result.
    rep["shader_cache"] = ({"stamp": cache_env.get("PS3RECOMP_CACHE_STAMP"),
                            "dir": str(Path(cache_env["PS3RECOMP_PIPELINE_CACHE"]).parent),
                            "files_before": cache_files} if cache_env else None)
    rep["pipeline_cache"] = pipeline_cache_report(err)
    log_bytes = sum((run / n).stat().st_size for n in LOG_NAMES if (run / n).is_file())
    rep["log_bytes"] = log_bytes
    rep["log_bytes_per_s"] = round(log_bytes / elapsed) if elapsed else None
    rep["no_matching_build"] = sorted(set(NO_BUILD_RE.findall(err)))
    rep["stale_build"] = sorted(set(STALE_RE.findall(err)))
    # Builds whose generated code was edited after translation (batch 9 review M-3).
    # Keyed by the binaries that ran (batch 10 review M-3): the started one and any build
    # the port exec'd for the play folder's EMAIN.SELF or an exit-spawn; other edited
    # builds are listed apart, so a clean run is not marked for another image's edits.
    rep["generated_edited"], rep["generated_edited_other"] = edited_builds(
        tree, gt6, _read(run / "stdout.log"))
    rep["spawns"] = []
    for d in spawn_dirs(frames_dir):
        n = d.name[5:]
        sms = parse_milestones(_read(run / f"milestones.log.spawn{n}"))
        flist, sdrawn, sfirst = frames_report(run, d, run / f"{STATS_NAME}.spawn{n}")
        rep["spawns"].append({"image": int(n) + 1, "last_keys": sms["keys"][-20:],
                              "flipped": FLIP_KEY in sms["keys"], "frames": len(flist),
                              "frames_list": flist, "drawn_frames": sdrawn,
                              "first_drawn": sfirst})
    if png:     # before the last cap pass, so stage 1 can drop this run's own twins (I-3)
        rep["frames_png"] = to_png(run)
    # The game has stopped: this run's ACTIVE marker would keep the last pass off its own
    # twinned .ppm and count its reserve for a finished run (batch 11 review I-1).
    _clear_active(run)
    rep["runs_cap"] = _merge_caps(cap_before, enforce_runs_cap(
        tree, keep=set() if png else {run.name}, whole={run.name}))
    (run / "report.json").write_text(json.dumps(rep, indent=2) + "\n")
    (run / "summary.md").write_text(_summary(rep, tree))
    # D123: after the report, the big logs are gzipped (lossless; read_log reads either).
    rep["logs_gzipped"] = gzip_logs(run)
    if rep["logs_gzipped"]:
        (run / "report.json").write_text(json.dumps(rep, indent=2) + "\n")
    return rep


def _merge_caps(first, second):
    """The cap dict of a whole boot: before from the first call, the rest from the second."""
    return {"before": first["before"], "after": second["after"],
            "removed_ppm": first["removed_ppm"] + second["removed_ppm"],
            "converted_ppm": first["converted_ppm"] + second["converted_ppm"],
            "removed_runs": first["removed_runs"] + second["removed_runs"],
            "over_cap": second["over_cap"]}


def _new_run(runs):
    """A new <runs>/<UTC yyyymmdd-HHMMSS> folder (waits for the next second if taken)."""
    runs.mkdir(parents=True, exist_ok=True)
    while True:
        run = runs / datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H%M%S")
        try:
            run.mkdir()
            return run
        except FileExistsError:
            time.sleep(0.2)


def _mark_booted(prepare_json, run_name):
    """With run_name None, return the run an earlier boot recorded in prepare.json (or None);
    otherwise record run_name there as "booted" and append it to "boots". An unreadable prepare.json is left alone."""
    try:
        rec = json.loads(Path(prepare_json).read_text())
    except (OSError, ValueError):
        return None
    if not isinstance(rec, dict):
        return None
    if run_name is None:
        return rec.get("booted")
    # Task 1 review I-1: keep every boot in "boots" (append, never overwrite), so a run an
    # earlier boot named (the install run of a clone, say) stays protected (D78); an old
    # record with only "booted" is carried into the list.
    boots = rec.get("boots") if isinstance(rec.get("boots"), list) else []
    if rec.get("booted") and rec["booted"] not in boots:
        boots.append(rec["booted"])
    if run_name not in boots:
        boots.append(run_name)
    rec["boots"] = boots
    rec["booted"] = run_name
    tmp = Path(prepare_json).with_name(".prepare.json.tmp")
    tmp.write_text(json.dumps(rec, indent=1) + "\n")
    tmp.rename(prepare_json)
    return run_name


def _unresolved(err, keys):
    """Distinct unresolved import NIDs, first seen first, as 0x%08X."""
    found = UNRESOLVED_RE.findall(err) + [k[len(UNRESOLVED_KEY):] for k in keys
                                          if k.startswith(UNRESOLVED_KEY)]
    return list(dict.fromkeys(f"0x{int(n, 16):08X}" for n in found))


def running_games():
    """'<pid> <path>' of every process whose executable is a port build (`.../port/gt6`),
    from `ps` (final review M-2). Empty if ps cannot be run."""
    try:
        out = subprocess.run(["ps", "-axo", "pid=,comm="], capture_output=True, text=True,
                             timeout=10).stdout
    except (OSError, subprocess.SubprocessError):
        return []
    found = []
    for line in out.splitlines():
        pid, _, comm = line.strip().partition(" ")
        if comm.strip().endswith("/port/gt6") and pid.isdigit() and int(pid) != os.getpid():
            found.append(f"{pid} {comm.strip()}")
    return found


def auto_sample_wanted(args):
    """The CLI's auto-sample choice: off with --no-auto-sample, and always off in an owner
    session (--owner-session, scripts/play_owner.sh; D125), since a sample freezes the game."""
    return not (args.no_auto_sample or args.owner_session)


def owner_play_error(play, owner_session, host_pad, window):
    """Why a run may not start on the owner's save, or None. `play-owner` and
    `play-owner-backup-*` and `play-owner-replaced-*` are the owner's own (CLAUDE.md): only an owner session, which is
    never headless or unattended, may run the game in them."""
    if is_owner_play(play) and not owner_session:   # case-insensitive (APFS), D121
        return (f"{play} is the owner's save: only the owner's own session may run the game "
                "in it (scripts/play_owner.sh, which passes --owner-session); test on a "
                "clone (cp -c -R) instead")
    if owner_session and not (host_pad and window):
        return "--owner-session needs --host-pad and --window (never headless or unattended)"
    return None


def build_parser():
    """The command line of main() (also read by the tests)."""
    ap = argparse.ArgumentParser(description="Run gt6 unattended and report how far it got.")
    ap.add_argument("tree", help="the player's game folder ($GT6_TREE)")
    ap.add_argument("--gt6", help="binary (default: <tree>/port-build/port/gt6)")
    ap.add_argument("--seconds", type=int, default=None,
                    help="stop after this many seconds (default 300; 3600 with --until presents)")
    ap.add_argument("--idle", type=int, default=60)
    ap.add_argument("--window", action="store_true", help="show the game window")
    ap.add_argument("--until", choices=UNTIL, default="flip",
                    help="flip: stop 5 s after the first flip (default); time: run to --seconds; "
                         "presents: stop cleanly at present --presents (D123)")
    ap.add_argument("--presents", type=int, metavar="N",
                    help="with --until presents: the present to stop at (default: the "
                         "recipe's stop_after_presents)")
    ap.add_argument("--recipe", metavar="PATH",
                    help="a run script as data (scripts/recipes/*.json, D123): its presses, "
                         "holds, sticks, pad clock, measured windows and clone source; "
                         "command-line flags add to it")
    ap.add_argument("--clone", action="store_true",
                    help="run on a fresh APFS clone (cp -c -R) of the recipe's clone_from (or "
                         "--clone-from), named play-m5-<stamp>, deleted after the run (D123); "
                         "never of the owner's folders (ruling M48)")
    ap.add_argument("--clone-from", metavar="play-SUFFIX",
                    help="the folder --clone copies (default: the recipe's clone_from)")
    ap.add_argument("--keep-clone", action="store_true", help="keep the --clone folder")
    ap.add_argument("--no-auto-sample", action="store_true",
                    help="no `sample` of the game at a pause in a measured window (D123): "
                         "sample suspends the game and lengthens the pause it measures "
                         "(Task 1 review I-2); use for before/after comparisons")
    ap.add_argument("--no-shader-cache", action="store_true",
                    help="run without the persistent shader and pipeline caches in "
                         "$GT6_TREE/shader-cache/<stamp> (D124; on by default)")
    ap.add_argument("--no-perf", action="store_true",
                    help="no frame-time records and no [perf] ledger or events (patch 0086; on "
                         "by default, D123): the overhead A/B")
    ap.add_argument("--frame-every", type=int, default=60, metavar="N",
                    help="dump presented frame 1 and every N-th after it (default 60)")
    ap.add_argument("--frame-max", type=int, default=300, metavar="N",
                    help="dump at most N frames (default 300)")
    ap.add_argument("--png", action="store_true",
                    help="convert the dumped frames to frames_png/*.png (sips) for viewing")
    ap.add_argument("--prune", action="store_true",
                    help=f"after the run, delete all but the newest {PRUNE_KEEP} runs")
    ap.add_argument("--play", default="play", metavar="play-SUFFIX",
                    help="run on <tree>/play-SUFFIX (from prepare_play.py --name) instead of "
                         "<tree>/play (D49)")
    ap.add_argument("--host-pad", action="store_true",
                    help="let a controller paired with this Mac reach the game (default: ignored, D65)")
    ap.add_argument("--owner-session", action="store_true",
                    help="only for the owner's own session via scripts/play_owner.sh (no time "
                         "limit: it ends when the window is closed; D121): allows "
                         "--play play-owner / play-owner-backup-* / play-owner-replaced-*, "
                         "which are refused "
                         "otherwise; needs --host-pad and --window; never auto-samples (D125)")
    ap.add_argument("--sound", action="store_true",
                    help="play the game's sound on this Mac's default output (default: silent; "
                         "the game's audio still runs at the console's rate, D118)")
    ap.add_argument("--audio-ab", choices=sorted(AUDIO_AB),
                    help="silent A/B of the host audio output (no sound either way): sdl-dummy "
                         "runs cellAudio's device path on SDL's dummy driver instead of the "
                         "null output (D119); not with --sound")
    ap.add_argument("--osk-text", action="append", default=[], metavar="TEXT",
                    help="answer the game's next on-screen keyboard with TEXT (repeatable, one "
                         "per keyboard in order; ASCII, no commas; D75). Without it each "
                         "keyboard is confirmed with its initial text")
    ap.add_argument("--press", action="append", default=[], metavar="[IMAGE@]SECONDS:BUTTON",
                    help="press a pad button SECONDS after image IMAGE (default 1; 2 is the "
                         "first exit-spawned one) first polls the pad (repeatable), "
                         "e.g. 480:cross or 2@30:cross")
    ap.add_argument("--hold", action="append", default=[],
                    metavar="[IMAGE@]START+DURATION:BUTTON[@PRESSURE]",
                    help="hold a pad button from START for DURATION seconds (repeatable; D79), "
                         "with pressure 0-255 on a pressure button, e.g. 300+20:cross or "
                         "300+20:r2@128")
    ap.add_argument("--stick", action="append", default=[],
                    metavar="[IMAGE@]START+DURATION:LX,LY,RX,RY",
                    help="hold the sticks at LX,LY,RX,RY (0-255, 128 centred) from START for "
                         "DURATION seconds (repeatable; D79); otherwise they read 128")
    ap.add_argument("--pad-clock", choices=PAD_CLOCKS, default=None,
                    help="what --press/--hold/--stick times count: seconds since the image's "
                         "first pad poll (default) or guest flips (D79)")
    return ap


def main(argv=None):
    ap = build_parser()
    args = ap.parse_args(argv)
    try:
        recipe = load_recipe(args.recipe) if args.recipe else None
    except ValueError as e:
        ap.error(str(e))
    if args.until == "presents":
        if args.presents is None and recipe:
            args.presents = recipe.get("stop_after_presents")
        if not args.presents or args.presents < 1:
            ap.error("--until presents needs --presents N (or a recipe's stop_after_presents)")
    if args.seconds is None:
        args.seconds = 3600 if args.until == "presents" else 300
    clone_from = None
    if args.clone:
        if args.play != "play":
            ap.error("--clone runs on its own clone; leave out --play")
        clone_from = args.clone_from or (recipe or {}).get("clone_from")
        if not clone_from:
            ap.error("--clone needs --clone-from or a recipe's clone_from")
        err = clone_source_error(clone_from)
        if err:
            ap.error(err)
    err = owner_play_error(args.play, args.owner_session, args.host_pad, args.window)
    if err:
        ap.error(err)
    if args.sound and args.audio_ab:
        ap.error("--audio-ab is a silent A/B; it cannot be combined with --sound")
    if args.frame_every < 1 or args.frame_max < 0:
        ap.error("--frame-every must be at least 1 and --frame-max at least 0")
    try:
        presses = [parse_press(p) for p in args.press]
        holds = [parse_hold(h) for h in args.hold]
        sticks = [parse_stick(t) for t in args.stick]
        presses, holds, sticks, pad_clock = merge_recipe(
            recipe, presses, holds, sticks,
            args.pad_clock)
    except ValueError as e:
        ap.error(str(e))
    args.pad_clock = pad_clock
    try:
        env = dict(press_env(presses, holds, sticks), PAD_CLOCK=args.pad_clock)
    except ValueError as e:
        ap.error(str(e))
    try:
        osk = osk_env(args.osk_text)
    except ValueError as e:
        ap.error(str(e))
    if osk:
        env = dict(env or {}, **osk)
    tree = Path(args.tree).expanduser()
    gt6 = Path(args.gt6) if args.gt6 else tree / GT6_REL
    play, clone = args.play, None
    if clone_from:
        if running_games():   # refuse before cloning, not after
            raise SystemExit("error: a game is already running; close it first (one game at "
                             "a time). Found:\n  " + "\n  ".join(running_games()))
        clone = make_clone(tree.resolve(), clone_from, CLONE_PREFIX
                           + datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%d-%H%M%S"))
        play = clone.name
    try:
        rep = boot(gt6, tree, args.seconds, args.idle, headless=not args.window,
                   until=args.until, frame_every=args.frame_every, frame_max=args.frame_max,
                   env=env, play=play, host_pad=args.host_pad, png=args.png, sound=args.sound,
                   audio_ab=args.audio_ab, owner_session=args.owner_session,
                   until_presents=args.presents if args.until == "presents" else None,
                   perf=not args.no_perf, windows=recipe_windows(recipe),
                   auto_sample=auto_sample_wanted(args),
                   shader_cache=not args.no_shader_cache)
    finally:
        if clone and not args.keep_clone:
            remove_clone(clone)
    run = Path(rep["run"])
    if recipe or clone:
        rep["recipe"] = args.recipe
        rep["clone"] = {"from": clone_from, "name": clone.name if clone else None,
                        "kept": bool(clone and args.keep_clone)}
        (run / "report.json").write_text(json.dumps(rep, indent=2) + "\n")
        with open(run / "summary.md", "a") as f:
            if recipe:
                f.write(f"- Recipe: {args.recipe}\n")
            if clone:
                f.write(f"- Played on a fresh clone of {clone_from} ({clone.name}, "
                        + ("kept" if args.keep_clone else "deleted after the run") + ")\n")
    if presses:
        rep["presses"] = [{"image": i, "seconds": t, "button": b}
                          for t, b, i in sorted(presses, key=lambda p: (p[2], p[0]))]
        (run / "report.json").write_text(json.dumps(rep, indent=2) + "\n")
        with open(run / "summary.md", "a") as f:
            f.write("- Pad presses (seconds after that image's first pad poll): "
                    + ", ".join(f"image {i} {t:g} s {b}"
                                for t, b, i in sorted(presses, key=lambda p: (p[2], p[0])))
                    + "\n")
    rep["pad_clock"] = args.pad_clock
    rep["holds"] = [{"image": i, "start": t, "duration": d, "button": b, "pressure": p}
                    for t, d, b, p, i in sorted(holds, key=lambda h: (h[4], h[0]))]
    rep["sticks"] = [{"image": i, "start": t, "duration": d, "axes": list(a)}
                     for t, d, a, i in sorted(sticks, key=lambda h: (h[3], h[0]))]
    (run / "report.json").write_text(json.dumps(rep, indent=2) + "\n")
    with open(run / "summary.md", "a") as f:
        f.write(f"- Pad clock: {args.pad_clock}\n")
        if holds:
            f.write("- Pad holds (start+duration after that image's first pad poll): "
                    + ", ".join(f"image {h['image']} {h['start']:g}+{h['duration']:g} "
                                f"{h['button']}" + ("" if h["pressure"] is None
                                                    else f" at pressure {h['pressure']}")
                                for h in rep["holds"]) + "\n")
        if sticks:
            f.write("- Stick segments (start+duration: lx,ly,rx,ry): "
                    + ", ".join(f"image {t['image']} {t['start']:g}+{t['duration']:g}: "
                                + ",".join(str(x) for x in t["axes"]) for t in rep["sticks"])
                    + "\n")
    if args.osk_text:
        rep["osk_text"] = list(args.osk_text)
        (run / "report.json").write_text(json.dumps(rep, indent=2) + "\n")
        with open(run / "summary.md", "a") as f:
            f.write("- On-screen keyboard answers, in order: "
                    + ", ".join(f'"{t}"' for t in args.osk_text) + "\n")
    if args.png:     # converted inside boot(), before its last cap pass (I-3)
        with open(run / "summary.md", "a") as f:
            f.write(f"- PNG copies of the frames: {rep['frames_png']} in {run / 'frames_png'}\n")
    print((run / "summary.md").read_text(), end="")
    if args.prune:   # D78 stage 1 first: every .ppm with a PNG twin, then old runs
        n = strip_ppm_twins(tree.resolve() / "runs")
        if n:
            print(f"pruned {n} .ppm frame(s) that have a PNG copy")
        for p in prune_runs(tree.resolve() / "runs", skip=protected_runs(tree.resolve())):
            print(f"pruned {p}")
    ok = rep["outcome"] in ("first_frame", "presents") or (
        args.until == "time" and rep["outcome"] == "timeout" and rep["flipped"]
        and rep["frames"] >= 1) or (
        # Final review M-9: the owner closing the window is how an owner session ends.
        args.owner_session and rep["outcome"] == "exited" and rep["returncode"] == 0
        and rep["flipped"])
    return 0 if ok and not rep.get("audio_guard") else 1


if __name__ == "__main__":
    sys.exit(main())
