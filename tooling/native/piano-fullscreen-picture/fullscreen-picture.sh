#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# On the tablet, as root, started while a full-screen picture is black (or fine, to compare): names the step where the picture is lost.
# Read only, about 20 s. Move the pointer a little while it runs: the last line says whether it still has a plane of its own.
#   bash fullscreen-picture.sh [SECONDS (20, at most 50)]
# The steps, in order: the app draws (piano_gpu_frames), CoreAnimation puts its picture into the desktop or hands it over as a plane of
# its own (the slots of each swap), the display driver shows it (the flip trace, docs/drivers/native-gop-display.md 5d).
set -u
seconds=${1:-20}
case $seconds in ''|*[!0-9]*) echo "usage: fullscreen-picture.sh [SECONDS]" >&2; exit 2 ;; esac
[ "$seconds" -ge 1 ] && [ "$seconds" -le 50 ] || { echo "SECONDS is 1 to 50" >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo "root only" >&2; exit 1; }
out=$(mktemp -d) || exit 1
trap 'rm -rf "$out"' EXIT
trace() { sysctl -n machdep.native_gop_flip_trace | grep '^#'; }
trace > "$out/start" || { echo "no flip trace on this system" >&2; exit 1; }
sysctl -n machdep.piano_gpu_frames > "$out/gpu0" 2> /dev/null
# The ring holds 256 presents, two seconds at 120 Hz: read before it wraps, each present kept once.
i=0
while [ "$i" -lt $((seconds * 2)) ]; do sleep 0.5; trace; i=$((i + 1)); done > "$out/run"
sysctl -n machdep.piano_gpu_frames > "$out/gpu1" 2> /dev/null

echo "== what the driver says it can show (one line per display)"
ioreg -l -w0 -r -c NativeGopDisplay | grep -E '"(IOMFBNumLayers|IOMFBSupportsGPLite|IOMFBYUVSupportKey)" =' | sed 's/^[ |]*//' | sort | uniq -c
echo "== GPU jobs during the run, the five busiest"
awk '/^p / { n = ""; jobs = 0; pid = ""
       for (i = 2; i <= NF; i++) { if ($i ~ /^pid=/) pid = $i; if ($i ~ /^jobs=/) jobs = substr($i, 6) }
       if (match($0, / name=.*/)) n = substr($0, RSTART + 6)
       if (FNR == NR) old[pid n] = jobs; else if (jobs - old[pid n] > 0) print jobs - old[pid n], n }' "$out/gpu0" "$out/gpu1" | sort -rn | head -5
echo "== presents"
# Only what came after the start, and the last present before it: that one is on the panel now. Older lines are from before full screen.
last=$(tail -1 "$out/start" | sed 's/^#\([0-9]*\).*/\1/')
tail -1 "$out/start" | cat - "$out/run" | awk -v seconds="$seconds" -v last="${last:-0}" '
  { number = substr($1, 2) + 0; if (number < last || seen[number]++) next
    swap = kind = kinds = op = res = cur = ""
    for (i = 2; i <= NF; i++) {
      if ($i ~ /^swap=/) { swap = substr($i, 6) + 0; kind = $(i + 1) }
      if ($i ~ /^kinds=/) kinds = substr($i, 7)
      if ($i ~ /^op=/) op = substr($i, 4)
      if ($i ~ /^res=/) res = substr($i, 5)
      if ($i ~ /^cur=/) cur = substr($i, 5)
    }
    if (number == last) first = swap; else { total++; if (kind != "cursor" && kind != "hide") pictures++; results[res]++
      if (op ~ /m/ && cur == "shown") moves++ }
    if (swap > newest) newest = swap
    all[kinds]++
    if (index(kinds, "o")) other = index(kinds, "o")
    if (index(kinds, "v")) video = index(kinds, "v")
    if (index(kinds, "b")) base = index(kinds, "b")
  }
  END {
    for (k in all) printf "slots %s: %d\n", k, all[k]
    for (r in results) printf "result %s: %d\n", r, results[r]
    printf "%d swaps, %d desktop pictures shown in %d s\n", newest - first, pictures, seconds
    print "   (slot letters: b the desktop, c the pointer, v video under it, o a layer that no plane shows, - nothing new)"
    print "== verdict"
    if (other) printf "LOST AT THE HANDOVER: CoreAnimation gives the picture as a layer of its own in slot %d, and the driver has no plane for it.\n", other - 1
    else if (video) printf "VIDEO LAYER: the picture is a video layer in slot %d that the driver puts under the desktop. If it is black, it is lost there.\n", video - 1
    else if (base > 1) printf "LOST AT THE HANDOVER: the desktop is in slot %d, so a layer that no plane shows has held slot 0 since before this run.\n", base - 1
    else if (pictures >= seconds * 5) print "NOT LOST IN THE DISPLAY PATH: the picture is part of the desktop and the desktop is shown. If it is black, the app or the GPU drew it black."
    else print "NO NEW PICTURES: the picture is part of the desktop and hardly any desktop frame comes. The app gives WindowServer none (is it paused?)."
    printf "pointer moves on its own plane: %d\n", moves
  }'
