#!/usr/bin/env python3
"""The cellMusic*2 calls of cellMusicUtility (libs/misc/cellMusic.c).

Titles import the music player's second API (cellMusicInitialize2 0xBE50B11E,
cellMusicSetVolume2 0x4014C246, and six more). The library had no source file,
so every one took the unresolved path and faked CELL_OK, and the title's
callback never heard back. Checks that the names hash to the imported NIDs,
then builds libs/misc/tests/test_music2.c, which includes cellMusic.c, and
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
NIDS = (('cellMusicInitialize2', 0xBE50B11E), ('cellMusicSetVolume2', 0x4014C246),
        ('cellMusicFinalize2', 0x7BE4DC31), ('cellMusicGetPlaybackStatus2', 0x648B7611),
        ('cellMusicGetSelectionContext2', 0x8793EF97), ('cellMusicSelectContents2', 0xAD04CDDD),
        ('cellMusicSetPlaybackCommand2', 0x98947A6E), ('cellMusicSetSelectionContext2', 0x2BDC5D6B))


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
        exe = Path(tmp) / 'test_music2'
        r = subprocess.run([cc, '-std=gnu17', '-O1', '-w', '-I' + str(ROOT / 'include'),
                            str(ROOT / 'libs/misc/tests/test_music2.c'), '-o', str(exe)],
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
