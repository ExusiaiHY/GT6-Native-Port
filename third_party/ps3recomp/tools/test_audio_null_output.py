#!/usr/bin/env python3
"""cellAudio's null host output (PS3_AUDIO_OUT=null).

Unattended runs must be silent, but a title's audio-driven timing (movie
clocks computed from samples handed to the port, mixers woken by the per-block
notify event) must not change. With PS3_AUDIO_OUT=null cellAudioInit opens no
host device and the mixing thread consumes one block per 256 samples at 48 kHz
on the monotonic clock. Builds tests/test_audio_null_output.c with the real
libs/audio/cellAudio.c and runs it with the variable set.
"""
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def sdl2_flags():
    if not shutil.which('pkg-config'):
        return None
    r = subprocess.run(['pkg-config', '--cflags', '--libs', 'sdl2'], capture_output=True, text=True)
    return r.stdout.split() if r.returncode == 0 else None


def main():
    if os.name == 'nt':
        print('SKIP: the fixture is POSIX; run on macOS/Linux')
        return 0
    sdl = sdl2_flags()
    if sdl is None:
        print('SKIP: SDL2 not found by pkg-config')
        return 0
    with tempfile.TemporaryDirectory(prefix='audio-null-') as tmp:
        exe = Path(tmp) / 'test_audio_null_output'
        link = ['-Wl,-undefined,dynamic_lookup'] if platform.system() == 'Darwin' else ['-Wl,--unresolved-symbols=ignore-all']
        r = subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-w',
                            '-I' + str(ROOT / 'include'), '-I' + str(ROOT / 'runtime'),
                            '-I' + str(ROOT / 'libs'),
                            str(ROOT / 'tests/test_audio_null_output.c'),
                            str(ROOT / 'libs/audio/cellAudio.c'), *sdl, '-lpthread',
                            *link, '-o', str(exe)],
                           capture_output=True, text=True)
        if r.returncode:
            print(r.stdout + r.stderr)
            print('FAIL: fixture did not build')
            return 1
        env = {k: v for k, v in os.environ.items() if k not in ('SDL_AUDIODRIVER', 'PS3_NO_AUDIO')}
        env['PS3_AUDIO_OUT'] = 'null'
        r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60, env=env)
        out = r.stdout + r.stderr
        sys.stdout.write(out)
        if r.returncode == 0 and 'host output: null' not in out:
            print('FAIL: Init did not log the null host output')
            return 1
        return r.returncode


if __name__ == '__main__':
    sys.exit(main())
