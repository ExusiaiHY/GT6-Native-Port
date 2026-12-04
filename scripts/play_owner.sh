#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The owner's launcher: play GT6 on your own save in $GT6_TREE/play-owner.
#
#   scripts/play_owner.sh [--sound] [--dry-run]
#   scripts/play_owner.sh --restore <backup-name> [--dry-run]
#
# Refuses if a game is already running. Makes today's APFS backup
# play-owner-backup-<yyyymmdd> if missing (cp -c -R), keeps the 5 newest backups (older ones
# go only after today's exists; one backup per day, so a second session on the same day is not
# backed up again), then runs boot_game.py on play-owner with the controller
# variables. --sound plays the game's audio. --dry-run prints the backup, the clean-up and the
# command, and changes nothing. --restore moves play-owner aside (play-owner-replaced-<time>,
# never deleted) and clones the named backup into its place. GT6_TREE defaults to ~/Gran Turismo 6/build/BCES01977-v1.22.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
tree=${GT6_TREE:-$HOME/Gran Turismo 6/build/BCES01977-v1.22}
today=${PLAY_OWNER_DATE:-$(date +%Y%m%d)}
pattern=${PLAY_OWNER_RUNNING_PATTERN:-boot_game\.py|port-build/port/gt6}
cp_cmd=${PLAY_OWNER_CP:-cp}
sound=; dry=0; restore=; want_restore=0
while [ $# -gt 0 ]; do
  case $1 in
    --sound) sound=--sound ;;
    --dry-run) dry=1 ;;
    --restore) shift; [ $# -gt 0 ] || { echo "--restore needs a backup name" >&2; exit 2; }
               want_restore=1; restore=$1 ;;
    *) echo "usage: play_owner.sh [--sound] [--dry-run] | --restore <backup-name> [--dry-run]" >&2; exit 2 ;;
  esac
  shift
done
[ -d "$tree/play-owner" ] || { echo "no $tree/play-owner" >&2; exit 1; }
found=$(pgrep -fl "$pattern" 2>/dev/null | head -n 3 || true)
if [ -n "$found" ]; then
  echo "a game is already running; close it first. Found:" >&2; echo "$found" >&2; exit 1
fi
if [ $want_restore = 1 ]; then
  case $restore in
    play-owner-backup-[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]) ;;
    *) echo "not a backup name: $restore (see: ls -d \"$tree\"/play-owner-backup-*)" >&2; exit 1 ;;
  esac
  [ -d "$tree/$restore" ] || { echo "no such backup: $tree/$restore" >&2; exit 1; }
  aside="play-owner-replaced-${PLAY_OWNER_TIME:-$(date +%Y%m%d-%H%M%S)}"
  n=1; base=$aside
  while [ -e "$tree/$aside" ]; do n=$((n+1)); aside="$base-$n"; done   # never nest in an old one
  if [ $dry = 1 ]; then
    echo "would move play-owner to $aside and clone $restore into play-owner"; exit 0
  fi
  rm -rf "${tree:?}/play-owner.partial"
  mv "$tree/play-owner" "$tree/$aside"
  if "$cp_cmd" -c -R "$tree/$restore" "$tree/play-owner.partial" && mv "$tree/play-owner.partial" "$tree/play-owner"; then
    echo "restored $restore; the previous save is kept as $aside"; exit 0
  fi
  rm -rf "${tree:?}/play-owner.partial" || true
  rm -rf "${tree:?}/play-owner" || true
  if [ -e "$tree/play-owner" ]; then   # mv would put the save inside the leftover folder
    echo "restore failed and $tree/play-owner could not be cleared; your save is safe in $tree/$aside" >&2; exit 1
  fi
  mv "$tree/$aside" "$tree/play-owner"
  echo "restore failed; play-owner is unchanged" >&2; exit 1
fi
backup="$tree/play-owner-backup-$today"
cmd=(env SDL_JOYSTICK_MFI=0 SDL_JOYSTICK_HIDAPI_PS5=1 "$here/.venv/bin/python"
     "$here/scripts/boot_game.py" "$tree" --play play-owner --owner-session --window --host-pad
     --until time --frame-max 0)   # no time limit, no frame dumps (D121, final review I-3/I-5)
[ -n "$sound" ] && cmd+=("$sound")
if [ -e "$backup" ]; then echo "backup exists: $backup"
elif [ $dry = 1 ]; then echo "would back up: cp -c -R play-owner $backup"
else
  rm -rf "${backup:?}.partial"
  if "$cp_cmd" -c -R "$tree/play-owner" "$backup.partial" && mv "$backup.partial" "$backup"; then
    echo "backup made: $backup"
  else
    rm -rf "${backup:?}.partial"; echo "backup failed; not starting" >&2; exit 1
  fi
fi
# Keep the 5 newest backups (names sort by date); today's exists (or would) before any goes.
names=$( (for d in "$tree"/play-owner-backup-[0-9][0-9][0-9][0-9][0-9][0-9][0-9][0-9]; do
            [ -d "$d" ] && [ ! -L "$d" ] && basename "$d"; done; basename "$backup") | sort -u)
old=$(printf '%s\n' "$names" | sort -r | tail -n +6)
for n in $old; do
  if [ $dry = 1 ]; then echo "would delete old backup: $n"
  else rm -rf "${tree:?}/$n"; echo "deleted old backup: $n"; fi
done
if [ $dry = 1 ]; then printf 'would run:'; printf ' %q' "${cmd[@]}"; echo; exit 0; fi
exec "${cmd[@]}"
