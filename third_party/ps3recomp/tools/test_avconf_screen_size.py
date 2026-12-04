#!/usr/bin/env python3
"""cellVideoOutGetScreenSize (libs/misc/cellAvconfExt.c).

Titles import it as 0xFAA275A4 (cellSysutilAvconfExt). It had no handler, so it
took the unresolved path and faked CELL_OK with the size unwritten. Checks that
the name hashes to that NID (the HLE table registers by the hash of the name),
then builds libs/misc/tests/test_avconf_screen_size.c, which includes
cellAvconfExt.c, and runs it.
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
    got = nid('cellVideoOutGetScreenSize')
    fails = got != 0xFAA275A4
    print(f"[{'FAIL' if fails else 'PASS'}] cellVideoOutGetScreenSize hashes to 0x{got:08X} "
          "(imported as 0xFAA275A4)")
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    if not cc:
        print('SKIP: no C compiler')
        return 1 if fails else 0
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test_avconf_screen_size'
        r = subprocess.run([cc, '-std=gnu17', '-O1', '-w', '-I' + str(ROOT / 'include'),
                            str(ROOT / 'libs/misc/tests/test_avconf_screen_size.c'), '-o', str(exe)],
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
