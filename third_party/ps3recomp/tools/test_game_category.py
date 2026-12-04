#!/usr/bin/env python3
"""cellGameBootCheck's game type and attributes from PARAM.SFO CATEGORY (libs/system/cellGame.c).

"HG" is an HDD game, "DG" a disc game, and "GD" a disc game's update: a disc game with
CELL_GAME_ATTRIBUTE_PATCH whose parameters (TITLE_ID, APP_VER, ...) are the update's. Builds
libs/system/tests/test_game_category.c, which includes cellGame.c, and runs it.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main():
    if os.name == 'nt':
        print('SKIP: the fixture is POSIX; run on macOS/Linux')
        return 0
    cc = os.environ.get('CC') or shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
    if not cc:
        print('SKIP: no C compiler')
        return 0
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'test_game_category'
        r = subprocess.run([cc, '-std=gnu17', '-O1', '-w', '-I' + str(ROOT / 'include'),
                            str(ROOT / 'libs/system/tests/test_game_category.c'),
                            '-Wl,-dead_strip' if sys.platform == 'darwin' else '-Wl,--gc-sections',
                            '-o', str(exe)], capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            print('FAIL: fixture did not build')
            return 1
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
        sys.stdout.write(r.stdout + r.stderr)
        return r.returncode


if __name__ == '__main__':
    sys.exit(main())
