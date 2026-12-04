# SPDX-License-Identifier: GPL-2.0-or-later
import json
import os
import subprocess
import shutil
import sys
import time
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
import boot_game  # noqa: E402

FIX = Path(__file__).resolve().parent / "fixtures" / "boot"
REPO = Path(__file__).resolve().parents[2]
LOG = """# ps3recomp milestone log v1
0\tboot:start
1\tfs:open
kv\tspurs:groups\t3
2\tgcm:flip
# counts
count\tgcm:flip\t10-99
# end
"""


@pytest.fixture(autouse=True)
def _no_other_game(request, monkeypatch):
    """M4 final review N-1: boot() refuses while a real game runs (running_games, final review
    M-2), which made these tests fail whenever the owner or an agent had a game open. Each test
    sees no other game unless it says otherwise; the test of running_games itself sees ps."""
    if "running_games_reads_ps" not in request.node.name:
        monkeypatch.setattr(boot_game, "running_games", lambda: [])


@pytest.fixture
def tree(tmp_path):
    t = tmp_path / "tree"
    (t / "play").mkdir(parents=True)
    (t / "play" / "prepare.json").write_text("{}")
    elf = t / boot_game.ELF_REL
    elf.parent.mkdir(parents=True)
    elf.write_bytes(b"x")
    return t


def fake(name, tmp_path):
    w = tmp_path / ("gt6_" + name)
    w.write_text(f"#!/bin/sh\nexec {sys.executable} {FIX / (name + '.py')} \"$@\"\n")
    w.chmod(0o755)
    return w


def test_parse_milestones():
    m = boot_game.parse_milestones(LOG)
    assert m == {"keys": ["boot:start", "fs:open", "gcm:flip"],
                 "kv": {"spurs:groups": 3}, "counts": {"gcm:flip": "10-99"}, "ended": True}


def test_parse_milestones_truncated():
    m = boot_game.parse_milestones("# ps3recomp milestone log v1\n0\ta\n1\tb")
    assert m["keys"] == ["a"] and not m["ended"]   # the last line may be half written


@pytest.mark.parametrize("rc,to,hung,keys,frames,want", [
    (0, False, False, ["a", "gcm:flip"], 1, "first_frame"),
    (-11, False, False, ["a", "gcm:flip"], 1, "crashed"),
    (0, False, False, ["a"], 0, "exited"),
    (None, True, False, ["gcm:flip"], 1, "first_frame"),
    (None, True, False, ["a"], 0, "timeout"),
    (None, False, True, ["a"], 0, "hung"),
    (139, False, False, ["a"], 0, "crashed"),
    (1, False, False, ["a"], 0, "exited"),
    # A flip with no frame dumped is not a first frame (run 20261027-195826).
    (0, False, False, ["a", "gcm:flip"], 0, "flip_no_frame"),
    (None, False, False, ["gcm:flip"], 0, "flip_no_frame"),
])
def test_classify(rc, to, hung, keys, frames, want):
    assert want in boot_game.OUTCOMES
    assert boot_game.classify(rc, to, hung, keys, frames) == want


def pid_gone(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return True
    return False


def test_boot_fake_hang_is_killed(tree, tmp_path):
    rep = boot_game.boot(fake("hang", tmp_path), tree, seconds=30, idle=2)
    assert rep["outcome"] == "hung"
    assert pid_gone(rep["pid"])
    assert rep["backtraces"].strip()


def test_boot_fake_crash(tree, tmp_path):
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20)
    assert rep["outcome"] == "crashed"
    assert rep["last_keys"][-1] == "spurs:init"
    assert pid_gone(rep["pid"])


def test_boot_collects_unresolved(tree, tmp_path):
    rep = boot_game.boot(fake("unresolved", tmp_path), tree, seconds=30, idle=20)
    assert rep["outcome"] == "exited"
    assert rep["unresolved_nids"] == ["0x1234ABCD", "0xDEADBEEF", "0x0D5B4A14", "0x30AA96C4"]
    assert rep["unimplemented_syscalls"] == [891]
    assert rep["spu_interpreted"] == {"F523F26F69764538": "100-999", "CB9BD0241BB0DE67": "1"}
    run = Path(rep["run"])
    assert json.loads((run / "report.json").read_text())["outcome"] == "exited"
    assert (run / "summary.md").read_text().startswith("The game")


def test_first_flip_stops_early_and_counts_frames(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 1.0)
    monkeypatch.setenv("FAKE_FRAME", "1")
    rep = boot_game.boot(fake("flip", tmp_path), tree, seconds=60, idle=30)
    assert rep["outcome"] == "first_frame"
    assert rep["seconds"] < 20
    assert rep["frames"] == 1
    assert pid_gone(rep["pid"])


def test_flip_without_a_dump_is_not_a_first_frame(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 1.0)
    monkeypatch.delenv("FAKE_FRAME", raising=False)
    rep = boot_game.boot(fake("flip", tmp_path), tree, seconds=60, idle=30)
    assert rep["frames"] == 0
    assert rep["outcome"] == "flip_no_frame"
    assert boot_game.main([str(tree), "--gt6", str(fake("flip", tmp_path))]) == 1


def test_boot_records_itself_and_warns_on_a_used_play_folder(tree, tmp_path, capsys):
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20)
    run = Path(rep["run"]).name
    rec = json.loads((tree / "play" / "prepare.json").read_text())
    assert rec["booted"] == run
    assert rep["play_reused"] is None
    assert "prepare_play.py" not in capsys.readouterr().err
    # The pad mode is recorded (batch 10 review M-7): host controllers ignored by default.
    assert rep["host_pad"] is False
    assert "Host controllers: ignored (D65)" in (Path(rep["run"]) / "summary.md").read_text()
    # A second boot on the same play folder still runs, but warns and says so in the report.
    rec["booted"] = "20000101-000000"
    (tree / "play" / "prepare.json").write_text(json.dumps(rec))
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20)
    err = capsys.readouterr().err
    # A used folder holds the first-run install: clone advice, never --force (D78).
    assert "20000101-000000" in err and "clone of an installed folder" in err
    assert "--force" not in err
    assert rep["play_reused"] == "20000101-000000"
    assert json.loads((tree / "play" / "prepare.json").read_text())["booted"] == Path(rep["run"]).name
    assert "used by run 20000101-000000" in (Path(rep["run"]) / "summary.md").read_text()


def test_default_environment(tree, tmp_path, monkeypatch):
    monkeypatch.delenv("PS3RECOMP_METAL_FRAME_DUMP", raising=False)
    env = boot_game.build_env(tree, Path(tmp_path / "run"), True, None)
    assert env["PS3RECOMP_METAL_HEADLESS"] == "1"
    assert env["PS3_MILESTONE_OUT"].endswith("milestones.log")
    # The numbered series replaces milestone 2's single overwritten dump.
    assert env["PS3RECOMP_METAL_FRAME_DIR"] == str(tmp_path / "run" / "frames")
    assert env["PS3RECOMP_METAL_FRAME_EVERY"] == "60"
    assert env["PS3RECOMP_METAL_FRAME_MAX"] == "300"
    assert env["PS3RECOMP_DRAW_STATS"] == str(tmp_path / "run" / "draw_stats.txt")
    assert "PS3RECOMP_METAL_FRAME_DUMP" not in env
    env = boot_game.build_env(tree, tmp_path, True, None, frame_every=7, frame_max=9)
    assert env["PS3RECOMP_METAL_FRAME_EVERY"] == "7" and env["PS3RECOMP_METAL_FRAME_MAX"] == "9"
    assert boot_game.build_env(tree, tmp_path, False, {"A": "b"})["A"] == "b"
    assert "PS3RECOMP_METAL_HEADLESS" not in boot_game.build_env(tree, tmp_path, False, None)


def test_osk_text_answers_the_keyboards_in_order(tree, tmp_path, monkeypatch):
    """D75: --osk-text becomes PS3_OSK_TEXT; a keyboard variable left in the shell is dropped."""
    assert boot_game.osk_env(["John", "Smith"]) == {"PS3_OSK_TEXT": "John,Smith"}
    assert boot_game.osk_env([]) == {}
    for bad in ("a,b", "Jos\u00e9", "tab\t"):
        with pytest.raises(ValueError):
            boot_game.osk_env([bad])
    monkeypatch.setenv("PS3_OSK_TEXT", "Left,Over")
    monkeypatch.setenv("PS3_OSK_CANCEL", "1")
    env = boot_game.build_env(tree, tmp_path, True, None)
    assert "PS3_OSK_TEXT" not in env and "PS3_OSK_CANCEL" not in env
    env = boot_game.build_env(tree, tmp_path, True, boot_game.osk_env(["John"]))
    assert env["PS3_OSK_TEXT"] == "John"


def test_host_pads_are_ignored_unless_asked(tree, tmp_path, monkeypatch):
    """D65: an unattended run reads no controller paired with the Mac; --host-pad allows it."""
    monkeypatch.delenv("PAD_NO_HOST", raising=False)
    assert boot_game.build_env(tree, tmp_path, True, None)["PAD_NO_HOST"] == "1"
    assert "PAD_NO_HOST" not in boot_game.build_env(tree, tmp_path, True, None, host_pad=True)
    # An inherited PAD_NO_HOST does not override --host-pad (batch 10 review M-7).
    monkeypatch.setenv("PAD_NO_HOST", "1")
    assert "PAD_NO_HOST" not in boot_game.build_env(tree, tmp_path, True, None, host_pad=True)
    assert boot_game.build_env(tree, tmp_path, True, None)["PAD_NO_HOST"] == "1"


def test_shell_pad_input_and_roots_do_not_reach_the_game(tree, tmp_path, monkeypatch):
    """D77 (final review I-1): pad input and file roots left in the shell are not passed on;
    only --press drives the pad and the roots are always the checked play folder's."""
    for k, v in (("PAD_SCRIPT", "1000:cross"), ("PAD_FILE", "/x"), ("PAD_AUTOPRESS", "1"),
                 ("PAD_STICK", "1"), ("PAD_SWEEP", "1"), ("GT6_PAD_SCRIPT_IMAGE2", "1:cross"),
                 ("PS3_HDD0_ROOT", "/elsewhere/dev_hdd0"), ("PS3_HDD1_ROOT", "/elsewhere/h1"),
                 ("PS3_VFS_ROOT", "/elsewhere/dev_bdvd"), ("PAD_NO_HOST", "0")):
        monkeypatch.setenv(k, v)
    env = boot_game.build_env(tree, tmp_path, True, None)
    assert not [k for k in env if k.startswith(("PAD_", "GT6_PAD_SCRIPT_IMAGE"))
                and k != "PAD_NO_HOST"]
    assert env["PAD_NO_HOST"] == "1"
    assert env["PS3_HDD0_ROOT"] == str(tree / "play" / "dev_hdd0")
    assert env["PS3_HDD1_ROOT"] == str(tree / "play" / "dev_hdd1")
    assert env["PS3_VFS_ROOT"] == str(tree / "dev_bdvd")
    assert env["PS3_GAMEDATA_ROOT"] == str(tree / "play")
    env = boot_game.build_env(tree, tmp_path, True, None, play=tree / "play-x")
    assert env["PS3_HDD0_ROOT"] == str(tree / "play-x" / "dev_hdd0")
    assert env["PS3_VFS_ROOT"] == str(tree / "dev_bdvd")
    env = boot_game.build_env(tree, tmp_path, True,
                              boot_game.press_env([(30, "cross", 1), (5, "cross", 2)]))
    assert env["PAD_SCRIPT"] != "1000:cross" and "GT6_PAD_SCRIPT_IMAGE2" in env
    assert env["GT6_PAD_SCRIPT_IMAGE2"] != "1:cross"
    assert "PAD_FILE" not in env


def test_runs_are_silent_by_default_and_the_shell_cannot_unmute(tree, tmp_path, monkeypatch):
    """D118, D119 (ruling M38): every run gets the null host audio output unless --sound; no
    shell variable (or env override) can turn the sound on or change the audio path."""
    for k in boot_game.AUDIO_ENV:
        monkeypatch.delenv(k, raising=False)
    env = boot_game.build_env(tree, tmp_path, True, None)
    assert env["PS3_AUDIO_OUT"] == "null" and env["SDL_AUDIODRIVER"] == "dummy"
    for k, v in (("PS3_AUDIO_OUT", "device"), ("SDL_AUDIODRIVER", "coreaudio"),
                 ("PS3_NO_AUDIO", "1"), ("PS3_MUTE", "0")):
        monkeypatch.setenv(k, v)
    env = boot_game.build_env(tree, tmp_path, True, None)
    assert env["PS3_AUDIO_OUT"] == "null" and env["SDL_AUDIODRIVER"] == "dummy"
    assert not [k for k in ("PS3_NO_AUDIO", "PS3_MUTE") if k in env]
    # Not even the env argument (diagnostic overrides) can undo it.
    env = boot_game.build_env(tree, tmp_path, True, {"PS3_AUDIO_OUT": "device",
                                                     "SDL_AUDIODRIVER": "coreaudio"})
    assert env["SDL_AUDIODRIVER"] == "dummy" and env["PS3_AUDIO_OUT"] == "null"
    # --sound: the default device, with the shell's audio variables still dropped.
    env = boot_game.build_env(tree, tmp_path, True, None, sound=True)
    assert not [k for k in boot_game.AUDIO_ENV if k in env]
    # The harness's own setting is not reported as an A/B switch.
    assert "PS3_AUDIO_OUT" not in boot_game.port_shell_env(
        boot_game.build_env(tree, tmp_path, True, None))


def test_audio_ab_sdl_dummy_stays_silent(tree, tmp_path, monkeypatch):
    """--audio-ab sdl-dummy (cellAudio's device path on SDL's dummy driver, which opens no
    host device) is silent too, the shell cannot change it, and not with --sound."""
    monkeypatch.setenv("SDL_AUDIODRIVER", "coreaudio")
    monkeypatch.setenv("PS3_AUDIO_OUT", "null")
    env = boot_game.build_env(tree, tmp_path, True, {"SDL_AUDIODRIVER": "coreaudio"},
                              audio_ab="sdl-dummy")
    assert env["SDL_AUDIODRIVER"] == "dummy" and "PS3_AUDIO_OUT" not in env
    with pytest.raises(SystemExit):
        boot_game.main([str(tree), "--sound", "--audio-ab", "sdl-dummy"])


PMSET = """Assertion status system-wide:
Listed by owning process:
   pid 523(coreaudiod): [0x00012d40000188d6] 00:00:03 PreventUserIdleSystemSleep named: "com.apple.audio.BuiltInSpeakerDevice.context.preventuseridlesleep"
	Created for PID: 26863.
	Resources: audio-out BuiltInSpeakerDevice
   pid 900(caffeinate): [0x0000000000000001] 00:01:00 PreventUserIdleSystemSleep named: "caffeinate"
	Created for PID: 777.
"""


def test_audio_output_held_reads_coreaudiod_assertions():
    """D119: the guard finds an audio output macOS holds for the game's pid, and only
    coreaudiod's (a caffeinate assertion for a pid is not audio)."""
    assert boot_game.audio_output_held(26863, PMSET) is True
    assert boot_game.audio_output_held(2686, PMSET) is False
    assert boot_game.audio_output_held(777, PMSET) is False


def test_audio_guard_stops_a_run_that_plays(tree, tmp_path, monkeypatch):
    """D119: a run whose process macOS reports playing audio is stopped and says so."""
    monkeypatch.setattr(boot_game, "AUDIO_GUARD_EVERY", 0.0)
    monkeypatch.setattr(boot_game, "audio_output_held", lambda pid, a=None: True)
    rc = boot_game.main([str(tree), "--gt6", str(fake("audioenv", tmp_path)), "--until", "time",
                         "--seconds", "30"])
    run = sorted((tree / "runs").iterdir())[-1]
    rep = json.loads((run / "report.json").read_text())
    assert rep["audio_guard"] and rep["seconds"] < 30
    assert "AUDIO GUARD" in (run / "summary.md").read_text()
    assert rc == 1


def test_audio_guard_records_checks_it_could_not_make(tree, tmp_path, monkeypatch):
    """D119, batch 21 review M-5: when pmset cannot be read the run goes on and report.json
    counts the checks not made (audio_guard_unavailable); 0 when every check ran."""
    monkeypatch.setattr(boot_game, "AUDIO_GUARD_EVERY", 0.0)
    monkeypatch.setattr(boot_game, "audio_output_held", lambda pid, a=None: None)
    rc = boot_game.main([str(tree), "--gt6", str(fake("audioenv", tmp_path)), "--until", "time",
                         "--seconds", "2"])
    rep = json.loads((sorted((tree / "runs").iterdir())[-1] / "report.json").read_text())
    assert rc == 0 and rep["audio_guard"] is None and rep["audio_guard_unavailable"] > 0
    assert "audio check unavailable" in (sorted((tree / "runs").iterdir())[-1]
                                         / "summary.md").read_text()
    monkeypatch.setattr(boot_game, "audio_output_held", lambda pid, a=None: False)
    boot_game.main([str(tree), "--gt6", str(fake("audioenv", tmp_path)), "--until", "time",
                    "--seconds", "2"])
    rep = json.loads((sorted((tree / "runs").iterdir())[-1] / "report.json").read_text())
    assert rep["audio_guard_unavailable"] == 0


def test_silent_run_reaches_the_game_and_the_report(tree, tmp_path, monkeypatch):
    """D118, D119: the child sees the null output, report.json and summary.md say the run
    was silent and which host output cellAudio reported; --sound is recorded too."""
    monkeypatch.setenv("PS3_AUDIO_OUT", "device")
    monkeypatch.setenv("SDL_AUDIODRIVER", "coreaudio")
    monkeypatch.setattr(boot_game, "audio_output_held", lambda pid, a=None: False)
    rc = boot_game.main([str(tree), "--gt6", str(fake("audioenv", tmp_path)), "--until", "time",
                         "--seconds", "2"])
    run = sorted((tree / "runs").iterdir())[-1]
    assert rc == 0
    out = (run / "stdout.log").read_text()
    assert "PS3_AUDIO_OUT=null" in out and "SDL_AUDIODRIVER=dummy" in out
    rep = json.loads((run / "report.json").read_text())
    assert rep["sound"] is False and rep["audio_out"] == "null" and rep["audio_guard"] is None
    assert "Sound: off (D118)" in (run / "summary.md").read_text()
    rc = boot_game.main([str(tree), "--gt6", str(fake("audioenv", tmp_path)), "--until", "time",
                         "--seconds", "2", "--audio-ab", "sdl-dummy"])
    assert rc == 0
    run = sorted((tree / "runs").iterdir())[-1]
    rep = json.loads((run / "report.json").read_text())
    assert rep["audio_out"] == "device" and rep["audio_ab"] == "sdl-dummy"
    assert rep["audio_driver"] == "dummy"
    rc = boot_game.main([str(tree), "--gt6", str(fake("audioenv", tmp_path)), "--until", "time",
                         "--seconds", "2", "--sound"])
    assert rc == 0
    run = sorted((tree / "runs").iterdir())[-1]
    out = (run / "stdout.log").read_text()
    assert "PS3_AUDIO_OUT=<unset>" in out and "SDL_AUDIODRIVER=<unset>" in out
    rep = json.loads((run / "report.json").read_text())
    assert rep["sound"] is True and rep["audio_out"] == "device"


def test_audio_out_reads_the_last_report():
    assert boot_game.audio_out("") is None
    assert boot_game.audio_out("[cellAudio] Init()\n[cellAudio] host output: null -- x\n") == "null"
    assert boot_game.audio_out("[cellAudio] host output: device\n") == "device"


def test_host_pad_run_records_it(tree, tmp_path):
    """Batch 11 review M-6: a --host-pad run says so in report.json and summary.md."""
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20, host_pad=True)
    assert rep["host_pad"] is True
    summary = (Path(rep["run"]) / "summary.md").read_text()
    assert "Host controllers: read (--host-pad)" in summary
    assert "ignored (D65)" not in summary


def test_play_option_runs_on_a_sibling_folder(tree, tmp_path):
    """D49: play="play-x" checks and marks <tree>/play-x and points both file layers there."""
    (tree / "play-x").mkdir()
    (tree / "play-x" / "prepare.json").write_text("{}")
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20, play="play-x")
    assert json.loads((tree / "play-x" / "prepare.json").read_text())["booted"] == Path(rep["run"]).name
    assert json.loads((tree / "play" / "prepare.json").read_text()) == {}
    assert rep["play"] == str((tree / "play-x").resolve())
    env = boot_game.build_env(tree, tmp_path, True, None, play=tree / "play-x")
    assert env["PS3_HDD0_ROOT"] == str(tree / "play-x" / "dev_hdd0")
    assert env["PS3_HDD1_ROOT"] == str(tree / "play-x" / "dev_hdd1")
    assert env["PS3_GAMEDATA_ROOT"] == str(tree / "play-x")
    (tree / "play-x" / "prepare.json").unlink()
    with pytest.raises(SystemExit, match="play-x/prepare.json is missing"):
        boot_game.boot(fake("crash", tmp_path), tree, play="play-x")
    with pytest.raises(SystemExit, match="play folder name"):
        boot_game.boot(fake("crash", tmp_path), tree, play="../elsewhere")


def test_refuses_tree_inside_repo():
    with pytest.raises(SystemExit) as e:
        boot_game.boot(Path("/bin/true"), REPO / "x")
    assert "inside a git work tree" in str(e.value)


def test_refuses_unprepared_play_folder(tree, tmp_path):
    (tree / "play" / "prepare.json").unlink()
    with pytest.raises(SystemExit) as e:
        boot_game.boot(fake("hang", tmp_path), tree)
    assert "prepare_play.py" in str(e.value)


@pytest.mark.parametrize("rc,to,keys,frames,want", [
    (None, True, ["gcm:flip"], 3, "timeout"),     # ran to the end: frames kept, still timeout
    (None, True, ["a"], 0, "timeout"),
    (-11, False, ["gcm:flip"], 3, "crashed"),
    (0, False, ["gcm:flip"], 3, "exited"),        # ended by itself before the time was up
    (0, False, ["gcm:flip"], 0, "exited"),
    (0, False, ["a"], 0, "exited"),
])
def test_classify_time_mode(rc, to, keys, frames, want):
    assert boot_game.classify(rc, to, False, keys, frames, until="time") == want


def test_until_time_ignores_flip(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 0.5)
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=4, idle=30, until="time",
                         frame_every=10)
    assert rep["outcome"] == "timeout"
    assert 3.5 <= rep["seconds"] < 15
    assert rep["frames"] >= 2                      # present 1, 10, 20, ...
    assert rep["returncode"] is None
    assert rep["dump_stopped"] is None
    assert pid_gone(rep["pid"])
    names = [f["file"] for f in rep["frames_list"]]
    assert names[0] == "frame_000001.ppm" and names == sorted(names)
    assert rep["frames_list"][0]["presented"] == 1


def test_until_flip_keeps_stopping_early(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 1.0)
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=60, idle=30)
    assert rep["outcome"] == "first_frame" and rep["seconds"] < 20


def test_drawn_needs_draw_calls(tree, tmp_path, monkeypatch):
    monkeypatch.setenv("FAKE_NONZERO", "1")
    monkeypatch.setenv("FAKE_DRAWS", "0")
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=2, idle=30, until="time")
    assert rep["frames"] >= 1
    first = rep["frames_list"][0]
    assert first["draws"] == 0 and first["clears"] == 1
    assert first["nonzero_share"] == 1.0
    assert rep["drawn_frames"] == 0 and rep["first_drawn"] is None


def test_drawn_needs_non_black_pixels(tree, tmp_path, monkeypatch):
    monkeypatch.delenv("FAKE_NONZERO", raising=False)
    monkeypatch.setenv("FAKE_DRAWS", "12")
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=2, idle=30, until="time")
    assert rep["frames_list"][0]["nonzero_share"] == 0.0
    assert rep["drawn_frames"] == 0 and rep["first_drawn"] is None


def test_drawn_frame_counted(tree, tmp_path, monkeypatch):
    monkeypatch.setenv("FAKE_NONZERO", "1")
    monkeypatch.setenv("FAKE_DRAWS", "12")
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=2, idle=30, until="time")
    assert rep["frames_list"][0]["draws"] == 12
    assert rep["drawn_frames"] == rep["frames"] >= 1
    assert rep["first_drawn"] == 1
    assert "drawn" in (Path(rep["run"]) / "summary.md").read_text()


def test_frame_stats_and_share():
    stats = boot_game.parse_draw_stats("1 0 2\n2 12 3\nbad line\n3 4")
    assert stats == {1: (0, 2), 2: (12, 3)}       # a last line without newline is ignored
    assert boot_game.nonzero_share(b"P6\n2 2\n255\n" + b"\0\0\0" * 3 + b"\0\0\1") == 0.25
    assert boot_game.nonzero_share(b"P6\n# comment\n1 1\n255\n\5\0\0") == 1.0
    assert boot_game.nonzero_share(b"P6\n2 2\n255\n\0") is None   # truncated
    assert boot_game.nonzero_share(b"not a ppm") is None


def test_frame_bytes_cap_stops_dumping(tree, tmp_path):
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=3, idle=30, until="time",
                         frame_every=1, frame_bytes=200)
    assert rep["dump_stopped"] == "bytes"
    assert rep["outcome"] == "timeout" and rep["returncode"] is None   # not killed for it
    assert rep["seconds"] >= 2.5
    run = Path(rep["run"])
    assert (run / "frames" / "STOP").is_file()
    assert 1 <= rep["frames"] < 20                 # a present every 0.05 s, dumps stopped
    stats = boot_game.parse_draw_stats((run / "draw_stats.txt").read_text())
    assert len(stats) > rep["frames"]              # the stats go on
    assert "bytes" in (run / "summary.md").read_text()


def test_free_space_floor(tree, tmp_path, monkeypatch):
    real = shutil.disk_usage
    def low(path):
        u = real(path)
        return type(u)(u.total, u.total - 10 * 2**30, 10 * 2**30)
    monkeypatch.setattr(boot_game.shutil, "disk_usage", low)
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=2, idle=30, until="time",
                         frame_every=1)
    assert rep["dump_stopped"] == "disk"
    assert rep["frames"] == 0                      # below the floor before it started
    assert (Path(rep["run"]) / "frames" / "STOP").is_file()


def test_prune_keeps_ten(tree):
    runs = tree / "runs"
    names = [f"202610{d:02d}-120000" for d in range(1, 14)]
    for n in names:
        (runs / n).mkdir(parents=True)
        (runs / n / "report.json").write_text("{}")
    (runs / "eboot-effects").mkdir()               # not a run: never touched
    (runs / "notes.txt").write_text("x")
    removed = boot_game.prune_runs(runs, keep=10)
    assert sorted(p.name for p in removed) == names[:3]
    left = sorted(p.name for p in runs.iterdir())
    assert left == names[3:] + ["eboot-effects", "notes.txt"]
    assert boot_game.prune_runs(runs, keep=10) == []


def test_prune_flag_runs_after_the_boot(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 0.5)
    monkeypatch.setenv("FAKE_FRAME", "1")
    for d in range(1, 13):
        (tree / "runs" / f"200001{d:02d}-000000").mkdir(parents=True)
    assert boot_game.main([str(tree), "--gt6", str(fake("flip", tmp_path)), "--prune"]) == 0
    runs = sorted(p.name for p in (tree / "runs").iterdir())
    assert len(runs) == 10 and not runs[-1].startswith("2000")   # the new run is kept


def test_stop_file_write_failure_is_not_fatal(tree, tmp_path, monkeypatch):
    real = Path.write_text
    def failing(self, *a, **k):
        if self.name == boot_game.STOP_NAME:
            raise OSError(28, "No space left on device")
        return real(self, *a, **k)
    monkeypatch.setattr(Path, "write_text", failing)
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=2, idle=30, until="time",
                         frame_every=1, frame_bytes=200)
    assert rep["dump_stopped"] == "bytes"
    assert rep["outcome"] == "timeout"
    assert (Path(rep["run"]) / "report.json").is_file()
    assert not (Path(rep["run"]) / "frames" / boot_game.STOP_NAME).exists()


def test_prune_skips_symlinks_and_files(tree, tmp_path):
    runs = tree / "runs"
    names = [f"202610{d:02d}-120000" for d in range(1, 13)]
    for n in names:
        (runs / n).mkdir(parents=True)
    target = tmp_path / "elsewhere"
    target.mkdir()
    (target / "keep.txt").write_text("x")
    (runs / "20000101-000000").symlink_to(target)        # run-like name, a symlink
    (runs / "20000102-000000").write_text("not a run")   # run-like name, a regular file
    removed = boot_game.prune_runs(runs, keep=10)
    assert sorted(p.name for p in removed) == names[:2]
    assert (runs / "20000101-000000").is_symlink() and (target / "keep.txt").is_file()
    assert (runs / "20000102-000000").read_text() == "not a run"


def test_prune_survives_rmtree_errors(tree, monkeypatch, capsys):
    runs = tree / "runs"
    for d in range(1, 13):
        (runs / f"202610{d:02d}-120000").mkdir(parents=True)
    def boom(path, *a, **k):
        raise OSError(13, "Permission denied")
    monkeypatch.setattr(boot_game.shutil, "rmtree", boom)
    assert boot_game.prune_runs(runs, keep=10) == []
    assert "could not delete" in capsys.readouterr().err
    assert len(list(runs.iterdir())) == 12


def test_group_killed_on_timeout_in_time_mode(tree, tmp_path, monkeypatch):
    pidfile = tmp_path / "child.pid"
    monkeypatch.setenv("FAKE_CHILD_PID", str(pidfile))
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=2, idle=30, until="time")
    assert rep["outcome"] == "timeout"
    child = int(pidfile.read_text())
    assert pid_gone(rep["pid"])
    for _ in range(50):                            # reparented to launchd, reaped soon
        if pid_gone(child):
            break
        time.sleep(0.1)
    assert pid_gone(child)


@pytest.mark.skipif(shutil.which("sips") is None, reason="sips is macOS only")
def test_png_flag_converts_frames(tree, tmp_path, monkeypatch):
    monkeypatch.setenv("FAKE_NONZERO", "1")
    rc = boot_game.main([str(tree), "--gt6", str(fake("series", tmp_path)), "--until", "time",
                         "--seconds", "2", "--frame-every", "5", "--frame-max", "3", "--png"])
    run = sorted((tree / "runs").iterdir())[-1]
    rep = json.loads((run / "report.json").read_text())
    assert rc == 0                                 # time mode: a frame was presented and kept
    assert rep["frames"] == 3                      # --frame-max reached the runtime
    pngs = sorted(p.name for p in (run / "frames_png").iterdir())
    assert pngs == [f["file"].replace(".ppm", ".png") for f in rep["frames_list"]]
    assert (run / "frames_png" / pngs[0]).read_bytes()[:8] == b"\x89PNG\r\n\x1a\n"


@pytest.mark.slow
def test_real_smoke(tmp_path):
    tree = os.environ.get("GT6_TREE")
    if not tree:
        pytest.skip("GT6_TREE is not set")
    gt6 = Path(tree) / "port-build" / "port" / "gt6"
    if not gt6.is_file():
        pytest.skip(f"{gt6} is not built")
    rep = boot_game.boot(gt6, Path(tree), seconds=60, idle=60)
    assert rep["outcome"] in boot_game.OUTCOMES
    assert (Path(rep["run"]) / "report.json").is_file()


def test_parse_press_and_pad_script():
    """--press S:BUTTON maps to ps3recomp's PAD_SCRIPT masks (CELL_PAD_CTRL_*, D40)."""
    assert boot_game.parse_press("480:cross") == (480.0, "cross", 1)
    assert boot_game.parse_press("2.5:START") == (2.5, "start", 1)
    assert boot_game.parse_press("2@30:cross") == (30.0, "cross", 2)
    for bad in ("cross", "10:", "10:x", "-1:cross", "abc:cross", "inf:cross", "nan:cross",
                "0@5:cross", "x@5:cross"):
        with pytest.raises(ValueError):
            boot_game.parse_press(bad)
    assert boot_game.pad_script([(30, "start"), (2.5, "cross")]) == "2.5:0x4000,30:0x0008"
    # each image gets only its own presses (Task 5 batch 1 review, I3)
    assert boot_game.press_env([(30, "start", 1), (5, "cross", 2), (2.5, "cross", 1)]) == {
        "PAD_SCRIPT": "2.5:0x4000,30:0x0008", "GT6_PAD_SCRIPT_IMAGE2": "5:0x4000"}
    assert boot_game.press_env([(5, "cross", 2)]) == {"GT6_PAD_SCRIPT_IMAGE2": "5:0x4000"}
    # the masks are cellPad.h's: START is DIGITAL1 bit 3, CROSS DIGITAL2 bit 6
    assert boot_game.PAD_BUTTONS["start"] == 1 << 3 and boot_game.PAD_BUTTONS["cross"] == 1 << 14
    assert boot_game.PAD_BUTTONS["circle"] == 1 << 13 and boot_game.PAD_BUTTONS["select"] == 1


def test_press_reaches_the_game_and_the_report(tree, tmp_path):
    rc = boot_game.main([str(tree), "--gt6", str(fake("padenv", tmp_path)), "--until", "time",
                         "--seconds", "2", "--press", "45:cross", "--press", "5:start"])
    run = sorted((tree / "runs").iterdir())[-1]
    assert rc == 0
    out = (run / "stdout.log").read_text()
    assert "PAD_SCRIPT=5:0x0008,45:0x4000" in out
    # D50: saves and trophies go into the play folder; the port runs in the run folder.
    assert f"PS3_GAMEDATA_ROOT={tree.resolve() / 'play'}" in out
    assert f"CWD={run.resolve()}" in out
    rep = json.loads((run / "report.json").read_text())
    assert rep["presses"] == [{"image": 1, "seconds": 5.0, "button": "start"},
                              {"image": 1, "seconds": 45.0, "button": "cross"}]
    assert "Pad presses" in (run / "summary.md").read_text()


def test_bad_press_is_a_usage_error(tree, tmp_path):
    with pytest.raises(SystemExit) as e:
        boot_game.main([str(tree), "--gt6", str(fake("padenv", tmp_path)), "--press", "5:jump"])
    assert e.value.code == 2
    assert not (tree / "runs").exists() or not any((tree / "runs").iterdir())


def test_exit_spawned_image_is_reported(tree, tmp_path):
    """An image the game exit-spawns (D41) writes under spawn<n>; the report keeps both."""
    rc = boot_game.main([str(tree), "--gt6", str(fake("spawn", tmp_path)), "--until", "time",
                         "--seconds", "2", "--png"])
    run = sorted((tree / "runs").iterdir())[-1]
    rep = json.loads((run / "report.json").read_text())
    assert rc == 0 and rep["frames"] == 1 and rep["drawn_frames"] == 1
    assert len(rep["spawns"]) == 1
    sp = rep["spawns"][0]
    assert sp["image"] == 2 and sp["flipped"] and sp["frames"] == 2 and sp["drawn_frames"] == 1
    assert sp["last_keys"][-1] == "hle:cellPadInit"
    assert (run / "frames_png" / "spawn1" / "frame_000061.png").is_file()
    assert "Image 2 (after an exit-spawn" in (run / "summary.md").read_text()


def test_stop_file_reaches_spawned_images(tmp_path):
    frames = tmp_path / "frames"
    (frames / "spawn1").mkdir(parents=True)
    (frames / "spawn10").mkdir()
    (frames / "spawnx").mkdir()
    assert [d.name for d in boot_game.spawn_dirs(frames)] == ["spawn1", "spawn10"]
    (frames / "spawn1" / "frame_000001.ppm").write_bytes(b"x" * 100)
    assert boot_game._frames_bytes(frames) == 100
    boot_game._stop_dumps(frames, "bytes")
    assert (frames / boot_game.STOP_NAME).is_file() and (frames / "spawn10" / boot_game.STOP_NAME).is_file()


def _image(tree, d, sha, elf, commit="c1", patches="p1"):
    p = tree / d / "port"
    p.mkdir(parents=True)
    (p / "gt6").write_text("")
    (p / "gt6.image").write_text(json.dumps({"self": "x", "self_sha256": sha, "elf": elf,
                                             "ps3recomp_commit": commit,
                                             "ps3recomp_patches": patches}))
    return p / "gt6"


def test_images_env_lists_every_build(tree, tmp_path, monkeypatch):
    """D44, D47: each current <tree>/port-build*/port becomes "<sha>=<bin>|<elf>|<patches>"."""
    _image(tree, "port-build", "aa", "decrypted/a.elf")
    _image(tree, "port-build-tpps122", "bb", "decrypted/b.elf")
    (tree / "port-build-junk" / "port").mkdir(parents=True)   # no image: ignored
    env = boot_game.images_env(tree, "c1", "p1")
    assert env == (f"aa={tree / 'port-build/port/gt6'}|{tree / 'decrypted/a.elf'}|p1;"
                   f"bb={tree / 'port-build-tpps122/port/gt6'}|{tree / 'decrypted/b.elf'}|p1")
    assert boot_game.image_info(tree / "port-build-tpps122/port/gt6")["elf"] == "decrypted/b.elf"
    assert boot_game.image_info(tree / "port-build-junk/port/gt6") is None
    monkeypatch.setattr(boot_game, "current_patch_set", lambda: ("c1", "p1"))
    e = boot_game.build_env(tree, tmp_path, True, None)
    assert e["GT6_IMAGES"] == env


def test_stale_and_duplicate_builds_are_problems(tree):
    """D47: a build from another patch set or ps3recomp commit, or a second build of one SELF,
    is reported, and left out of GT6_IMAGES."""
    _image(tree, "port-build", "aa", "decrypted/a.elf")
    _image(tree, "port-build-old", "bb", "decrypted/b.elf", patches="p0")
    _image(tree, "port-build-oldcommit", "cc", "decrypted/c.elf", commit="c0")
    _image(tree, "port-build-twin", "aa", "decrypted/a.elf")
    current, problems = boot_game.check_images(tree, "c1", "p1")
    assert [c[0] for c in current] == ["aa"]
    assert len(problems) == 3
    assert any("port-build-old/" in p and "p0" in p for p in problems)
    assert any("port-build-oldcommit/" in p and "c0" in p for p in problems)
    assert any("both builds of the SELF aa" in p for p in problems)
    assert "bb=" not in boot_game.images_env(tree, "c1", "p1")


def test_boot_refuses_a_stale_build(tree, tmp_path, monkeypatch):
    """D47: boot() stops before launching while any build is stale."""
    gt6 = _image(tree, "port-build", "aa", str(boot_game.ELF_REL), patches="p0")
    monkeypatch.setattr(boot_game, "current_patch_set", lambda: ("c1", "p1"))
    with pytest.raises(SystemExit, match="does not match this checkout's ps3recomp patches"):
        boot_game.boot(gt6, tree, seconds=1)
    assert not (tree / "runs").exists()


def test_build_without_a_complete_image_is_a_problem(tree):
    """D47 (review m4): a port-build*/port/gt6 with no gt6.image, or one missing a field, is
    stale, not skipped."""
    _image(tree, "port-build", "aa", "decrypted/a.elf")
    (tree / "port-build-noimage" / "port").mkdir(parents=True)
    (tree / "port-build-noimage" / "port" / "gt6").write_text("")
    half = _image(tree, "port-build-half", "bb", "decrypted/b.elf")
    info = json.loads((half.parent / "gt6.image").read_text())
    del info["ps3recomp_patches"]
    (half.parent / "gt6.image").write_text(json.dumps(info))
    current, problems = boot_game.check_images(tree, "c1", "p1")
    assert [c[0] for c in current] == ["aa"]
    assert any("port-build-noimage/" in p and "no complete gt6.image" in p for p in problems)
    assert any("port-build-half/" in p and "ps3recomp_patches" in p for p in problems)


def test_edited_submodule_tree_makes_a_build_stale(tree):
    """D47 (review m4): the working-tree hash must match too, when it is known."""
    gt6 = _image(tree, "port-build", "aa", "decrypted/a.elf")
    info = json.loads((gt6.parent / "gt6.image").read_text())
    info["ps3recomp_tree"] = "t1"
    (gt6.parent / "gt6.image").write_text(json.dumps(info))
    assert boot_game.check_images(tree, "c1", "p1", "t1")[1] == []
    _, problems = boot_game.check_images(tree, "c1", "p1", "t2")
    assert len(problems) == 1 and "another ps3recomp working tree" in problems[0]


def test_tree_hash_follows_edits_and_untracked_files(tmp_path):
    sub = tmp_path / "sub"
    sub.mkdir()
    subprocess.run(["git", "init", "-q", str(sub)], check=True)
    (sub / "a.c").write_text("x\n")
    subprocess.run(["git", "-C", str(sub), "add", "a.c"], check=True)
    subprocess.run(["git", "-C", str(sub), "-c", "user.name=t", "-c", "user.email=t@t",
                    "commit", "-q", "-m", "a"], check=True)
    h0 = boot_game.ps3recomp_tree_hash(sub)
    (sub / "a.c").write_text("y\n")
    h1 = boot_game.ps3recomp_tree_hash(sub)
    (sub / "new.c").write_text("z\n")
    h2 = boot_game.ps3recomp_tree_hash(sub)
    (sub / "__pycache__").mkdir()
    (sub / "__pycache__" / "m.pyc").write_bytes(b"c")
    assert len({h0, h1, h2}) == 3 and boot_game.ps3recomp_tree_hash(sub) == h2


def test_tree_hash_python_and_cmake_agree_with_crlf(tmp_path):
    """Review M-1: port/write_image.cmake and ps3recomp_tree_hash give the same value, also
    for a diff with CRLF lines (CMake drops carriage returns from captured output, so both
    hash the diff without them) and with an untracked file."""
    import shutil
    cmake = shutil.which("cmake")
    if not cmake:
        pytest.skip("cmake not installed")
    sub = tmp_path / "sub"
    sub.mkdir()
    subprocess.run(["git", "init", "-q", str(sub)], check=True)
    (sub / "a.c").write_bytes(b"one\r\ntwo\r\n")
    subprocess.run(["git", "-C", str(sub), "add", "a.c"], check=True)
    subprocess.run(["git", "-C", str(sub), "-c", "user.name=t", "-c", "user.email=t@t",
                    "commit", "-q", "-m", "a"], check=True)
    (sub / "a.c").write_bytes(b"one\r\nTWO\r\n")
    (sub / "new.c").write_text("z\n")
    pending = tmp_path / "in.json"
    pending.write_text('{"self_sha256": "x"}\n')
    out = tmp_path / "out.json"
    stamp = tmp_path / "tree.stamp"
    subprocess.run([cmake, f"-DSUB={sub}", f"-DSTAMP={stamp}", "-P",
                    str(boot_game.REPO / "port" / "write_tree_stamp.cmake")], check=True)
    subprocess.run([cmake, f"-DSTAMP={stamp}", f"-DIN={pending}", f"-DOUT={out}", "-P",
                    str(boot_game.REPO / "port" / "write_image.cmake")], check=True)
    assert json.loads(out.read_text())["ps3recomp_tree"] == boot_game.ps3recomp_tree_hash(sub)


def test_tree_stamp_rebuilds_a_source_restored_with_its_old_time(tmp_path):
    """D72 (batch 11's stale binary): a submodule source changed, built, then copied back
    with its old modification time (`cp -p`) is older than its object, so the build tool
    alone keeps the changed object. The tree stamp (port/tree_stamp.cmake, as the port uses
    it) makes every object depend on the tree hash: the rebuilt program runs the restored
    code, and the image records the tree it was built from."""
    cmake, ninja = shutil.which("cmake"), shutil.which("ninja")
    if not (cmake and ninja):
        pytest.skip("cmake and ninja not installed")
    sub = tmp_path / "sub"
    sub.mkdir()
    subprocess.run(["git", "init", "-q", str(sub)], check=True)
    (sub / "lib.c").write_text("int value(void) { return 1; }\n")
    (sub / "CMakeLists.txt").write_text("add_library(sublib STATIC lib.c)\n")
    subprocess.run(["git", "-C", str(sub), "add", "."], check=True)
    subprocess.run(["git", "-C", str(sub), "-c", "user.name=t", "-c", "user.email=t@t",
                    "commit", "-q", "-m", "a"], check=True)
    proj = tmp_path / "proj"
    proj.mkdir()
    (proj / "main.c").write_text('#include <stdio.h>\nint value(void);\n'
                                 'int main(void) { printf("%d\\n", value()); return 0; }\n')
    (proj / "pending.json").write_text('{"self_sha256": "x"}\n')
    port = (boot_game.REPO / "port").as_posix()
    (proj / "CMakeLists.txt").write_text(f"""cmake_minimum_required(VERSION 3.24)
project(t C)
add_subdirectory("{sub.as_posix()}" sub)
add_executable(app main.c)
target_link_libraries(app PRIVATE sublib)
include("{port}/tree_stamp.cmake")
set(STAMP "${{CMAKE_BINARY_DIR}}/tree.stamp")
gt6_tree_stamp(app_tree_stamp SUB "{sub.as_posix()}" STAMP "${{STAMP}}" TARGETS app sublib)
add_custom_command(TARGET app POST_BUILD COMMAND ${{CMAKE_COMMAND}} -DSTAMP=${{STAMP}}
    -DIN=${{CMAKE_SOURCE_DIR}}/pending.json -DOUT=$<TARGET_FILE_DIR:app>/app.image
    -P "{port}/write_image.cmake")
""")
    build = tmp_path / "build"
    subprocess.run([cmake, "-S", str(proj), "-B", str(build), "-G", "Ninja"], check=True,
                   capture_output=True)

    def build_and_run():
        subprocess.run([cmake, "--build", str(build)], check=True, capture_output=True)
        image = json.loads((build / "app.image").read_text())
        return subprocess.run([str(build / "app")], capture_output=True, text=True,
                              check=True).stdout.strip(), image["ps3recomp_tree"]

    assert build_and_run() == ("1", boot_game.ps3recomp_tree_hash(sub))
    saved = tmp_path / "lib.c.saved"
    shutil.copy2(sub / "lib.c", saved)                       # the original, with its time
    old = (sub / "lib.c").stat().st_mtime - 3600
    os.utime(saved, (old, old))
    time.sleep(1.1)
    (sub / "lib.c").write_text("int value(void) { return 2; }\n")
    assert build_and_run() == ("2", boot_game.ps3recomp_tree_hash(sub))
    shutil.copy2(saved, sub / "lib.c")                       # `cp -p`: older than lib.c.o
    assert build_and_run() == ("1", boot_game.ps3recomp_tree_hash(sub))
    # Nothing changed: no rebuild, and the record stays.
    p = subprocess.run([cmake, "--build", str(build)], check=True, capture_output=True,
                       text=True)
    assert "lib.c.o" not in p.stdout


def test_tree_hash_ignores_external_diff_and_textconv(tmp_path):
    """Review M-2: a developer's diff.external or textconv driver must not change the hash
    (both hashers pass --no-ext-diff --no-textconv), or builds would differ between machines."""
    sub = tmp_path / "sub"
    sub.mkdir()
    subprocess.run(["git", "init", "-q", str(sub)], check=True)
    (sub / "a.c").write_text("x\n")
    subprocess.run(["git", "-C", str(sub), "add", "a.c"], check=True)
    subprocess.run(["git", "-C", str(sub), "-c", "user.name=t", "-c", "user.email=t@t",
                    "commit", "-q", "-m", "a"], check=True)
    (sub / "a.c").write_text("y\n")
    plain = boot_game.ps3recomp_tree_hash(sub)
    tool = tmp_path / "junk-diff.sh"
    tool.write_text("#!/bin/sh\necho junk\n")
    tool.chmod(0o755)
    (sub / ".gitattributes").write_text("*.c diff=junk\n")
    subprocess.run(["git", "-C", str(sub), "add", ".gitattributes"], check=True)
    subprocess.run(["git", "-C", str(sub), "-c", "user.name=t", "-c", "user.email=t@t",
                    "commit", "-q", "-m", "attr"], check=True)
    subprocess.run(["git", "-C", str(sub), "config", "diff.junk.textconv", str(tool)], check=True)
    subprocess.run(["git", "-C", str(sub), "config", "diff.external", str(tool)], check=True)
    assert boot_game.ps3recomp_tree_hash(sub) == plain


def test_gt6_outside_port_build_is_checked(tree, tmp_path, monkeypatch, capsys):
    """D47 (review m4): --gt6 outside port-build* is refused when its image is stale and runs
    with a warning when it has none."""
    monkeypatch.setattr(boot_game, "current_patch_set", lambda: ("c1", "p1"))
    monkeypatch.setattr(boot_game, "ps3recomp_tree_hash", lambda sub=None: "t1")
    stale = _image(tmp_path, "elsewhere", "aa", str(boot_game.ELF_REL), patches="p0")
    info = json.loads((stale.parent / "gt6.image").read_text())
    info["ps3recomp_tree"] = "t1"
    (stale.parent / "gt6.image").write_text(json.dumps(info))
    with pytest.raises(SystemExit, match="patch set p0"):
        boot_game.boot(stale, tree, seconds=1)
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20)
    assert rep["unchecked_build"] and "cannot be checked" in capsys.readouterr().err


def test_boot_refuses_a_writable_disc_layer(tree, tmp_path, monkeypatch):
    """D46: boot() stops while <tree>/dev_bdvd is writable on the host."""
    (tree / "dev_bdvd" / "PS3_GAME").mkdir(parents=True)
    (tree / "dev_bdvd" / "PS3_GAME" / "f").write_text("x")
    monkeypatch.setattr(boot_game, "current_patch_set", lambda: ("c1", "p1"))
    gt6 = fake("ok", tmp_path) if (FIX / "ok.py").exists() else tmp_path / "gt6"
    try:
        with pytest.raises(SystemExit, match="must be read-only"):
            boot_game.boot(gt6, tree, seconds=1)
        for p in [tree / "dev_bdvd" / "PS3_GAME" / "f", tree / "dev_bdvd" / "PS3_GAME", tree / "dev_bdvd"]:
            p.chmod(0o555 if p.is_dir() else 0o444)
        assert boot_game.disc_layer_writable(tree) is None
    finally:
        for p in [tree / "dev_bdvd", tree / "dev_bdvd" / "PS3_GAME", tree / "dev_bdvd" / "PS3_GAME" / "f"]:
            p.chmod(0o755 if p.is_dir() else 0o644)


def test_no_matching_build_and_stale_lines_are_reported():
    """D47: the port's "[image] no-matching-build" and "stale-build" lines reach report.json."""
    sha = "ab" * 32
    err = f"x\n[image] no-matching-build sha256={sha}: the play folder...\n[image] stale-build /b/gt6\n"
    assert boot_game.NO_BUILD_RE.findall(err) == [sha]
    assert boot_game.STALE_RE.findall(err) == ["/b/gt6"]


# ---- the runs/ cap (D78) -------------------------------------------------------------

GB = 10**9   # the cap is 40 GB as Finder counts (M22): decimal gigabytes


def make_runs(tree, names, sizes=None):
    """Run folders with a report.json each; sizes (GB per run) are faked through runs_bytes."""
    runs = tree / "runs"
    for n in names:
        (runs / n).mkdir(parents=True)
        (runs / n / "report.json").write_text("{}")
    return runs


def fake_sizes(monkeypatch, runs, sizes):
    """runs_bytes(): sizes[name] for a run folder (0 once deleted), the sum for runs/ itself."""
    def rb(path):
        path = Path(path)
        if path == runs:
            return sum(rb(runs / n) for n in sizes)
        return sizes.get(path.name, 0) * GB if path.exists() else 0
    monkeypatch.setattr(boot_game, "runs_bytes", rb)


def empty_repo(tmp_path):
    r = tmp_path / "repo"
    (r / "docs").mkdir(parents=True, exist_ok=True)
    return r


def test_cap_is_forty_gb():
    # Ruling M22: 40 GB as Finder shows it (40,000,000,000 bytes), not 40 GiB.
    assert boot_game.RUNS_CAP_BYTES == 40 * 10**9 == 40_000_000_000


def test_cap_deletes_oldest_unprotected_first(tree, tmp_path, monkeypatch):
    names = [f"202610{d:02d}-120000" for d in range(1, 6)]
    runs = make_runs(tree, names)
    # 12 GB each, not the brief's 15: five 15 GB runs need three deleted to reach 40 GB.
    fake_sizes(monkeypatch, runs, {n: 12 for n in names})
    res = boot_game.enforce_runs_cap(tree, repo=empty_repo(tmp_path))
    assert res["before"] == 60 * GB and res["after"] == 36 * GB
    assert res["removed_runs"] == names[:2] and not res["over_cap"]
    assert sorted(p.name for p in runs.iterdir()) == names[2:]


def test_cap_never_deletes_doc_verdict_or_install_runs(tree, tmp_path, monkeypatch):
    docd, verd, inst, plain = ("20261001-120000", "20261002-120000", "20261003-120000",
                               "20261004-120000")
    runs = make_runs(tree, [docd, verd, inst, plain])
    (runs / verd / "verdict.json").write_text("{}")
    (tree / "play-a").mkdir()
    (tree / "play-a" / "prepare.json").write_text(json.dumps({"booted": inst}))
    repo = empty_repo(tmp_path)
    (repo / "docs" / "x.md").write_text(f"see run {docd} for the page\n")
    fake_sizes(monkeypatch, runs, {n: 20 for n in (docd, verd, inst, plain)})
    assert boot_game.protected_runs(tree, repo) == {docd, verd, inst}
    res = boot_game.enforce_runs_cap(tree, repo=repo)
    assert res["removed_runs"] == [plain] and res["over_cap"] is True
    assert sorted(p.name for p in runs.iterdir()) == sorted([docd, verd, inst])


def test_protected_runs_reads_readme_claude_md_and_docs_not_superpowers(tree, tmp_path):
    repo = empty_repo(tmp_path)
    (repo / "README.md").write_text("run 20261001-000001")
    (repo / "CLAUDE.md").write_text("run 20261001-000002")
    (repo / "docs" / "deep").mkdir()
    (repo / "docs" / "deep" / "a.md").write_text("run 20261001-000003")
    (repo / ".superpowers" / "sdd").mkdir(parents=True)
    (repo / ".superpowers" / "sdd" / "r.md").write_text("run 20261001-000004")  # scratch
    (repo / "docs" / "notes.txt").write_text("run 20261001-000005")   # not markdown
    assert boot_game.protected_runs(tree, repo) == {f"20261001-00000{i}" for i in range(1, 4)}


PPM = b"P6\n2 2\n255\n" + bytes(12)


def put_frames(run, ppm_only=("a",), both=()):
    (run / "frames").mkdir(exist_ok=True)
    (run / "frames_png").mkdir(exist_ok=True)
    for n in ppm_only:
        (run / "frames" / f"{n}.ppm").write_bytes(PPM)
    for n in both:
        (run / "frames" / f"{n}.ppm").write_bytes(PPM)
        (run / "frames_png" / f"{n}.png").write_bytes(b"n")


def test_cap_strips_ppm_of_doc_only_runs_before_deleting_anything_else(tree, tmp_path, monkeypatch):
    docd, verd, inst, plain = ("20261001-120000", "20261002-120000", "20261003-120000",
                               "20261004-120000")
    runs = make_runs(tree, [docd, verd, inst, plain])
    (runs / verd / "verdict.json").write_text("{}")
    (tree / "play-a").mkdir()
    (tree / "play-a" / "prepare.json").write_text(json.dumps({"booted": inst}))
    for n in (docd, verd, inst):
        put_frames(runs / n, ppm_only=("a",), both=("b",))
        (runs / n / "summary.md").write_text("s")
    repo = empty_repo(tmp_path)
    (repo / "docs" / "x.md").write_text(f"run {docd}")
    held = {}
    real = boot_game.runs_bytes
    def rb(p):
        p = Path(p)
        if p == runs:     # over the cap until the doc-only run's ppm are gone
            return 40 * GB + (10**6 if (runs / docd / "frames" / "a.ppm").exists() else 0)
        return real(p)
    monkeypatch.setattr(boot_game, "runs_bytes", rb)
    res = boot_game.enforce_runs_cap(tree, repo=repo)
    assert not (runs / docd / "frames" / "a.ppm").exists()      # ppm without a png: gone
    assert not (runs / docd / "frames" / "b.ppm").exists()
    assert (runs / docd / "frames_png" / "b.png").exists() and (runs / docd / "summary.md").exists()
    assert (runs / docd / "report.json").exists()
    for n in (verd, inst):    # stage 2 never touches them (a png-less ppm stays; b.ppm has a
        assert (runs / n / "frames" / "a.ppm").exists()   # png twin and went in stage 1)
        assert (runs / n / "frames_png" / "b.png").exists() and (runs / n / "summary.md").exists()
    assert (runs / plain).is_dir() or res["removed_runs"] == [plain]
    assert not res["over_cap"]


def test_doc_only_strip_stops_as_soon_as_under_cap_oldest_first(tree, tmp_path, monkeypatch):
    names = ["20261001-120000", "20261002-120000"]
    runs = make_runs(tree, names)
    for n in names:
        put_frames(runs / n, ppm_only=("a",))
    repo = empty_repo(tmp_path)
    (repo / "docs" / "x.md").write_text(" ".join(names))
    monkeypatch.setattr(boot_game, "runs_bytes", lambda p: 40 * GB + (
        1 if Path(p) == runs and (runs / names[0] / "frames" / "a.ppm").exists() else 0)
        if Path(p) == runs else 0)
    res = boot_game.enforce_runs_cap(tree, repo=repo)
    assert not (runs / names[0] / "frames" / "a.ppm").exists()
    assert (runs / names[1] / "frames" / "a.ppm").exists()
    assert not res["over_cap"] and res["removed_runs"] == []


def test_doc_only_strip_spares_the_current_run(tree, tmp_path, monkeypatch):
    n = "20261001-120000"
    runs = make_runs(tree, [n])
    put_frames(runs / n, ppm_only=("a",))
    repo = empty_repo(tmp_path)
    (repo / "docs" / "x.md").write_text(n)
    monkeypatch.setattr(boot_game, "runs_bytes", lambda p: 50 * GB)
    res = boot_game.enforce_runs_cap(tree, repo=repo, keep={n})
    assert (runs / n / "frames" / "a.ppm").exists() and res["over_cap"]


def test_boot_refuses_when_only_protected_runs_exceed_cap(tree, tmp_path, monkeypatch):
    big, small = "20261001-120000", "20261002-120000"
    runs = make_runs(tree, [big, small])
    for n in (big, small):
        (runs / n / "verdict.json").write_text("{}")
    fake_sizes(monkeypatch, runs, {big: 30, small: 20})
    with pytest.raises(SystemExit) as e:
        boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20)
    msg = str(e.value)
    assert big in msg and small in msg and msg.index(big) < msg.index(small)
    assert (runs / big).is_dir() and (runs / small).is_dir()      # nothing deleted
    assert sorted(p.name for p in runs.iterdir()) == [big, small]  # and no new run started


def test_cap_strips_ppm_with_png_first(tree, tmp_path, monkeypatch):
    old, new = "20261001-120000", "20261002-120000"
    runs = make_runs(tree, [old, new])
    (runs / old / "frames").mkdir()
    (runs / old / "frames_png").mkdir()
    (runs / old / "frames" / "frame_000001.ppm").write_bytes(b"p" * 1000)
    (runs / old / "frames_png" / "frame_000001.png").write_bytes(b"n")
    (runs / old / "frames" / "frame_000002.ppm").write_bytes(b"p" * 1000)
    real = boot_game.runs_bytes
    # Over the cap until the one ppm with a png is gone.
    monkeypatch.setattr(boot_game, "runs_bytes", lambda p: (
        40 * GB + (1 if (runs / old / "frames" / "frame_000001.ppm").exists() else 0)
        if Path(p) == runs else real(p)))
    res = boot_game.enforce_runs_cap(tree, repo=empty_repo(tmp_path))
    assert not (runs / old / "frames" / "frame_000001.ppm").exists()
    assert (runs / old / "frames" / "frame_000002.ppm").exists()
    assert (runs / old / "frames_png" / "frame_000001.png").exists()
    assert res["removed_ppm"] == 1 and res["removed_runs"] == [] and not res["over_cap"]
    assert (runs / old).is_dir() and (runs / new).is_dir()


def test_cap_keeps_the_current_run(tree, tmp_path, monkeypatch):
    names = ["20261001-120000", "20261002-120000", "20261003-120000"]
    runs = make_runs(tree, names)
    (runs / names[0] / "frames").mkdir()
    (runs / names[0] / "frames_png").mkdir()
    (runs / names[0] / "frames" / "f.ppm").write_bytes(b"p")
    (runs / names[0] / "frames_png" / "f.png").write_bytes(b"n")
    fake_sizes(monkeypatch, runs, {n: 30 for n in names})
    res = boot_game.enforce_runs_cap(tree, repo=empty_repo(tmp_path), keep={names[0]})
    assert names[0] not in res["removed_runs"] and (runs / names[0]).is_dir()
    assert (runs / names[0] / "frames" / "f.ppm").exists()      # not even stripped
    assert res["removed_runs"] == names[1:] and res["over_cap"] is False   # 90 -> 30 GB


def test_cap_reserve_counts_against_the_cap(tree, tmp_path, monkeypatch):
    names = ["20261001-120000", "20261002-120000"]
    runs = make_runs(tree, names)
    fake_sizes(monkeypatch, runs, {n: 19 for n in names})
    assert boot_game.enforce_runs_cap(tree, repo=empty_repo(tmp_path))["removed_runs"] == []
    res = boot_game.enforce_runs_cap(tree, repo=empty_repo(tmp_path), reserve=3 * GB)
    assert res["removed_runs"] == names[:1]


def test_runs_bytes_counts_allocated_blocks_and_skips_symlinks(tmp_path):
    runs = tmp_path / "runs"
    (runs / "a").mkdir(parents=True)
    f = runs / "a" / "f"
    f.write_bytes(b"x" * 10000)
    outside = tmp_path / "outside"
    outside.write_bytes(b"y" * 1000000)
    (runs / "link").symlink_to(outside)
    n = boot_game.runs_bytes(runs)
    assert n >= f.stat().st_blocks * 512 and n < 1000000


def test_boot_enforces_the_cap_and_reports_it(tree, tmp_path):
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20)
    cap = rep["runs_cap"]
    assert set(cap) == {"before", "after", "removed_ppm", "converted_ppm", "removed_runs",
                       "over_cap"}
    assert cap["over_cap"] is False


def test_prune_flag_keeps_protected_runs(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 0.5)
    monkeypatch.setenv("FAKE_FRAME", "1")
    names = [f"200001{d:02d}-000000" for d in range(1, 13)]
    runs = make_runs(tree, names)
    (runs / names[0] / "verdict.json").write_text("{}")
    assert boot_game.main([str(tree), "--gt6", str(fake("flip", tmp_path)), "--prune"]) == 0
    left = sorted(p.name for p in runs.iterdir())
    assert names[0] in left and (runs / names[0] / "verdict.json").is_file()
    assert len(left) == 11 and not left[-1].startswith("2000")   # 10 unprotected + the protected


def test_prune_runs_skip_argument(tree):
    names = [f"202610{d:02d}-120000" for d in range(1, 8)]
    runs = make_runs(tree, names)
    removed = boot_game.prune_runs(runs, keep=2, skip={names[0]})
    assert sorted(p.name for p in removed) == names[1:5]
    assert (runs / names[0]).is_dir()


def test_reuse_warning_on_installed_clone_does_not_suggest_force(tree, tmp_path, capsys):
    clone = tree / "play-clone"
    clone.mkdir()
    (clone / "prepare.json").write_text(json.dumps({"booted": "20261028-063057"}))
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20, play="play-clone")
    err = capsys.readouterr().err
    summary = (Path(rep["run"]) / "summary.md").read_text()
    assert rep["play_reused"] == "20261028-063057"
    assert "clone of an installed folder" in err and "new clone" in err
    assert "clone of an installed folder" in summary
    assert "--force" not in err and "--force" not in summary


def test_reuse_advice_without_an_install_keeps_the_force_advice():
    assert "--force" in boot_game.reuse_advice({})
    assert "--force" not in boot_game.reuse_advice({"booted": "20261028-063057"})


def test_doc_only_stage_converts_a_lone_ppm_to_png_then_deletes_it(tree, tmp_path, monkeypatch):
    n = "20261001-120000"
    runs = make_runs(tree, [n])
    put_frames(runs / n, ppm_only=("lone",))
    repo = empty_repo(tmp_path)
    (repo / "docs" / "x.md").write_text(n)
    monkeypatch.setattr(boot_game, "runs_bytes", lambda p: 50 * GB if (
        runs / n / "frames" / "lone.ppm").exists() else 1)
    res = boot_game.enforce_runs_cap(tree, repo=repo)
    assert (runs / n / "frames_png" / "lone.png").is_file()
    assert not (runs / n / "frames" / "lone.ppm").exists()
    assert res["converted_ppm"] == 1 and res["removed_ppm"] == 1


def test_doc_only_stage_keeps_a_ppm_it_cannot_convert(tree, tmp_path, monkeypatch):
    n = "20261001-120000"
    runs = make_runs(tree, [n])
    put_frames(runs / n, ppm_only=("lone",))
    repo = empty_repo(tmp_path)
    (repo / "docs" / "x.md").write_text(n)
    monkeypatch.setattr(boot_game, "runs_bytes", lambda p: 50 * GB)
    monkeypatch.setattr(boot_game, "_ppm_to_png", lambda a, b: False)
    res = boot_game.enforce_runs_cap(tree, repo=repo)
    assert (runs / n / "frames" / "lone.ppm").exists() and res["converted_ppm"] == 0


# Task 1 review fixes (I-1, M-1 to M-4).

def test_reused_play_folder_keeps_protecting_its_earlier_runs(tree, tmp_path):
    """I-1: a boot appends to prepare.json "boots" (booted stays the latest), so the install
    run a clone names stays protected after the clone is booted again."""
    inst = "20261028-063057"
    clone = tree / "play-clone"
    clone.mkdir()
    (clone / "prepare.json").write_text(json.dumps({"booted": inst}))   # old single-value record
    r1 = Path(boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20,
                             play="play-clone")["run"]).name
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20, play="play-clone")
    r2 = Path(rep["run"]).name
    rec = json.loads((clone / "prepare.json").read_text())
    assert rec["booted"] == r2 and rec["boots"] == [inst, r1, r2]
    assert rep["play_reused"] == r1
    assert {inst, r1, r2} <= boot_game.hard_protected_runs(tree)


def test_cap_does_not_follow_symlinked_frame_folders(tree, tmp_path, monkeypatch):
    """M-1: a symlinked frames/ or frames_png/ is never followed (stage 1 or 2)."""
    a, b = "20261001-120000", "20261002-120000"
    runs = make_runs(tree, [a, b])
    out = tmp_path / "outside"
    (out / "frames").mkdir(parents=True)
    (out / "frames_png").mkdir()
    (out / "frames" / "f.ppm").write_bytes(PPM)
    (out / "frames_png" / "f.png").write_bytes(b"n")
    (runs / a / "frames").symlink_to(out / "frames")
    (runs / a / "frames_png").symlink_to(out / "frames_png")
    put_frames(runs / b, ppm_only=("g",))
    (runs / b / "frames_png").rmdir()
    (runs / b / "frames_png").symlink_to(out / "frames_png")
    repo = empty_repo(tmp_path)
    (repo / "docs" / "x.md").write_text(f"{a} {b}")
    monkeypatch.setattr(boot_game, "runs_bytes", lambda p: 50 * GB)
    boot_game.enforce_runs_cap(tree, repo=repo)
    assert (out / "frames" / "f.ppm").exists()
    assert (runs / b / "frames" / "g.ppm").exists() and not (out / "frames_png" / "g.png").exists()


def test_empty_png_is_not_a_twin(tree, tmp_path, monkeypatch):
    """M-2: a zero-byte PNG (a failed conversion) does not let the ppm go."""
    n, d = "20261001-120000", "20261002-120000"
    runs = make_runs(tree, [n, d])
    for r in (n, d):
        put_frames(runs / r, ppm_only=("a",))
        (runs / r / "frames_png" / "a.png").write_bytes(b"")
    (runs / n / "verdict.json").write_text("{}")
    repo = empty_repo(tmp_path)
    (repo / "docs" / "x.md").write_text(d)
    monkeypatch.setattr(boot_game, "runs_bytes", lambda p: 50 * GB)
    monkeypatch.setattr(boot_game, "_ppm_to_png", lambda a, b: False)
    boot_game.enforce_runs_cap(tree, repo=repo)
    assert (runs / n / "frames" / "a.ppm").exists()     # stage 1 kept it
    assert (runs / d / "frames" / "a.ppm").exists()     # stage 2 tried to convert, failed, kept


def test_reuse_text_is_neutral_about_an_install():
    """M-3: a folder used before is not claimed to be an installed clone."""
    s = boot_game.reuse_advice({"booted": "20261029-000000"})
    assert "used before" in s and "new clone" in s and "--force" not in s


def test_cap_refusal_wording_and_other_files(tree, tmp_path, monkeypatch):
    """M-4: the refusal does not claim the frame data is gone and names other files in runs/."""
    n = "20261001-120000"
    runs = make_runs(tree, [n])
    (runs / n / "verdict.json").write_text("{}")
    (runs / "stray.bin").write_bytes(b"x" * 100000)
    msg = boot_game.cap_refusal(tree, boot_game.RUNS_CAP_BYTES, repo=empty_repo(tmp_path))
    assert "already gone" not in msg and "where possible" in msg
    assert "other files in runs/" in msg and n in msg


# Task 2 (D79): held presses with pressure, stick timeline, pad clock, frame rate.

def test_parse_hold_and_stick():
    assert boot_game.parse_hold("45+20:cross") == (45.0, 20.0, "cross", None, 1)
    assert boot_game.parse_hold("2@45.5+2.5:R2@200") == (45.5, 2.5, "r2", 200, 2)
    assert boot_game.parse_hold("0+1:square@0") == (0.0, 1.0, "square", 0, 1)
    for bad in ("45:cross", "45+0:cross", "45+-1:cross", "45+20:jump", "45+20:cross@256",
                "45+20:cross@-1", "45+20:cross@x", "45+20:start@100", "0@45+20:cross",
                "x@45+20:cross", "nan+1:cross", "1+inf:cross", "-1+2:cross", "+2:cross",
                "45+20"):
        with pytest.raises(ValueError):
            boot_game.parse_hold(bad)
    assert boot_game.parse_stick("100+30:128,0,128,128") == (100.0, 30.0, (128, 0, 128, 128), 1)
    assert boot_game.parse_stick("2@1+2:0,255,30,200") == (1.0, 2.0, (0, 255, 30, 200), 2)
    for bad in ("100:128,0,128,128", "100+30:128,0,128", "100+30:128,0,128,256",
                "100+30:128,0,128,-1", "100+30:a,0,128,128", "100+0:128,128,128,128",
                "0@1+2:128,128,128,128", "inf+2:128,128,128,128", "100+30:128,0,128,128,5"):
        with pytest.raises(ValueError):
            boot_game.parse_stick(bad)


def test_hold_and_stick_env_per_image():
    """Each image gets only its own presses, holds and sticks; holds carry duration and
    pressure in PAD_SCRIPT, sticks are PAD_STICK segments lx,ly,rx,ry,start,end (patch 0052)."""
    env = boot_game.press_env(
        [(30, "start", 1), (5, "cross", 2)],
        holds=[(45, 20, "cross", None, 1), (10, 2.5, "r2", 200, 1), (7, 1, "l2", 90, 2)],
        sticks=[(100, 30, (128, 0, 128, 128), 1), (50, 5, (0, 128, 128, 128), 1),
                (3, 4, (255, 128, 128, 128), 2)])
    assert env == {
        "PAD_SCRIPT": "10+2.5:0x0200@200,30:0x0008,45+20:0x4000",
        "PAD_STICK": "0,128,128,128,50,55;128,0,128,128,100,130",
        "GT6_PAD_SCRIPT_IMAGE2": "5:0x4000,7+1:0x0100@90",
        "GT6_PAD_STICK_IMAGE2": "255,128,128,128,3,7"}
    # old callers: presses only
    assert boot_game.press_env([(5, "cross", 1)]) == {"PAD_SCRIPT": "5:0x4000"}
    assert boot_game.press_env([], sticks=[(1, 1, (1, 2, 3, 4), 1)]) == {
        "PAD_STICK": "1,2,3,4,1,2"}


def test_shell_pad_stick_and_file_do_not_reach_the_game(tree, tmp_path, monkeypatch):
    """D77 for every new variable: a PAD_STICK, PAD_FILE, PAD_CLOCK or GT6_PAD_STICK_IMAGE<n>
    left in the shell never reaches the game; only --hold/--stick/--pad-clock set them."""
    for k, v in (("PAD_STICK", "128,0,128,128"), ("PAD_FILE", "/tmp/pad.txt"),
                 ("PAD_CLOCK", "flips"), ("GT6_PAD_STICK_IMAGE2", "0,0,0,0,0,9"),
                 ("GT6_PAD_SCRIPT_IMAGE3", "1+9:0x4000"), ("YDKJ_INJECT_PAD", "1"),
                 ("YDKJ_PAD_BTN", "0x0008"), ("YDKJ_PAD_DELAY", "5")):
        monkeypatch.setenv(k, v)
    env = boot_game.build_env(tree, tmp_path, True, None)
    assert not [k for k in env if k.startswith(("PAD_", "GT6_PAD_")) and k != "PAD_NO_HOST"]
    assert not [k for k in env if k.startswith("YDKJ_")]   # review M-2: the pulse injector
    env = boot_game.build_env(tree, tmp_path, True, boot_game.press_env(
        [], sticks=[(1, 2, (1, 2, 3, 4), 1)]))
    assert env["PAD_STICK"] == "1,2,3,4,1,3" and "PAD_FILE" not in env
    assert "GT6_PAD_STICK_IMAGE2" not in env and "PAD_CLOCK" not in env
    # through main(): the run's own values only
    rc = boot_game.main([str(tree), "--gt6", str(fake("padenv", tmp_path)), "--until", "time",
                         "--seconds", "2"])
    out = (sorted((tree / "runs").iterdir())[-1] / "stdout.log").read_text()
    assert rc == 0 and "PAD_STICK=<unset>" in out and "GT6_PAD_STICK_IMAGE2=<unset>" in out
    assert "PAD_CLOCK=seconds" in out


def test_hold_stick_and_clock_reach_the_game_and_the_report(tree, tmp_path):
    rc = boot_game.main([str(tree), "--gt6", str(fake("padenv", tmp_path)), "--until", "time",
                         "--seconds", "2", "--press", "5:start", "--hold", "300+20:cross",
                         "--hold", "2@10+3:r2@128", "--stick", "310+5:255,128,128,128",
                         "--pad-clock", "flips"])
    run = sorted((tree / "runs").iterdir())[-1]
    assert rc == 0
    out = (run / "stdout.log").read_text()
    assert "PAD_SCRIPT=5:0x0008,300+20:0x4000" in out
    assert "PAD_STICK=255,128,128,128,310,315" in out
    assert "GT6_PAD_SCRIPT_IMAGE2=10+3:0x0200@128" in out and "PAD_CLOCK=flips" in out
    rep = json.loads((run / "report.json").read_text())
    assert rep["pad_clock"] == "flips"
    assert rep["holds"] == [
        {"image": 1, "start": 300.0, "duration": 20.0, "button": "cross", "pressure": None},
        {"image": 2, "start": 10.0, "duration": 3.0, "button": "r2", "pressure": 128}]
    assert rep["sticks"] == [{"image": 1, "start": 310.0, "duration": 5.0,
                              "axes": [255, 128, 128, 128]}]
    s = (run / "summary.md").read_text()
    assert "Pad holds" in s and "Stick segments" in s and "Pad clock: flips" in s
    with pytest.raises(SystemExit) as e:
        boot_game.main([str(tree), "--gt6", str(fake("padenv", tmp_path)), "--hold", "5:cross"])
    assert e.value.code == 2


def test_fps_report_median_and_p10():
    r = boot_game.fps_report([[0, 0], [5, 300], [10, 320], [15, 620]])
    assert r["median"] == 60 and r["windows"] == 3 and r["max"] == 60
    assert r["p10"] == pytest.approx(15.2)
    # a window with no present is not counted (the game was loading or stopped)
    r = boot_game.fps_report([[0, 0], [5, 0], [10, 50], [15, 50]])
    assert r == {"median": 10.0, "p10": 10.0, "max": 10.0, "windows": 1}
    assert boot_game.fps_report([]) == {"median": None, "p10": None, "max": None, "windows": 0}
    assert boot_game.fps_report([[0, 0]])["windows"] == 0


def test_fps_written_to_report_and_summary(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FPS_EVERY", 0.5)
    rc = boot_game.main([str(tree), "--gt6", str(fake("series", tmp_path)), "--until", "time",
                         "--seconds", "3"])
    run = sorted((tree / "runs").iterdir())[-1]
    rep = json.loads((run / "report.json").read_text())
    assert rc == 0                                 # the series fixture times out cleanly
    s = rep["fps_samples"]
    assert s[0] == [0.0, 0] and len(s) >= 4
    assert all(b[0] > a[0] and b[1] >= a[1] for a, b in zip(s, s[1:]))
    # The series fake writes one present and then sleeps 0.05 s, so it cannot exceed 20 a second
    # however idle the machine; under load it only gets slower, so the floor is "it ran" (review
    # M-3). The exact values are pinned by the fps_report comparison below and its own tests.
    assert rep["fps"]["windows"] >= 3 and 0 < rep["fps"]["median"] <= 21
    assert rep["fps"] == boot_game.fps_report(s)
    assert "presents a second: median" in (run / "summary.md").read_text().lower()


def test_wants_trace_dump():
    assert boot_game.wants_trace_dump({"PS3_FIBER_TRACE": "2000"})
    assert not boot_game.wants_trace_dump({"PS3_FIBER_TRACE": "0"})
    assert not boot_game.wants_trace_dump({"PS3_FIBER_TRACE": ""})
    assert not boot_game.wants_trace_dump({})


def test_traced_run_is_asked_for_its_dump_before_the_kill(tree, tmp_path, monkeypatch):
    """A SIGKILL skips the child's exit dump, so the harness sends SIGUSR1 first (D80)."""
    monkeypatch.setattr(boot_game, "TRACE_DUMP_WAIT", 1.0)
    rep = boot_game.boot(fake("trace", tmp_path), tree, seconds=2, idle=30, until="time",
                         env={"PS3_FIBER_TRACE": "10"})
    assert rep["outcome"] == "timeout"
    assert pid_gone(rep["pid"])
    err = (Path(rep["run"]) / "stderr.log").read_text()
    assert "[cellFiber] trace end: 1 events" in err


def test_untraced_run_gets_no_sigusr1(tree, tmp_path):
    rep = boot_game.boot(fake("trace", tmp_path), tree, seconds=2, idle=30, until="time")
    assert rep["outcome"] == "timeout"
    assert "trace end" not in (Path(rep["run"]) / "stderr.log").read_text()


def test_pad_poll_watch_finds_the_line_across_reads(tmp_path):
    """Review M-4: the first pad poll is found even when it is split across two reads."""
    log = tmp_path / "stdout.log"
    log.write_bytes(b"noise\n[cellPad] GetData pol")
    w = boot_game.PadPollWatch(log)
    assert not w.seen()
    with open(log, "ab") as f:
        f.write(b"ling begins (port 0)\n")
    assert w.seen()
    assert not boot_game.PadPollWatch(tmp_path / "missing.log").seen()


def test_first_pad_poll_in_report_and_summary(tree, tmp_path, monkeypatch):
    monkeypatch.setenv("FAKE_PAD_POLL", "1")
    rc = boot_game.main([str(tree), "--gt6", str(fake("series", tmp_path)), "--until", "time",
                         "--seconds", "2"])
    run = sorted((tree / "runs").iterdir())[-1]
    rep = json.loads((run / "report.json").read_text())
    assert rc == 0
    assert rep["first_pad_poll_s"] is not None and 0 <= rep["first_pad_poll_s"] < 2
    assert "First pad poll" in (run / "summary.md").read_text()


def test_gcm_settings_from_the_shell_are_recorded(tree, tmp_path, monkeypatch):
    """D77, D82 (batch 1 review M-1): a GCM_* variable left in the shell changes the run (the port
    keeps a caller's GCM_SEMA_ACQUIRE), so the report names it."""
    monkeypatch.setenv("GCM_SEMA_ACQUIRE", "0")
    monkeypatch.setenv("GCM_SEMA_ACQUIRE_MS", "250")
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20)
    assert rep["gcm_env"] == {"GCM_SEMA_ACQUIRE": "0", "GCM_SEMA_ACQUIRE_MS": "250"}
    assert "GCM_SEMA_ACQUIRE=0" in (Path(rep["run"]) / "summary.md").read_text()
    monkeypatch.delenv("GCM_SEMA_ACQUIRE")
    monkeypatch.delenv("GCM_SEMA_ACQUIRE_MS")
    rep = boot_game.boot(fake("crash", tmp_path), tree, seconds=30, idle=20)
    assert rep["gcm_env"] == {}


def test_sema_give_ups_are_counted():
    """D82: every ACQUIRE the bound ended is one stderr line (patch 0056); the report counts them."""
    err = ("[SEMA] acquire off=0xFE0 == 0x00000000 gave up after 5001 ms (label 0x00000001), give-up 1\n"
           "other\n"
           "[SEMA] acquire off=0xFE0 == 0x00000000 gave up after 5000 ms (label 0x00000001), give-up 2\n")
    assert boot_game.sema_giveups(err) == 2
    assert boot_game.sema_giveups("") == 0


def test_surface_reads_take_the_last_totals():
    """D87 (patch 0064): the engine logs running totals of its reads of part of another colour
    surface every 600 presents; the report keeps the last line's numbers."""
    err = ("[rsx engine] surface reads after 600 frames: s 10 i 2,"
           " i to guest memory: stale 1 in_step 0 failed 0, cube 0\n"
           "other\n"
           "[rsx engine] surface reads after 1200 frames: s 25 i 7,"
           " i to guest memory: stale 3 in_step 4 failed 1, cube 9\n")
    assert boot_game.surface_reads(err) == {"frames": 1200, "s": 25, "i": 7, "i_stale": 3,
                                            "i_in_step": 4, "i_failed": 1, "cube": 9,
                                            "db": None, "db_taken": None,
                                            "db_stores": None, "db_stores_taken": None,
                                            "border": None, "border_stored": None,
                                            "border_bytes": None, "border_guest": None,
                                            "border_clean": None, "border_refused": None,
                                            "border_plain": None}
    assert boot_game.surface_reads("") is None
    # 0069 (D98): reads of a display buffer, and those that took its guest writes first.
    newer = ("[rsx engine] surface reads after 600 frames: s 10 i 2,"
             " i to guest memory: stale 1 in_step 0 failed 0, cube 0,"
             " display buffer 40 taken 12, stores 9 taken 3\n")
    got = boot_game.surface_reads(newer)
    assert got["db"] == 40 and got["db_taken"] == 12 and got["cube"] == 0
    assert got["db_stores"] == 9 and got["db_stores_taken"] == 3
    assert got["border"] is None
    # 0078 (D115): border-texture binds, stores of surface rows first, their bytes, and those
    # left to guest memory.
    b = boot_game.surface_reads(newer.rstrip("\n") + ", border 7 stored 2 bytes 69632 guest 5\n")
    assert (b["border"], b["border_stored"], b["border_bytes"], b["border_guest"]) == (7, 2, 69632, 5)
    assert b["db_stores_taken"] == 3
    # 0080 (D116): already stored since the last redraw, surface refused, no surface.
    c = boot_game.surface_reads(newer.rstrip("\n")
                                + ", border 9 stored 2 bytes 4096 clean 3 refused 1 plain 3\n")
    assert (c["border_clean"], c["border_refused"], c["border_plain"]) == (3, 1, 3)
    assert c["border_guest"] is None and c["border_stored"] == 2


def test_draw_drops_take_the_last_totals():
    """D93 (patch 0065): the engine logs running totals of the guest draws it drops before the
    backend, by reason, every 600 presents; the report keeps the last line's numbers."""
    err = ("[rsx engine] draws dropped after 600 frames: fetch 1 mixed 0 topology 0 empty 0"
           " target 0 pipeline 2 texture 0\n"
           "[rsx engine] draws dropped after 1200 frames: fetch 5 mixed 1 topology 2 empty 3"
           " target 4 pipeline 6 texture 7, pipelines 4096\n")
    assert boot_game.draw_drops(err) == {"frames": 1200, "fetch": 5, "mixed": 1, "topology": 2,
                                         "empty": 3, "target": 4, "pipeline": 6, "texture": 7,
                                         "pipelines": 4096, "memory": None,
                                         "shared_surfaces": None, "stale_siblings": None}
    # A line from the first 0065 build, before the pipeline count was added.
    old = ("[rsx engine] draws dropped after 600 frames: fetch 0 mixed 0 topology 0 empty 0"
           " target 0 pipeline 9 texture 0\n")
    assert boot_game.draw_drops(old)["pipelines"] is None
    assert boot_game.draw_drops("") is None
    # 0066: host-memory drops and the surfaces made beside another format's (D94).
    new = ("[rsx engine] draws dropped after 600 frames: fetch 0 mixed 0 topology 0 empty 0"
           " target 0 pipeline 0 texture 0, pipelines 812, memory 2, shared surfaces 3\n")
    got = boot_game.draw_drops(new)
    assert got["pipelines"] == 812 and got["memory"] == 2 and got["shared_surfaces"] == 3


def test_draw_health_warns_on_drops_full_tables_and_gives_memory():
    """Batch 6 review M-4: a nonzero drop count or a "table full" line is a bold warning in
    summary.md, and the Metal backend's memory line is reported (patch 0066)."""
    err = ("[rsx engine] draws dropped after 600 frames: fetch 0 mixed 0 topology 0 empty 0"
           " target 0 pipeline 7 texture 0, pipelines 32768, memory 0, shared surfaces 1\n"
           "[metal] pipeline table full (32768)\n"
           "[metal] pipeline table full (32768)\n"
           "[rsx engine] zeta table full: evicting the least recently used\n"
           "[metal] memory after 600 presents: device 812 MB, footprint 2048 MB\n"
           "[metal] memory after 1200 presents: device 900 MB, footprint 2100 MB\n")
    assert boot_game.table_full(err) == ["[metal] pipeline table full (32768)",
                                         "[rsx engine] zeta table full: evicting the least"
                                         " recently used"]
    assert boot_game.gpu_memory(err) == {"presents": 1200, "device_mb": 900,
                                         "footprint_mb": 2100}
    rep = {"draw_drops": boot_game.draw_drops(err), "table_full": boot_game.table_full(err),
           "gpu_memory": boot_game.gpu_memory(err)}
    lines = boot_game.draw_health_lines(rep)
    assert any(l.startswith("- **Warning: 7 guest draws dropped") for l in lines)
    assert any(l.startswith("- **Warning: a table filled") and "pipeline table full" in l
               for l in lines)
    assert any("device 900 MB" in l and "footprint 2100 MB" in l for l in lines)
    clean = boot_game.draw_drops(err.replace("pipeline 7", "pipeline 0"))
    assert not any("Warning" in l for l in boot_game.draw_health_lines(
        {"draw_drops": clean, "table_full": [], "gpu_memory": None}))
    assert boot_game.gpu_memory("") is None and boot_game.table_full("") == []


def test_draw_drops_take_stale_siblings_and_port_env_is_reported():
    """Patch 0067 (D95): the drop line gains the reads that passed over an older same-format
    surface; batch 7 review M-1: the PS3RECOMP_* switches in the run's environment (an A/B
    such as PS3RECOMP_ENG_ALPHA_TO_ONE=0) are in report.json like the GCM_* ones."""
    line = ("[rsx engine] draws dropped after 600 frames: fetch 0 mixed 0 topology 0 empty 0"
            " target 0 pipeline 0 texture 0, pipelines 812, memory 0, shared surfaces 1,"
            " stale siblings 4\n")
    got = boot_game.draw_drops(line)
    assert got["shared_surfaces"] == 1 and got["stale_siblings"] == 4
    older = ("[rsx engine] draws dropped after 600 frames: fetch 0 mixed 0 topology 0 empty 0"
             " target 0 pipeline 0 texture 0, pipelines 812, memory 0, shared surfaces 1\n")
    assert boot_game.draw_drops(older)["stale_siblings"] is None
    env = {"PS3RECOMP_ENG_ALPHA_TO_ONE": "0", "GCM_X": "1", "HOME": "/h",
           "PS3RECOMP_METAL_FRAME_DIR": "/run/frames", "PS3RECOMP_DRAW_STATS": "/run/s",
           "PS3RECOMP_METAL_HEADLESS": "1"}
    # The harness's own per-run paths are left out; the switches are kept.
    assert boot_game.port_shell_env(env) == {"PS3RECOMP_ENG_ALPHA_TO_ONE": "0"}


def test_press_env_refuses_more_than_cellpad_keeps():
    """cellPad keeps 256 PAD_SCRIPT events and 64 stick segments and ignores the rest with a
    log line only (batch 10: a chopped throttle of 450 holds lost its second half)."""
    import pytest
    holds = [(float(t), 0.5, "cross", None, 1) for t in range(256)]
    assert "PAD_SCRIPT" in boot_game.press_env([], holds)
    with pytest.raises(ValueError, match="at most 256"):
        boot_game.press_env([(300.0, "cross", 1)], holds)
    sticks = [(float(t), 0.5, (128, 128, 128, 128), 1) for t in range(65)]
    with pytest.raises(ValueError, match="at most 64"):
        boot_game.press_env([], (), sticks)


def test_port_env_keeps_diagnostic_switches():
    """Batch 9 review M-3: PS3_*, FS_*, FLOW_* and the other trace switches reach
    report.json; the harness's own roots do not."""
    env = {"PS3_FSLOG": "1", "FS_READ_ALL": "1", "FLOW_FSDBG": "1", "PS3_ICALL_TRACE": "9",
           "PS3_PAGE_GUARD": "C5000000-C5300000", "PS3_HDD0_ROOT": "/p/dev_hdd0",
           "PS3_VFS_ROOT": "/t/dev_bdvd", "PS3_MILESTONE_OUT": "/r/m.log", "HOME": "/h",
           "PAD_NO_HOST": "1", "GCM_SEMA_ACQUIRE": "1", "PS3_OSK_TEXT": "John,Smith"}
    assert boot_game.port_shell_env(env) == {
        "FLOW_FSDBG": "1", "FS_READ_ALL": "1", "PS3_FSLOG": "1",
        "PS3_ICALL_TRACE": "9", "PS3_PAGE_GUARD": "C5000000-C5300000"}


def test_generated_code_edits_are_found(tmp_path):
    """Batch 9 review M-3: a generated source newer than its translate.json is reported."""
    recomp = tmp_path / "recomp"
    (recomp / "ppu").mkdir(parents=True)
    src = recomp / "ppu" / "ppu_recomp_001.cpp"
    src.write_text("// lifted\n")
    (recomp / "translate.json").write_text("{}")
    os.utime(src, (1000, 1000))
    os.utime(recomp / "translate.json", (2000, 2000))
    build = tmp_path / "port-build"
    (build / "port").mkdir(parents=True)
    (build / "CMakeCache.txt").write_text(f"X:BOOL=1\nGT6_RECOMP:PATH={recomp}\n")
    gt6 = build / "port" / "gt6"
    assert boot_game.generated_code_edits(gt6) == []
    os.utime(src, (3000, 3000))
    assert boot_game.generated_code_edits(gt6) == ["recomp/ppu/ppu_recomp_001.cpp"]
    assert boot_game.generated_code_edits(tmp_path / "nowhere" / "port" / "gt6") == []


def test_nv0039_copies_are_reported():
    """Patch 0067 (D95): the walker runs NV0039 copies and logs a running total."""
    err = ("[NV0039] 4096 copies, 1048576 bytes, 0 refused\n"
           "[NV0039] 8192 copies, 2097152 bytes, 1 refused\n")
    assert boot_game.nv0039_copies(err) == {"copies": 8192, "bytes": 2097152, "refused": 1}
    assert boot_game.nv0039_copies("") is None


# ---- batch 10 review I-3: the cap with --png, logs and boots side by side -----------------

def _twinned(runs, name, n=2, nested=False):
    d = runs / name / "frames"
    p = runs / name / "frames_png"
    if nested:
        d, p = d / "spawn1", p / "spawn1"
    d.mkdir(parents=True, exist_ok=True)
    p.mkdir(parents=True, exist_ok=True)
    for i in range(1, n + 1):
        (d / f"frame_{i:06d}.ppm").write_bytes(b"p" * 1000)
        (p / f"frame_{i:06d}.png").write_bytes(b"n")


def test_uncited_twinned_ppm_are_freed_instead_of_refusing(tree, tmp_path, monkeypatch):
    # An uncited run held only by a play folder's mark (a live clone): stage 3 may not delete
    # it, so its twinned .ppm (also in a spawn folder) must go before the boot refuses.
    old = "20261001-120000"
    runs = make_runs(tree, [old])
    (tree / "play-clone").mkdir()
    (tree / "play-clone" / "prepare.json").write_text(json.dumps({"boots": [old]}))
    _twinned(runs, old)
    _twinned(runs, old, nested=True)
    real = boot_game.runs_bytes
    blk = (runs / old / "frames" / "frame_000001.ppm").lstat().st_blocks * 512
    # Over the cap until all four .ppm are gone.
    monkeypatch.setattr(boot_game, "runs_bytes", lambda p: (
        40 * GB + 1 - blk + blk * len(list((runs / old / "frames").rglob("*.ppm"))))
        if Path(p) == runs else real(p))
    res = boot_game.enforce_runs_cap(tree, repo=empty_repo(tmp_path))
    assert not res["over_cap"] and res["removed_ppm"] == 4 and res["removed_runs"] == []
    assert len(list((runs / old / "frames_png").rglob("*.png"))) == 4


def test_active_runs_are_skipped_and_their_reserve_counted(tree, tmp_path, monkeypatch):
    names = ["20261001-120000", "20261002-120000", "20261003-120000"]
    runs = make_runs(tree, names)
    (runs / names[0] / boot_game.ACTIVE_NAME).write_text(f"{os.getpid()} {10 * GB}\n")
    (runs / names[1] / boot_game.ACTIVE_NAME).write_text("999999999 0\n")   # dead harness
    _twinned(runs, names[0])
    fake_sizes(monkeypatch, runs, {names[0]: 6, names[1]: 18, names[2]: 18})
    # The live boot reserved 10 GB and has written 6: only the 4 GB still to come are
    # reserved on top of runs/ (batch 11 review M-3; counting 10 deleted both other runs).
    assert boot_game.active_runs(runs) == {names[0]: 4 * GB}
    res = boot_game.enforce_runs_cap(tree, repo=empty_repo(tmp_path))
    # 42 GB + 4 GB: one other run goes, the running one stays whole.
    assert res["removed_runs"] == [names[1]] and (runs / names[0]).is_dir()
    assert (runs / names[0] / "frames" / "frame_000001.ppm").exists()


def test_active_marker_of_a_reused_pid_is_ignored(tree, monkeypatch):
    # Batch 11 review M-3: the harness died and its pid now belongs to another process (here
    # this test's own pid, with another start time): the marker no longer shields the run.
    runs = make_runs(tree, ["20261001-120000", "20261002-120000"])
    (runs / "20261001-120000" / boot_game.ACTIVE_NAME).write_text(
        f"{os.getpid()} {GB} Thu Jan  1 00:00:00 1970\n")
    boot_game._mark_active(runs / "20261002-120000", GB)
    assert set(boot_game.active_runs(runs)) == {"20261002-120000"}


def test_active_marker_kept_when_ps_fails(tree, monkeypatch):
    # Batch 12 review M-6: a `ps` that fails or times out (None) proves nothing about a live
    # pid, so the running boot's marker keeps shielding its run.
    runs = make_runs(tree, ["20261001-120000"])
    (runs / "20261001-120000" / boot_game.ACTIVE_NAME).write_text(
        f"{os.getpid()} {GB} Thu Jan  1 00:00:00 1970\n")
    monkeypatch.setattr(boot_game, "_process_start", lambda pid: None)
    assert set(boot_game.active_runs(runs)) == {"20261001-120000"}


def test_boot_marks_itself_active_and_clears_it(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 0.5)
    monkeypatch.setenv("FAKE_FRAME", "1")
    seen = {}
    real = boot_game._boot_run
    def spy(gt6, tree_, run, *a, **k):
        seen["active"] = boot_game.active_runs(run.parent)
        return real(gt6, tree_, run, *a, **k)
    monkeypatch.setattr(boot_game, "_boot_run", spy)
    rep = boot_game.boot(fake("flip", tmp_path), tree, seconds=20, idle=20)
    name = Path(rep["run"]).name
    full = boot_game.FRAME_BYTES + boot_game.LOG_ALLOWANCE
    assert set(seen["active"]) == {name} and full - 10**7 < seen["active"][name] <= full
    assert not (Path(rep["run"]) / boot_game.ACTIVE_NAME).exists()


def test_png_boot_converts_before_its_last_cap_pass(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 0.5)
    monkeypatch.setenv("FAKE_FRAME", "1")
    calls = []
    real = boot_game.enforce_runs_cap
    def spy(tree_, **k):
        run = [p for p in (Path(tree_) / "runs").iterdir()] if (Path(tree_) / "runs").is_dir() else []
        calls.append((k, [len(list((p / "frames_png").glob("*.png"))) for p in run]))
        return real(tree_, **k)
    monkeypatch.setattr(boot_game, "enforce_runs_cap", spy)
    rep = boot_game.boot(fake("flip", tmp_path), tree, seconds=20, idle=20, png=True)
    assert rep["frames_png"] >= 1
    last_kwargs, pngs = calls[-1]
    assert sum(pngs) >= 1                          # the PNGs exist at the last pass
    assert last_kwargs["keep"] == set() and Path(rep["run"]).name in last_kwargs["whole"]
    assert Path(rep["run"]).is_dir()


def test_prune_flag_strips_twinned_ppm_first(tree, tmp_path, monkeypatch):
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 0.5)
    monkeypatch.setenv("FAKE_FRAME", "1")
    names = [f"200001{d:02d}-000000" for d in range(1, 4)]
    runs = make_runs(tree, names)
    (runs / names[0] / "verdict.json").write_text("{}")
    _twinned(runs, names[0])
    (runs / names[1] / "frames").mkdir()
    (runs / names[1] / "frames" / "frame_000001.ppm").write_bytes(b"p")   # no twin: kept
    assert boot_game.main([str(tree), "--gt6", str(fake("flip", tmp_path)), "--prune"]) == 0
    assert not list((runs / names[0] / "frames").glob("*.ppm"))
    assert len(list((runs / names[0] / "frames_png").glob("*.png"))) == 2
    assert (runs / names[1] / "frames" / "frame_000001.ppm").exists()


def test_generated_edited_names_only_the_build_that_ran(tree, monkeypatch):
    a = tree / "port-build" / "port" / "gt6"
    b = tree / "port-build-tpps122" / "port" / "gt6"
    for x in (a, b):
        x.parent.mkdir(parents=True)
        x.write_text("x")
    monkeypatch.setattr(boot_game, "generated_code_edits",
                        lambda g: ["recomp-tpps122/ppu/a.cpp"] if Path(g) == b else [])
    ran, other = boot_game.edited_builds(tree, a, "[image] this binary: ...\n")
    assert ran == {} and other == {str(b): ["recomp-tpps122/ppu/a.cpp"]}
    ran, other = boot_game.edited_builds(
        tree, a, f"[image] the play folder's EMAIN.SELF is another executable: exec {b} /e.elf\n")
    assert ran == {str(b): ["recomp-tpps122/ppu/a.cpp"]} and other == {}


def test_png_boot_last_pass_drops_its_own_twins(tree, tmp_path, monkeypatch):
    # Batch 11 review I-1: at the last cap pass the boot's own ACTIVE marker still named a live
    # pid, so stage 1 skipped the run's twinned .ppm and its 3 GiB reserve was counted for a
    # finished run. Over the cap until this run's own .ppm are gone.
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 0.5)
    monkeypatch.setenv("FAKE_FRAME", "1")
    runs = tree / "runs"
    def rb(p):
        p = Path(p)
        if p != runs:
            return 0
        found = [d for d in runs.iterdir() if d.is_dir()] if runs.is_dir() else []
        n = sum(len(list((d / "frames").rglob("*.ppm"))) for d in found)
        return boot_game.RUNS_CAP_BYTES + n if found else 0
    monkeypatch.setattr(boot_game, "runs_bytes", rb)
    rep = boot_game.boot(fake("flip", tmp_path), tree, seconds=20, idle=20, png=True)
    run = Path(rep["run"])
    assert rep["frames_png"] >= 1
    assert rep["runs_cap"]["removed_ppm"] >= 1 and rep["runs_cap"]["over_cap"] is False
    assert not list((run / "frames").rglob("*.ppm"))
    assert len(list((run / "frames_png").rglob("*.png"))) == rep["frames_png"]


def test_generated_edited_follows_an_exit_spawn_into_another_binary(tree, monkeypatch):
    # Batch 11 review M-4: an exit-spawn into another binary prints "another executable:"
    # without "exec ".
    a = tree / "port-build" / "port" / "gt6"
    b = tree / "port-build-tpps122" / "port" / "gt6"
    for x in (a, b):
        x.parent.mkdir(parents=True)
        x.write_text("x")
    monkeypatch.setattr(boot_game, "generated_code_edits",
                        lambda g: ["recomp-tpps122/ppu/a.cpp"] if Path(g) == b else [])
    ran, other = boot_game.edited_builds(
        tree, a, f"[exitspawn] the play folder's EMAIN.SELF is another executable: {b} /e.elf\n")
    assert ran == {str(b): ["recomp-tpps122/ppu/a.cpp"]} and other == {}


def test_owner_save_needs_owner_session():
    f = boot_game.owner_play_error
    assert f("play-owner", False, False, False)
    assert f("play-owner-backup-20261107", False, True, True)
    assert f("play-owner", True, True, True) is None
    assert f("play-owner-backup-20261107", True, True, True) is None
    assert f("play-owner", True, True, False) and f("play-owner", True, False, True)
    assert f("play-car-20261101", False, False, False) is None
    assert f("play-owner-drive-x", False, False, False) is None


def test_main_refuses_owner_save_before_doing_anything(tmp_path, capsys):
    for extra in ([], ["--owner-session"], ["--owner-session", "--host-pad"]):
        with pytest.raises(SystemExit) as e:
            boot_game.main([str(tmp_path), "--play", "play-owner", *extra])
        assert e.value.code == 2
    assert "owner" in capsys.readouterr().err


def test_owner_save_refusal_ignores_case():
    assert boot_game.owner_play_error("play-Owner", False, False, False)
    assert boot_game.owner_play_error("PLAY-OWNER-BACKUP-20261107", False, True, True)


def test_owner_save_refusal_covers_replaced_folders():
    assert boot_game.owner_play_error("play-owner-replaced-20261107-101500", False, True, True)
    assert boot_game.owner_play_error("Play-Owner-Replaced-T1", False, True, True)


def test_boot_itself_refuses_the_owners_save(tree, tmp_path):
    """Final review M-1: a Python caller of boot() meets the same guard as the CLI (D121)."""
    (tree / "play-owner").mkdir()
    (tree / "play-owner" / "prepare.json").write_text("{}")
    for play in ("play-owner", "play-Owner-Backup-20261107", "play-owner-replaced-T1"):
        with pytest.raises(SystemExit, match="owner"):
            boot_game.boot(fake("flip", tmp_path), tree, play=play)
    with pytest.raises(SystemExit, match="--host-pad and --window"):
        boot_game.boot(fake("flip", tmp_path), tree, play="play-owner", owner_session=True)
    assert not (tree / "runs").exists()


def test_owner_sessions_do_not_pile_up_protected_runs(tree, tmp_path, monkeypatch):
    """Final review I-3 (D121): each owner session used to be appended to play-owner's
    prepare.json "boots", which hard-protects it, so about a dozen sessions would leave runs/
    over the cap with nothing deletable and every boot refused. Here each run counts a fifth of
    the cap: twelve owner sessions in a row must all start, the oldest ones deleted."""
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 0.2)
    monkeypatch.setattr(boot_game, "_mark_active", lambda run, reserve: None)
    owner = tree / "play-owner"
    owner.mkdir()
    rec = {"boots": ["20261107-092441"], "booted": "20261107-092441"}
    (owner / "prepare.json").write_text(json.dumps(rec))
    runs = tree / "runs"
    share = boot_game.RUNS_CAP_BYTES // 5
    def rb(p):
        p = Path(p)
        if p == runs:
            return share * sum(1 for d in runs.iterdir() if d.is_dir()) if runs.is_dir() else 0
        return share
    monkeypatch.setattr(boot_game, "runs_bytes", rb)
    monkeypatch.setattr(boot_game, "protected_runs",
                        lambda t, repo=None: boot_game.hard_protected_runs(t))
    started = []
    for _ in range(12):
        rep = boot_game.boot(fake("flip", tmp_path), tree, seconds=10, idle=10, play="play-owner",
                             owner_session=True, host_pad=True, headless=False, frame_max=0,
                             frame_bytes=0)
        started.append(Path(rep["run"]).name)
    assert json.loads((owner / "prepare.json").read_text()) == rec
    assert not set(started) & boot_game.hard_protected_runs(tree)
    assert rep["runs_cap"]["removed_runs"]   # the oldest sessions made room


def test_owner_session_has_no_time_limit_and_a_closed_window_is_ok(tree, tmp_path, monkeypatch,
                                                                   capsys):
    """Final review I-5: an owner session is never stopped (SIGKILL) on time, which could cut
    a save write; M-9: the owner closing the window is a clean end (exit 0), not a failure."""
    monkeypatch.setenv("FAKE_QUIT_AFTER", "3")
    owner = tree / "play-owner"
    owner.mkdir()
    (owner / "prepare.json").write_text("{}")
    g = fake("flip_then_quit", tmp_path)
    rc = boot_game.main([str(tree), "--gt6", str(g), "--play", "play-owner", "--owner-session",
                         "--window", "--host-pad", "--until", "time", "--seconds", "1",
                         "--frame-max", "0"])
    out = capsys.readouterr().out
    rep = json.loads(next((tree / "runs").iterdir()).joinpath("report.json").read_text())
    assert rep["outcome"] == "exited" and rep["returncode"] == 0 and rep["seconds"] >= 2.5
    assert "after presenting frames" in out and "before drawing a frame" not in out
    assert rc == 0
    # an agent's run with the same time limit is still stopped on time
    monkeypatch.setenv("FAKE_QUIT_AFTER", "30")
    r2 = boot_game.boot(g, tree, seconds=1, idle=20, until="time", frame_max=0)
    assert r2["outcome"] == "timeout" and r2["seconds"] < 10


def test_refuses_while_another_game_runs(tree, tmp_path, monkeypatch):
    """Final review M-2: boot() itself refuses while a port build is running, and names it."""
    monkeypatch.setattr(boot_game, "running_games",
                        lambda: ["4242 /x/port-build/port/gt6"])
    with pytest.raises(SystemExit, match="4242 /x/port-build/port/gt6"):
        boot_game.boot(fake("flip", tmp_path), tree)
    assert not (tree / "runs").exists()


def test_running_games_reads_ps(monkeypatch):
    out = ("  1 /sbin/launchd\n 77 /Users/a/Gran Turismo 6/build/x/port-build/port/gt6\n"
           f" {os.getpid()} /y/port/gt6\n 78 /tmp/gt6_flip\n")
    monkeypatch.setattr(boot_game.subprocess, "run",
                        lambda *a, **k: subprocess.CompletedProcess(a, 0, out, ""))
    assert boot_game.running_games() == ["77 /Users/a/Gran Turismo 6/build/x/port-build/port/gt6"]


# ---- milestone 5 measurement (D123) --------------------------------------------------------

RECIPE = REPO / "scripts" / "recipes" / "arcade-rbr.json"


def test_recipe_load_and_merge_flags(tmp_path):
    r = boot_game.load_recipe(RECIPE)
    assert r["clone_from"] == "play-car-20261101" and r["pad_clock"] == "flips"
    assert r["stop_after_presents"] == 11000
    assert boot_game.recipe_windows(r) == {"race": (8700, 11000), "race_full": (8700, 14000),
                                           "replay": (14700, 16500)}
    presses, holds, sticks, clock = boot_game.merge_recipe(
        r, [boot_game.parse_press("100:circle")], [boot_game.parse_hold("200+5:square")])
    assert presses[0] == (2400.0, "cross", 1) and presses[-1] == (100.0, "circle", 1)
    assert holds[0] == (2800.0, 5.0, "cross", None, 1) and holds[-1] == (200.0, 5.0, "square",
                                                                          None, 1)
    assert (8530.0, 130.0, "cross", 150, 1) in holds and sticks == [] and clock == "flips"
    assert boot_game.merge_recipe(r, pad_clock="seconds")[3] == "seconds"   # the flag wins
    assert boot_game.merge_recipe(None)[3] == "seconds"
    env = boot_game.press_env(presses, holds, sticks)
    assert env["PAD_SCRIPT"].startswith("100:0x") and "8530+130:0x" in env["PAD_SCRIPT"]
    bad = tmp_path / "bad.json"
    for body in ('{"presses": ["x:cross"]}', '{"windows": {"race": [1, "nowhere"]}}',
                 '{"surprise": 1}', '[]'):
        bad.write_text(body)
        with pytest.raises(ValueError):
            boot_game.load_recipe(bad)


@pytest.mark.parametrize("name", ["play-owner", "PLAY-OWNER-backup-x", "play-owner-replaced-y",
                                  "Play-Owner"])
def test_clone_refuses_owner_folders(tree, name):
    assert "owner" in boot_game.clone_source_error(name)
    (tree / name).mkdir()
    (tree / name / "prepare.json").write_text("{}")
    with pytest.raises(SystemExit, match="owner"):
        boot_game.make_clone(tree, name, "play-m5-x")
    assert not (tree / "play-m5-x").exists()
    assert boot_game.clone_source_error("play-car-20261101") is None
    with pytest.raises(ValueError):
        boot_game.remove_clone(tree / name)   # only play-m5-* clones are ever deleted


@pytest.mark.parametrize("keep", [False, True])
def test_clone_deleted_after_run_unless_keep(tree, tmp_path, monkeypatch, keep):
    src = tree / "play-car-x"
    (src / "dev_hdd0").mkdir(parents=True)
    (src / "prepare.json").write_text("{}")
    (src / "dev_hdd0" / "save.bin").write_bytes(b"s")
    seen = {}

    def fake_boot(gt6, t, *a, play="play", **k):
        seen["play"] = play
        assert (Path(t).resolve() / play / "dev_hdd0" / "save.bin").read_bytes() == b"s"
        run = tree / "runs" / "20990101-000000"
        run.mkdir(parents=True)
        (run / "summary.md").write_text("")
        return {"run": str(run), "outcome": "presents", "flipped": True, "frames": 1,
                "returncode": None}
    monkeypatch.setattr(boot_game, "boot", fake_boot)
    argv = [str(tree), "--clone", "--clone-from", "play-car-x", "--until", "presents",
            "--presents", "5"] + (["--keep-clone"] if keep else [])
    assert boot_game.main(argv) == 0
    assert seen["play"].startswith("play-m5-")
    assert (tree / seen["play"]).exists() == keep
    assert (src / "dev_hdd0" / "save.bin").exists()   # the source is untouched
    rep = json.loads((tree / "runs" / "20990101-000000" / "report.json").read_text())
    assert rep["clone"] == {"from": "play-car-x", "name": seen["play"], "kept": keep}
    with pytest.raises(SystemExit):   # usage error: the owner's folder is never cloned
        boot_game.main([str(tree), "--clone", "--clone-from", "play-owner"])


def test_until_presents_stops_at_n(tree, tmp_path):
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=60, idle=30,
                         until="presents", until_presents=20, frame_max=0,
                         windows={"w": (5, 15)})
    assert rep["outcome"] == "presents" and rep["until_presents"] == 20
    assert pid_gone(rep["pid"]) and rep["seconds"] < 20
    n = boot_game.presents(Path(rep["run"]))
    assert 20 <= n < 40
    w = rep["frame_times"]["windows"]["w"]
    assert w["presents"] == 11 and w["first"] == 5 and w["last"] == 15
    assert 30 < w["median_ms"] < 200 and w["flips_missing"] == 0 and w["flips_doubled"] == 0
    assert rep["perf_on"] and rep["hitches"] is not None
    assert "Frame times, w (presents 5-15)" in (Path(rep["run"]) / "summary.md").read_text()
    with pytest.raises(ValueError):
        boot_game.boot(fake("series", tmp_path), tree, until="presents")


def test_no_perf_sets_nothing(tree, tmp_path, monkeypatch):
    monkeypatch.setenv("PS3RECOMP_PERF", "1")   # a shell's value never reaches the run
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=60, idle=30,
                         until="presents", until_presents=5, frame_max=0, perf=False)
    assert rep["outcome"] == "presents" and not rep["perf_on"] and rep["frame_times"] is None
    assert not (Path(rep["run"]) / boot_game.FRAME_TIMES_NAME).exists()


def _recs(intervals_ms, flips=None, first=1):
    t, out = 1_000_000_000, []
    for i in range(len(intervals_ms) + 1):
        out.append((first + i, flips[i] if flips else first + i, t, 0))
        if i < len(intervals_ms):
            t += int(intervals_ms[i] * 1e6)
    return out


def test_frame_time_windows():
    iv = [50.0] * 200 + [120.0, 300.0, 1500.0]
    recs = _recs(iv)
    w = boot_game.frame_time_window(recs, 1, len(recs))
    assert w["presents"] == len(recs) and w["median_ms"] == 50.0 and w["max_ms"] == 1500.0
    assert w["over_100ms"] == 3 and w["over_250ms"] == 2 and w["over_1s"] == 1
    assert w["p90_ms"] == 50.0 and w["p999_ms"] > 300
    assert 18 < w["fps_median"] <= 20.0 and w["fps_p10"] is not None
    assert w["flips_missing"] == 0 and w["flips_doubled"] == 0
    # A window is by present index: presents 11..21 only.
    assert boot_game.frame_time_window(recs, 11, 21)["presents"] == 11
    # Flips: 1,2,4 (one missing), 4 again (doubled), 5.
    f = boot_game.frame_time_window(_recs([16.7] * 4, flips=[1, 2, 4, 4, 5]), 1, 5)
    assert f["flips_missing"] == 1 and f["flips_doubled"] == 1
    assert boot_game.frame_time_window(recs, 900, 1000) == {"presents": 0}
    # A later image restarts at present 1: only its records are read.
    import struct
    data = b"".join(struct.pack("<4Q", *r) for r in _recs([10] * 5) + _recs([20] * 3))
    p = Path(os.environ.get("TMPDIR", "/tmp")) / f"ft-{os.getpid()}.bin"
    p.write_bytes(data + b"\0" * 7)   # a partial last record is ignored
    try:
        assert [r[0] for r in boot_game.read_frame_times(p)] == [1, 2, 3, 4]
    finally:
        p.unlink()


def test_hitch_cause_longest_overlap():
    recs = _recs([50, 1200, 50, 150, 50])
    gap0 = recs[1][2]                       # the 1.2 s gap: presents 2 -> 3
    text = "\n".join([
        f"[perf] t={gap0 + 950_000_000} pipeline build 900.00 (shader translate 800.00, "
        f"library 90.00, pipeline 10.00)",
        f"[perf] t={gap0 + 1_100_000_000} park wait 60.00 at 0x1234",
        "[perf] t=5 file read 30.00 /dev_bdvd/early.dat",   # long before: no overlap
    ]) + "\n"
    ev = boot_game.perf_events(text)
    assert [e[2] for e in ev] == ["pipeline", "park", "file_read"]
    h = boot_game.hitch_list(recs, ev, {"race": (3, 4)},
                             samples=[{"present": 3, "file": "hitch-3.txt", "t": 1.0}])
    assert [x["present"] for x in h] == [3, 5]
    assert h[0]["cause"] == "pipeline" and h[0]["ms"] == 1200.0 and h[0]["window"] == "race"
    assert h[0]["evidence"]["overlap_ms"] == {"park": 60.0, "pipeline": 900.0}
    assert h[0]["evidence"]["sample"] == "hitch-3.txt" and "pipeline build" in h[0]["evidence"]["event"]
    assert h[1]["cause"] == "unknown" and h[1]["window"] is None
    # The SPU interp line names its image before the time.
    spu = boot_game.perf_events("[perf] t=99000000 spu interp job_00ff 12.50\n")
    assert spu[0][0] == 99000000 - 12_500_000 and spu[0][2] == "spu_interp"


def test_auto_sample_rate_limited(tmp_path):
    started = []
    s = boot_game.AutoSampler(tmp_path, 1, start=started.append)
    t, count = 0.0, 0
    # 400 s of presents stopping for 0.6 s every 2 s.
    while t < 400:
        count += 1
        s.poll(t, count)
        for k in range(1, 4):
            s.poll(t + 0.2 * k, count)   # same count: a pause from t
        t += 2.0
    assert len(started) == 10 and len(s.taken) == 10
    times = [r["t"] for r in s.taken]
    assert all(b - a >= 30 for a, b in zip(times, times[1:]))
    assert started[0] == tmp_path / f"hitch-{s.taken[0]['present']}.txt"
    # No sample before the first present, under 400 ms, or outside a window.
    q = boot_game.AutoSampler(tmp_path, 1, start=started.append)
    q.poll(0, 0)
    q.poll(5, 0)
    q.poll(6, 7)
    q.poll(6.3, 7)
    q.poll(9, 7, in_window=False)
    assert q.taken == []
    q.poll(9.5, 7)
    assert q.taken == [{"present": 8, "file": "hitch-8.txt", "t": 9.5}]


def test_logs_gzipped_after_report(tree, tmp_path, monkeypatch):
    run = tmp_path / "run"
    run.mkdir()
    big = ("[perf] line " * 100 + "\n") * 2000
    (run / "stderr.log").write_text(big)
    (run / "stdout.log").write_text("small\n")
    assert boot_game.gzip_logs(run, over=1000) == ["stderr.log"]
    assert not (run / "stderr.log").exists() and (run / "stderr.log.gz").is_file()
    assert (run / "stdout.log").exists()
    assert boot_game.read_log(run / "stderr.log") == big
    assert boot_game.read_log(run / "stdout.log") == "small\n"
    assert boot_game.read_log(run / "nothing.log") == ""
    # A boot gzips its own big logs after the report is written.
    monkeypatch.setattr(boot_game, "GZIP_OVER", 0)
    monkeypatch.setattr(boot_game.gzip_logs, "__defaults__", (0,))
    monkeypatch.setenv("FAKE_PAD_POLL", "1")
    rep = boot_game.boot(fake("series", tmp_path), tree, seconds=60, idle=30,
                         until="presents", until_presents=5, frame_max=0)
    r = Path(rep["run"])
    assert "stdout.log" in rep["logs_gzipped"] and (r / "stdout.log.gz").is_file()
    assert json.loads((r / "report.json").read_text())["logs_gzipped"] == rep["logs_gzipped"]
    assert "polling begins" in boot_game.read_log(r / "stdout.log")


def test_perf_window_sums():
    recs = _recs([100.0] * 200)            # presents 1..201 every 100 ms from t=1 s
    t0 = recs[0][2]

    def line(end_s, presents, ppu):
        t = t0 + int(end_s * 1e9)
        return (f"[perf] t={t} dt_ms=5000.0 presents={presents} cpu ppu={ppu} spu=10.0 "
                f"walker=20.0 metal=5.0 main=1.0 other=2.0 walk busy=15.0 put=3.0 park=1.0 "
                f"gpu=4.0 gpu_busy=30.0 pipelines=2/8.0 waits present=50/40.0,guest-reference=5/2.5\n"
                f"[perf] threads t={t} ppu_main#5={ppu} spu_job#6=10.0 spurs_jc_0#95\n")
    # (the runtime cuts a long threads line mid-token: the cut token is skipped)
    text = line(5, 50, 100.0) + line(10, 50, 200.0) + line(15, 50, 300.0) + line(25, 50, 9.0)
    lines = boot_game.perf_lines(text)
    assert len(lines) == 4 and lines[0][3]["waits"]["present"] == (50, 40.0)
    # Window: presents 51..151 = t 6 s .. 16 s after the first; the lines centred at 7.5 s
    # and 12.5 s are inside, 2.5 s and 22.5 s are not.
    p = boot_game.perf_window_sums(lines, recs, {"race": (51, 151)})["race"]
    assert p["lines"] == 2 and p["presents"] == 100
    m = p["ms_per_frame"]
    assert m["ppu"] == 5.0 and m["spu"] == 0.2 and m["walker"] == 0.4 and m["walk_busy"] == 0.3
    assert m["gpu_busy"] == 0.6 and m["pipeline_ms"] == 0.16 and p["pipelines"] == 4
    assert p["waits"]["present"] == {"per_frame": 1.0, "ms_per_frame": 0.8}
    assert p["wall_ms_per_frame"] == 100.0
    assert p["threads_ms_per_frame"]["ppu_main#5"] == 5.0
    out = boot_game.perf_summary_lines({"race": p})
    assert len(out) == 5 and "guest PPU threads 5.0" in out[1]


# ---- milestone 5 Task 2: shader and pipeline cache (D124) ----------------------------------

STAMP = "ab12" * 16


def test_shader_cache_env_per_stamp(tmp_path):
    tree = tmp_path / "tree"
    tree.mkdir()
    env = boot_game.shader_cache_env(tree, {"ps3recomp_tree": STAMP})
    d = tree / "shader-cache" / STAMP[:16]
    assert env["PS3RECOMP_MSL_CACHE"] == str(d / "msl")
    assert env["PS3RECOMP_SPIRV_CACHE"] == str(d / "spirv")
    assert env["PS3RECOMP_PIPELINE_CACHE"] == str(d / "pipelines")
    assert env["PS3RECOMP_CACHE_STAMP"] == STAMP[:16]
    assert all(Path(env[k]).is_dir() for k in ("PS3RECOMP_MSL_CACHE", "PS3RECOMP_SPIRV_CACHE",
                                               "PS3RECOMP_PIPELINE_CACHE"))
    # No image record (a test or debug build): no cache, never a shared unstamped one.
    assert boot_game.shader_cache_env(tree, None) == {}
    assert boot_game.shader_cache_env(tree, {"elf": "x"}) == {}


def test_cache_from_other_stamp_ignored(tmp_path):
    """Another build's cache folder is never used, and the harness removes it; folders that
    are not a stamp's (Task 1's flat msl/ and spirv/) are left alone."""
    tree = tmp_path / "tree"
    old = tree / "shader-cache" / ("cd34" * 4)
    (old / "pipelines").mkdir(parents=True)
    (old / "pipelines" / "0123456789abcdef.pipe").write_bytes(b"x")
    (tree / "shader-cache" / "msl").mkdir()
    env = boot_game.shader_cache_env(tree, {"ps3recomp_tree": STAMP})
    assert ("cd34" * 4) not in env["PS3RECOMP_PIPELINE_CACHE"]
    assert not old.exists()
    assert (tree / "shader-cache" / "msl").is_dir()
    assert (tree / "shader-cache" / STAMP[:16] / "pipelines").is_dir()


def test_cache_dir_refused_inside_git_tree(tmp_path):
    repo = tmp_path / "repo"
    repo.mkdir()
    subprocess.run(["git", "init", "-q", str(repo)], check=True)
    with pytest.raises(SystemExit, match="git work tree"):
        boot_game.shader_cache_env(repo / "tree", {"ps3recomp_tree": STAMP})
    assert not (repo / "tree" / "shader-cache").exists()


def test_pipeline_cache_report():
    text = "\n".join([
        "[pipeline-cache] /x/pipelines: 1200 recorded pipelines queued (3 rejected), "
        "read in 41.5 ms; prewarm on 3 threads",
        "noise",
        "[pipeline-cache] lookups 500: prewarmed 480, waited 5, claimed 10, not recorded 5; "
        "recorded this run 5",
        "[pipeline-cache] prewarm done: 1180 built, 2 failed, 18 claimed by draws first, in 9123 ms",
        "[pipeline-cache] lookups 1000: prewarmed 900, waited 6, claimed 18, not recorded 76; "
        "recorded this run 76",
    ]) + "\n"
    r = boot_game.pipeline_cache_report(text)
    assert r["queued"] == 1200 and r["rejected"] == 3 and r["threads"] == 3
    assert r["read_ms"] == 41.5
    assert r["prewarm"] == {"built": 1180, "failed": 2, "claimed_first": 18, "ms": 9123}
    assert r["lookups"] == {"lookups": 1000, "prewarmed": 900, "waited": 6, "claimed": 18,
                            "not_recorded": 76, "recorded": 76}
    assert boot_game.pipeline_cache_report("nothing\n") is None


# ---- Task 1 fix round 1 (review I-1, I-2) ---------------------------------------------------

def _dispatch(fp, n):
    return "".join(f"[spurs-job] dispatch HIT fp=0x{fp} image=1 job=0x800A8280\n"
                   f"[spurs-job] job 0x800A8280 RETURNED rc=0\n" for _ in range(n))


def test_run_mode_from_job_images():
    a = _dispatch("FE031AF67ED048DE", 5) + _dispatch("F523F26F69764538", 2)
    b = _dispatch("CB9BD0241BB0DE67", 4) + _dispatch("F523F26F69764538", 1)
    assert boot_game.run_mode(a) == {"run_mode": "A", "spu_jobs": 7}
    assert boot_game.run_mode(b) == {"run_mode": "B", "spu_jobs": 5}
    assert boot_game.run_mode(_dispatch("F523F26F69764538", 3))["run_mode"] == "unknown"
    both = _dispatch("FE031AF67ED048DE", 1) + _dispatch("CB9BD0241BB0DE67", 1)
    assert boot_game.run_mode(both)["run_mode"] == "unknown"
    # Both images run in both modes; the one that dominates names the mode.
    assert boot_game.run_mode(_dispatch("CB9BD0241BB0DE67", 50)
                              + _dispatch("FE031AF67ED048DE", 2))["run_mode"] == "B"
    assert boot_game.run_mode(_dispatch("FE031AF67ED048DE", 30)
                              + _dispatch("CB9BD0241BB0DE67", 10))["run_mode"] == "A"
    assert boot_game.run_mode(_dispatch("FE031AF67ED048DE", 10)
                              + _dispatch("CB9BD0241BB0DE67", 30))["run_mode"] == "unknown"


def test_spu_jobs_per_frame_by_window():
    recs = _recs([100.0] * 200)          # presents 1..201, 100 ms apart
    t = [r[2] for r in recs]
    # Ledger lines every 5 s (50 presents); 10 jobs before the first, 200 in each later span.
    text = _dispatch("FE031AF67ED048DE", 10)
    for k in (50, 100, 150, 200):
        text += f"[perf] t={t[k]} dt_ms=5000.0 presents=50 cpu ppu=1.0\n"
        if k < 200:
            text += _dispatch("FE031AF67ED048DE", 200)
    w = boot_game.spu_jobs_per_window(text, recs, {"race": (101, 201)})
    assert w == {"race": {"spu_jobs": 400, "presents": 100, "per_frame": 4.0}}


def test_sampled_hitches_flagged_and_left_out():
    iv = [50.0] * 100 + [1500.0] + [50.0] * 10 + [400.0] + [50.0] * 10
    recs = _recs(iv)
    sampled_present = recs[101][0]                    # the 1.5 s interval ends here
    samples = [{"present": sampled_present, "file": "hitch.txt", "t": 1.0}]
    h = boot_game.hitch_list(recs, [], {"race": (1, len(recs))}, samples)
    assert [x.get("sampled", False) for x in h] == [True, False]
    w = boot_game.frame_time_window(recs, 1, len(recs), sampled={sampled_present})
    assert w["max_ms"] == 1500.0 and w["sampled_intervals"] == 1
    assert w["without_sampled"]["max_ms"] == 400.0
    assert w["without_sampled"]["over_1s"] == 0 and w["without_sampled"]["over_250ms"] == 1
    r = boot_game.frame_times_report(recs, {"race": (1, len(recs))}, samples)
    assert r["windows"]["race"]["sampled_intervals"] == 1


def test_no_auto_sample_flag():
    import inspect
    assert inspect.signature(boot_game.boot).parameters["auto_sample"].default is True
    ap = boot_game.build_parser()
    assert ap.parse_args(["tree"]).no_auto_sample is False
    assert ap.parse_args(["tree", "--no-auto-sample"]).no_auto_sample is True
    assert ap.parse_args(["tree", "--no-shader-cache"]).no_shader_cache is True


def test_owner_session_never_auto_samples(tree, tmp_path, monkeypatch):
    """Night 2 Item 0 (D125): `sample` freezes the game about 1 s, and the owner's session of
    2026-11-13 took 7. An owner session never auto-samples, from boot() and from the CLI."""
    monkeypatch.setattr(boot_game, "FLIP_GRACE", 0.2)
    owner = tree / "play-owner"
    owner.mkdir()
    (owner / "prepare.json").write_text("{}")
    made = []
    real = boot_game.AutoSampler
    monkeypatch.setattr(boot_game, "AutoSampler",
                        lambda *a, **k: made.append(a) or real(*a, **k))
    rep = boot_game.boot(fake("flip", tmp_path), tree, seconds=10, idle=10, play="play-owner",
                         owner_session=True, host_pad=True, headless=False, frame_max=0,
                         frame_bytes=0)
    assert rep["auto_sample"] is False and not made
    ap = boot_game.build_parser()
    args = ap.parse_args(["tree", "--owner-session"])
    assert boot_game.auto_sample_wanted(args) is False
    assert boot_game.auto_sample_wanted(ap.parse_args(["tree"])) is True
    assert boot_game.auto_sample_wanted(ap.parse_args(["tree", "--no-auto-sample"])) is False
    # an agent's run still samples by default
    rep2 = boot_game.boot(fake("flip", tmp_path), tree, seconds=10, idle=10, frame_max=0,
                          frame_bytes=0)
    assert rep2["auto_sample"] is True and made


def test_overlap_copies_take_the_last_total():
    """Night 2 (patch 0089): the engine's running count of copies between overlapping colour
    surfaces, one line every 600 presents; report.json keeps the last, the summary shows it."""
    err = ("[rsx engine] overlapping surfaces after 600 frames: copies 12\n"
           "noise\n"
           "[rsx engine] overlapping surfaces after 1200 frames: copies 30\n")
    assert boot_game.overlap_copies(err) == {"frames": 1200, "copies": 30}
    assert boot_game.overlap_copies("") is None
    assert boot_game.overlap_summary({"overlap_copies": {"frames": 1200, "copies": 30}}) == (
        "- Copies between overlapping colour surfaces after 1200 frames: 30 (D126)")
    assert boot_game.overlap_summary({"overlap_copies": None}) is None


def test_mip_reads_take_the_last_total():
    """Night 2 (patch 0090): the engine's running count of mipmapped copies of a surface's
    levels; report.json keeps the last, the summary shows it."""
    err = ("[rsx engine] mipmapped surface reads after 600 frames: 4\n"
           "[rsx engine] mipmapped surface reads after 1200 frames: 9\n")
    assert boot_game.mip_reads(err) == {"frames": 1200, "reads": 9}
    assert boot_game.mip_reads("") is None
    assert boot_game.mip_summary({"mip_reads": {"frames": 1200, "reads": 9}}) == (
        "- Mipmapped reads of a surface's levels after 1200 frames: 9 (D127)")
    assert boot_game.mip_summary({}) is None
