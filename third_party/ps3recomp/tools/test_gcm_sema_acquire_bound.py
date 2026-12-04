#!/usr/bin/env python3
"""GCM_SEMA_ACQUIRE_MS bounds each blocked semaphore ACQUIRE on its own
(libs/video/tests/test_gcm_sema_acquire_bound.c, which compiles cellGcmSys.c in): a met
ACQUIRE resets the clock, so a later wait on the same label is not skipped at once, and a
give-up is counted and logged with the real wait."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
if os.name == 'nt':
    print('SKIP: the GCM fixture uses POSIX linking')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='gcm-sema-acquire-bound-') as tmp:
    binary = Path(tmp) / 'test'
    linker = ['-Wl,-dead_strip'] if sys.platform == 'darwin' else ['-Wl,--gc-sections', '-pthread', '-lm']
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG',
                    '-ffunction-sections', '-fdata-sections',
                    '-I' + str(root / 'include'), '-I' + str(root / 'libs/video'),
                    str(root / 'libs/video/tests/test_gcm_sema_acquire_bound.c'), *linker,
                    '-o', str(binary)], check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith('GCM_')}
    env.update(GCM_SEMA_ACQUIRE='1', GCM_SEMA_ACQUIRE_MS='400')
    result = subprocess.run([str(binary)], timeout=30, capture_output=True, text=True, env=env)
    print(result.stdout.strip())
    lines = re.findall(r'^\[SEMA\] acquire .*$', result.stderr, re.M)
    total = re.findall(r'^\[SEMA\] (\d+) acquire\(s\) ended by GCM_SEMA_ACQUIRE_MS', result.stderr, re.M)
    waited = [int(w) for w in re.findall(r'gave up after (\d+) ms', ''.join(lines))]
    ok = (result.returncode == 0 and len(lines) == 1 and waited and 400 <= waited[0] < 2000
          and lines[0].endswith('give-up 1') and total == ['1'])
    print('[PASS]' if ok else '[FAIL]', 'one give-up line with the real wait (400 ms or more), and the count at exit:',
          lines, total)
    if not ok:
        print(result.stderr[-2000:])
        raise SystemExit('test_gcm_sema_acquire_bound failed')
