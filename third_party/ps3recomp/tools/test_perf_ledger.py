#!/usr/bin/env python3
"""Frame-time records are written off the present thread, the CPU ledger groups host
threads by name, and the pipeline-build and park-wait event lines keep their thresholds
(libs/video/tests/test_perf_ledger.c, include/ps3emu/ps3_perf.h)."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
if os.name == 'nt':
    print('SKIP: the perf ledger fixture uses POSIX threads')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='perf-ledger-') as tmp:
    binary = Path(tmp) / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG', '-Wall',
                    '-pthread', '-I' + str(root / 'include'),
                    str(root / 'libs/video/tests/test_perf_ledger.c'), '-o', str(binary)],
                   check=True)
    result = subprocess.run([str(binary)], timeout=30, capture_output=True, text=True)
    print(result.stdout.strip())
    if result.returncode:
        print(result.stderr[-2000:])
        raise SystemExit('test_perf_ledger failed')
