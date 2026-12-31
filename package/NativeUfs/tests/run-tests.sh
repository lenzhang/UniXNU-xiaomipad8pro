#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host tests of the transport, power and GPT/FAT paths and the Data consumer's
# concurrency, write-back and store guard. Each runs plain and with ASan/UBSan.
#   package/NativeUfs/tests/run-tests.sh          UFS_TEST_VERBOSE=1 also prints RootPower.h's console lines
#   UFS_READ_COPY_BENCH=1 adds the model's 1 GiB copy benchmark
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
if elsewhere "$0" "$@"; then exit 0; fi
T=$(cd "$(dirname "$0")" && pwd)
B=$(mktemp -d "${TMPDIR:-/tmp}/native-ufs.XXXXXX"); trap 'rm -rf "$B"' EXIT
FLAGS=(-std=c++17 -UNDEBUG -Wall -Wextra -Werror -Wno-unused-parameter -Wno-unused-function -Wno-unused-variable
       -DNATIVE_UFS_SM8750=1 -DNATIVE_UFS_UNVERIFIED_ROOT=1)
fail=0
R="$T/../../NativeRamBlock/tests"
FAT="$T/../../PianoPower"
for t in SmmuTakeover CoherentDma NvramController RootCommands CommandVotes RootPower SleepClocks RootShutdown RootRecover RootWindowRead RootDirect RootDirectRead RootDevice RuntimeQuery RootRpmb StartupDiskEsp StoreDerived LargeStore WideTransfer CompletionIrq CompletionIrqRace SlotPool AsyncSlotSnapshot \
         writeback_barrier_model_host ramblock_concurrent_quarantine_host; do
  modes="plain san"; [ $t = CompletionIrqRace ] && modes="plain san tsan"   # native-ufs-irq: the handler and the waiters as threads
  [ $t = SlotPool ] && modes="plain san tsan"                                # ufs-slots: the pool with 31 data slots and threads
  for mode in $modes; do
    extra=(-O2); [ $mode = san ] && extra=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
    [ $mode = tsan ] && extra=(-O1 -g -fsanitize=thread)
    extra+=(-Wframe-larger-than=2048 -Wno-error=frame-larger-than)
    source="$T/$t.cpp"
    build=("${FLAGS[@]}")
    objects=()
    case $t in
      StartupDiskEsp)
        clang -std=c11 -Wall -Wextra -Werror "${extra[@]}" -c "$FAT/FatVolume.c" -o "$B/fat-$mode.o"
        build+=(-I "$FAT")
        objects+=("$B/fat-$mode.o")
        ;;
      CompletionIrqRace|SlotPool) build+=(-pthread) ;;
      *_host)
        source="$R/$t.cpp"
        build=(-std=c++20 -UNDEBUG -Wall -Wextra -Werror -pthread -DNATIVE_UFS_SM8750=1)
        ;;
    esac
    [ "$t" = WideTransfer ] && extra+=(-Werror=frame-larger-than)
    if ! clang++ "${build[@]}" "${extra[@]}" -o "$B/$t-$mode" "$source" ${objects[@]+"${objects[@]}"} 2> "$B/$t-$mode.log"; then
      echo "FAIL $t ($mode): does not build"; cat "$B/$t-$mode.log"; fail=1; continue
    fi
    if [ -s "$B/$t-$mode.log" ]; then cat "$B/$t-$mode.log"; fi
    if out=$("$B/$t-$mode" 2>&1); then echo "$t ($mode):"; echo "$out" | sed 's/^/  /'; else echo "FAIL $t ($mode):"; echo "$out"; fail=1; fi
  done
done
if [ "$fail" = 0 ] && [ "${UFS_READ_COPY_BENCH:-0}" = 1 ]; then
  "$B/RootDirectRead-plain" --bench
fi
exit $fail
