#!/usr/bin/env python3
"""The sys_mempool_* calls and sys_prx_get_module_list (libs/system/sysPrxForUser.c).

Titles import sys_mempool_create (0xCA9A60BF) and sys_prx_get_module_list
(0xA5D06BF0), among others. None had a handler, so each took the unresolved
path and faked CELL_OK with nothing written. Checks that the names hash to the
imported NIDs (the HLE table registers by the hash of the name), then builds
libs/system/tests/test_mempool_module_list.c, which includes sysPrxForUser.c,
and runs it.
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
NIDS = (('sys_mempool_create', 0xCA9A60BF), ('sys_mempool_destroy', 0x9D3C0F81),
        ('sys_mempool_free_block', 0x608212FC), ('sys_mempool_try_allocate_block', 0x05C65656),
        ('sys_prx_get_module_list', 0xA5D06BF0))


def nid(name):
    return struct.unpack('<I', hashlib.sha1(name.encode() + SUFFIX).digest()[:4])[0]


def main():
    if os.name == 'nt':
        print('SKIP: the fixture uses pthreads; run on macOS/Linux')
        return 0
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
        exe = Path(tmp) / 'test_mempool_module_list'
        r = subprocess.run([cc, '-std=gnu17', '-O1', '-w', '-pthread', '-I' + str(ROOT / 'include'),
                            str(ROOT / 'libs/system/tests/test_mempool_module_list.c'), '-o', str(exe)],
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
