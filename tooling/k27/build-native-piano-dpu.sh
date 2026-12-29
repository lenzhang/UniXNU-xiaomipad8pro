#!/bin/bash
# Build package/PianoDpu (the display processor; level 1: a read-only survey of what the boot stages left driving the panel: pipes,
# CTL paths, layer mixers, DSPP colour blocks, DSC, INTF and DSI timing, the DPU's SMMU route, the refresh measured from the INTF frame
# counters; B1b's zero-copy flips in DpuFlip.cpp at piano-dpu=2; and the opt-in writing slices B1c refresh, B1d Night Light, B1e panel
# sleep in DpuSlices.cpp) as a k27 native kext: the host tests first (tests/dpu_host.cpp: the clock gate and what is and is never
# loaded, the decoders, the path and flip verdicts on a modelled boot-loader state, the SMMU scan and the page-table walk;
# tests/dpu_flip_host.cpp: B1b; tests/dpu_refresh_host.cpp, dpu_pcc_host.cpp, dpu_panel_host.cpp: the slices' sequences on a timed
# register model), then the objects in out/native-kexts/PianoDpu for tooling/k27/kext/PianoDpu.json.
# Inert without the boot argument piano-dpu (docs/drivers/dpu.md).
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), CXX (host compiler
#                for the tests, default c++), K27_KERNEL (for the import check; skipped when absent),
#                KC_BASE (the base collection with IOSurface, default K27_KC or the legacy base)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
. "$D/tooling/k27/probe.sh"
P=$D/package/PianoDpu; O=$D/out/native-kexts/PianoDpu; G=$O/gen
mkdir -p "$O/host-tests" "$G"
# The panel tables (data/panel, DpuPanel.h's replay and PPS): the tool's self-test, then the data as pinned
# (a changed or truncated table stops the build), then the header DpuDsc.h includes.
python3 "$D/tooling/panel/panel-tables.py" --self-test
python3 "$D/tooling/panel/panel-tables.py" check "$D/data/panel" || { echo "Error: data/panel does not match its MANIFEST" >&2; exit 1; }
python3 "$D/tooling/panel/panel-tables.py" header "$D/data/panel" "$G/PanelTables.h"
# dpu_mode_switch_host exercises the runtime transaction on the register model.
for test in "$P"/tests/*_host.cpp "$P"/tests/{cold-link,cold-path,sleep-scanout}.cpp; do
  name=$(basename "$test" .cpp)
  sources=("$test")
  if [ "$name" = dpu_dp_scanout_host ]; then sources+=("$P/DpuDpScanout.cpp"); fi
  "${CXX:-c++}" -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -I "$P" -I "$G" "${sources[@]}" -o "$O/host-tests/$name"
  "$O/host-tests/$name" || { echo "Error: PianoDpu $name failed" >&2; exit 1; }
done
python3 "$P/tests/test_cold_suspend.py" --build "$O/host-tests"
# Bind the optional accessor only when the target IOSurface supplies a unique definition.
IOSURFACE_CACHE_MODE=0
if probe_input "IOSurface cache-mode accessor (KC_BASE)" "${KC_BASE:-$K27_BASE}"; then
  probe_answer accessor "IOSurface cache-mode accessor" 'present|absent' python3 -B "$D/tooling/k27/probe-symbols.py" \
    --bundle com.apple.iokit.IOSurface "${KC_BASE:-$K27_BASE}" __ZNK9IOSurface12getCacheModeEv
  if [ "$accessor" = present ]; then IOSURFACE_CACHE_MODE=1; fi
fi
if [ "$IOSURFACE_CACHE_MODE" = 0 ]; then
  echo "PianoDpu: IOSurface cache-mode accessor unavailable; every flip will clean its rows" >&2
fi
python3 "$D/tooling/k27/build-native-kext.py" PianoDpu "$P/PianoDpu.cpp" "$P/DpuFlip.cpp" "$P/DpuSlices.cpp" "$P/DpuSnapshot.cpp" \
  "$P/DpuDpScanout.cpp" "$P/DpuDpKernel.cpp" "$D/tooling/k27/NativeKextGlue.cpp" -I "$P" -I "$G" \
  -D "PIANO_DPU_IOSURFACE_CACHE_MODE=$IOSURFACE_CACHE_MODE" --obj "${K27_OBJ:-k27-native-obj}"
# The AHB lock and RPMh helpers come from PianoA830, a library of PianoDpu.json.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _sm8750_gcc_vote_owner \
  --library-prefix _Sm8750CmdDbVrm --library-prefix _Sm8750RpmhArcLevel --library-prefix _piano_mm_votes \
  --library-prefix _Sm8750CmdDbCopy --library-prefix _Sm8750CmdDbBcm --library-prefix _Sm8750BcmCommand --library-prefix _Sm8750RpmhWriteActive \
  --library-prefix _native_adreno_display_lease_current --library-prefix _Sm8750CmdDbArc --library-prefix _Sm8750RpmhReadActive \
  --library-prefix _adreno830_dcvs_display_bound --library-prefix _adreno830_dcvs_display_activity \
  --library-prefix __ZNK9IOSurface12getCacheModeEv --library-prefix __ZNK9IOSurface13getUnlockSeedEv \
  --library-prefix __ZNK9IOSurface19getMemoryDescriptorEv \
  | cut -c1-160 >&2
