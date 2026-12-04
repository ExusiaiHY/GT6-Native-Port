# CLAUDE.md: Gran Turismo 6 for Mac (session handover)

Read this first, then `docs/superpowers/specs/2026-10-27-gt6-mac-port-design.md` (design),
`docs/DECISIONS.md` (decisions), `docs/FINDINGS.md` (measurements), `docs/BACKLOG.md`
(deferred work: log the proper fix there under 1) Stability, 2) Performance, 3) Mac GUI
whenever a shortcut is taken).

## How to write for the owner

The owner does not write code. Decades running large technology change programmes, so assume
full fluency in systems, delivery, risk and trade-offs, but none in language-specific detail.
The owner makes every product and architecture decision.

- Lead with the decision, outcome or risk. Mechanism only if asked.
- Questions must be answerable from their consequence for the player alone. No code or API
  names in questions.
- Keep summaries to a few sentences or a small table; long reasoning goes in docs.
- The owner hands the Mac over in the evenings for long unattended runs and wants a short
  morning summary (outcome first). Daytime work must not disturb the owner's use of the machine.

## What this repo is

A native Apple Silicon port of Gran Turismo 6 (PS3) by static recompilation, not emulation.
GitHub: https://github.com/Wooloomooloo2/Gran_Turismo_6_Mac_Port (public). Licence GPL-2.0-or-later,
except `tools/gt6unpack/` (GPL-2.0-only: it holds RPCS3-derived code, D24).

## Decisions already made (don't re-litigate)

See `docs/DECISIONS.md`: the owner decisions D1-D12 and D15. Headlines: native translation not emulation (D1); target
BCES-01977 v1.22 (D3); handling must match the PS3 exactly (D10); public PS3 keys live in
source (D15). Anything that would change one goes to the owner with evidence.

## Machine and paths

- Host: Apple M4 Max, macOS, arm64. Python venv at `.venv/` (`python3 -m venv .venv &&
  .venv/bin/pip install -r scripts/requirements-dev.txt`). Tests: `.venv/bin/python -m pytest tests -q` (with `GT6_TREE` set for the tests that need the game folder) and `ctest --test-dir build`.
- Disc ISO: `~/Gran Turismo 6/Gran Turismo 6 (UK)/Gran Turismo 6 (UK).iso`. Leave untouched.
- Updates 1.02-1.22 (verified): `~/Gran Turismo 6/updates/`.
- RPCS3 source (reference): `~/Developer/others/rpcs3/`; binary: `~/Developer/others/rpcs3-bin/`.
- **Never commit game files, keys, firmware or translated code.** Run `scripts/install_hooks.sh`
  once; `scripts/check_no_game_files.py` blocks PS3 signatures. Never push without the owner's say-so.
- **Progress screenshots (D110):** after every major task, add the best new frame to README "Progress so far" as a 640-wide JPEG in `docs/progress/` (originals in `~/Gran Turismo 6/progress-screenshots/`) and update its works/doesn't table. No other game images, frames or media are ever committed.

## State as of 2026-11-13

Milestones 1 (unpack and map, `m1/unpack`) and 2 (first frame, `m2/first-frame`) are done: `gt6unpack build` makes a verified v1.22 tree at `~/Gran Turismo 6/build/BCES01977-v1.22` (`$GT6_TREE`); `scripts/translate_game.py`, `scripts/prepare_play.py`, the port (`port/`) and `scripts/boot_game.py` translate, prepare, build and run it (README "Translate and boot"); ps3recomp changes are patch files in `patches/ps3recomp/` (D28); dev tools are Homebrew `sdl2 glslang spirv-cross` (D29). Milestone 3 (first menu, `m3/first-menu`) reached the first-run player page (D77 and before).

Milestone 4 (a race) is reached, except the plan's frame-rate floor (20 presents a second; races run at 12-13), which is not met: the owner rejected the D122 waiver and set the target as a locked 60 with headroom for slower Macs (D130), on `m4/a-race` (handover 2026-11-13; FINDINGS "Owner summary: milestone 4" and "Bring-up log (milestone 4)"; to be merged into `main` locally after the final review; not pushed). ps3recomp patches 0001-0085; decisions to D122. Outcome: from a saved game (clone of `play-car-20261101`) a scripted Arcade single race at the Red Bull Ring runs from the grid to the finish, results, replay and the race's menu (verdict `runs/20261107-043253/verdict.json`), and on to Arcade's Game Mode Selection (run 20261107-051937) (ruling M43); the owner drove and won a Career Sunday Cup race on a DualSense (run 20261107-092441, ruling M45) and keeps playing their own save (below, D121). On the way: the drive's 3D world and the car's colours (D85-D95, D112-D117), saving at My Home and a second start back to My Home (D102, D111), the opening movie's timing with stand-in picture and sound, but only with `PS3_DMUX_PAMF=1` (D104-D109): by default cellDmux answers FATAL (D57, a non-console answer on every start), the movie does not play and a start from a save is black until Cross, silent unattended runs with an audio guard (D118, D119), and the race stall where the port skipped a park in GT6's command stream (D120). Runs are silent unless `--sound`; `$GT6_TREE/runs` is capped at 40 GB by `boot_game.py` (D78, D103); old runs' large logs are gzipped (`stderr.log.gz`; use zgrep). Kept clone sources: `play-car-20261101` (first car bought), `play-saved-20261101`, `play-myhome-20261030`, `play-fresh-20261028`, `play-installed-20261028`; make a fresh APFS clone per run and delete it after. `boot_game.py` refuses to start while another port build runs. **No debugger attach to the game** (ruling M41: an attach can raise a Developer Tools prompt on the owner's screen); use `sample <pid>`; `scripts/guest_memory.py dump` needs `--allow-debugger`. ps3recomp patches carry no title names in code paths, identifiers or switches; a comment may cite GT6 as the case that showed the behaviour (D28, final review M-8).

## The owner's save (2026-11-07)

`$GT6_TREE/play-owner` and `play-owner-backup-*` and `play-owner-replaced-*` (the save a restore moved aside) belong to the owner (they play with `scripts/play_owner.sh`). Agents never run the game in them and never delete or modify them; they only clone them (`cp -c -R`) for tests. `boot_game.py` (CLI and `boot()`) refuses them without `--owner-session`, and `prepare_play.py` never makes or replaces them (D121). Before handing a new build back to the owner, check that `play-owner` still works with it on a clone. The runs cap already protects any run named in a `play*/prepare.json` (covers these folders); owner sessions are not written into `prepare.json`, so they are not protected and the cap may delete old ones (D121). Nothing but this rule stops a plain `rm -rf` of a play folder.

## Next steps

Milestone 5 Task 1 (measure first) is done on `m5/frame-rate` (patch 0086, D123): the reference race is `scripts/recipes/arcade-rbr.json` run with `boot_game.py --recipe ... --clone --until presents`; baseline 11.75 presents a second in the race window (noise band 11.37-11.94), pauses mostly pipeline builds (FINDINGS "Frame-rate measurement and baseline (milestone 5)"). Milestone 5 (locked 60 FPS), as the owner asked on 2026-11-12 ("improving performance and lowering graphical glitches"): races run at about 12 frames a second with pauses of 1 to 3 seconds, and cars flicker or show black textures. Profile one race window before changing anything (BACKLOG, "Milestone 5 leads", the frame rate first). Plan it first (in `.superpowers/sdd/`, local only). Task 3 batch 1 (2026-11-14): patch 0091 (D128, the two run modes were leftover job-chain walkers; fixed) and D129 (`GT6_FIFO_POLL_US`, the frame clock looks every 500 us); race window 12.75-13.01 (FINDINGS "Frame-rate bring-up, Task 3 batch 1"); patches to 0091, decisions to D129.

Also see `docs/BACKLOG.md`.
