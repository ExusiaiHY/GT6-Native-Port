#!/usr/bin/env python3
"""cellKbRead and cellKbGetConfiguration (libs/input/cellKb.c).

Titles import the keyboard read as cellKbRead (0xFF0A21B7) and the layout
query as cellKbGetConfiguration (0x1F71ECBE). Neither was registered: the
read existed only as "cellKbGetData", whose NID nothing imports, so both
faked CELL_OK without writing their structs, and Gran Turismo 6 walked an
uninitialised keycode count off the top of its thread stack.

Checks that both names hash to those NIDs (the HLE table registers by the
hash of the function name), then builds libs/input/tests/test_kb_read.c,
which includes cellKb.c, and runs it.
"""
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SUFFIX = b"\x67\x59\x65\x99\x04\x25\x04\x90\x56\x64\x27\x49\x94\x89\x74\x1A"


def nid(name):
    return struct.unpack('<I', hashlib.sha1(name.encode() + SUFFIX).digest()[:4])[0]


def main():
    fails = 0
    for name, want in (('cellKbRead', 0xFF0A21B7), ('cellKbGetConfiguration', 0x1F71ECBE)):
        got = nid(name)
        ok = got == want
        fails += not ok
        print(f"[{'PASS' if ok else 'FAIL'}] {name} hashes to 0x{got:08X} (imported as 0x{want:08X})")
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    if not cc:
        print('SKIP: no C compiler')
        return 1 if fails else 0
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test_kb_read'
        r = subprocess.run([cc, '-std=gnu17', '-O1', '-w', '-I' + str(ROOT / 'include'),
                            str(ROOT / 'libs/input/tests/test_kb_read.c'), '-o', str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            print('FAIL: fixture did not build')
            return 1
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        sys.stdout.write(r.stdout)
        return 1 if (fails or r.returncode) else 0


if __name__ == '__main__':
    sys.exit(main())
