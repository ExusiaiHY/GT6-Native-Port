#!/usr/bin/env python3
"""lv2 page-fault notification (327, 57) and memory objects through the real
runtime/syscalls/sys_mmapper_pf.c, with sys_memory.c and sys_event.c.

A title can ask lv2 to tell it, by an event on a queue, when one of its
threads touches an unmapped page of a reserved area; its pager maps memory
there and resumes the thread. The flat VM backed every page, so the pager was
never told and the title read zeros. Builds tests/test_mmapper_page_fault.c
with the three files and runs it.
"""
import os
import platform
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main():
    if os.name == 'nt':
        print('SKIP: the fixture is POSIX; run on macOS/Linux')
        return 0
    with tempfile.TemporaryDirectory(prefix='mmapper-page-fault-') as tmp:
        exe = Path(tmp) / 'test_mmapper_page_fault'
        link = ['-Wl,-undefined,dynamic_lookup'] if platform.system() == 'Darwin' else ['-Wl,--unresolved-symbols=ignore-all']
        r = subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-w', '-pthread', '-DPS3_PF_TEST',
                            '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'runtime'),
                            str(ROOT / 'tests/test_mmapper_page_fault.c'),
                            *(str(ROOT / 'runtime/syscalls' / f) for f in ('sys_event.c', 'sys_memory.c', 'sys_mmapper_pf.c')),
                            *link, '-o', str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            print('FAIL: fixture did not build')
            return 1
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        sys.stdout.write(r.stdout + r.stderr)
        return r.returncode


if __name__ == '__main__':
    sys.exit(main())
