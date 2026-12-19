#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# sanitize.sh: the port's host tests (tests/fastrpc_port_host.cpp + tests/dspqueue_host.cpp) and the PianoFastrpc kext's
# host tests (package/PianoFastrpc/tests/fastrpc_host.cpp) under AddressSanitizer + UndefinedBehaviorSanitizer.
# Builds in a fresh mktemp directory (nothing in the tree is touched, nothing is deleted); exit 0 only when both suites
# report 0 failures and the sanitizers print nothing.
#   usage: tests/sanitize.sh [LOOPS]     LOOPS (default 1) runs the port suite that many times (a flake hunt)
#   environment: CC/CXX (default cc/c++)
set -uo pipefail
D=$(cd "$(dirname "$0")/../../../.." && pwd)
F=$D/tooling/native/fastrpc
P=$D/package/PianoFastrpc
S=$D/package/PianoSensors
CC_BIN=${CC:-cc}
CXX_BIN=${CXX:-c++}
LOOPS=${1:-1}
T=$(mktemp -d "${TMPDIR:-/tmp}/sanitize.XXXXXX") || exit 1
SAN=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
export ASAN_OPTIONS=detect_stack_use_after_return=1
export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=0
bad=0

echo "== port suite under ASan+UBSan"
for f in remote_darwin rpcmem_darwin transport_ioconnect dspqueue_darwin dspqueue_rpc_stub; do
    "$CC_BIN" -std=c11 -Wall -Wextra -Werror "${SAN[@]}" -I "$F/include" -I "$F/src" -c "$F/src/$f.c" -o "$T/$f.o" || exit 1
done
"$CC_BIN" -std=c11 -Wall -Wextra -Werror "${SAN[@]}" -c "$F/tests/calculator_skel.c" -o "$T/calculator_skel.o" || exit 1
"$CC_BIN" -std=c11 -Wall -Wextra -Werror "${SAN[@]}" -I "$F/include" -I "$F/llama-shim/htp_iface" -c "$F/llama-shim/htp_iface/htp_iface_stub.c" -o "$T/htp_iface_stub.o" || exit 1
"$CXX_BIN" -std=c++20 -Wall -Wextra -Werror "${SAN[@]}" -I "$F/include" -I "$F/src" \
    "$F/tests/fastrpc_port_host.cpp" "$F/tests/dspqueue_host.cpp" "$T"/*.o -o "$T/port_host" \
    -framework IOKit -framework CoreFoundation || exit 1
for i in $(seq 1 "$LOOPS"); do
    "$T/port_host" > "$T/port.$i.log" 2>&1
    rc=$?
    summary=$(grep -a "port host tests:" "$T/port.$i.log" | tail -1)
    findings=$(grep -ac "runtime error\|ERROR: AddressSanitizer\|ERROR: LeakSanitizer" "$T/port.$i.log")
    echo "   run $i: rc=$rc, ${summary:-no summary}, sanitizer findings $findings"
    if [ $rc -ne 0 ] || [ "$findings" != 0 ]; then bad=1; grep -a "^FAIL\|runtime error\|ERROR" "$T/port.$i.log" | head -5 | cut -c1-200; fi
done

echo "== kext suite under ASan+UBSan"
mkdir -p "$T/kext"
for f in Plan Wire Pool Files; do
    "$CC_BIN" -std=c11 -Wall -Wextra "${SAN[@]}" -I "$P" -c "$P/PianoFastrpc$f.c" -o "$T/kext/$f.o" || exit 1
done
"$CC_BIN" -std=c11 -Wall -Wextra "${SAN[@]}" -I "$P" -DPF_VFS_HOST_TEST -c "$P/PianoFastrpcVfs.c" -o "$T/kext/Vfs.o" || exit 1
"$CXX_BIN" -std=c++20 -Wall -Wextra -Werror "${SAN[@]}" -I "$P" -I "$S" "$P/tests/fastrpc_host.cpp" \
    "$T/kext/Plan.o" "$T/kext/Wire.o" "$T/kext/Pool.o" "$T/kext/Files.o" "$T/kext/Vfs.o" -o "$T/kext_host" || exit 1
"$T/kext_host" > "$T/kext.log" 2>&1
rc=$?
summary=$(grep -a "host tests:" "$T/kext.log" | tail -1)
findings=$(grep -ac "runtime error\|ERROR: AddressSanitizer\|ERROR: LeakSanitizer" "$T/kext.log")
echo "   rc=$rc, ${summary:-no summary}, sanitizer findings $findings"
if [ $rc -ne 0 ] || [ "$findings" != 0 ]; then bad=1; grep -a "^FAIL\|runtime error\|ERROR" "$T/kext.log" | head -5 | cut -c1-200; fi

if [ $bad -ne 0 ]; then echo "sanitize: PROBLEM (logs in $T)"; exit 1; fi
echo "sanitize: both suites green and clean"
