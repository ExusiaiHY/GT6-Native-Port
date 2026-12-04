#!/usr/bin/env python3
"""sceNpTrophySetSoundLevel (libs/network/sceNpTrophy.c).

Titles import it as 0x27DEDA93. It had no handler, so it took the unresolved
path and faked CELL_OK whatever its arguments. Checks that the name hashes to
that NID, then builds libs/network/tests/test_trophy_sound_level.c, which
includes sceNpTrophy.c, and runs it.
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
NIDS = (('sceNpTrophySetSoundLevel', 0x27DEDA93),)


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
        exe = Path(tmp) / 'test_trophy_sound_level'
        r = subprocess.run([cc, '-std=gnu17', '-O1', '-w', '-Wl,-dead_strip' if sys.platform == 'darwin' else '-Wl,--gc-sections', '-ffunction-sections', '-fdata-sections', '-I' + str(ROOT / 'include'),
                            str(ROOT / 'libs/network/tests/test_trophy_sound_level.c'), '-o', str(exe)],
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
