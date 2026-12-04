#!/usr/bin/env python3
"""The SPU interpreter takes an enabled, pending SPU interrupt: execution goes
to the branch at LS 0 with srr0 = the interrupted pc, and iret returns there.
Builds runtime/spu/tests/test_spu_interp_takes_interrupt.c with the real
runtime/spu/spu_interp.c and runs it."""
import os
import subprocess
import tempfile
from pathlib import Path

if os.name == 'nt':
    print('SKIP: fixture currently requires a POSIX C compiler')
    raise SystemExit(0)
root = Path(__file__).resolve().parents[1]
spu = root / 'runtime/spu'
env = {k: v for k, v in os.environ.items()
       if not k.startswith(('SPU_', 'SPURS_', 'YDKJ_', 'LBP_', 'GH3_'))}
with tempfile.TemporaryDirectory(prefix='spu-interp-irq-') as tmp:
    binary = Path(tmp) / 'test_spu_interp_takes_interrupt'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG',
                    '-I' + str(root / 'include'), '-I' + str(spu),
                    str(spu / 'tests' / 'test_spu_interp_takes_interrupt.c'), str(spu / 'spu_interp.c'),
                    '-lm', '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True, timeout=5, env=env, cwd=tmp)
