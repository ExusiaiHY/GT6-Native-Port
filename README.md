# Gran Turismo 6 for Mac

Play Gran Turismo 6 on Apple Silicon Macs as a native Mac app, from your own copy of the
game, without the stutter, freezes and crashes of running it under a PS3 emulator.

This is **not an emulator**. The game's own program code is translated ahead of time (static
recompilation) from PS3 machine code into Apple Silicon code and runs as a real macOS process.
The PS3's system software is replaced by a Mac runtime, and its graphics commands become Metal.

> **No game files or copyrighted assets are included, and none will ever be distributed.**
> You must provide your own legally owned copy of Gran Turismo 6 (European edition
> BCES-01977 for now). Translation of the game's code runs on your Mac, and the translated
> code never leaves it. This project is not affiliated with or endorsed by Sony Interactive
> Entertainment or Polyphony Digital.

## Status: pre-alpha, milestone 4 reached (a race) except the frame-rate floor (not met; the owner rejected the waiver, D130); milestone 5 (frame rate, target a locked 60 with headroom) in progress

Milestones 1 to 4 are done. Milestone 4 ("a race") was reached on 7 November, except its
frame-rate floor of 20 frames a second (races run at 12-13), which is **not met**: the owner rejected the waiver (D122, D130) and set the target as a
locked 60 with room to spare for slower Macs: from a saved
game, a test script ran an Arcade single race at the Red Bull Ring from the grid to the finish,
the results, the replay, the race's own menu and back to the Arcade menu; and the owner drove a
Career race on a real DualSense controller and won it. It is not yet comfortably playable: races
run at about 12 frames a second with pauses of 1 to 3 seconds, cars flicker or show black
textures, and the sound is garbled at that speed. Those open milestone 5. "Progress so far"
below tells the story with screenshots.

| Milestone | Outcome | State |
|---|---|---|
| 1 | Game unpacked, verified as v1.22, fully mapped | done |
| 2 | Translated program starts on the Mac and draws something | done |
| 3 | Reach the first menu | done: the first-run player page with its text |
| 4 | A race | done: an Arcade race to its results and back to the menu (scripted); the owner won a Career race on a DualSense |
| 5 | Locked 60 FPS | next: about 12 frames a second in races today |
| 6 | MetalFX upscaling to 4K | not started |
| 7 | Racing wheel support | not started |

Online play is out of scope (Sony shut the servers down in 2018).

## Progress so far

Updated after every major task. Screenshots are from the Mac build, scaled down; the game's
artwork, logos and text in them belong to Sony Interactive Entertainment and Polyphony
Digital and are shown only to document the port's progress (D110). Nothing else from the
game is in this repository.

**27 October: milestones 1 and 2.** The disc was unpacked and verified as version 1.22, and
GT6's program was translated into Mac code for the first time. It started and showed its
first frame, which was solid black: the game was drawing, but nothing reached the screen yet.

**28 October: the first-run install.** On a new save GT6 first installs data to the hard
disk. The Mac build showed that screen, faintly, with the install window's boxes empty: its
text was not drawn yet, and the progress bar did not move far.

![The install screen: faint copyright text, an empty install window](docs/progress/01-2026-10-28-first-install-screen.jpg)

**29 October: milestone 3, the first menu.** After the install, GT6's first menu on a new
save is the player-name page, and it appeared with all its text. Two black rectangles above
the name panel were not explained. With scripted presses and placeholder names the game went
on and started its first drive at Brands Hatch, but the 3D world was not drawn: at first it
was black, and later that night mostly white with a sliver of track at the edge.

![The player-name page with the Welcome box](docs/progress/02-2026-10-29-first-menu-player-name.jpg)

![The first drive: driving display over a mostly white screen](docs/progress/03-2026-10-29-first-drive-track-mostly-white.jpg)

**30 October: the track appears, and the first drive reaches My Home.** Fixing how the
Mac's graphics layer handles a surface GT6 reuses in two formats, and where its copy
commands go, brought the world back: the barriers, the trees, the stands, the rear-view
mirror and the driving display all draw. The car itself does not: its bonnet and cockpit
show as bright colour blocks, worst in the cockpit view. The pad's throttle works, and the
first drive runs to its end and opens the My Home menu, GT6's main menu.

![Driving at Brands Hatch: track, mirror and gauges drawn, green blocks over the car](docs/progress/04-2026-10-30-driving-track-drawn.jpg)

![Cockpit view: the welcome message over strong green and purple blocks](docs/progress/05-2026-10-30-cockpit-view-colour-blocks.jpg)

![The My Home menu](docs/progress/06-2026-10-30-my-home-menu.jpg)

**31 October: a second start.** Starting the game again used to stop on a black screen. Two
causes are fixed: GT6 thought its player data was damaged (it reported "Insufficient free
space") because data written by the PS3's other processors did not reach it, and its opening
movie would not play, then froze after a second. With a developer switch (`PS3_DMUX_PAMF=1`)
the movie now plays to its end, with a plain grey stand-in picture and no sound, because real
video and audio decoding are not built yet (video will use Apple's own decoder, D109). Without
the switch, the default, the movie does not play at all (D57). After the movie GT6's startup script stops, and the menu does
not appear; that is the current work.

![The opening movie running with a grey stand-in picture](docs/progress/07-2026-10-31-movie-plays-stand-in-picture.jpg)

**1 November: the second start gets past the movie.** The stop after the movie turned out
to be the port, not the game: the Mac's save-data loader made part of GT6's own memory
manager's space look already filled, so GT6's car database, placed there later, read as
zeros. With no data for the first car, GT6's startup script simply had nothing to start
(D111). With that fixed, the second start goes from the movie to the player page and on into
the first drive again. It repeats the introduction because the only save GT6 had written
was made before the first drive. On a first start the drive was finished to My Home twice,
and the Options menu opens from there, but GT6 saved nothing in the 14-23 minutes it was left there, so finding
the moment it does save (perhaps buying the first car) is the next step towards an Arcade
race.

![A second start: past the movie, back at the player page](docs/progress/08-2026-11-01-second-boot-past-movie-welcome-back.jpg)

![A second start: the first drive again, track drawn](docs/progress/09-2026-11-01-second-boot-first-drive-again.jpg)

![The Options menu, opened from My Home](docs/progress/10-2026-11-01-options-page-from-my-home.jpg)

**1 November, later: the cockpit in its real colours.** The bright colour blocks over the car
came from one small texture: GT6's lighting cube, which tells every surface how much light
falls on it from each direction. The PS3 stores some textures with a padded border around
the picture, flagged by one bit, and the port ignored that bit, so it read padding and
left-over data as light (D112). With the border read properly the cockpit, bonnet and road
take their natural colours. A second fix stopped the scene turning black behind the
tutorial boxes: while the drive is paused GT6 redraws the same picture into the screen
memory every frame, and the port missed those rewrites (D113). The two black rectangles on
the player page from 29 October turned out to have been fixed already by an earlier change.

![Before: the cockpit covered in colour blocks](docs/progress/12-2026-11-01-cockpit-colour-blocks-before-fix.jpg)

![After: the cockpit and track in their natural colours](docs/progress/11-2026-11-01-cockpit-natural-colours-after-fix.jpg)

![Before: a tutorial box over a black screen](docs/progress/15-2026-11-01-tutorial-box-over-black-before-fix.jpg)

![After: the same box over the dimmed scene](docs/progress/14-2026-11-01-tutorial-box-over-the-scene-after-fix.jpg)

![The player page now, without the black rectangles](docs/progress/13-2026-11-01-player-page-without-black-rectangles.jpg)

**1 November, evening: the game saves, and comes back to My Home.** A broad check of the
first lap found no textures made worse by the morning's fixes; a review did catch a slowdown
the follow-up fix had introduced (one picture copied around 24 times a frame), which is now
fixed (D116). GT6 does not save on its own after the introduction: the player saves from the
My Home menu. Picking Save there showed GT6's "Save complete." message, and starting the game
again from that save went straight to My Home, with Arcade and Career modes on offer. That
is the starting point for the first Arcade race.

![The Brands Hatch lap in natural colours](docs/progress/16-2026-11-01-brands-hatch-lap-natural-colours.jpg)

![Saving from the My Home menu](docs/progress/17-2026-11-01-my-home-save-complete.jpg)

![Starting again from the save: straight to My Home](docs/progress/18-2026-11-01-second-boot-lands-at-my-home.jpg)

**1 November, night: the first race, start to results.** Arcade mode stays shut until the
player owns a car, so the test script bought one (a Honda Fit RS from the dealership, and
GT6 saved). It then followed the game into its first Career race, the Sunday Cup at High
Speed Ring: two laps against five computer cars, rolling start. The script can only hold
the accelerator, not steer, so our car bumped along the barriers and finished last, but the
race ran to the end and GT6 showed its results table. There is still plenty wrong on screen
in the race (black boards beside the track, the odd white flash, the results drawn over plain
white) and it runs at about 14 frames a second. Next: an Arcade race, and getting back to a
menu afterwards.

![The rolling start of the Sunday Cup at High Speed Ring](docs/progress/19-2026-11-01-sunday-cup-rolling-start.jpg)

![Lap 2, accelerator held by the test script](docs/progress/20-2026-11-01-sunday-cup-lap-2-under-throttle.jpg)

![The results: sixth of six, but a finished race](docs/progress/21-2026-11-01-sunday-cup-results.jpg)

**7 November: an Arcade race, and back to the menu.** Runs are now silent unless asked for
sound (the game's audio still runs at the console's pace, D118). The test script took the
saved game into Arcade mode and ran a single race at the Red Bull Ring against five computer
cars, from the grid to the results and the replay. In most attempts, though, the picture froze
a few hundred frames after the start. The cause was the port: GT6 sometimes links its graphics
commands a little late, the port's graphics-chip stand-in gave up waiting after 50
milliseconds and skipped ahead, and the skipped commands included a signal a background task
was waiting for, so the game waited for ever. The console's graphics chip simply waits, and
now the port does too (D120). All four race attempts since have run on, and leaving the replay
brings back the race's own menu (Retry, Replay, Exit and so on). The results screen still
flashes white for a moment, and the race runs at about 12 frames a second.

![Arcade race at the Red Bull Ring: the rolling start](docs/progress/22-2026-11-07-arcade-red-bull-ring-rolling-start.jpg)

![The Arcade race results: sixth of six (still shown on a white background for now)](docs/progress/23-2026-11-07-arcade-single-race-results.jpg)

![After the replay: back at the race menu](docs/progress/24-2026-11-07-arcade-race-back-at-the-race-menu.jpg)

**7 November, later: the owner drives a race.** For the first time a person played: the
owner drove a Career Sunday Cup race at High Speed Ring on a real DualSense controller, two
laps against five computer cars, from the grid (6th) up to 2nd on lap 2 and across the line
in 1st, then back to the Sunday Cup menu with the prize money paid (credits 13,000 to 17,420).
The owner's verdict: steering felt fine, the cars flicker or show black textures (more in the
replay), the game runs too slowly (about 12 frames a second, with pauses of 1 to 3 seconds)
and the sound is garbled at that speed. Details in FINDINGS and BACKLOG.

![The owner's win: results of the Sunday Cup race, 1st](docs/progress/25-2026-11-07-owner-drive-wins-sunday-cup.jpg)

![The owner's drive, lap 2, in 2nd place](docs/progress/26-2026-11-07-owner-drive-lap-2-second-place.jpg)

**13 November: milestone 4 reached.** With the scripted Arcade race run from the grid to the
results and on, through Exit, to Arcade's Game Mode Selection menu (run 20261107-051937; the
track is unloaded and Single Race opens again), and the owner's own win in a Career race,
milestone 4 ("a race") is done. The owner keeps playing their own save ("Play your own save"
below). Milestone 5 starts with the frame rate: races run at about 12 frames a second against
the console's 60, with pauses of 1 to 3 seconds; the cars' flicker and black textures are the
next most visible fault.

![After the race: back at Arcade's Game Mode Selection menu](docs/progress/27-2026-11-07-back-at-the-arcade-menu.jpg)

**14 November: the car's paint.** The owner saw the car body drawn black in the Garage and
the full-screen car view, with orange only along the edges. The cause was in the port: GT6
draws the showroom's reflection map (a cube of six pictures of the room) one face at a time,
five of them into areas that the port kept apart from the map itself, so five faces read
black, and the paint, which mixes in the reflection, went black wherever it reflected them.
The port now treats overlapping drawing areas as the one memory they are on the console
(D126). A second fault drew a black staircase over the lower right of the showroom: the
floor's reflection was read with its blurred copies spread over it (D127). Both are fixed: the
car is drawn in its colour on a whole floor.

![The dealership showroom: the FIT RS drawn in Sunset Orange](docs/progress/28-2026-11-14-showroom-car-drawn-in-colour.jpg)

![The Garage's full-screen car view, on a copy of the owner's save](docs/progress/29-2026-11-14-garage-car-view-in-colour.jpg)

**What works and what does not, as of 13 November (milestone 4):**

| | State |
|---|---|
| First-run install, player page, first drive to My Home, Options menu | works, with scripted presses |
| Track and driving display | drawn |
| Throttle from the pad | works |
| Car bonnet and cockpit | natural colours (fixed 1 November) |
| Tutorial boxes during the drive | show the dimmed scene behind them |
| Second start of the game | from a save made at My Home, goes straight back to My Home |
| Opening movie | does not play by default (the port answers that its demuxer cannot be opened, D57): black until Cross; stand-in picture and sound only with a developer switch |
| Saving | works, from the My Home menu |
| A full race against computer cars | runs to the results table (Career race, scripted accelerator) |
| An Arcade race against computer cars | runs to the results, the replay, the race menu and back to the Arcade menu (scripted accelerator) |
| Unattended test runs | silent (no sound unless asked for) |
| Driving a race yourself, on a DualSense | works: the owner won a Career race (steering, accelerator, brake, finish, back to the menu); slow, with pauses |
| Car in the showroom, the Garage and the full-screen car view | drawn in its colour (fixed 14 November, D126, D127) |
| Cars in races | flicker and show black textures from some angles, worse in the replay (not yet checked after the 14 November fix) |
| Sound with `--sound` | garbled at the current frame rate |
| Race display | mostly right; black track-side boards, white flashes, results shown on white for a moment |
| Frame rate | about 12-15 frames a second in races, 40-60 in menus (target 60) |

## Unpack your copy (developer preview)

This turns your own disc image and the official updates into a verified version 1.22 game
folder. It is a developer tool for now; the game is playable only as a developer preview ("Play your own save"). It needs an Apple Silicon Mac
with Xcode's command line tools and CMake, a decrypted disc image of BCES-01977 (`.iso`),
and the update files from Sony's update server: 21 packages, 1.02 to 1.22, 11.2 GB, as named
in the list Sony publishes for the title (`BCES01977-ver.xml`). Each package is checked against
Sony's SHA-1 before anything is written. A downloader that fetches them for you is planned
(see `docs/BACKLOG.md`).

```sh
# 1. Build the tool (from the repository folder).
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build

# 2. Mount the disc image read-only. The tool reads a folder, not the .iso itself.
mkdir -p /private/tmp/gt6iso
hdiutil attach -readonly -nobrowse -mountpoint /private/tmp/gt6iso "/path/to/Gran Turismo 6.iso"

# 3. Build the game folder. --out must be a new folder outside this repository
#    (the tool refuses a folder inside a git work tree). About 25 GB; a few minutes.
build/tools/gt6unpack/gt6unpack build --disc /private/tmp/gt6iso \
    --updates "/path/to/updates" --out "/path/to/build/BCES01977-v1.22"

# 4. Check it against the recorded v1.22 hashes. "0 mismatched, 0 missing" means it matches.
build/tools/gt6unpack/gt6unpack verify "/path/to/build/BCES01977-v1.22" \
    --manifest manifests/BCES01977-v1.22.json

# 5. Unmount the disc image.
hdiutil detach /private/tmp/gt6iso
```

`--force` rebuilds over a folder that an earlier `gt6unpack build` made; it never replaces
any other folder. Keep the game folder outside this repository so its files can never be
committed.

## Translate and boot (developer preview)

This translates the game's code, builds the Mac program and starts it for a few seconds. It is
a developer tool; it does not play the game. It needs the verified game folder from the step
above (called `$GT6_TREE` here), Python with the dev packages, CMake, Ninja, Apple's command
line tools, and three Homebrew packages: `brew install sdl2 glslang spirv-cross`. Everything
generated goes into `$GT6_TREE`, never into this repository.

```sh
export GT6_TREE="/path/to/build/BCES01977-v1.22"

# 1. Once: Python environment.
python3 -m venv .venv && .venv/bin/pip install -r scripts/requirements-dev.txt

# 2. Translate the game's code to C/C++ (58 s on an M4 Max, FINDINGS). It first applies
#    patches/ps3recomp to third_party/ps3recomp and refuses unless every patch is in.
.venv/bin/python scripts/translate_game.py "$GT6_TREE"

# 3. Make the play folder the game runs on (a clone of the tree's dev_hdd0 with the
#    launcher's on-disk changes applied). --force replaces one an earlier run used, and
#    with it any first-run install that run did (see "To get to GT6's first menu").
.venv/bin/python scripts/prepare_play.py "$GT6_TREE" --force

# 4. Build the Mac program (78 s on an M4 Max, FINDINGS; the lifted code is built at -O1,
#    D30). The build folder must be outside this repository and any git work tree; the
#    binary is $GT6_TREE/port-build/port/gt6.
cmake -S . -B "$GT6_TREE/port-build" -G Ninja -DGT6_BUILD_PORT=ON \
      -DGT6_TREE="$GT6_TREE" -DCMAKE_BUILD_TYPE=Release
cmake --build "$GT6_TREE/port-build" --target gt6

# 4b. The first-run install replaces USRDIR/EMAIN.SELF with a newer program (D44), so
#     translate and build that one too; the port starts whichever the play folder holds.
#     Repeat steps 2, 4 and 4b for every image after any change to patches/ps3recomp or the
#     submodule: boot_game.py refuses to run while a build is from another patch set (D47).
.venv/bin/python scripts/translate_game.py "$GT6_TREE" -o "$GT6_TREE/recomp-tpps122" \
      --elf decrypted/dev_hdd0/game/BCES01977/USRDIR/TPPS-01.22/EMAIN.SELF.elf
cmake -S . -B "$GT6_TREE/port-build-tpps122" -G Ninja -DGT6_BUILD_PORT=ON \
      -DGT6_TREE="$GT6_TREE" -DGT6_RECOMP="$GT6_TREE/recomp-tpps122" -DCMAKE_BUILD_TYPE=Release
cmake --build "$GT6_TREE/port-build-tpps122" --target gt6

# 4c. Once, after a passing `gt6unpack verify`: make the verified disc layer read-only, so
#     nothing can change it (D46; boot_game.py refuses while it is writable). Undo with
#     chmod -R u+w before anything that must write there.
chmod -R a-w "$GT6_TREE/dev_bdvd"

# 5. Start it unattended. It stops 5 s after the first flip, when the process exits,
#    when it hangs (--idle) or after --seconds. Options: --seconds N, --idle N, --window.
.venv/bin/python scripts/boot_game.py "$GT6_TREE"

# 5b. A long run: keep going after the first flip and keep a series of frames.
.venv/bin/python scripts/boot_game.py "$GT6_TREE" --until time --seconds 240 --png
```

`boot_game.py` refuses to start while another port build (`.../port/gt6`) is running, and
names it: one game at a time.

Options for long runs (D35):

- `--until time` runs to `--seconds` instead of stopping 5 s after the first flip; a run that
  reaches the limit without crashing is `timeout`, with its frames kept, and one that ends by
  itself first is `exited` (`--until flip`, the default, is the old behaviour).
- `--frame-every N` dumps presented frame 1 and every N-th after it (default 60).
- `--frame-max N` dumps at most N frames per run (default 300). Dumps also stop by themselves
  when `frames/` passes 2 GB or the disk has less than 20 GB free (`dump_stopped` in
  `report.json`).
- `--png` copies the dumped frames to `frames_png/` as PNG (with macOS `sips`) for viewing.
- `--prune` first deletes every `frames/**/*.ppm` that has a `frames_png/` PNG copy (any run but
  a running boot), then all but the newest 10 runs in `$GT6_TREE/runs` after this one, except
  protected runs (below).
- `$GT6_TREE/runs` stays under 40 GB as Finder counts, 40,000,000,000 bytes (owner's cap, D78, D103): before each run (with room for the
  frame dumps) and after it, `boot_game.py` deletes `frames/*.ppm` that have a `frames_png/*.png`
  copy, then the `.ppm` frames of runs cited only by the README, CLAUDE.md or `docs/`, then
  whole uncited runs, oldest first. The room kept free is this run's frame cap plus 1 GiB for its
  logs, plus the same for each boot still running beside it (a running boot marks its folder
  with an `ACTIVE` file, and the cap leaves it alone); with `--png` the frames are converted
  before the last pass, so a run's own `.ppm` copies go then (D100). Runs with a `verdict.json`, runs named in a play folder's
  `prepare.json` and the run just started are never touched, and a cited run is never deleted
  whole; if the folder is still over the cap the boot refuses to start and names the largest. `report.json` has `runs_cap`.
- `--play play-SUFFIX` runs on `$GT6_TREE/play-SUFFIX`, made with `prepare_play.py --name
  play-SUFFIX`, instead of `$GT6_TREE/play` (D49). Saves and trophies stay inside the play
  folder (`dev_hdd0/home/00000001/savedata`, `trophies/`), and the port runs in the run folder
  (D50).
- `--press [IMAGE@]SECONDS:BUTTON` (repeatable) presses a pad button that many seconds after
  the game first polls the pad, e.g. `--press 480:cross` for GT6's "Installation complete."
  dialog; `2@30:cross` aims at the first exit-spawned program instead of the first (D40).
  Buttons: cross, circle, triangle, square, start, select, the d-pad, l1-l3, r1-r3.
- `--hold [IMAGE@]START+DURATION:BUTTON[@PRESSURE]` (repeatable) holds a button from START
  for DURATION seconds, e.g. `--hold 300+20:cross` for GT6's accelerator; `@PRESSURE` (0-255)
  sets how far a pressure button is pressed (`--hold 300+20:r2@128`, half travel; start,
  select, l3 and r3 have none); without it a held button reads full pressure. Overlapping
  holds press all their buttons and the higher pressure wins (D79).
- `--stick [IMAGE@]START+DURATION:LX,LY,RX,RY` (repeatable) holds the sticks at those
  positions (0-255, 128 centred, LY 0 is up) for that window, e.g. `--stick 310+2:80,128,128,128`
  steers left; outside every window both sticks are centred (D79).
- `--pad-clock flips` counts the times of `--press`, `--hold` and `--stick` in guest flips
  instead of seconds since that image's first pad poll (`seconds`, the default), so a script
  replays the same screens on a slow run; if the game stops flipping the script freezes, a hold
  in progress included. `report.json` records `holds`, `sticks` and `pad_clock`, and
  `first_pad_poll_s`: the harness seconds from the start to that first pad poll, so pad times
  and harness times (`fps_samples`, the run's length) can be compared.
- Each run samples the presents so far every 5 s: `report.json` has `fps_samples`
  (`[elapsed_s, presents]`) and `fps` (median, 10th percentile and max presents a second over
  the 5 s windows with at least one present), and `summary.md` a "Presents a second" line (D79).
- Measuring frame rate (milestone 5, D123). `--recipe PATH` loads a run script as data
  (`scripts/recipes/*.json`: `clone_from`, `pad_clock`, `presses`, `holds`, `sticks`,
  `windows`, `markers`, `stop_after_presents`); flags on the command line add to it, and
  `--pad-clock` overrides the recipe's. `scripts/recipes/arcade-rbr.json` is the reference race
  (an Arcade single race at the Red Bull Ring Short Track, the script of run 20261107-043253);
  its windows are `race` (presents 8,700-11,000), `race_full` (8,700 to the results, about
  14,000) and `replay` (14,700-16,500). `--clone` runs on a fresh APFS clone (`cp -c -R`) of
  the recipe's `clone_from` (or `--clone-from play-SUFFIX`), named `play-m5-<stamp>`, and
  deletes it after the run (`--keep-clone` keeps it); it refuses the owner's folders
  (`play-owner*`, any case). `--until presents --presents N` stops the game cleanly
  (SIGTERM) at present N (default: the recipe's `stop_after_presents`; `--seconds` defaults
  to 3600 then); outcome `presents`. The short reference run:

  ```bash
  .venv/bin/python scripts/boot_game.py "$GT6_TREE" --recipe scripts/recipes/arcade-rbr.json \
      --clone --until presents --presents 11000 --frame-every 600 --frame-max 15
  ```

  `scripts/recipes/showroom.json` opens the Honda FIT's dealership showroom (from a clone of
  `play-saved-20261101`; window `showroom`, presents 6,000-6,400, about 6 a second), the scene
  that showed the black car body (D126). For a pass dump that starts on a frame boundary, use
  `RSX_ENGINE_PASS_DUMP_MINDRAWS=1000` (the first frame of over 1,000 draws is the showroom's;
  31 passes a frame, the scene pass 31 + 31k) with `RSX_ENGINE_PASS_DUMP_STEPS=<pass>`.
  `report.json` `overlap_copies` and `mip_reads` (and summary lines) give the copies between
  overlapping colour surfaces (D126) and the mipmapped reads of a surface's levels (D127).
  `scripts/recipes/garage-car-view.json` goes from My Home to the Garage and its full-screen
  car view and back, on a save whose My Home opens with a gift box (the owner's); it has no
  `clone_from`: run it with `--play` on a hand clone of that save (never `--clone`, M48), e.g.
  `--play play-m5-carcheck-<stamp> --recipe scripts/recipes/garage-car-view.json --until presents`.

  (`--frame-every 600 --frame-max 15` dumps frames only before the race window, ruling M49;
  `--presents 16600` runs the whole race and replay.) Each run writes `frame_times.bin` (one
  record per present, patch 0086's `PS3RECOMP_FRAME_TIMES`) and turns on the runtime's
  `[perf]` ledger (`PS3RECOMP_PERF=1`): `report.json` has `fps_windows` (the 5 s present
  rates inside each window), `frame_times` (per window: interval median, p90, p99, p99.9, max,
  standard deviation, presents a second median and 10th percentile, intervals over 100 ms,
  250 ms and 1 s, flips missing and doubled), `hitches` (every interval over 100 ms with the
  runtime event that overlaps it most as its cause: `pipeline`, `park`, `gpu_wait`,
  `file_read`, `spu_interp`, else `unknown`), `auto_samples` (a 1 s `sample` of the game when
  no present has come for 400 ms inside a window, at most one per 30 s and 10 a run, saved as
  `hitch-<present>.txt`) and `perf` (per window, CPU ms a frame per thread group, the FIFO
  walker's split, GPU busy, GPU waits by reason, pipelines built); `summary.md` a line per
  window and a five-line "where a race frame's time goes" table. `--no-perf` turns frame
  times, the ledger and the auto-samples off (the overhead A/B). After the report, logs over
  10 MB are gzipped (`stderr.log.gz`; read them with `zgrep`/`zcat`).
- The runtime's switches behind that (patch 0086, usable without the harness):
  `PS3RECOMP_FRAME_TIMES=<path>` appends four little-endian u64 per present (present index,
  guest flip index, host ns at submission, host ns when shown or 0), written off the present
  thread; `PS3RECOMP_PERF=1` prints a `[perf]` ledger line every
  `PS3RECOMP_PERF_EVERY_MS` (default 5000) and `[perf]` event lines for a pipeline build over
  2 ms, a park or blocked ACQUIRE over 50 ms, a GPU wait over 5 ms, a file read over 20 ms
  and an interpreted SPU run over 5 ms. `PS3RECOMP_MSL_CACHE=<dir>` and
  `PS3RECOMP_SPIRV_CACHE=<dir>` (ps3recomp's own) keep translated shaders on disk; a cache
  belongs under `$GT6_TREE`, never in the repository.
- `report.json` also has `run_mode` (`A`, `B` or `unknown`: which of the two boot-time SPU
  job patterns the run took, ruling M53; compare runs only within one mode), `spu_jobs` and
  `spu_jobs_per_frame` per window. A hitch that an auto-sample overlapped is marked
  `"sampled": true`, and each `frame_times` window gives `sampled_intervals` and
  `without_sampled` (max, p99, over 100 ms/250 ms/1 s without them), because `sample`
  suspends the game. `--no-auto-sample` turns the sampler off: use it for before/after runs.
  An owner session (`--owner-session`, `scripts/play_owner.sh`) never auto-samples (D125).
- **Shader and pipeline cache (D124).** `boot_game.py` (and so `scripts/play_owner.sh`)
  keeps every translated shader and every pipeline the game has built in
  `$GT6_TREE/shader-cache/<stamp>/` (`msl/`, `spirv/`, `pipelines/`), `<stamp>` being the
  first 16 hex digits of the build's ps3recomp tree stamp (D72): a new build starts a new
  folder, and the harness deletes the folders of other builds. At start the port builds every
  recorded pipeline again on three background threads (`[pipeline-cache]` lines in
  `stderr.log`, `pipeline_cache` in `report.json`), so a race on a warm cache builds almost
  none while it is drawn. The first run of a new build (a cold cache) still builds them as
  they are drawn. To clear the cache: `rm -rf "$GT6_TREE/shader-cache"` (the next run starts
  cold). `--no-shader-cache` runs without it. The runtime's switches (patch 0088):
  `PS3RECOMP_PIPELINE_CACHE=<dir>`, `PS3RECOMP_CACHE_STAMP=<stamp>` (records of another stamp
  are ignored), `PS3RECOMP_PIPELINE_PREWARM_THREADS=<n>` (default 3). The cache is built from
  GT6's own programs, so it never goes into the repository or anywhere outside `$GT6_TREE`.
- `PS3_FIBER_TRACE=<n>` in the environment keeps the last n fiber-context events in memory and writes them to the run's `stderr.log` at exit and on `kill -USR1 <pid>` (the game goes on); the harness sends that signal before it stops a traced run (D80). Attach a debugger only after it: an lldb detach ends the game.
- `PS3_GT6_STALL_WATCH=<ms>` in the environment starts a read-only watch on GT6's GPU sync
  object (0x017C1900, SPURS workload 5's data; batch 22): every period a `[stall-watch]` line
  in `stderr.log` when it changes, and after 8 unchanged periods a dump of the object, its two
  record tables, the 16-byte blocks the type-5 records wait on, the GCM control register
  (put, get) and GT6's user-handler queue;
  `PS3_GT6_STALL_WATCH_SPURS=<ea>` adds the SPURS instance's first 0x100 bytes. No debugger:
  it reads guest memory from inside the process.
- The GPU-wait settings the port sets for GT6 unless the environment already has them (D82,
  D120; for experiments only): `GCM_SEMA_ACQUIRE=1` with `GCM_SEMA_ACQUIRE_MS=5000` (the
  graphics-chip stand-in waits at semaphore acquires, each wait bounded and logged), and
  `GCM_PARK_HOLE_GRACE_MS=0` with `GCM_PARK_GRACE_MS=86400000` (it waits at a park in the
  command stream for ever, or 24 hours, as the console does). The boot line in `stdout.log`
  states the settings in force.
- `GT6_FIFO_POLL_US=<us>` sets how often the frame clock looks at GT6's command stream
  (default 500 microseconds, 50 to 4000; it was 4 ms before D129, and `4000` gives that back
  for an A/B). It does not change the vblank and flip ticks (a 16 ms grid in wall time) or the
  window's 4 ms event pump. `stderr.log` says the value in force (`[rsx] frame clock: ...`).
- `PS3_PAGE_GUARD=<lo>-<hi>` (guest addresses, hex) is a diagnostic write watch (D95): it
  logs the first writer of each page in that range every `PS3_PAGE_GUARD_REARM` seconds
  (default 5), from `PS3_PAGE_GUARD_DELAY` seconds on (default 5), up to `PS3_PAGE_GUARD_MAX`
  lines (default 400). Some kernel-side writes are not seen (`port/gt6_page_guard.cpp`).
- `--host-pad` lets a controller paired with this Mac reach the game; by default runs ignore
  it, so a pad left switched on cannot press buttons in an unattended run (D65).
- Runs are silent by default (D118): cellAudio's null output opens no audio device, and the
  game's audio is still consumed at the console's rate (187.5 blocks a second). No shell
  variable can turn sound on. `--sound` plays on this Mac's default output; it is for the
  owner's own drive only, never for unattended runs.
- Every 5 s the harness checks that macOS reports no audio output for the game's process and
  stops a run that is playing audio (D119; `report.json` `audio_guard`). It is a backstop: the
  environment above is the control. The check starts 5 s in and covers the game's process
  (exit-spawned images run in the same process); `report.json` `audio_guard_unavailable`
  counts checks `pmset` could not make.
- `--audio-ab sdl-dummy` runs a silent A/B with cellAudio's device path on SDL's dummy driver
  instead of the null output (D119); not with `--sound`.
- `--gt6 BINARY` runs another build than `$GT6_TREE/port-build/port/gt6` (it must still be
  current for the patch set, D47).
- `--osk-text TEXT` (repeatable) answers the game's on-screen keyboards in order, e.g.
  `--osk-text John --osk-text Smith` for GT6's player-name page; without it each keyboard is
  confirmed with the text it opened with (D75).

`scripts/prepare_play.py --name play-SUFFIX` makes a second play folder beside `play` (D49),
so a run can keep one folder (a finished first-run install, say) while another is used.

To get to GT6's first menu on a new save (milestone 3) the play folder must already hold a
finished first-run install, which takes about 8 minutes. Make one once and keep it, then run
each boot on an APFS clone of it (`cp -c -R` copies in a moment and takes no extra disk until
the game writes):

```sh
# Once: a play folder with the first-run install done. Cross at 480 s answers
# "Installation complete."; GT6 then restarts itself into its new program (a spawn in
# report.json) and the run ends by itself or at --seconds.
.venv/bin/python scripts/prepare_play.py "$GT6_TREE" --name play-installed
.venv/bin/python scripts/boot_game.py "$GT6_TREE" --play play-installed --until time \
      --seconds 540 --press 480:cross

# Each time: a fresh clone (any new name), then the presses below.
cp -c -R "$GT6_TREE/play-installed" "$GT6_TREE/play-run1"
.venv/bin/python scripts/boot_game.py "$GT6_TREE" --play play-run1 --until time --seconds 300 \
      --png --press 45:cross --press 75:cross --press 125:cross --press 145:cross --press 165:cross
```

A clone carries the install run's "used" mark, so `boot_game.py` warns that the folder was
"used before (expected for a clone of an installed folder)" and `report.json` names the install run in
`play_reused`. For a clean start make a new clone; do not run `prepare_play.py --force` on a
clone or on `play-installed`, because that wipes the install. Delete a clone (`rm -rf`) when its run is done. The scripted presses are `--press 45:cross --press 75:cross --press
125:cross --press 145:cross --press 165:cross` (past the screen-adjust page, the opening movie,
the welcome boxes); the player page is up at about 110 s. `--press 185:cross --press 200:down
--press 210:cross --press 225:down --press 235:cross --osk-text John --osk-text Smith` then
enters two placeholder names and confirms them, and further Cross presses go through the
first drive's tutorial boxes.

Each boot writes `$GT6_TREE/runs/<date-time>/` with `report.json` (outcome, frames, unresolved
imports), `summary.md`, the logs, the dumped frames (`frames/frame_<present>.ppm`) and
`draw_stats.txt` (one `<present> <draw calls> <clears>` line per presented frame).
`report.json` lists each dumped frame with its draw calls, clears and share of non-black pixels
(`frames_list`), and counts the frames that were really drawn: at least one draw call and more
than 1% non-black pixels (`drawn_frames`, `first_drawn`). The outcome is `first_frame` only
when the game flipped a frame and at least one frame was dumped (`flip_no_frame` otherwise). A
play folder that a run has used is not clean: for a clean boot from scratch, run step 3 with
`--force` before the next boot. For runs that start from a finished install, use a fresh
clone instead, as above; there the warning is expected. Re-run step 2 after changing anything under
`patches/`. To take the patches back out of the submodule:
`git -C third_party/ps3recomp checkout . && git -C third_party/ps3recomp clean -fd`.

## Play your own save

Developer preview, for the owner's own sessions at the Mac. Your save lives in
`$GT6_TREE/play-owner` (made on 7 November from the race-test folder) and you play
**directly in it**, so progress accumulates. It is yours: nothing else runs the game in it.

```sh
scripts/play_owner.sh            # silent; add --sound for audio; --dry-run shows the plan
```

The launcher refuses if a game is already running; makes today's backup
`play-owner-backup-<yyyymmdd>` if it does not exist yet (an APFS clone, instant, no extra
disk until the game writes); keeps the 5 newest backups (deleting older ones only after the
new one exists); then runs, with `SDL_JOYSTICK_MFI=0 SDL_JOYSTICK_HIDAPI_PS5=1` set:

```sh
.venv/bin/python scripts/boot_game.py "$GT6_TREE" --play play-owner --owner-session --window --host-pad \
      --until time --frame-max 0
```

- **Backups:** one per day. A second session on the same day is not backed up again (the
  morning's backup is the one to roll back to); backups are listed with
  `ls -d "$HOME/Gran Turismo 6/build/BCES01977-v1.22"/play-owner-backup-*`.
- **Roll back:** close the game, then
  `scripts/play_owner.sh --restore play-owner-backup-<yyyymmdd>`. It refuses if a game is
  running, moves the current save aside as `play-owner-replaced-<time>` (never deleted or pruned automatically;
  the owner deletes it when sure) and clones the backup into `play-owner`. `--dry-run` shows
  the plan.
- **Pair the controller first** (System Settings > Bluetooth; on a DualSense hold Create and
  the PS button until the light bar flashes). `--host-pad` lets it reach the game; without it
  the game ignores every pad (D65).
- **The two `SDL_JOYSTICK_*` variables.** On the owner's first attempt the controller stopped
  answering at a My Home tip box after the window was switched away, although the game kept
  drawing and polling the pad (run 20261107-091334). Restarted with these two variables
  (the DualSense is read directly instead of through Apple's game-controller layer) it kept
  working for the whole drive of about 15 minutes (run 20261107-092441). That the variables
  are the reason is inferred, not proven; the owner later checked that the pad is picked up
  again after switching back in full screen. Keep the window in full screen.
- **Buttons** (GT6's own PS3 defaults on a DualSense): Cross accelerates, Square brakes,
  left stick steers (observed in the owner's drive). Circle goes back, Options is Start
  (pause/race menu) and Create is the PS3's Select (change view): those are the GT6/PS3
  defaults and the DualSense mapping, not yet checked on this port. GT6's own Driving Options can move throttle and brake to the
  analogue triggers; the owner changed GT6's controller settings in the first session and
  saved, and they are kept inside the save, so they persist (and roll back with it).
- The first screen is black until you press **Cross**.
- **Save in GT6 before quitting** (My Home > Save, or after a race when GT6 offers it), then
  quit by closing the window (or Cmd+Q). A session has no time limit: nothing stops the game
  while you play, so it is never cut off in the middle of a save. Closing the window is a
  normal end (`boot_game.py` exits 0 and the summary says the window was closed).
- Sessions never take an automatic `sample` of the game (each one froze it for about a second; D125).
- Sessions dump no frames, and their run folders are not protected from the runs cap: the
  oldest are deleted when `runs/` nears 40 GB, so play never fills the disk (D121).
- `--sound` is optional. The game runs under 20 frames a second (the owner's words; about 12 measured in the race, report.json), so its sound is
  garbled for now (owner, 7 November).
- `boot_game.py` refuses `--play play-owner`, `play-owner-backup-*` and `play-owner-replaced-*` unless `--owner-session` is given (which needs `--host-pad` and `--window`), whether started from the command line or from Python, and `prepare_play.py` never makes or replaces any of them, `--force` included (D121).
- Developers: agents never run the game in `play-owner` or its backups; they test on a clone
  (`cp -c -R`) of it.

## Guard against game files

`scripts/check_no_game_files.py` refuses a file when any of these is true:

- it is larger than 50 MB;
- it starts with a PS3 file signature: SCE container (SELF, SPRX), PKG, firmware PUP,
  PARAM.SFO, EDAT/SDAT, trophy file (TRP), or a PS3 PPU or SPU ELF;
- its SHA-256 is listed in a manifest under `manifests/` (the hashes of every file of a
  built v1.22 game folder). This catches game files that carry no signature at all, which is
  most of them;
- it is an image or video file anywhere but directly in `docs/progress/`, or a progress
  screenshot there larger than 150 KB (D110: only small curated screenshots are committed).

It cannot recognise game files from other versions or editions that have no signature, so
`gt6unpack build` also refuses to write its output inside a git work tree. Run
`scripts/install_hooks.sh` once after cloning to install the check as a pre-commit hook; CI
runs it on every push.

## Credits

- [RPCS3](https://github.com/RPCS3/rpcs3) (GPL-2.0-only): reference for PS3 behaviour. The
  unpacker's key table, SELF decryption and package reader are adapted from its
  `rpcs3/Crypto` code (`key_vault`, `unself`, `unpkg`).
- [ps3recomp](https://github.com/sp00nznet/ps3recomp) (MIT) by Ned Heller / sp00nznet: its
  tools map and translate the game's code (git submodule, dev-only), its runtime runs the
  translated program, and the port's build file and runner (`port/`) are adapted from its
  project template (MIT). Its runtime includes `at3_standalone` (LGPL-2.1), PPSSPP's
  extraction of FFmpeg's ATRAC3plus decoder.
  The changes this project makes to ps3recomp (`patches/ps3recomp/0001`-`0088`) are
  derivative of it and carry its MIT licence; they are meant to go upstream under MIT.
  Patches 0004, 0005, 0007, 0011-0024, 0026, 0028-0039, 0048, 0049, 0051, 0059, 0062-0067, 0070-0075, 0077 and 0084 follow RPCS3's
  behaviour (error answers, checks, lv2 and library semantics; each header names what);
  RPCS3 is a behaviour reference only, and no RPCS3 code is copied into them.
- [bloodborne_mac_port](https://github.com/Wooloomooloo2/bloodborne_mac_port): launcher,
  renderer machinery and project conventions; the idea of a persistent pipeline cache built
  again in the background at start (patch 0088, D124; no code taken).
- [SDL2](https://www.libsdl.org/) (zlib), [glslang](https://github.com/KhronosGroup/glslang) and
  [SPIRV-Cross](https://github.com/KhronosGroup/SPIRV-Cross) (Apache-2.0): installed from
  Homebrew and linked into the locally built program for controllers, sound and shader
  translation; none of them is in this repository.
- [doctest](https://github.com/doctest/doctest) (MIT): C++ test framework.

See `THIRD-PARTY-NOTICES.md` for licence details.

## Licence

The project is GPL-2.0-or-later, except the unpacker `gt6unpack` (`tools/gt6unpack/`), which
is GPL-2.0-only because it includes code adapted from RPCS3, which is GPL-2.0-only. Each
source file states its licence in an `SPDX-License-Identifier` line. See `LICENSE` (GPL-2.0
text) and `THIRD-PARTY-NOTICES.md`.
