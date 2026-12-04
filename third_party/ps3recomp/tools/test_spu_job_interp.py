#!/usr/bin/env python3
"""SPU_JOB_INTERP=1 runs a SPURS job with no lifted image in the SPU interpreter
(runtime/spu/spu_workload.c) instead of dropping it; without it the job is dropped.
spu_policy_interp_entry enters a policy module at LS 0xA00 and reports it, and
interpreted images get distinct ids even when their fingerprints' low bits collide."""
import os
from pathlib import Path
import platform
import re
import subprocess
import tempfile
root = Path(__file__).resolve().parents[1]
if os.name == 'nt':
    print('SKIP: fixture currently uses POSIX linking')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='spu-job-interp-') as tmp:
    out = Path(tmp) / 'test'
    units = ['spu_channels', 'spu_drain', 'spu_lockstep', 'spu_coherency', 'spu_workload',
             'spurs_policy', 'spurs_job', 'spu_tsp_weak', 'spu_vm_pagemap',
             'spurs_policy_blob_weak', 'spu_interp']
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-D_GNU_SOURCE', '-O1', '-UNDEBUG',
                    '-ffunction-sections', '-fdata-sections',
                    '-Wl,-dead_strip' if platform.system() == 'Darwin' else '-Wl,--gc-sections',
                    '-I' + str(root / 'include'), '-I' + str(root / 'runtime/spu'),
                    '-I' + str(root / 'runtime/platform'),
                    str(root / 'tests/test_spu_job_interp.c'),
                    *[str(root / 'runtime/spu' / f'{u}.c') for u in units],
                    str(root / 'runtime/platform/win32_compat.c'), '-pthread', '-lm', '-o', str(out)],
                   check=True)
    base = {k: v for k, v in os.environ.items()
            if k not in ('SPU_MISS_FATAL', 'SPU_DUMP_MISS', 'SPU_JOB_INTERP')}

    p = subprocess.run([str(out)], env=base, capture_output=True, text=True, timeout=15)
    assert p.returncode == 0, (p.returncode, p.stderr)
    m = re.search(r'job-interp: r=(\d+) mbox=0x([0-9A-F]+) hook=(\d+)', p.stderr)
    assert m and m.group(1) == '0' and m.group(3) == '0', p.stderr
    assert 'DROPPED' in p.stderr and 'INTERPRETED' not in p.stderr, p.stderr

    dump = Path(tmp) / 'dump'
    dump.mkdir()
    p = subprocess.run([str(out)], env={**base, 'SPU_JOB_INTERP': '1', 'SPU_DUMP_MISS': str(dump)},
                       capture_output=True, text=True, timeout=15)
    assert p.returncode == 0, (p.returncode, p.stderr)
    m = re.search(r'job-interp: r=(\d+) mbox=0x([0-9A-F]+) hook=(\d+) fp=0x([0-9A-F]{16})', p.stderr)
    assert m, p.stderr
    assert m.group(1) == '1', 'the interpreted job must count as run: ' + p.stderr
    assert m.group(2) == '1234', 'the job ran and wrote its mailbox: ' + p.stderr
    assert m.group(3) == '1', 'the hook sees every interpreted run: ' + p.stderr
    assert 'DROPPED' not in p.stderr, p.stderr
    assert re.search(r'INTERPRETED .*fp=0x%s' % m.group(4), p.stderr), p.stderr
    dumped = list(dump.glob('spujob_*.bin'))
    assert len(dumped) == 1 and dumped[0].stat().st_size == 256, dumped
    assert m.group(4) in dumped[0].name, (dumped, m.group(4))
    pm = re.search(r'pm-interp: mbox=0x([0-9A-F]+) hook=(\d+) fp=0x([0-9A-F]{16})', p.stderr)
    assert pm and pm.group(1) == '5678', 'the policy module ran from LS 0xA00: ' + p.stderr
    assert pm.group(2) == '1' and pm.group(3) == '1122334455667788', 'and was reported: ' + p.stderr
    assert 'ids: distinct=1 stable=1 range=1' in p.stderr, p.stderr
print('PASS')
