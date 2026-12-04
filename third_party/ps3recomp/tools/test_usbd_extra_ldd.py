#!/usr/bin/env python3
"""The extra LDD calls of cellUsbd (libs/hardware/cellUsbd.c).

Titles import cellUsbdRegisterExtraLdd (0x7FE92C54), cellUsbdRegisterExtraLdd2
(0xBD554BCB) and cellUsbdSetThreadPriority2 (0x5C832BD7). None had a handler,
so each took the unresolved path and faked CELL_OK. Checks that the names hash
to those NIDs (the HLE table registers by the hash of the name), then builds
libs/hardware/tests/test_usbd_extra_ldd.c, which includes cellUsbd.c, and
runs it.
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
NIDS = (('cellUsbdRegisterExtraLdd', 0x7FE92C54), ('cellUsbdRegisterExtraLdd2', 0xBD554BCB),
        ('cellUsbdSetThreadPriority2', 0x5C832BD7), ('cellUsbdUnregisterExtraLdd', 0x90460081))


def nid(name):
    return struct.unpack('<I', hashlib.sha1(name.encode() + SUFFIX).digest()[:4])[0]


def main():
    fails = 0
    for name, want in NIDS:
        got = nid(name)
        fails += got != want
        print(f"[{'PASS' if got == want else 'FAIL'}] {name} hashes to 0x{got:08X} (imported as 0x{want:08X})")
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    if not cc:
        print('SKIP: no C compiler')
        return 1 if fails else 0
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test_usbd_extra_ldd'
        r = subprocess.run([cc, '-std=gnu17', '-O1', '-w', '-I' + str(ROOT / 'include'),
                            str(ROOT / 'libs/hardware/tests/test_usbd_extra_ldd.c'), '-o', str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            print('FAIL: fixture did not build')
            return 1
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        sys.stdout.write(r.stdout + r.stderr)
        return 1 if (fails or r.returncode) else 0


if __name__ == '__main__':
    sys.exit(main())
