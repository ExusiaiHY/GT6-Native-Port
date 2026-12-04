#!/usr/bin/env python3
"""Exercise real SPU interpretation/drain boundaries without game binaries."""
import os
import subprocess
import tempfile
from pathlib import Path

if os.name == 'nt':
    print('SKIP: fixture currently requires the POSIX compiler/linker')
    raise SystemExit(0)
root = Path(__file__).resolve().parents[1]
spu = root / 'runtime/spu'
sources = ['spu_channels.c', 'spu_drain.c', 'spu_lockstep.c', 'spu_coherency.c',
           'spu_workload.c', 'spurs_policy.c', 'spurs_job.c', 'spu_tsp_weak.c',
           'spu_vm_pagemap.c', 'spurs_policy_blob_weak.c', 'spu_interp.c']
with tempfile.TemporaryDirectory(prefix='spu-interp-handoff-') as tmp:
    binary = Path(tmp) / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG',
                    '-I'+str(root/'include'), '-I'+str(spu),
                    '-I'+str(root/'runtime/platform'),
                    str(spu/'tests/test_spu_interpreter_handoff.c'),
                    *[str(spu / name) for name in sources],
                    str(root/'runtime/platform/win32_compat.c'), '-pthread', '-lm',
                    '-o', str(binary)], check=True)
    failed = []
    for mode in ['top', 'top-zero', 'nested-return', 'nested-return-unlifted', 'nested-return-indirect-call', 'nested-return-recursive', 'nested-return-recursive-lifted', 'nested-indirect-restores-outer', 'nested-calls', 'stop-zero',
                 'nested-stop', 'stop-code', 'halt', 'smc', 'smc-ldst', 'smc-ldst-diag', 'pure-interpreter', 'stepcap', 'negative-stepcap']:
        env = {k: v for k, v in os.environ.items()
               if not k.startswith(('SPU_', 'SPURS_', 'YDKJ_', 'LBP_', 'GH3_'))}
        if mode in ('stepcap', 'negative-stepcap'):
            env.update(YDKJ_SPU_TRACE='1', SPU_STEPCAP='2')
        result = subprocess.run([str(binary), mode], capture_output=True,
                                text=True, timeout=5, cwd=tmp, env=env)
        print(result.stdout.strip())
        if result.returncode:
            print(result.stderr[-2500:])
            failed.append(mode)
        # Batch 11 review M-3: the return turned down by the frame check is
        # noted (the interpreter's in -recursive, the drain's in -lifted).
        note = {'nested-return-recursive': '[spu_interp] return to 0x00204 from a deeper frame runs on',
                'nested-return-recursive-lifted': '[spu] drain: return to 0x00204 from a deeper frame runs on'}
        if mode in note and note[mode] not in result.stderr:
            print(f'{mode}: no note of the deeper return:\n{result.stderr[-1500:]}')
            failed.append(mode)
    if failed:
        raise SystemExit('FAILED: ' + ', '.join(failed))
