#!/usr/bin/env python3
"""cellNetCtlGetState offline through the real libs/network/cellNetCtl.c.

The SDK, and RPCS3, answer NOT_INITIALIZED only before cellNetCtlInit; after it
an offline console answers CELL_OK with state Disconnected. The runtime
answered NOT_INITIALIZED after Init too (for one title's connect job), which
a title's start-up sees as the library failing. PS3_NETCTL_OFFLINE_FAIL=1
keeps that answer for the title that needs it. Builds
tests/test_netctl_getstate.c with cellNetCtl.c and runs it both ways.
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
    with tempfile.TemporaryDirectory(prefix='netctl-getstate-') as tmp:
        exe = Path(tmp) / 'test_netctl_getstate'
        link = ['-Wl,-undefined,dynamic_lookup'] if platform.system() == 'Darwin' else ['-Wl,--unresolved-symbols=ignore-all']
        r = subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-w',
                            '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'runtime'),
                            '-I' + str(ROOT / 'libs/network'), '-I' + str(ROOT / 'libs/system'),
                            '-I' + str(ROOT / 'libs'),
                            str(ROOT / 'tests/test_netctl_getstate.c'), str(ROOT / 'libs/network/cellNetCtl.c'),
                            *link, '-o', str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            print('FAIL: fixture did not build')
            return 1
        rc = 0
        for args, extra in (([], {}), (['legacy'], {'PS3_NETCTL_OFFLINE_FAIL': '1'})):
            env = {k: v for k, v in os.environ.items() if k not in ('PS3_NET_ONLINE', 'PS3_NETCTL_OFFLINE_FAIL')}
            env.update(extra)
            r = subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=30, env=env)
            sys.stdout.write(r.stdout + r.stderr)
            rc |= r.returncode
        return rc


if __name__ == '__main__':
    sys.exit(main())
