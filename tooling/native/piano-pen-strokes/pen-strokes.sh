#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, unlocked, no finger on the glass: does a stroke vanish from a note while the next one is written (GitHub #44)?
# A made-up pen writes A, then B; pictures of the screen are taken while B is written and read pixel by pixel. About 15 s.
#   bash make-run.sh > one-file.sh            (on the Mac; the tablet gets that file, with the program of pictures.c in it)
#   bash one-file.sh [X Y [OUT, a new folder (/private/var/tmp/w571-TIME)]]
# The screen before, by hand: README.md. X,Y is the top left corner of the writing area in panel pixels (850 800); it is 1500 x 520.
# The last lines say PASS or FAIL for each source of pictures, or NO WORD and why. Exit: 0 A stayed, 1 it vanished, 2 no word.
set -u
pictures_b64=''   # make-run.sh fills this in
x=${1:-850}; y=${2:-800}; out=${3:-/private/var/tmp/w571-$(date +%H%M%S)}
stop() { echo "NO WORD  $*" >&2; exit 2; }
case "$x$y" in *[!0-9]*) stop "X and Y are numbers of panel pixels" ;; esac
[ "$(id -u)" = 0 ] || stop "root only: the made-up pen and the scanout"
[ -n "$pictures_b64" ] || stop "no helper in this file: run what make-run.sh prints"
pen=$(sysctl -n machdep.piano_touch_pen 2>/dev/null) || stop "this touch driver has no pen"
case "$pen " in *service=1*) ;; *) stop "the pen's service is not there (the panel's pen numbers did not come): ${pen:0:200}" ;; esac
touch=$(sysctl -n machdep.piano_touch_inject 2>/dev/null) || stop "this touch driver does not take made-up touches"
case "$touch " in *" rotation=0 "*) ;; *) stop "the screen has to be in landscape, not turned (rotation 0)" ;; esac
mkdir -m 700 "$out" || exit 2
echo "$pictures_b64" | base64 -D | gunzip > "$out/pictures" && chmod 755 "$out/pictures" || exit 2
user=$(stat -f %Su /dev/console); uid=$(id -u "$user")
flips() { sysctl -n machdep.native_gop_flip_trace 2>/dev/null | grep '^#'; }
jobs_of() { sysctl -n machdep.piano_gpu_frames 2>/dev/null; }

launchctl asuser "$uid" sudo -u "$user" open -a Notes || stop "Notes does not open"
sleep 2
flips | tail -1 > "$out/flip-start"; jobs_of > "$out/gpu-start"
( while [ ! -e "$out/stop" ]; do flips; sleep 0.5; done > "$out/flips" ) & reader=$!
launchctl asuser "$uid" "$out/pictures" "$x" "$y" "$out" > "$out/pictures.txt" 2>&1; word=$?
touch "$out/stop"; wait "$reader"; jobs_of > "$out/gpu-end"
played=$(sysctl -n machdep.piano_touch_inject | sed -n 's/.* last="\([^"]*\).*/\1/p')

echo "== pictures of the area at $x,$y (PNGs in $out)"
grep '^  ' "$out/pictures.txt"
echo "== GPU jobs meanwhile"
awk '/^p / { n = ""; jobs = 0; pid = ""
       for (i = 2; i <= NF; i++) { if ($i ~ /^pid=/) pid = $i; if ($i ~ /^jobs=/) jobs = substr($i, 6) }
       if (match($0, / name=.*/)) n = substr($0, RSTART + 6)
       if (FNR == NR) old[pid n] = jobs; else if (jobs - old[pid n] > 0) print "  " jobs - old[pid n], n }' "$out/gpu-start" "$out/gpu-end" | sort -rn | head -5
echo "== presents (slot letters: b the desktop, c the pointer, v video, o a layer that no plane shows, - nothing new)"
cat "$out/flip-start" "$out/flips" | awk '
  { number = substr($1, 2) + 0; if (!first) first = number; if (number <= first || seen[number]++) next
    for (i = 2; i <= NF; i++) if ($i ~ /^kinds=/) kinds[$i]++; else if ($i ~ /^res=/) kinds[$i]++ }
  END { for (k in kinds) printf "  %s %d\n", k, kinds[k] }' | sort
echo "== verdict"
case "$played" in played*) ;; *) echo "NO WORD  the pen did not play: ${played:-no word from the touch driver}"; exit 2 ;; esac
grep -v '^  ' "$out/pictures.txt"
exit "$word"
