#!/usr/bin/env python3
"""The persistent pipeline record and its boot-time prewarm: the key covers every part, a
record from another build or a corrupt one is rejected, recorded pipelines are built ahead,
and a draw waits for one in flight instead of being dropped
(libs/video/tests/test_pipeline_cache.c, libs/video/rsx_pipeline_cache.c)."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
if os.name == 'nt':
    print('SKIP: the pipeline cache fixture uses POSIX threads')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='pipeline-cache-') as tmp:
    binary = Path(tmp) / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG', '-Wall',
                    '-pthread', '-I' + str(root / 'include'), '-I' + str(root / 'libs/video'),
                    str(root / 'libs/video/tests/test_pipeline_cache.c'),
                    str(root / 'libs/video/rsx_pipeline_cache.c'), '-o', str(binary)],
                   check=True)
    result = subprocess.run([str(binary)], timeout=60, capture_output=True, text=True,
                            env=dict(os.environ, TMPDIR_TEST=tmp))
    print(result.stdout.strip())
    if result.returncode:
        print(result.stderr[-4000:])
        raise SystemExit('test_pipeline_cache failed')
