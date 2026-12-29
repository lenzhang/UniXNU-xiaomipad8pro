#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Run the kext suite under ASan and UBSan, and the process suite under TSan too.
set -uo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
P=$D/package/PianoFastrpc
S=$D/package/PianoSensors
CC_BIN=${CC:-cc}
CXX_BIN=${CXX:-c++}
T=$(mktemp -d "${TMPDIR:-/tmp}/sanitize.XXXXXX") || exit 1
SAN=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
export ASAN_OPTIONS=detect_stack_use_after_return=1
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0
bad=0

# These two run beside the others; their results are printed last.
"$P/tests/process-suite.sh" "$T/process-asan" -Werror "${SAN[@]}" > "$T/process-asan.log" 2>&1 & process_asan=$!
"$P/tests/process-suite.sh" "$T/process-tsan" -Werror -fsanitize=thread > "$T/process-tsan.log" 2>&1 & process_tsan=$!

echo "== kext suite under ASan+UBSan"
mkdir -p "$T/kext"
for f in Plan Wire Pool Files; do
    "$CC_BIN" -std=c11 -Wall -Wextra "${SAN[@]}" -I "$P" -c "$P/PianoFastrpc$f.c" -o "$T/kext/$f.o" || exit 1
done
"$CC_BIN" -std=c11 -Wall -Wextra "${SAN[@]}" -I "$P" -DPF_VFS_HOST_TEST -c "$P/PianoFastrpcVfs.c" -o "$T/kext/Vfs.o" || exit 1
"$CXX_BIN" -std=c++20 -Wall -Wextra "${SAN[@]}" -I "$P" -DPF_DMA_HOST_TEST -c "$P/PianoFastrpcDma.cpp" -o "$T/kext/Dma.o" || exit 1
"$CXX_BIN" -std=c++20 -Wall -Wextra -Werror "${SAN[@]}" -I "$P" -I "$S" "$P/tests/fastrpc_host.cpp" \
    "$T/kext/Plan.o" "$T/kext/Wire.o" "$T/kext/Pool.o" "$T/kext/Files.o" "$T/kext/Vfs.o" "$T/kext/Dma.o" -o "$T/kext_host" || exit 1
"$T/kext_host" > "$T/kext.log" 2>&1
rc=$?
summary=$(grep -a "host tests:" "$T/kext.log" | tail -1)
findings=$(grep -ac "runtime error\|ERROR: AddressSanitizer\|ERROR: LeakSanitizer" "$T/kext.log")
echo "   rc=$rc, ${summary:-no summary}, sanitizer findings $findings"
if [ $rc -ne 0 ] || [ "$findings" != 0 ]; then bad=1; grep -a "^FAIL\|runtime error\|ERROR" "$T/kext.log" | head -5 | cut -c1-200; fi

echo "== process suite under ASan+UBSan, and under TSan"
wait $process_asan || bad=1
wait $process_tsan || bad=1
sed 's/^/   /' "$T/process-asan.log" "$T/process-tsan.log"

if [ $bad -ne 0 ]; then echo "sanitize: PROBLEM (logs in $T)"; exit 1; fi
echo "sanitize: every suite green and clean"
