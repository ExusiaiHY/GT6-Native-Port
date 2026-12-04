#!/usr/bin/env python3
"""cellPad scripted holds, pressure, stick segments and the SDL host path, through the
actual cellPadGetData with a fake clock and a fake SDL controller; no live game, and no
physical controller is opened."""
import os, pathlib, shlex, subprocess, sys, tempfile
r = pathlib.Path(__file__).resolve().parents[1]
if os.name == 'nt':
    print('SKIP: the fake-clock SDL fixture uses a POSIX toolchain'); raise SystemExit(0)
CASES = ('held_press_lasts_its_duration', 'overlapping_holds_or_and_take_max_pressure',
         'stick_segments_return_to_centre_between', 'single_old_style_press_unchanged',
         'host_trigger_sets_r2_bit_and_pressure', 'pad_no_host_ignores_host_trigger')
with tempfile.TemporaryDirectory(prefix='pad-holds-') as d:
    exe = pathlib.Path(d) / 'fixture'
    sdl = lambda *a: subprocess.check_output(['sdl2-config', *a], text=True)
    link = ['-Wl,-dead_strip'] if sys.platform == 'darwin' else ['-Wl,--gc-sections', '-pthread', '-lm']
    cmd = [os.environ.get('CC', 'cc'), '-std=gnu17', '-O2', '-UNDEBUG', '-ffunction-sections',
           '-fdata-sections', *link, '-I' + str(r / 'include'),
           '-I' + sdl('--prefix').strip() + '/include', *shlex.split(sdl('--cflags')),
           str(r / 'libs/input/tests/test_pad_holds.c'), *shlex.split(sdl('--libs')), '-o', str(exe)]
    b = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    if b.returncode:
        print(b.stdout + b.stderr); raise SystemExit(1)
    # Only what each case sets reaches cellPad: no PAD_* from the shell, no real pad.
    env = {k: v for k, v in os.environ.items() if not k.startswith(('PAD_', 'YDKJ_'))}
    ok = True
    for c in CASES:
        x = subprocess.run([str(exe), c], env=env, capture_output=True, text=True, timeout=10)
        last = (x.stdout.strip().splitlines() or [''])[-1]
        print(c, 'ok' if x.returncode == 0 else f'FAILED ({x.returncode})', last, flush=True)
        if x.returncode:
            print(x.stdout[-2000:] + x.stderr[-2000:])
            ok = False
    raise SystemExit(0 if ok else 1)
