# Milestone 4: A Race Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** a race is driven from start to finish on the Mac. The 3D world (track, sky, cars) is drawn, the car answers pad input (scripted in unattended runs, a real controller for the owner), the race finishes, and GT6 returns to a menu.

**Milestone 4 definition (controller's ruling, stated here so every task argues from it):**
- **Which race.** GT6's first drive at Brands Hatch ("Try a lap") is one car on a timed lap. It has a start, a finish line and a way back to a menu, but no opponents, so the definition's "cars" is not shown by it. Planner's judgement: it is the **first gate** (it must be finished anyway, because My Home only comes after it), and the **milestone bar is an Arcade single race** against AI cars, started from My Home, driven to the finish and back to a menu.
- **Frame rate is not the bar** (milestone 5 is the locked 60). Every run records it, and no change may make it worse without a recorded reason. The bar is "drivable", an agent judgement with these numbers: a median of at least 20 presents a second during the race, and the unattended race finishes in at most 30 minutes of wall time. If that cannot be reached, it is a stop condition (Task 5), not a quiet lowering of the bar.
- **Evidence.** A `verdict.json` and PNG frames in the run folder (outside git), quoted in FINDINGS, then the owner's own drive and eye check (as milestone 3's ruling M1). There is no RPCS3 reference picture: RPCS3 stops before the first menu on this game (FINDINGS, "RPCS3 reference").

**Architecture:**
1. Housekeeping first. The harness enforces the owner's 40 GB cap on `runs/`, and its reuse warning stops contradicting the README.
2. The harness learns to drive: held buttons with pressure, timed stick positions, a frame-rate record in every report, and a check of the real-controller path.
3. Every boot after the first must work, because a player's save (and every Arcade test after the first drive) lives there. Then the on-screen keyboard gets a text field the player can type into.
4. A bring-up loop fixes one blocker per round: the player page's two black rectangles, the missing 3D world, the frame rate, the first drive to My Home, then an Arcade race to its finish.
5. The owner drives a race with a real controller; then docs and handover.

**Tech Stack:** as milestone 3: Python 3 (.venv, pytest), ps3recomp 4e8f3ca8 plus `patches/ps3recomp/0001-0051` (D28), CMake/Ninja, Apple clang, Metal, SDL2 (host pads), AppKit (the text field). RPCS3 (`~/Developer/others/rpcs3-bin/RPCS3.app`, GPL-2.0-only) is a behaviour reference only.

**Spec:** `docs/superpowers/specs/2026-10-27-gt6-mac-port-design.md`: milestone 4, sections 2 (goals, anti-goals), 3, 4 (O10, O11), 6.3, 6.4 and 6.6. Decisions so far: `docs/DECISIONS.md` D1-D77 (next free **D78**). Patches `patches/ps3recomp/0001-0051` (next free **0052**). State: `CLAUDE.md`, `docs/FINDINGS.md` ("Owner summary: milestone 3", "Bring-up log (milestone 3)"), `docs/BACKLOG.md` ("Milestone 4 leads"), and the milestone 3 ledger `.superpowers/sdd/2026-10-27-milestone-3-first-menu/progress.md` (rulings M1-M23). This milestone's ledger: `.superpowers/sdd/2026-10-29-milestone-4-a-race/progress.md` (local only).

## Global Constraints

- **Repository contents.** Never commit game files, keys outside source (D15 keeps the public PS3 keys in source; nothing else), GT6's klicensee, firmware (the PUP stays outside git, never committed), decrypted executables, translated code, run logs, frame dumps, screenshots, saves, movies or SPU images (`spu-missed/`). Every generated file lives under `$GT6_TREE`. Every new tool refuses an output path inside a git work tree (`in_git_work_tree`, as `scripts/translate_game.py`). `scripts/check_no_game_files.py $(git ls-files)` stays clean.
- **RPCS3.** A behaviour reference only. Its GPL-2.0-only code is never copied into the MIT ps3recomp patches, and a patch does not follow its code's shape either (milestone 3 batch 13 review M-2): write from the SDK contract and say "behaviour follows RPCS3". After any RPCS3 run, delete `~/Library/Caches/rpcs3/RPCS3.log` and every `RPCS3*.log*` there, and say so in the task report. Quote no line containing 32 or more hex digits.
- **Licences (D24, owner-confirmed).** `tools/gt6unpack/` GPL-2.0-only; the rest of this repo GPL-2.0-or-later (new files carry `SPDX-License-Identifier: GPL-2.0-or-later`); ps3recomp patches MIT, keeping its notices. `tests/scripts/test_licence_headers.py` stays green.
- **Documentation.** Every design decision is a D-number in `docs/DECISIONS.md` (D78 onwards), dated, with the reason. Measurements in `docs/FINDINGS.md`, shortcuts with their proper fix in `docs/BACKLOG.md`. README updated for every new flag or recipe. Credits (README, `THIRD-PARTY-NOTICES.md`) for any new source or RPCS3-modelled behaviour.
- **ps3recomp.** Submodule pinned at 4e8f3ca8; changes only as numbered patches from **0052**, applied by `scripts/apply_ps3recomp_patches.sh`, each generic and upstreamable (no GT6 names in runtime code; GT6-only switches in `port/`). **Every patch change: re-translate and rebuild both images** (EMAIN and TPPS-01.22, README steps 2, 4, 4b); `boot_game.py` refuses a stale build (D47). **D44 cap:** one translation and one build per EMAIN image the play folder can hold (two today); no extra build folders.
- **Fidelity (D10/O10).** Handling must match the PS3. Physics and anything that affects driving is a faithful translation, never a hand-written replacement. Calls on the race path are implemented as the console behaves, or refused as the console would; faked success is never the final state. A non-PS3 answer needs its own D-number.
- **Game folder.** `dev_bdvd` stays read-only (D46). `gt6unpack verify` gives 16568 checked, 0 mismatched, 0 missing, 0 extra, at the end of every task that ran the game.
- **Disk.** At least 20 GB free at all times (frame dumps stop below it, D35). `$GT6_TREE/runs` at most **40 GB** (owner, 2026-10-29; enforced from Task 1 on). Delete each APFS play clone when its run is done.
- **Input.** Unattended runs set `PAD_NO_HOST=1` (D65, D77): a paired controller never reaches them. Only the owner's own session (Task 6) uses `--host-pad`.
- **Machine use.** No game runs or builds while the owner is using the Mac in the daytime (ruling M16); light read-only work only. Long runs whenever the owner has handed the Mac over (evening, or a stated absence such as 2026-10-29's 12 hours). Never touch, stop or reconfigure other projects' processes or folders (for example a running Bloodborne app). Do not work around a permission refusal; report it.
- **Online.** Online calls answer "offline" and never hang.
- **Tests.** `.venv/bin/python -m pytest tests -q` and `ctest --test-dir build` stay green without game data; game-dependent tests skip visibly without `GT6_TREE`. The two load-sensitive upstream runners (BACKLOG) may be retried once.
- **Git.** Branch `m4/a-race`, merged into `main` locally at the end (owner rule). Pushing needs the owner's OK.

## Facts this plan relies on (milestone 3, measured 2026-10-29)

- **Recipe.** README "Translate and boot" and "To get to GT6's first menu" are authoritative. Runs start from an APFS clone (`cp -c -R`) of `$GT6_TREE/play-fresh-20261028` (first-run install done, install run 20261028-063057; `play-installed-20261028` is an earlier, unfinished try, its mark 20261028-035526). Presses to the player page: `--press 45:cross --press 75:cross --press 125:cross --press 145:cross --press 165:cross` (page up about 110 s); then `--press 185:cross --press 200:down --press 210:cross --press 225:down --press 235:cross --osk-text John --osk-text Smith` enters and confirms the names; more Cross presses go through the first drive's tutorial boxes. Each boot writes `runs/<UTC yyyymmdd-HHMMSS>/` with `report.json`, `summary.md`, logs, `frames/`, `draw_stats.txt` (`<present> <draws> <clears>` per present).
- **Harness.** `boot_game.boot(gt6, tree, seconds, idle, headless, env, until, frame_every, frame_max, frame_bytes, play, host_pad)`; `prune_runs(runs, keep=PRUNE_KEEP)` (10, newest kept, `RUN_RE` folders only, symlinks left); `build_env` drops shell `PAD_*` except `PAD_NO_HOST` and every `GT6_PAD_SCRIPT_IMAGE<n>` (D77); `--press` sets `PAD_SCRIPT` (`<sec>:<mask>`, each press held about 250 ms, `PAD_CLOCK=flips` counts guest flips instead); cellPad also reads `PAD_STICK="lx,ly,rx,ry[,start,end]"` (one hold) and `PAD_FILE`. Injected digital bits read full pressure. The reuse warning (`boot()` and `_summary`) says "run scripts/prepare_play.py --force", which the README forbids on a clone.
- **Second boot.** On a folder whose first boot reached the player page: black screen to 200 s. The main thread waits in func_006171D0 (a sync with GT6's task fiber) for a job that is no longer queued; the fiber is parked in `cellFiberPpuContextReturnToThread` as designed. Likely trigger: the movie path after `cellDmuxQueryAttr` answers FATAL (D57), which no console gives. `PS3_FIBER_TRACE` stops at 4,000 lines, before the hang (BACKLOG §1 "Second boot").
- **First drive.** "Welcome, J. Smith! This is Brands Hatch", tutorial boxes, "Try a lap" with AUTO DRIVE offered; black behind the driving display; presents fall to a few a second (run 20261029-032401) against about 60 on the page.
- **Graphics suspects** (BACKLOG): FP16 colour-feedback rectangles of the 2048x2176 post-process target still rejected (D70); scene shaders that fail to translate; per-text-run zeta re-conversion and per-draw render-pass breaks as known costs. Tools: `RSX_ENGINE_PASS_DUMP` (with `_AFTER`, `_DRAWS`, `_MAX`, `_MINDRAWS`), `RSX_ENGINE_SHADER_DUMP`, `PS3_FTRACE`, `PS3_FIBER_TRACE`.
- **Player page rectangles.** Both verdict frames (20261029-052136 `frame_005280.png`, 20261029-030728 `frame_010320.png`) show two black rectangles at about x 468-622, y 162-256. The owner does not remember them in the real game: a port bug.
- **Keyboard.** `cellOskDialog` (patch 0049, D75) answers from the host: `PS3_OSK_TEXT` in order, otherwise the initial text, after 1 s, with nothing on screen. The guest runs on its own thread; the host main thread turns the AppKit run loop (`port/main.cpp`, "Running the guest").
- **Disk.** About 234 GB free; `runs/` about 10 GB after the owner-approved prune.

## Review Focus

1. **The cap deletes something someone needs.** A run named in any README, CLAUDE.md, `docs/` or `.superpowers/` file, a run holding `verdict.json`, a run named in any play folder's `prepare.json`, and the run just started are never pruned, whatever the cap. If only protected runs remain over 40 GB, the boot refuses to start and names the largest protected runs; it never deletes one. Tests in Task 1.
2. **A held input outlives its window or two overlap.** A hold ends at its end time, overlapping holds OR their buttons (the higher pressure wins), sticks return to centre (128) between segments, and on an exit-spawned image the script restarts from that image's first poll. Tests in Task 2.
3. **A shell-exported `PAD_STICK` or `PAD_FILE` drives an unattended race.** D77's rule holds for every new variable: only `--hold`/`--stick` set them. Test in Task 2.
4. **The player types an awkward name.** Empty, longer than the field's limit, non-ASCII (accented, emoji), or the sheet closed with Cancel or the window closed: the dialog answers exactly as the SDK says (cut to `numCharsResultString`, canceled result on Cancel), the game never waits forever, and an unattended run never shows a sheet. Tests in Task 4.
5. **A run whose frames look like a race but whose game is not racing.** A replay, the AUTO DRIVE demo or an attract loop must not be counted as the player driving. The verdict names the input source (`scripted`, `auto_drive`, `owner`) and carries frames showing the scripted input changing the car's speed on the HUD. Checked in Task 5's verdict step.

---

### Task 1: The runs folder stays under 40 GB; the reuse warning matches the README

**Files:**
- Modify: `scripts/boot_game.py`, `tests/scripts/test_boot_game.py`, `README.md` ("Translate and boot", the clone recipe and `--prune`), `docs/DECISIONS.md` (D78), `docs/BACKLOG.md` (close the m-5 runs item)

**Interfaces:**
- Consumes: `prune_runs`, `RUN_RE`, `REPO`, `boot()`, `_summary`, `_mark_booted` (the `prepare.json` "used" mark).
- Produces:
  - `RUNS_CAP_BYTES = 40 * 1024**3`.
  - `protected_runs(tree: Path, repo: Path = REPO) -> set[str]`: run names found by `RUN_RE` in `repo/README.md`, `repo/CLAUDE.md`, `repo/docs/**/*.md`, `repo/.superpowers/**/*.md`; every run folder with `verdict.json`; every run named in `tree/play*/prepare.json`.
  - `runs_bytes(runs: Path) -> int`: allocated bytes (`st_blocks * 512`), symlinks not followed.
  - `enforce_runs_cap(tree: Path, cap: int = RUNS_CAP_BYTES, reserve: int = 0, keep: set[str] = frozenset()) -> dict` returns `{"before": int, "after": int, "removed_ppm": int, "removed_runs": [names], "over_cap": bool}`. Order: (1) delete each `frames/*.ppm` that has a matching `frames_png/*.png`, in any run except `keep`; (2) delete whole unprotected runs, oldest first, until `after + reserve <= cap`. It never deletes a protected run or one in `keep`.
  - `boot()` calls it before the run with `reserve=frame_bytes` and `keep={the new run}`, and refuses to start (`SystemExit`, naming the three largest protected runs and their sizes) when `over_cap` stays true; it calls it again after the run. `report.json` gains `runs_cap` (the dict). `--prune` now calls `prune_runs` with the protected set kept out of it.
  - Reuse warning text (both places): for a play folder whose `prepare.json` has an install, "this folder is a clone of an installed folder (expected); for a clean start make a new clone (README)"; otherwise the old `--force` advice. No text tells anyone to run `--force` on an installed folder or its clone.

- [ ] **Step 1: Failing tests** in `tests/scripts/test_boot_game.py`, on the fake tree with sized dummy files:
  - `test_cap_deletes_oldest_unprotected_first`: five runs of 15 GB (sparse sizes via a monkeypatched `runs_bytes`), cap 40 GB: the oldest two go, the newest three stay.
  - `test_cap_never_deletes_doc_verdict_or_install_runs`: one run named in a fake `docs/x.md`, one with `verdict.json`, one in `play-a/prepare.json`: all three survive even over the cap, and `over_cap` is true.
  - `test_boot_refuses_when_only_protected_runs_exceed_cap`: `SystemExit`, message names the largest protected run.
  - `test_cap_strips_ppm_with_png_first`: a run with `frame_1.ppm` + `frame_1.png` and `frame_2.ppm` alone: only `frame_1.ppm` is deleted, and no whole run is removed when that suffices.
  - `test_cap_keeps_the_current_run`.
  - `test_prune_flag_keeps_protected_runs`.
  - `test_reuse_warning_on_installed_clone_does_not_suggest_force`: the warning on stderr and in `summary.md` contains no `--force`.
- [ ] **Step 2: Run them** (`.venv/bin/python -m pytest tests/scripts/test_boot_game.py -q`): the new tests fail, the old ones pass.
- [ ] **Step 3: Implement** the functions above and the two call sites in `boot()`.
- [ ] **Step 4: Run the whole suite** (`.venv/bin/python -m pytest tests -q`): all pass. Then a dry check on the real tree with no game run: `.venv/bin/python -c 'import sys; sys.path.insert(0,"scripts"); import boot_game as b; from pathlib import Path; import os; t=Path(os.environ["GT6_TREE"]); print(b.runs_bytes(t/"runs"), sorted(b.protected_runs(t)))'`. Record the size and the protected count in FINDINGS ("Runs folder cap").
- [ ] **Step 5: Docs and commit.** D78: the cap, what is protected and why, the refusal rather than deleting a protected run, and the ppm-with-png rule. README lines for the cap and the corrected clone advice. Commit `feat(boot): keep runs/ under the owner's 40 GB cap; clone-aware reuse warning (D78)`.

### Task 2: Driving input, the real-controller path, and a frame-rate record

**Files:**
- Create: `patches/ps3recomp/0052-cellpad-held-presses-and-stick-timeline.patch` (with a C test in `libs/input/tests/` and its `tools/test_*.py` runner)
- Modify: `scripts/boot_game.py`, `tests/scripts/test_boot_game.py`, `port/main.cpp` (per-image stick script, as `GT6_PAD_SCRIPT_IMAGE<n>`), `README.md`, `docs/DECISIONS.md` (D79), `docs/FINDINGS.md`

**Interfaces:**
- Consumes: cellPad's `PAD_SCRIPT`, `PAD_STICK`, `PAD_CLOCK` and its SDL host path; `press_env`, `parse_press`, `build_env`; the draw-stats file.
- Produces:
  - **Patch 0052 (backward compatible):**
    - `PAD_SCRIPT` entries may be `<t>:<mask>` (as today), `<t>+<dur>:<mask>` (held for `dur`), or `<t>+<dur>:<mask>@<p>` (held, with pressure `p` 0-255 on every pressure-capable button in `mask`). Overlaps OR the masks; the higher pressure wins.
    - `PAD_STICK` accepts several segments separated by `;`, each `lx,ly,rx,ry,start,end`; outside every segment the sticks read 128.
    - Both use the same clock as today (`PAD_CLOCK=flips` or seconds since the first poll).
    - Host path check: with `PAD_NO_HOST` unset, an SDL pad's sticks, L2/R2 triggers (digital bit plus pressure), face buttons with pressure, and Start/Select reach `cellPadGetData` in the PS3's layout. Fix any gap found, in the same patch.
  - **Harness:** `--hold [IMAGE@]START+DURATION:BUTTON[@PRESSURE]` and `--stick [IMAGE@]START+DURATION:LX,LY,RX,RY` (repeatable), `--pad-clock {seconds,flips}` (default seconds). `parse_hold(text) -> (start: float, dur: float, button: str, pressure: int | None, image: int)`, `parse_stick(text) -> (start: float, dur: float, axes: tuple[int, int, int, int], image: int)`; `press_env(presses, holds=(), sticks=())` writes `PAD_SCRIPT`, `PAD_STICK`, `GT6_PAD_SCRIPT_IMAGE<n>`, `GT6_PAD_STICK_IMAGE<n>`. `report.json` records `holds`, `sticks`, `pad_clock`.
  - **Frame rate:** `boot()` samples the draw-stats line count every 5 s into `fps_samples: [[elapsed_s, presents], ...]`; `fps_report(samples) -> {"median": float, "p10": float, "max": float, "windows": int}` over 5 s windows with at least one present; `report.json` gains `fps_samples` and `fps`, and `summary.md` one line "presents a second: median M (10th percentile P)".

- [ ] **Step 1: Failing tests.**
  - C, through the runner: `held_press_lasts_its_duration`, `overlapping_holds_or_and_take_max_pressure`, `stick_segments_return_to_centre_between`, `single_old_style_press_unchanged`, `host_trigger_sets_r2_bit_and_pressure` (with a fake SDL state, as `test_pad_file_reports.c` does), `pad_no_host_ignores_host_trigger`.
  - Python: `test_parse_hold_and_stick` (good and bad inputs, as `parse_press`'s tests), `test_hold_and_stick_env_per_image`, `test_shell_pad_stick_and_file_do_not_reach_the_game` (extends D77's test), `test_fps_report_median_and_p10` (samples `[[0,0],[5,300],[10,320],[15,620]]` -> windows 60, 4, 60 a second -> median 60, `windows == 3`), `test_fps_written_to_report_and_summary`.
- [ ] **Step 2: Run them**: they fail.
- [ ] **Step 3: Implement** the patch in the submodule tree, export it as 0052 (`git -C third_party/ps3recomp diff`, as D28), then the harness and `port/main.cpp`. Run `scripts/apply_ps3recomp_patches.sh --check` and `--verify`, the runner, and `tests/scripts/test_ps3recomp_patches.py`.
- [ ] **Step 4: Rebuild both images** (README steps 2, 4, 4b; at an owner handover), then one run to measure the baseline: a fresh clone of `play-installed-20261028`, the README presses and names, then Cross presses into the first drive, `--until time --seconds 600 --png`, plus `--hold <drive start>+20:cross` once the drive is up. Record in FINDINGS ("Frame rate baseline"): `fps` on the page and in the drive, and whether the HUD speed rises during the hold (describe two PNGs). Delete the clone.
- [ ] **Step 5: Docs and commit.** D79 (the input formats and why pressure and per-image sticks; the fps sampling). README lines for each flag. Commit `feat(input): held presses with pressure, stick timeline, fps record (0052, D79)`.

### Task 3: Every boot after the first

**Files:** patches from the next free number (0053) as needed (a ring-buffered `PS3_FIBER_TRACE` first), `port/` if a GT6-only switch is needed, `docs/FINDINGS.md` ("Second boot"), `docs/DECISIONS.md`, `docs/BACKLOG.md`

**Interfaces:**
- Consumes: Tasks 1-2; patch 0050's fiber trace; BACKLOG §1 "Second boot".
- Produces: a second boot of a folder whose first boot reached the player page (or got further) reaches GT6's next interactive screen (the player page again, or My Home once a first drive is saved) within 300 s, on two separate folders. Recorded in `runs/<ts>/verdict.json` as `{"second_boot": true, "frame": "...", "first_boot_run": "...", "notes": "..."}`.
  - `PS3_FIBER_TRACE=<n>` keeps the last `n` events in a ring buffer and writes them when the process ends or on `SIGUSR1` (the cap of 4,000 first lines goes).

- [ ] **Step 1: Failing test** for the ring buffer (C test: 10 events into a ring of 4 keeps the last 4 in order; the dump on signal is complete). Implement, export it as the next free patch, rebuild both images.
- [ ] **Step 2: Reproduce** on a clone of a folder whose first boot reached the player page, with `PS3_FIBER_TRACE=2000` and `SIGUSR1` at the hang. Find who queues func_006166C0's job and why it stops (superpowers:systematic-debugging). Write the chain in FINDINGS.
- [ ] **Step 3: Decide the fix and record it as a D-number.** If the cause is D57's FATAL demuxer (a console never gives it), the answer is the console's: a working PAMF demuxer and video decoder for this movie (BACKLOG "Movies"), as its own patch with tests. Real playback is taken on only if it is what blocks the second boot; otherwise it stays in BACKLOG. Any other cause is fixed where it lies.
- [ ] **Step 4: Prove it.** Two second boots on two folders (one stopped at the player page, one stopped in the first drive), each reaching the next interactive screen; write the verdict; `gt6unpack verify` 16568/0/0/0. Commit per patch; final commit `fix: every boot after the first reaches GT6's next screen` naming its D-number. D-numbers and patch numbers from here on are simply the next free ones (D80, 0053 onwards if Tasks 1-2 took D78, D79 and 0052).

### Task 4: A text field the player can type a name into

**Files:**
- Create: `port/osk_prompt.mm` (AppKit sheet), its CMake entry in `port/CMakeLists.txt`; the next free patch, `00NN-cellosk-host-prompt-hook.patch` with a C test
- Modify: `README.md`, `docs/DECISIONS.md`, `docs/BACKLOG.md` (close §3 "On-screen keyboard" or narrow it)

**Interfaces:**
- Consumes: patch 0049 (D75); the guest-thread / main-run-loop split in `port/main.cpp`.
- Produces:
  - In ps3recomp: `typedef void (*cell_osk_host_prompt_fn)(const char16_t* message, const char16_t* initial, uint32_t max_chars, void (*answer)(int canceled, const char16_t* text, void* ctx), void* ctx);` and `void cellOskDialog_set_host_prompt(cell_osk_host_prompt_fn fn);`. With a prompt set and no `PS3_OSK_TEXT`, `LoadAsync` calls it and the dialog stays open (no `FINISHED`) until `answer` is called; `answer` may come from any thread; `FINISHED` follows on the next `cellSysutilCheckCallback`. Without a prompt, D75's behaviour is unchanged.
  - In `port/`: `osk_prompt.mm` registers a prompt only when the window is shown (not `PS3RECOMP_METAL_HEADLESS`) and `PS3_OSK_TEXT` is unset. It shows a sheet on the main queue (`dispatch_async`), never blocking the guest thread, with the dialog's message, the initial text, OK and Cancel, and limits the field to `max_chars` UTF-16 units.

- [ ] **Step 1: Failing C tests**: `prompt_holds_dialog_open_until_answer`, `prompt_answer_from_other_thread`, `prompt_cancel_gives_canceled_result`, `prompt_overlong_answer_cut_to_limit`, `prompt_non_ascii_round_trips_utf16`, `prompt_empty_answer_is_empty_string`, `env_text_wins_over_prompt`, `no_prompt_keeps_d75_behaviour`.
- [ ] **Step 2: Implement**, export the patch, add `osk_prompt.mm`; rebuild both images; full suites.
- [ ] **Step 3: Check with the window** when the owner is at the Mac (with Task 6): a fresh clone, `--window`, presses to the player page, no `--osk-text`; type a name with an accent into the sheet; the page shows it. Then open the sheet again and close the game window while it is up: the process ends cleanly (no hang). Then one headless run proves no sheet appears and D75's answer still comes. Record in FINDINGS.
- [ ] **Step 4: Docs and commit.** D-number (the hook, the threading, why headless never prompts). If AppKit cannot be driven this way, the interim is recorded instead: `--osk-text` plus a README note for players, and the native field stays in BACKLOG §3. Commit `feat(osk): a text field for the on-screen keyboard` naming its patch and D-number.

### Task 5: Bring-up loop to a race

**Files:** whatever each round needs: patches from the next free number, `port/`, `scripts/`. Every round appends one row to `docs/FINDINGS.md` "Bring-up log (milestone 4)" (symptom, root cause, fix, run ids, `fps` median before and after). Shortcuts in BACKLOG, decisions as D-numbers.

**Interfaces:**
- Consumes: Tasks 1-4.
- Produces, in this order (each one a gate; later items may start once earlier ones are understood):
  1. **The player page's two black rectangles.** A pass dump (`RSX_ENGINE_PASS_DUMP`) of one page frame; find the draws covering x 468-622, y 162-256 and why their output is black. Fixed, with the page re-captured.
  2. **The 3D world in the first drive.** A pass dump of one drive frame: count the scene pass's draws against what reaches the target; check D70's rejected FP16 rectangles and untranslated shaders first. Done when frames show track, sky and the car.
  3. **Frame rate in the drive.** Profile one drive window (`PS3_FTRACE`, the walker, the SPU job timeline) before changing anything; then the BACKLOG §2 costs it points at. Target: the "drivable" numbers above.
  4. **The first drive to its finish and My Home.** Scripted throttle (`--hold`) shows the car answering; the lap is finished (by scripted input if a flip-clocked script can do it, otherwise AUTO DRIVE, named as such in the verdict); GT6 saves and shows My Home. Keep that folder as `$GT6_TREE/play-myhome-<date>` (APFS clone source for later rounds).
  5. **An Arcade single race.** From a clone of `play-myhome-<date>` (a second boot, Task 3): scripted presses into Arcade, a single race with AI cars, the start, the race driven by a flip-clocked `--hold`/`--stick` script until the finish, the results screen, and the return to a menu. If scripted driving cannot finish the race within the round budget, the unattended verdict proves everything up to and including pad control of the car during the race (and how the race ends: finish or the game's own retire), and the finish is left to the owner's drive in Task 6.
  - **Verdict** (agent judgement, never inferred by the harness): `runs/<ts>/verdict.json` = `{"race": true, "event": "first drive|arcade single race", "track": "...", "input": "scripted|auto_drive|owner", "frames": {"grid": "...", "control": ["speed rising", "speed falling"], "mid_race": "...", "finish": "...", "menu": "..."}, "fps": {...from report...}, "wall_seconds": N, "notes": "..."}`, quoted in FINDINGS.

- [ ] **Each round:**
  1. Boot on a fresh APFS clone (of `play-installed-20261028`, or `play-myhome-<date>` once it exists), `--until time --png`, with the round's presses, holds and sticks.
  2. Read the report, `fps`, milestones and last frames.
  3. Find the one blocker (superpowers:systematic-debugging; compare against RPCS3's behaviour and source for that call, never its code).
  4. Fix it with a test; for any patch change re-translate and rebuild both images; commit.
  5. After any SPU dump into `spu-missed/`, re-translate so the next round runs those images natively.
  6. Delete the clone; check `fps` did not fall against the previous round (a fall needs a recorded reason).
- [ ] **Stop conditions** (bring these to the controller with evidence; do not work around them): the fix needs Sony firmware; it would break a recorded decision; ps3recomp is shown unsuitable for something on the race path; driving physics would need a hand-written replacement (O10); the drivable numbers look out of reach without milestone 5's work.
- [ ] **Round budget per dispatch:** at most 6 blockers or about 2.5 hours, during an owner handover only; then report PROGRESS for review before the next batch.

### Task 6: The owner drives a race

**Files:**
- Modify: `README.md` (a new section "Drive a race yourself": make a clone of `play-myhome-<date>`, then `boot_game.py "$GT6_TREE" --play <clone> --window --host-pad --until time --seconds 1800 --png`, how to pair the controller, which GT6 buttons drive, how to quit), `docs/FINDINGS.md`

**Interfaces:**
- Consumes: Task 5's `play-myhome-<date>` and the final build; Task 2's host-pad check; Task 4's text field.
- Produces: the owner's run folder, with a `verdict.json` written by the agent from the owner's words (`"input": "owner"`) and the `fps` the run measured.

- [ ] **Step 1: Rehearse** the README section once, headless and without `--host-pad`, to show it starts and reaches My Home (a scripted press or two).
- [ ] **Step 2: Hand over.** When the owner chooses (never in an unattended run), the owner follows the section, drives an Arcade race to the finish with their controller and says what they saw (world, control, finish, return to menu, how it felt).
- [ ] **Step 3: Record** the owner's words and the run's `fps` in FINDINGS and the verdict; any fault they report becomes a BACKLOG line or a Task 5 round. Commit `docs: owner's race on a real controller`.

### Task 7: Docs and handover

**Files:**
- Modify: `README.md` (status: milestone 4 reached, or how far; every new flag and recipe), `CLAUDE.md` (state), `docs/FINDINGS.md` (owner summary for milestone 4 at the top: plain language, a 4-row table like milestone 3's), `docs/BACKLOG.md` (close the milestone 4 leads done; open milestone 5 leads, the frame rate first), `THIRD-PARTY-NOTICES.md` (new RPCS3-modelled behaviour, any new source)

- [ ] **Step 1: Write the docs.** `tests/scripts/test_docs.py` and `test_licence_headers.py` pass.
- [ ] **Step 2: Full suite.** `ctest --test-dir build`; `.venv/bin/python -m pytest tests -q`, then with `GT6_TREE` set; `scripts/apply_ps3recomp_patches.sh --check` and `--verify`; `boot_game.check_images` no problems; `scripts/check_no_game_files.py $(git ls-files)` clean; `gt6unpack verify` 16568/0/0/0; `runs/` under 40 GB and at least 20 GB free; no RPCS3 log in `~/Library/Caches/rpcs3/`; no play clones left. Record the counts in FINDINGS.
- [ ] **Step 3: Commit** `docs: milestone 4 handover`.
