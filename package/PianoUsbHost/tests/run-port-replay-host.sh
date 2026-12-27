#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The port's replay (replay/port_replay_host.cpp): PianoUsbHost.cpp itself on a stand-in kernel and board. The kernel headers it names are
# empty files here; replay/Kernel.h has what it uses of them.
#   run-port-replay-host.sh [SCENARIO]     REPLAY_LOG=1: the driver's lines
set -euo pipefail
T=$(cd "$(dirname "$0")" && pwd); P=$T/..; O=$(mktemp -d); trap 'rm -rf "$O"' EXIT
for h in IOKit/{IOService,IOMessage,IOPlatformExpert,IOLib,IODeviceMemory,IOMemoryDescriptor,IOWorkLoop,IOInterruptEventSource}.h \
  IOKit/pwr_mgt/RootDomain.h libkern/{libkern,OSKextLib}.h libkern/c++/{OSMetaClass,OSSymbol,OSNumber,OSString,OSBoolean,OSData}.h \
  kern/{clock,thread,sched_prim}.h machine/machine_routines.h pexpert/pexpert.h; do
  mkdir -p "$O/headers/$(dirname "$h")"; : > "$O/headers/$h"
done
${CXX:-c++} -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I "$O/headers" -I "$T/replay" \
  -I "$P" -I "$P/../PianoDwc3" -I "$P/../PianoPower" -I "$P/../include" "$T/replay/port_replay_host.cpp" -o "$O/replay"
"$O/replay" "$@"
