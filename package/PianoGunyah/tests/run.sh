#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU-piano contributors. All rights reserved.
# PianoGunyah's host tests: run.sh OUT. The driver's kernel headers are all tests/host_kernel.h here.
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
T=$1
mkdir -p "$T/include/IOKit" "$T/include/kern"
for header in IOKit/{IOLib,IOBufferMemoryDescriptor,IOKitKeys,IODeviceTreeSupport,IOService,IOUserClient}.h \
              kern/{clock,sched_prim,thread,thread_call}.h PianoIrq.h PianoPowerContract.h; do
  echo '#include "host_kernel.h"' > "$T/include/$header"
done
flags=(-std=c++20 -g -O1 -Wall -Wextra -Werror -fno-omit-frame-pointer -pthread -I "$T/include" -I "$P" -I "$P/tests" -DPIANO_GUNYAH_HOST_TEST)
checked=(-fsanitize=address,undefined -fno-sanitize-recover=all)
"${CXX:-c++}" "${flags[@]}" "${checked[@]}" "$P/tests/abi_host.cpp" -o "$T/abi_host" & a=$!
"${CXX:-c++}" "${flags[@]}" "${checked[@]}" "$P/tests/gunyah_host.cpp" -o "$T/gunyah_host" & b=$!
"${CXX:-c++}" "${flags[@]}" "${checked[@]}" "$P/tests/cpu_qos_host.cpp" -o "$T/cpu_qos_host" & c=$!
wait $a; wait $b; wait $c
"$T/abi_host"
"$T/cpu_qos_host"
"$T/gunyah_host" ${2:+"$2"} ${3:+"$3"}
