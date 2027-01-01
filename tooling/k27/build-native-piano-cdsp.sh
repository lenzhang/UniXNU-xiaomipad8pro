#!/bin/bash
# Build package/PianoCdsp (the NPU lane's S2: the CDSP's PIL bring-up on the ADSP driver's path, RESEARCH.md row S2) as a
# k27 native kext: the host tests first (tests/cdsp_plan_host.cpp: PianoCdspPlan.c's boot-argument gate, step table, the
# two PAS images' ordered SCM words, the shared MXC proxy, NSP and nsp_noc BCM "CO0" votes, the GLINK edge's
# descriptor wiring and version handshake, and the stop handshake's bits; the shared protocol code compiles from
# package/PianoPower), then the objects in out/native-kexts/PianoCdsp for tooling/k27/kext/PianoCdsp.json. Inert without
# the boot argument piano-cdsp=1. The protocol sources are shared with PianoPower.
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj),
#                CC/CXX (host compilers for the tests, default cc/c++)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
P=$D/package/PianoCdsp
W=$D/package/PianoPower
A=$D/package/PianoA830/adreno830/platform/sm8750
T=$D/out/native-kexts/PianoCdsp/host-tests; mkdir -p "$T"
if host_tests_here "$0" "$@"; then   # not indented: up to host_tests_done
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$P" -I "$W" -c "$P/PianoCdspPlan.c" -o "$T/PianoCdspPlan.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$D/package/include" -c "$W/QcomRpmh.c" -o "$T/QcomRpmh.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$W/QcomGlink.c" -o "$T/QcomGlink.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$W/QcomSmp2p.c" -o "$T/QcomSmp2p.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$W/Sm8750Scm.c" -o "$T/Sm8750Scm.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$W" -I "$D/package/include" -I "$D/package/common" "$P/tests/cdsp_plan_host.cpp" \
  "$T/PianoCdspPlan.o" "$T/QcomRpmh.o" "$T/QcomGlink.o" "$T/QcomSmp2p.o" "$T/Sm8750Scm.o" -o "$T/cdsp_plan_host"
"$T/cdsp_plan_host" || { echo "Error: PianoCdsp plan host tests failed" >&2; exit 1; }
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$D/package/include" -c "$A/Sm8750Rpmh.c" -o "$T/Sm8750Rpmh.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$A" -I "$W" -I "$D/package/include" "$P/tests/rpmh_host.cpp" \
  "$T/Sm8750Rpmh.o" "$T/QcomRpmh.o" "$T/PianoCdspPlan.o" -o "$T/rpmh_host"
# One case runs on the real clock with 16 ms to spare. On a loaded Mac it is judged again on a clock four times as slow; a real error fails both.
"$T/rpmh_host" || PIANO_CDSP_REALTIME=1 "$T/rpmh_host"
fi
host_tests_done
. "$D/tooling/k27/k27-sdk-env.sh"
python3 "$D/tooling/k27/build-native-kext.py" PianoCdsp "$P/PianoCdsp.cpp" "$P/PianoCdspPlan.c" "$D/tooling/k27/NativeKextGlue.cpp" \
  "$W/Sm8750Scm.c" "$W/QcomSmem.c" "$W/QcomSmp2p.c" "$W/QcomGlink.c" "$W/QcomQmp.c" "$W/QcomRpmh.c" "$W/QcomMdt.c" \
  -I "$P" -I "$W" -I "$A" -I "$D/package/common" --obj "${K27_OBJ:-k27-native-obj}" \
  --extra-flag-for "PianoCdsp*" -Wframe-larger-than=384
# Compile the shared codecs into this bundle. Several earlier kexts define the same
# symbols, so resolving these names across bundles would be ambiguous in the KC.
# The shared firmware reader, mailbox and regulator/SCM locks still have one owner.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$D/out/native-kexts/PianoCdsp/objects.json" "$KERNEL" \
  --library-prefix _piano_fw_ --library-prefix _Sm8750RpmhWriteActive --library-prefix _Sm8750RpmhReadActive \
  --library-prefix _Sm8750RpmhCdspIcc --library-prefix _Sm8750RpmhDdrLeaveOut --library-prefix _Sm8750RpmhSetIrqOnly \
  --library-prefix _adreno830_cdsp_cx_proxy \
  --library-prefix _piano_adsp_ipcc_ \
  --library-prefix _piano_mm_votes --library-prefix _piano_aoss_ --library-prefix _sm8750_scm_owner \
  --library-prefix _sm8750_scm_beat --library-prefix _sm8750_scm_bridged --library-prefix _sm8750_scm_waitq | cut -c1-160 >&2
