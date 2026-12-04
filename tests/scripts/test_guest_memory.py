# SPDX-License-Identifier: GPL-2.0-or-later
"""scripts/guest_memory.py: the texture-set survey and word search over a dump (D97)."""
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
import guest_memory  # noqa: E402


def _dump(tmp_path):
    main = bytearray(0x10000)
    local = bytearray(0x10000)
    hdr, recs = 0x100, 0x140
    # tXS3 header: magic, 0, self, 0, 1, count, 0, records, RSX local base.
    main[hdr:hdr + 0x24] = b"tXS3" + struct.pack(">8I", 0, 0x80000000 + hdr, 0, 1, 2, 0,
                                                 0x80000000 + recs, 0xC0000100)
    for k, (ea, size) in enumerate([(0xC0000100, 0x80), (0xC0000200, 0x100)]):
        main[recs + k * 0x20:recs + k * 0x20 + 0x20] = struct.pack(
            ">IIIIIIII", ea, size, 0x00860702, 0x00400040, 0x10000, 0, 0, ea - 0xC0000000)
    local[0x100:0x180] = b"\x11" * 0x80          # the first texture has data, the second none
    (tmp_path / "w_80000000.bin").write_bytes(bytes(main))
    (tmp_path / "w_c0000000.bin").write_bytes(bytes(local))
    return guest_memory.Guest(tmp_path)


def test_txs3_survey_counts_zero_textures(tmp_path):
    g = _dump(tmp_path)
    assert guest_memory.txs3_sets(g) == [(0x80000100, 2, 0xC0000100, 0x200, 1, 2, 0)]


def test_find_words_is_big_endian_and_aligned(tmp_path):
    g = _dump(tmp_path)
    hits = guest_memory.find_words(g, [0x00000200])
    assert (0x00000200, 0x80000140 + 0x20 + 0x1C) in hits
    assert all(ea % 4 == 0 for _, ea in hits)


def test_dump_refuses_a_git_work_tree(tmp_path):
    import pytest
    (tmp_path / ".git").mkdir()
    with pytest.raises(SystemExit, match="git work tree"):
        guest_memory.dump(1, tmp_path / "out")


def test_unread_chunks_are_not_counted_as_zero_textures(tmp_path):
    import json
    (tmp_path / "unread.json").write_text(json.dumps([0xC0000000]))   # lldb failed there
    g = _dump(tmp_path)
    assert guest_memory.txs3_sets(g) == [(0x80000100, 2, 0xC0000100, 0x200, 0, 2, 2)]


def test_dump_refuses_a_process_that_is_not_the_port(tmp_path):
    import os
    import pytest
    with pytest.raises(SystemExit, match="not a running gt6 port"):
        guest_memory.dump(os.getpid(), tmp_path / "out")


def test_lldb_script_takes_its_arguments_from_a_file():
    # batch 10 review M-2: no output path on the lldb command line (paths with spaces)
    assert "gdump.json" in guest_memory.LLDB_SCRIPT and "command.split" not in guest_memory.LLDB_SCRIPT


def test_dump_removes_its_files_when_lldb_cannot_start(tmp_path, monkeypatch):
    # Batch 11 review M-7: an lldb that cannot be started left gdump_lldb.py and gdump.json.
    monkeypatch.setattr(guest_memory, "_is_port", lambda pid: True)
    monkeypatch.setattr(guest_memory.shutil, "which", lambda name: str(tmp_path / "no-lldb"))
    out = tmp_path / "out"
    assert guest_memory.dump(1, out) == 1
    assert not (out / "gdump_lldb.py").exists() and not (out / "gdump.json").exists()


def test_dump_without_a_dumped_line_fails_and_cleans_up(tmp_path, monkeypatch):
    # A fake lldb that prints nothing: no "dumped" line, a non-zero answer, no files left.
    fake = tmp_path / "lldb"
    fake.write_text("#!/bin/sh\nexit 0\n")
    fake.chmod(0o755)
    monkeypatch.setattr(guest_memory, "_is_port", lambda pid: True)
    monkeypatch.setattr(guest_memory.shutil, "which", lambda name: str(fake))
    out = tmp_path / "out"
    assert guest_memory.dump(1, out) == 1
    assert not list(out.glob("gdump*"))


def test_dump_windows_include_the_paged_heap():
    # Batch 17 (BACKLOG): GT6's script objects live at 0x40000000-0x4FFFFFFF.
    assert (0x40000000, 0x50000000) in guest_memory.WINDOWS
    spans = sorted(guest_memory.WINDOWS)
    assert all(a[1] <= b[0] for a, b in zip(spans, spans[1:]))     # no overlap


def test_lldb_script_retries_a_failed_chunk_in_blocks():
    # A partly mapped 1 MB chunk of the paged heap is read block by block.
    assert "partly mapped" in guest_memory.LLDB_SCRIPT and "failed.append(b)" in guest_memory.LLDB_SCRIPT


def test_unread_blocks_are_64k_granular(tmp_path):
    import json
    (tmp_path / "unread.json").write_text(json.dumps([0x40010000]))
    (tmp_path / "w_40000000.bin").write_bytes(bytes(0x20000))
    g = guest_memory.Guest(tmp_path)
    assert g.unread_in(0x40010004, 4) and g.unread_in(0x4000FFFC, 8)
    assert not g.unread_in(0x40000000, 0x10000) and not g.unread_in(0x40020000, 4)


def test_dump_refuses_a_debugger_attach_by_default(tmp_path, monkeypatch, capsys):
    """Final review M-5: ruling M41, no lldb attach to the game unless explicitly allowed."""
    called = []
    monkeypatch.setattr(guest_memory, "dump", lambda pid, out: called.append((pid, out)) or 0)
    assert guest_memory.main(["dump", "123", str(tmp_path / "d")]) == 2
    assert "M41" in capsys.readouterr().err and not called
    assert guest_memory.main(["dump", "--allow-debugger", "123", str(tmp_path / "d")]) == 0
    assert called == [(123, str(tmp_path / "d"))]
