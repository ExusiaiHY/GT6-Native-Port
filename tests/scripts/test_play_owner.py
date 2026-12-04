# SPDX-License-Identifier: GPL-2.0-or-later
"""scripts/play_owner.sh: backup, clean-up, command and refusal, without starting a game."""
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "scripts" / "play_owner.sh"


def run(tree, *args, **env):
    e = dict(os.environ, GT6_TREE=str(tree), PLAY_OWNER_RUNNING_PATTERN="no-such-process-xyz")
    e.update(env)
    return subprocess.run([str(SCRIPT), *args], capture_output=True, text=True, env=e)


def make_tree(tmp_path, backups=()):
    (tmp_path / "play-owner").mkdir()
    for b in backups:
        (tmp_path / f"play-owner-backup-{b}").mkdir()
    return tmp_path


def test_dry_run_prints_plan_and_changes_nothing(tmp_path):
    tree = make_tree(tmp_path, ["20261101", "20261102", "20261103", "20261104", "20261105"])
    r = run(tree, "--dry-run", PLAY_OWNER_DATE="20261107")
    assert r.returncode == 0, r.stderr
    assert "would back up" in r.stdout and "play-owner-backup-20261107" in r.stdout
    assert "would delete old backup: play-owner-backup-20261101" in r.stdout
    assert "SDL_JOYSTICK_MFI=0" in r.stdout and "SDL_JOYSTICK_HIDAPI_PS5=1" in r.stdout
    assert "--play play-owner --owner-session --window --host-pad --until time --frame-max 0" in r.stdout
    # Final review I-5: no time limit (the harness never kills an owner session on time) and
    # I-3: no frame dumps.
    assert "--seconds" not in r.stdout
    assert "--sound" not in r.stdout
    assert not (tree / "play-owner-backup-20261107").exists()
    assert (tree / "play-owner-backup-20261101").exists()


def test_sound_only_when_asked(tmp_path):
    tree = make_tree(tmp_path)
    r = run(tree, "--dry-run", "--sound", PLAY_OWNER_DATE="20261107")
    assert "--sound" in r.stdout


def test_existing_backup_not_remade_and_five_kept(tmp_path):
    tree = make_tree(tmp_path, ["20261101", "20261102", "20261103", "20261104", "20261107"])
    r = run(tree, "--dry-run", PLAY_OWNER_DATE="20261107")
    assert "backup exists" in r.stdout and "would delete" not in r.stdout


def test_refuses_when_a_game_is_running(tmp_path):
    tree = make_tree(tmp_path)
    p = subprocess.Popen(["sleep", "31337"])
    try:
        r = run(tree, "--dry-run", PLAY_OWNER_RUNNING_PATTERN="sleep 31337")
        assert r.returncode == 1 and "already running" in r.stderr
    finally:
        p.kill()


def test_refuses_without_play_owner(tmp_path):
    assert run(tmp_path, "--dry-run").returncode == 1


def test_failed_copy_leaves_no_trusted_backup(tmp_path):
    tree = make_tree(tmp_path)
    r = run(tree, PLAY_OWNER_DATE="20261107", PLAY_OWNER_CP="false")
    assert r.returncode == 1 and "backup failed" in r.stderr
    assert not (tree / "play-owner-backup-20261107").exists()
    assert not (tree / "play-owner-backup-20261107.partial").exists()


def test_stale_partial_not_trusted_or_counted(tmp_path):
    tree = make_tree(tmp_path, ["20261101", "20261102", "20261103", "20261104", "20261105"])
    (tree / "play-owner-backup-20261106.partial").mkdir()
    r = run(tree, "--dry-run", PLAY_OWNER_DATE="20261107")
    assert "would back up" in r.stdout
    assert ".partial" not in r.stdout
    assert "would delete old backup: play-owner-backup-20261101" in r.stdout
    assert (tree / "play-owner-backup-20261106.partial").exists()


def test_tree_path_with_spaces(tmp_path):
    spaced = tmp_path / "Gran Turismo 6" / "build"
    spaced.mkdir(parents=True)
    tree = make_tree(spaced, ["20261106"])
    (tree / "play-owner" / "v").write_text("new")
    (tree / "play-owner-backup-20261106" / "v").write_text("old")
    r = run(tree, "--dry-run", PLAY_OWNER_DATE="20261107")
    assert r.returncode == 0 and "Gran\\ Turismo\\ 6" in r.stdout   # quoted in the command
    r = run(tree, "--restore", "play-owner-backup-20261106", PLAY_OWNER_TIME="T1")
    assert r.returncode == 0, r.stderr
    assert (tree / "play-owner" / "v").read_text() == "old"


def test_restore_moves_aside_and_clones(tmp_path):
    tree = make_tree(tmp_path, ["20261106"])
    (tree / "play-owner" / "v").write_text("new")
    (tree / "play-owner-backup-20261106" / "v").write_text("old")
    r = run(tree, "--restore", "play-owner-backup-20261106", PLAY_OWNER_TIME="T1")
    assert r.returncode == 0, r.stderr
    assert (tree / "play-owner" / "v").read_text() == "old"
    assert (tree / "play-owner-replaced-T1" / "v").read_text() == "new"


def test_restore_failure_keeps_play_owner(tmp_path):
    tree = make_tree(tmp_path, ["20261106"])
    (tree / "play-owner" / "v").write_text("new")
    r = run(tree, "--restore", "play-owner-backup-20261106", PLAY_OWNER_CP="false")
    assert r.returncode == 1
    assert (tree / "play-owner" / "v").read_text() == "new"


def test_restore_rejects_bad_names_and_running_game(tmp_path):
    tree = make_tree(tmp_path, ["20261106"])
    assert run(tree, "--restore", "../x").returncode == 1
    assert run(tree, "--restore", "play-owner-backup-20269999").returncode == 1
    p = subprocess.Popen(["sleep", "31338"])
    try:
        r = run(tree, "--restore", "play-owner-backup-20261106", PLAY_OWNER_RUNNING_PATTERN="sleep 31338")
        assert r.returncode == 1 and "sleep 31338" in r.stderr
    finally:
        p.kill()


def test_restore_never_nests_in_an_existing_aside(tmp_path):
    tree = make_tree(tmp_path, ["20261106"])
    (tree / "play-owner" / "v").write_text("new")
    (tree / "play-owner-backup-20261106" / "v").write_text("old")
    (tree / "play-owner-replaced-T1").mkdir()
    (tree / "play-owner-replaced-T1" / "keep").write_text("k")
    r = run(tree, "--restore", "play-owner-backup-20261106", PLAY_OWNER_TIME="T1")
    assert r.returncode == 0, r.stderr
    assert (tree / "play-owner-replaced-T1" / "keep").read_text() == "k"
    assert not (tree / "play-owner-replaced-T1" / "play-owner").exists()
    assert (tree / "play-owner-replaced-T1-2" / "v").read_text() == "new"


def test_restore_removes_stale_partial(tmp_path):
    tree = make_tree(tmp_path, ["20261106"])
    (tree / "play-owner-backup-20261106" / "v").write_text("old")
    (tree / "play-owner.partial").mkdir()
    (tree / "play-owner.partial" / "junk").write_text("j")
    r = run(tree, "--restore", "play-owner-backup-20261106", PLAY_OWNER_TIME="T2")
    assert r.returncode == 0, r.stderr
    assert not (tree / "play-owner" / "junk").exists()
    assert (tree / "play-owner" / "v").read_text() == "old"


def test_failed_restore_with_failing_cleanup_still_moves_back(tmp_path):
    tree = make_tree(tmp_path, ["20261106"])
    (tree / "play-owner" / "v").write_text("new")
    fake = tmp_path / "fakebin"
    fake.mkdir()
    rm = fake / "rm"
    rm.write_text("#!/bin/sh\nexit 1\n")
    rm.chmod(0o755)
    r = run(tree, "--restore", "play-owner-backup-20261106", PLAY_OWNER_CP="false",
            PATH=f"{fake}:{os.environ['PATH']}")
    assert r.returncode == 1
    assert (tree / "play-owner" / "v").read_text() == "new"


def test_failed_restore_never_nests_the_save_in_a_leftover_play_owner(tmp_path):
    # Task 6 deferred minor: when the failed copy left a play-owner folder behind and rm
    # cannot remove it, the moved-aside save must stay where it is, not go inside it.
    tree = make_tree(tmp_path, ["20261106"])
    (tree / "play-owner" / "v").write_text("new")
    fake = tmp_path / "fakebin"
    fake.mkdir()
    rm = fake / "rm"
    rm.write_text('#!/bin/sh\nfor a; do last=$a; done\n'
                  'case $last in */play-owner) exit 1 ;; esac\nexec /bin/rm "$@"\n')
    rm.chmod(0o755)
    cp = fake / "cp-leaves-play-owner"
    cp.write_text('#!/bin/sh\nd=$(dirname "$4")\nmkdir -p "$d/play-owner"\n'
                  'echo junk > "$d/play-owner/junk"\nexit 1\n')
    cp.chmod(0o755)
    r = run(tree, "--restore", "play-owner-backup-20261106", PLAY_OWNER_CP=str(cp),
            PLAY_OWNER_TIME="T3", PATH=f"{fake}:{os.environ['PATH']}")
    assert r.returncode == 1
    assert (tree / "play-owner-replaced-T3" / "v").read_text() == "new"
    assert not (tree / "play-owner" / "play-owner-replaced-T3").exists()
    assert "play-owner-replaced-T3" in r.stderr
