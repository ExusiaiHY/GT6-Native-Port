#!/usr/bin/env python3
"""The last-N-lines trace ring (libs/spurs/trace_ring.c) behind cellFiber's PS3_FIBER_TRACE=<n>.

Builds libs/spurs/tests/test_trace_ring.c with trace_ring.c and runs each case in its own
process: the ring keeps the last n lines in order, a SIGUSR1 dump is complete (also while
another thread adds lines), and a normal exit dumps the ring.
"""
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
CASES = ('lines_for', 'keeps_last_n', 'fewer_than_n', 'signal_dump_complete', 'signal_under_load')
EXIT_DUMP = ['[t] trace begin: last 4 of 10 events', '[t] #7 event 7', '[t] #8 event 8',
             '[t] #9 event 9', '[t] #10 event 10', '[t] trace end: 4 events']


def main():
    if os.name == 'nt':
        print('SKIP: the fixture uses POSIX signals')
        return 0
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('clang')
    if not cc:
        print('SKIP: no C compiler')
        return 0
    with tempfile.TemporaryDirectory(prefix='trace-ring-') as d:
        exe = pathlib.Path(d) / 'test_trace_ring'
        b = subprocess.run([cc, '-std=gnu17', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
                            str(ROOT / 'libs/spurs/tests/test_trace_ring.c'),
                            str(ROOT / 'libs/spurs/trace_ring.c'), '-o', str(exe)],
                           capture_output=True, text=True, timeout=60)
        if b.returncode:
            print(b.stdout + b.stderr)
            print('FAIL: test_trace_ring did not build')
            return 1
        ok = True
        for c in CASES:
            x = subprocess.run([str(exe), c], capture_output=True, text=True, timeout=30)
            last = (x.stdout.strip().splitlines() or [''])[-1]
            print(c, 'ok' if x.returncode == 0 else f'FAILED ({x.returncode})', last, flush=True)
            if x.returncode:
                print(x.stdout[-2000:] + x.stderr[-2000:])
                ok = False
        x = subprocess.run([str(exe), 'exit_dump'], capture_output=True, text=True, timeout=30)
        good = x.returncode == 0 and x.stdout.splitlines() == EXIT_DUMP
        print('exit_dump', 'ok' if good else f'FAILED ({x.returncode})', flush=True)
        if not good:
            print(x.stdout[-2000:] + x.stderr[-2000:])
            ok = False
        return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
