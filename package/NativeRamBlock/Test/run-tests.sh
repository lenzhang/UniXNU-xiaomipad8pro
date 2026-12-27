#!/bin/bash
# Host tests of NativeRamBlock's disk and store code (no tablet, no kernel): build each test with the host compiler and run it.
#   package/NativeRamBlock/Test/run-tests.sh [SEED.img]   SEED: also print SeedDisk.h's identity of a packed seed (seed-identity.cpp),
#                                                          to compare with tooling/persist/common.py seed_info
# From upstream (UniXNU drivers/NativeRamBlock/Test, see ../UPSTREAM): sparse, persist (adapted to the store guard), direct, seeddisk,
# seed-identity. UniXNU-piano: guard (the store guard, replace, flatten with power cuts, self-contained stores, header compatibility),
# volatile (VolatileDisk.h), volatile-stress (VolatilePool.h: sustained writes, the budget, low memory, unmap, threads with a refill
# thread and a watchdog, and the model of the 2026-11-11 hang; about 20 s), volatile-pool (VolatilePool.h against the 2026-11-12
# desktop session: the boot reservation, fragmented and exhausted address ranges, the backoff, bursts, unmap and the reads after
# it; about 4 s), power (PowerHold.h: the Data disk's part of a system
# sleep), concurrent (direct admission, page ranges, durable bitmap publication and drains), batch (data-store-batch-publish:
# every power cut of cached first touches, sync and bitmap publication; about 30 s), split (data-store-split against the serial
# loop, failures, and a timing model), pipeline (data-store-pipeline: cached writes complete with their command in flight; power cuts,
# failures, negative controls, threads), stagepool (StagePool.h: the staging memory all requests share), staging-lifetime (the whole
# driver on HostKernel.h: the staging memory wired before use, in use, after a lost command and after the close), and the serial command/byte transcript from 8301b9bb. Binaries go to a temporary directory.
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
tests="sparse persist direct seeddisk guard volatile volatile-stress volatile-pool power concurrent batch split stagepool pipeline dataio daily log-quiet serial-parity async-snapshot"
# depth wants 31 threads asleep at once for 300 us, which the build machine's scheduler does not give: always on the Mac.
if elsewhere "$0" "$@"; then tests=depth; elif [ "$(uname -s)" = Darwin ]; then tests="$tests depth"; fi
T=$(cd "$(dirname "$0")" && pwd)
B=$(mktemp -d "${TMPDIR:-/tmp}/native-ram-block.XXXXXX"); trap 'rm -rf "$B"' EXIT
fail=0
# This digest covers the complete command/return trace and disk bytes from the base commit's DirectDisk.h.
serial_hash=3ef1a172ffcdd70afaa4999ebf9b4bdedd5492505dff900f08169be9707c88b1
for mode in plain san; do
  extra=(-O2)
  [ "$mode" = san ] && extra=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
  for t in $tests; do
    if ! clang++ -std=c++17 -UNDEBUG -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -I "$T/.." \
         -Wframe-larger-than=2048 -pthread "${extra[@]}" -o "$B/$t" "$T/$t.cpp"; then
      echo "FAIL $t ($mode): does not build"
      fail=1
      continue
    fi
    if [ "$t" = serial-parity ]; then
      if "$B/$t" > "$B/serial-transcript" &&
          [[ $(shasum -a 256 "$B/serial-transcript" | cut -d ' ' -f 1) = "$serial_hash" ]]; then
        echo "$t ($mode): byte-identical I/O transcript and durable store versus 8301b9bb"
      else
        echo "FAIL $t ($mode): transcript differs from 8301b9bb"
        fail=1
      fi
    elif out=$("$B/$t" 2>&1); then
      echo "$t ($mode): $out"
    else
      echo "FAIL $t ($mode): $out"
      fail=1
    fi
  done
done
if ! "$T/staging-lifetime.sh"; then echo "FAIL staging-lifetime"; fail=1; fi
if [ $# -gt 0 ]; then
  clang++ -std=c++17 -O2 -Wno-unused-function -I "$T/.." -Wframe-larger-than=2048 -o "$B/seed-identity" "$T/seed-identity.cpp"
  echo "seed identity of $1: $("$B/seed-identity" "$1")"
fi
exit $fail
