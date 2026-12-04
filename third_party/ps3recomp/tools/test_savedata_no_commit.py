#!/usr/bin/env python3
"""cellSaveData's file operations commit no guest pages.

The funcFile path committed the whole fileBufSize before a READ or WRITE so
that fread/fwrite could hand guest pages to the kernel. Inside an area with
lv2 page-fault notification that made pages accessible behind the title's
pager, which never filled them (Gran Turismo 6 then read its car database as
zeros after a load). Now the bytes go through a host buffer with ordinary
copies. libs/system/tests/test_savedata_no_commit.c checks that a READ and a
WRITE touch only the pages of the bytes they move, and that
dispatch_func_file touches none.

It needs a host C compiler (under CI=1 a missing one fails instead of
skipping) and a POSIX host (mmap, sigaction).

Usage:
    python3 tools/test_savedata_no_commit.py
"""

import os
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
SOURCE = os.path.join(ROOT, "libs", "system", "tests", "test_savedata_no_commit.c")


def _cc():
    return (shutil.which(os.environ.get("CC", "cc")) or shutil.which("clang")
            or shutil.which("gcc"))


def main():
    if os.name == "nt":
        print("SKIP: the fixture is POSIX; run on macOS/Linux")
        return 0
    cc = _cc()
    if cc is None:
        if os.environ.get("CI"):
            print("FAIL: no C compiler found")
            return 1
        print("skip test_savedata_no_commit.c: no C compiler")
        return 0
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "test_savedata_no_commit")
        r = subprocess.run([cc, "-std=gnu17", "-w", "-I" + os.path.join(ROOT, "include"),
                            "-o", exe, SOURCE], capture_output=True, text=True)
        if r.returncode != 0:
            print("FAIL: fixture did not build")
            print((r.stdout + r.stderr)[-4000:])
            return 1
        saves = os.path.join(td, "saves")
        os.mkdir(saves)
        r = subprocess.run([exe, saves], capture_output=True, text=True, timeout=60)
        print("\n".join(l for l in r.stdout.splitlines() if not l.startswith("[cellSaveData]")))
        return r.returncode


if __name__ == "__main__":
    sys.exit(main())
