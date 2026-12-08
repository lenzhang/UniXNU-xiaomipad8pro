#!/bin/bash
# Host tests of package/include's shared protocols: PianoScmLock.h (the kernel-wide secure-call lock, docs/scm-lock.md),
# PianoWcnRails.h (the WCN7860 PMU's rails shared by Wi-Fi and Bluetooth, docs/drivers/bluetooth.md §7.1) and PianoMmVotes.h (the
# MXC/MMCX/MM1 votes shared by video and camera, docs/drivers/camera.md §4.3.1) and PianoSpmi.h (the SPMI transaction lock every
# kext that drives the PMIC arbiter shares, docs/spmi-lock.md: its test runs PianoWifi's, PianoPower's, PianoInput's, PianoThermal's
# and PianoTorch's own accessors at once on a model of the arbiter) and PianoRam.h (the PA domain over the memory KPI, IMPL-WP3.md)
# and the pressure pass's handler table and class order (k27 0136: vm_pressure_host.cpp compiles the kernel's own piano_vm_kpi.h).
# The build scripts of PianoA830, PianoPower, PianoVideo,
# PianoCamera, PianoBluetooth and PianoWifi run it before their own tests (one full image build runs it several times already).
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
flags=(-Wall -Wextra -Werror)
if [[ ${1:-} == --sanitize ]]; then
  flags+=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
fi
for t in scm_lock_host wcn_rails_host mm_votes_host spmi_lock_host gpu_preset_host piano_ram_host poll_backoff_host dark_idle_host unit_mac_host if_self_name_host; do
  "${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" "$P/tests/$t.cpp" -o "$T/$t"
  "$T/$t"
done
# The protocol halves are plain C too.
printf '#include "PianoScmLock.h"\n#include "PianoWcnRails.h"\n#include "PianoMmVotes.h"\n#include "PianoSpmi.h"\nint main(void) { return piano_scm_lock_owner(0) == 0 && piano_wcn_rails_owners(0) == 0 && piano_mm_need(0, 0, 0) == 0 && piano_spmi_owner(0) == 0 ? 0 : 1; }\n' > "$T/c.c"
"${CC:-cc}" -std=c11 "${flags[@]}" -I "$P" "$T/c.c" -o "$T/c" && "$T/c"
# The pressure pass's table and class order (k27 0136): vm_pressure_host.cpp compiles the kernel's own plain-C header,
# taken out of the patch, over the two mach stubs it includes - the test of the pass order and the handler table.
K="$T/kernel-include"
mkdir -p "$K/mach"
printf '#pragma once\ntypedef int kern_return_t;\n#define KERN_SUCCESS 0\n#define KERN_INVALID_ARGUMENT 4\n#define KERN_FAILURE 5\n#define KERN_NO_SPACE 3\n#define KERN_ALREADY_IN_SET 13\n' > "$K/mach/kern_return.h"
printf '#pragma once\ntypedef unsigned int ppnum_t;\n' > "$K/mach/vm_types.h"
awk '/^\+\+\+ b\/osfmk\/arm64\/piano_vm_kpi\.h$/{f=1;next} f&&/^diff --git/{exit} f&&/^\+/&&!/^\+\+\+/{print substr($0,2)}' \
  "$P"/../../patches/k27/0136-*.patch > "$K/piano_vm_kpi.h"
"${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" -I "$K" "$P/tests/vm_pressure_host.cpp" -o "$T/vm_pressure_host"
"$T/vm_pressure_host"
