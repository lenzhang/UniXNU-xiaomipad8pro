#!/bin/bash
# SPDX-License-Identifier: MIT
# Gate row "compositor cost": what a displayed frame costs WindowServer with the NEW bundle against the INSTALLED one, on
# CompositorCostHost.mm's scenes at 3048x2032 with two and three frames in flight. Every userland step runs it.
#
# usage: compositor-cost.sh INSTALLED.bundle NEW.bundle TREE
#   TREE       a built source tree: its out/direct-a830/arm64e (DIRECT_A830_BUILD overrides) has the register headers. The
#              fake kernel is this checkout's, so both bundles must speak its ABI. A bundle since 760c4c87c has no compute
#              fake kernel in its library: it gets the tree's libpiano_a830_direct_mock.a.
#
# Limits, NEW against INSTALLED (compositor-cost.py):
#   + 2 %      instructions per frame of the main thread, and of all other threads, once Core Animation has compiled the scene's
#              shaders; the fake kernel's own are taken off
#   + 5 %      kernel calls, submits, waits, allocations, maps, temporary bytes, passes + colour flushes (each cleans the
#              caches once) per frame, and the most temporary bytes in flight
#   + 50 MiB   GPU memory while frames run, and its peak: one full-screen surface of 8 bytes per pixel, the scratch every pass shares
#   +  4 MiB   GPU memory six seconds after the last frame
#   a process that never stops drawing, with its shaders compiled by itself (cold) and read from the cache (warm), at the end
#   of COMPOSITOR_COST_MOTION seconds (default 120) at 60 frames per second, of 8 s with one frame per second, and of 6 s without:
#   + 50 MiB   its GPU memory while it draws, + 4 MiB once it stopped
#   +  4 MiB   its own heap, at each of the three
#   16 MiB     its own heap once it stopped, cold over warm (the new bundle alone): what it keeps for having compiled its shaders
#   0          BOs left whose free the kernel refused once, because a job was unfinished
#   0          register blocks built (piano_render_state_blocks_built): every pipeline and state has drawn before
#   captures   not more of them early, and their passes in the ring at most 20 % later
# Exit 0 only when every row holds.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
[ "$#" = 3 ] || { sed -n '3,26p' "$0" >&2; exit 2; }
installed=$(cd "$1" && pwd) && new=$(cd "$2" && pwd) && tree=$(cd "$3" && pwd) || exit 2
out=$(mktemp -d "${TMPDIR:-/tmp}/compositor-cost.XXXXXX") || exit 1
trap 'rm -rf "$out"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

. "$here/compositor-host.sh"
prepare installed "$installed" & a=$!
prepare new "$new" & b=$!
wait "$a" && wait "$b" || exit 1

# The counts repeat exactly; of the instructions the least of three runs counts, the two bundles taking turns.
for round in 1 2 3; do
    for row in "desktop 40 3" "weather 20 3" "capture 40 3" "editor 20 3" "editor500 20 3"; do
        read -r scene frames flight <<<"$row"
        run installed "$installed" "$scene" "$frames" "$flight" COMPOSITOR_COST_NO_IDLE=1 || exit 1
        run new "$new" "$scene" "$frames" "$flight" COMPOSITOR_COST_NO_IDLE=1 || exit 1
    done
done
# Two frames in flight, and the memory that stays: six seconds of sleep each, so side by side. There the hosts disturb each
# other: one buffer more in a run is timing, so here too the least counts, of two runs.
for round in 1 2; do
    pids=()
    for scene in desktop weather; do
        run installed "$installed" "$scene" 20 2 & pids+=($!)
        run new "$new" "$scene" 20 2 & pids+=($!)
    done
    for pid in "${pids[@]}"; do wait "$pid" || exit 1; done
done
# The memory of a process that never stops drawing. Runs of 20 to 40 frames end before the pass scratch's first period does, and
# the rows above count GPU memory only: u7-mem and u7-canvas passed them and held 130 MiB more on the tablet. The cold run
# fills the cache the warm one reads: that of Metal's compiler service, or a bundle's own before slim-service-1227.
for kind in cold:15 "warm:${COMPOSITOR_COST_MOTION:-120}"; do
    pids=()
    for scene in desktop weather; do
        for side in installed new; do
            [ "$side" = installed ] && bundle=$installed || bundle=$new
            mkdir -p "$out/$side/cache-$scene"
            run "$side" "$bundle" "$scene" 1 2 COMPOSITOR_COST_STEADY="$kind" \
                DIRECT_SERVICE_CACHE="$out/$side/cache-$scene" \
                PIANO_DIRECT_RENDER_CACHE_DIR="$out/$side/cache-$scene" & pids+=($!)
        done
    done
    for pid in "${pids[@]}"; do wait "$pid" || exit 1; done
done
python3 -B "$here/compositor-cost.py" "$out/installed/lines" "$out/new/lines"
