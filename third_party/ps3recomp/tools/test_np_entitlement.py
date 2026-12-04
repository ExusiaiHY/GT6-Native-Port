#!/usr/bin/env python3
"""sceNpManagerGetEntitlementById through the real libs/network/sceNp.c.

It had no handler, so the call answered CELL_OK and left the entitlement
record as it was, which reads as a held entitlement. Offline none is held: as
RPCS3 answers, NOT_INITIALIZED before sceNpInit, INVALID_ARGUMENT for a NULL
id, ID_NOT_FOUND otherwise. Builds tests/test_np_entitlement.c with sceNp.c
and runs it.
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
    with tempfile.TemporaryDirectory(prefix='np-entitlement-') as tmp:
        exe = Path(tmp) / 'test_np_entitlement'
        link = ['-Wl,-undefined,dynamic_lookup'] if platform.system() == 'Darwin' else ['-Wl,--unresolved-symbols=ignore-all']
        r = subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-w',
                            '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'runtime'),
                            '-I' + str(ROOT / 'libs/network'), '-I' + str(ROOT / 'libs/system'),
                            '-I' + str(ROOT / 'libs'),
                            str(ROOT / 'tests/test_np_entitlement.c'), str(ROOT / 'libs/network/sceNp.c'),
                            *link, '-o', str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            print('FAIL: fixture did not build')
            return 1
        rc = 0
        for args, extra in (([], {}),):
            env = {k: v for k, v in os.environ.items() if k not in ('PS3_NET_ONLINE', 'PS3_NETCTL_OFFLINE_FAIL')}
            env.update(extra)
            r = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=30, env=env)
            sys.stdout.write(r.stdout + r.stderr)
            rc |= r.returncode
        return rc


if __name__ == '__main__':
    sys.exit(main())
