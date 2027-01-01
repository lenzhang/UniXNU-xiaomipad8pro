#!/bin/bash
# Host tests of package/include's shared protocols: PianoScmLock.h (the kernel-wide secure-call lock, docs/scm-lock.md),
# PianoWcnRails.h (the WCN7860 PMU's rails shared by Wi-Fi and Bluetooth, docs/drivers/bluetooth.md §7.1) and PianoMmVotes.h (the
# MXC/MMCX/MM1 votes shared by video and camera, docs/drivers/camera.md §4.3.1) and PianoSpmi.h (the SPMI transaction lock every
# kext that drives the PMIC arbiter shares, docs/spmi-lock.md: its test runs PianoWifi's, PianoPower's, PianoInput's, PianoThermal's
# and PianoTorch's own accessors at once on a model of the arbiter) and PianoRam.h (the PA domain over the memory KPI, IMPL-WP3.md)
# and PianoMem.h (the memory policy's lease contract and its ledger row, the columns of machdep.piano_mem) and the pressure pass's
# handler table, class order, pass and ledger text (k27 0136, 0139: vm_pressure_host.cpp compiles the kernel's own piano_vm_kpi.h).
# The build scripts of PianoA830, PianoPower, PianoVideo,
# PianoCamera, PianoBluetooth and PianoWifi run it before their own tests (one full image build runs it several times already).
# PianoUnitMac.h's sibling PianoUnitIdentity.h (the unit's MLB and ROM into NVRAM from the device tree, docs/identity.md section 11)
# is unit_identity_host. PianoSmmuLeaf.h (the stage-1 leaf and the ASID of every translating bank) is smmu_leaf_host.
# PianoIsland.h (piano-island=0: the device tree without the Dynamic Island's two values, docs/island.md) is island_host.
# PianoDisplayEvents.h (the word in NVRAM's boot-args that keeps Core Animation from waiting for the display) is display_events_host.
# PianoGccBranches.h (the counted branch votes of QUP1 and the I2C master hub, docs/power.md section 3.8) is gcc_branches_host.
# PianoCallerPrivilege.h (root, the console user or neither: who sets the charge and audio controls) is caller_privilege_host.
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
if elsewhere "$0" "$@"; then exit 0; fi
P=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
flags=(-Wall -Wextra -Werror)
if [[ ${1:-} == --sanitize ]]; then
  flags+=(-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all)
fi
for t in scm_lock_host wcn_rails_host mm_votes_host spmi_lock_host gpu_preset_host piano_ram_host piano_mem_host poll_backoff_host dark_idle_host unit_mac_host if_self_name_host unit_identity_host island_host display_events_host smmu_leaf_host gcc_branches_host; do
  "${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" "$P/tests/$t.cpp" -o "$T/$t"
  "$T/$t"
done
"${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" -I "$P/tests/host" "$P/tests/caller_privilege_host.cpp" -o "$T/caller_privilege_host"
"$T/caller_privilege_host"
# The protocol halves are plain C too.
printf '#include "PianoScmLock.h"\n#include "PianoWcnRails.h"\n#include "PianoMmVotes.h"\n#include "PianoSpmi.h"\nint main(void) { return piano_scm_lock_owner(0) == 0 && piano_wcn_rails_owners(0) == 0 && piano_mm_need(0, 0, 0) == 0 && piano_spmi_owner(0) == 0 ? 0 : 1; }\n' > "$T/c.c"
"${CC:-cc}" -std=c11 "${flags[@]}" -I "$P" "$T/c.c" -o "$T/c" && "$T/c"
# The pressure pass's table, class order, pass and the ledger's row (k27 0136, 0139): vm_pressure_host.cpp compiles the kernel's
# own plain-C header, taken out of the patches (0136's file with 0139's hunks applied over it, by patch(1)), over the two mach
# stubs it includes; PianoMem.h's kernel half is compiled with it (the row of machdep.piano_mem).
K="$T/kernel-include"
mkdir -p "$K/mach" "$K/osfmk/arm64"
printf '#pragma once\ntypedef int kern_return_t;\n#define KERN_SUCCESS 0\n#define KERN_INVALID_ARGUMENT 4\n#define KERN_FAILURE 5\n#define KERN_NO_SPACE 3\n#define KERN_ALREADY_IN_SET 13\n' > "$K/mach/kern_return.h"
printf '#pragma once\ntypedef unsigned int ppnum_t;\n' > "$K/mach/vm_types.h"
awk '/^\+\+\+ b\/osfmk\/arm64\/piano_vm_kpi\.h$/{f=1;next} f&&/^diff --git/{exit} f&&/^\+/&&!/^\+\+\+/{print substr($0,2)}' \
  "$P"/../../patches/k27/0136-*.patch > "$K/osfmk/arm64/piano_vm_kpi.h"
awk '/^diff --git /{f=($0 ~ / b\/osfmk\/arm64\/piano_vm_kpi\.h$/)} f{print}' "$P"/../../patches/k27/0139-*.patch | patch -s -p1 -d "$K"
"${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$P" -I "$K" -I "$K/osfmk/arm64" "$P/tests/vm_pressure_host.cpp" -o "$T/vm_pressure_host"
"$T/vm_pressure_host"
