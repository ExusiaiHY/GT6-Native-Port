#!/usr/bin/env python3
"""sys_event_queue_destroy through the real runtime/syscalls/sys_event.c.

lv2's destroy takes a mode: 0 refuses (EBUSY) while a thread is blocked in the
queue, SYS_EVENT_QUEUE_DESTROY_FORCE (1) wakes every blocked receiver with
CELL_ECANCELED, anything else is EINVAL. The runtime ignored the mode, woke
nobody and destroyed the lock under the waiters, so a thread joined at
shutdown never left its receive. Builds tests/test_event_queue_destroy.c (which
includes sys_event.c) and runs it.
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
    with tempfile.TemporaryDirectory(prefix='event-queue-destroy-') as tmp:
        exe = Path(tmp) / 'test_event_queue_destroy'
        link = ['-Wl,-undefined,dynamic_lookup'] if platform.system() == 'Darwin' else ['-Wl,--unresolved-symbols=ignore-all']
        r = subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-w', '-pthread',
                            '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'runtime'),
                            str(ROOT / 'tests/test_event_queue_destroy.c'), *link, '-o', str(exe)],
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
