#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Dump a running port's guest memory and survey GT6's texture sets in it (dev-only, D97).

Usage:
    .venv/bin/python scripts/guest_memory.py dump --allow-debugger <pid> <out-dir>
    .venv/bin/python scripts/guest_memory.py txs3 <out-dir>
    .venv/bin/python scripts/guest_memory.py find <out-dir> <hex>[,<hex>...]

`dump` is refused unless --allow-debugger is given: no debugger attach to the game (ruling
M41, 2026-11-07; final review M-5). An attach can raise a macOS Developer Tools prompt on the
owner's screen and once hung for about 10 minutes; use `sample <pid>` for stacks instead, and
take a dump only with the owner's say-so while they are away from the Mac.

`dump` attaches lldb to the game (a process this user started), copies the guest windows
0x00000000-0x0FFFFFFF, 0x20000000-0x3FFFFFFF, 0x40000000-0x4FFFFFFF (GT6's paged heap,
where its script objects live; batch 17), 0x80000000-0xAFFFFFFF and 0xC0000000-0xDFFFFFFF
into sparse files w_<base>.bin (all-zero 64 KB blocks are not written), and detaches.
lldb reads the host's memory without faulting, so pages the pager has not mapped are not
brought in: a 1 MB read that fails is retried in 64 KB blocks, and the blocks that still
cannot be read are listed in unread.json (64 KB granularity). An lldb detach ends the game (README, D80): use it at the end of
a run. The dump is the game's memory, so it refuses an output inside any git work tree
(D26); delete it when done.

`txs3` lists GT6's texture-set headers ("tXS3": self pointer, count, record table, RSX
local base) whose base is in RSX local memory, with each set's extent (the end of its
last texture) and how many of its textures hold only zeros (records of 0x20 bytes: EA,
size, format, width/height, ..., offset at +0x1C). `find` prints where a big-endian word
occurs, 4-aligned.
"""
import argparse
import json
import mmap
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

WINDOWS = ((0x00000000, 0x10000000), (0x20000000, 0x40000000), (0x40000000, 0x50000000),
           (0x80000000, 0xB0000000), (0xC0000000, 0xE0000000))
BLOCK = 1 << 16

LLDB_SCRIPT = r'''
import lldb, os, json
def gdump(debugger, command, result, internal_dict):
    # Arguments come from a JSON file beside this script (batch 10 review M-2): an output
    # path with spaces ("Gran Turismo 6") cannot be split apart by lldb's command parser.
    cfg = json.load(open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "gdump.json")))
    out, wins = cfg["out"], cfg["windows"]
    t = debugger.GetSelectedTarget(); p = t.GetProcess(); err = lldb.SBError()
    a = t.FindSymbols("vm_base").GetContextAtIndex(0).GetSymbol().GetStartAddress()
    base = p.ReadPointerFromMemory(a.GetLoadAddress(t), err)
    if not err.Success() or not base:
        print("gdump-error no vm_base:", err.GetCString()); return
    print("vm_base", hex(base)); total = 0; zero = bytes(%d); failed = []
    for lo, hi in wins:
        with open(os.path.join(out, "w_%%08x.bin" %% lo), "wb") as f:
            g = lo
            while g < hi:
                data = p.ReadMemory(base + g, 1 << 20, err)
                if err.Success():
                    for o in range(0, len(data), len(zero)):
                        c = data[o:o + len(zero)]
                        if c != zero:
                            f.seek(g - lo + o); f.write(c); total += len(c)
                else:
                    # A partly mapped chunk (the paged heap): retry block by block.
                    for b in range(g, g + (1 << 20), len(zero)):
                        c = p.ReadMemory(base + b, len(zero), err)
                        if err.Success():
                            if c != zero:
                                f.seek(b - lo); f.write(c); total += len(c)
                        else:
                            failed.append(b)
                g += 1 << 20
            f.truncate(hi - lo)
    with open(os.path.join(out, "unread.json"), "w") as f:
        json.dump(failed, f)
    print("dumped non-zero bytes", total, "unread 64 KB blocks", len(failed))
''' % BLOCK


def in_git_work_tree(path):
    p = Path(path).resolve()
    for d in [p, *p.parents]:
        if (d / ".git").exists():
            return True
    return False


def _is_port(pid):
    """True when pid is a running gt6 port process (batch 10 review M-2)."""
    r = subprocess.run(["ps", "-p", str(pid), "-o", "comm="], capture_output=True, text=True)
    return r.returncode == 0 and Path(r.stdout.strip()).name == "gt6"


def dump(pid, out):
    out = Path(out)
    if in_git_work_tree(out.parent if not out.exists() else out):
        raise SystemExit(f"error: {out} is inside a git work tree; a guest dump is game data")
    if not _is_port(pid):
        raise SystemExit(f"error: process {pid} is not a running gt6 port")
    out.mkdir(parents=True, exist_ok=True)
    script = out / "gdump_lldb.py"
    script.write_text(LLDB_SCRIPT)
    cfg = out / "gdump.json"
    cfg.write_text(json.dumps({"out": str(out), "windows": [list(w) for w in WINDOWS]}))
    lldb = shutil.which("lldb") or "lldb"
    try:
        r = subprocess.run([lldb, "-b", "-p", str(pid), "-o", f'command script import "{script}"',
                            "-o", "command script add -f gdump_lldb.gdump gdump",
                            "-o", "gdump", "-o", "process detach"],
                           capture_output=True, text=True)
    except OSError as e:            # lldb missing or not runnable (batch 11 review M-7)
        print(f"error: could not run lldb: {e}", file=sys.stderr)
        return 1
    finally:
        script.unlink(missing_ok=True)
        cfg.unlink(missing_ok=True)
    lines = [l for l in r.stdout.splitlines()
             if "vm_base" in l or "dumped" in l or "gdump-error" in l]
    print("\n".join(lines))
    if not any("dumped" in l for l in lines):
        print(r.stderr.strip() or r.stdout[-2000:], file=sys.stderr)
        return r.returncode or 1
    return 0


class Guest:
    """Read guest memory from a dump folder's w_<base>.bin files."""

    def __init__(self, folder):
        self.wins = []
        try:
            self.unread = set(json.loads((Path(folder) / "unread.json").read_text()))
        except (OSError, ValueError):
            self.unread = set()
        for f in sorted(Path(folder).glob("w_*.bin")):
            fh = open(f, "rb")
            m = mmap.mmap(fh.fileno(), 0, access=mmap.ACCESS_READ) if f.stat().st_size else b""
            self.wins.append((int(f.stem[2:], 16), m))

    def unread_in(self, ea, n):
        """True when [ea, ea+n) touches a 64 KB block lldb could not read (it reads as zeros)."""
        return any(c in self.unread for c in range(ea & ~(BLOCK - 1), ea + n, BLOCK))

    def read(self, ea, n):
        for base, m in self.wins:
            if base <= ea and ea + n <= base + len(m):
                return m[ea - base:ea - base + n]
        return None


def txs3_sets(g):
    """[(header EA, count, base, extent, zero textures, textures in RSX local, textures on
    chunks the dump could not read)]."""
    sets = []
    for base, m in g.wins:
        if base >= 0xC0000000:
            continue
        i = m.find(b"tXS3")
        while i >= 0:
            a = base + i
            h = m[i:i + 0x24]
            if len(h) == 0x24:
                selfp, _, _, cnt, _, recs, vbase = struct.unpack(">7I", h[8:36])
                if selfp == a and 0 < cnt < 4096 and vbase >> 28 == 0xC:
                    zero = local = unread = 0
                    end = vbase
                    for k in range(cnt):
                        r = g.read(recs + k * 0x20, 0x20)
                        if not r:
                            break
                        ea, size = struct.unpack(">II", r[:8])
                        if ea >> 28 != 0xC or not size:
                            continue
                        local += 1
                        if g.unread_in(ea, size):
                            unread += 1         # not a zero texture: not read at all
                            end = max(end, ea + size)
                            continue
                        data = g.read(ea, size)
                        if data is not None and not any(data):
                            zero += 1
                        end = max(end, ea + size)
                    sets.append((a, cnt, vbase, end - vbase, zero, local, unread))
            i = m.find(b"tXS3", i + 1)
    return sets


def find_words(g, values):
    hits = []
    for base, m in g.wins:
        for v in values:
            pat = struct.pack(">I", v)
            i = m.find(pat)
            while i >= 0:
                if i % 4 == 0:
                    hits.append((v, base + i))
                i = m.find(pat, i + 1)
    return sorted(hits)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    d = sub.add_parser("dump"); d.add_argument("pid", type=int); d.add_argument("out")
    d.add_argument("--allow-debugger", action="store_true",
                   help="attach lldb anyway (refused by default: ruling M41)")
    t = sub.add_parser("txs3"); t.add_argument("dir")
    f = sub.add_parser("find"); f.add_argument("dir"); f.add_argument("values")
    a = ap.parse_args(argv)
    if a.cmd == "dump":
        if not a.allow_debugger:
            print("error: dump attaches a debugger to the game, which is refused by default "
                  "(ruling M41: it can raise a Developer Tools prompt on the owner's screen); "
                  "use `sample <pid>` for stacks, or pass --allow-debugger only with the "
                  "owner's say-so while they are away", file=sys.stderr)
            return 2
        return dump(a.pid, a.out)
    g = Guest(a.dir)
    if a.cmd == "txs3":
        for h, cnt, vbase, extent, zero, local, unread in txs3_sets(g):
            print(f"tXS3 {h:08x} textures {cnt} base {vbase:08x} extent {extent:x} "
                  f"zero {zero}/{local} in RSX local"
                  + (f", {unread} on chunks the dump could not read" if unread else ""))
    else:
        for v, ea in find_words(g, [int(x, 16) for x in a.values.split(",")]):
            print(f"{v:08x} at {ea:08x}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
