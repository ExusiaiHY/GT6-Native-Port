#!/usr/bin/env python3
"""The sys_net offline model's bind, getsockname and inet_pton
(runtime/ppu/ppu_net_offline.h). Checks the two NIDs are the hashes of their
names, then builds runtime/ppu/tests/test_net_offline.cpp and runs it.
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
    for name, want in (("getsockname", 0x13EFE7F5), ("inet_pton", 0x8AF3825E), ("bind", 0xB0A59804)):
        ok = nid(name) == want
        fails += not ok
        print(f"[{'PASS' if ok else 'FAIL'}] {name} hashes to 0x{nid(name):08X} (imported as 0x{want:08X})")
    cxx = os.environ.get('CXX') or shutil.which('c++') or shutil.which('clang++')
    if not cxx:
        print('SKIP: no C++ compiler')
        return 1 if fails else 0
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test_net_offline'
        r = subprocess.run([cxx, '-std=gnu++17', '-O1', '-w', '-I' + str(ROOT / 'include'),
                            '-I' + str(ROOT / 'runtime'), '-I' + str(ROOT / 'runtime/ppu'),
                            str(ROOT / 'runtime/ppu/tests/test_net_offline.cpp'), '-o', str(exe)],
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
