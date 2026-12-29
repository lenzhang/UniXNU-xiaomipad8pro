#!/bin/bash
# Build package/PianoFastrpc (the NPU lane's S3: the FastRPC forward driver, RESEARCH.md row S3) as a k27 native
# kext: the host tests first (tests/fastrpc_host.cpp: the gate and stage table, the compute-cb@1 stage-1 bank and its
# table against an SMMU model, the DSP buffers' whole life over fake pages, the INIT_CREATE message of the unsigned PD, the
# wire marshalling byte-exact, the request builders, the DMA pool's lifetime, and the reverse file service against a memory
# backend through every error path; tests/process_host.cpp: the clients' DSP processes, their deaths and their ends against a
# fake DSP on threads), then the objects in out/native-kexts/PianoFastrpc for tooling/k27/kext/PianoFastrpc.json.
# Inert without piano-cdsp=1 AND piano-fastrpc=1; PianoCdsp's own build (tooling/k27/build-native-piano-cdsp.sh)
# must run first (the S3 client bridge in PianoCdsp.cpp).
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj),
#                CC/CXX (host compilers for the tests, default cc/c++),
#                PIANO_FASTRPC_CALCULATOR_ELF (optional 4880-byte stream test fixture)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/pipeline/compute.sh"
P=$D/package/PianoFastrpc
W=$D/package/PianoPower
C=$D/package/PianoCdsp
S=$D/package/PianoSensors
I=$D/package/include
T=$D/out/native-kexts/PianoFastrpc/host-tests; mkdir -p "$T"
# The frame guard: every function's frame stays under 384 bytes. The pad2 fastrpc-probe calculator overflowed
# the 16 KiB kernel stack through methodInvoke's kern[32]+bounces[32] and pf_uc_invoke's wire[32] on top of the
# IOKit dispatch (pc el1_sp0_synchronous_vector_long+0xf0, lr IORecursiveLockLock+0x34, 2026-12-10); the large
# scratch now lives in heap/session buffers. The guard compiles here (host) and in the kext build below, scoped
# to this kext's own TUs (--extra-flag-for "PianoFastrpc*"): the shared FatVolume.c (PianoPower) and
# NativeKextGlue.cpp are linked here but their frames are not this kext's to shrink.
if host_tests_here "$0" "$@"; then   # not indented: up to host_tests_done
FRAME='-Wframe-larger-than=384 -Werror'
"${CC:-cc}" -std=c11 -Wall -Wextra $FRAME -I "$P" -c "$P/PianoFastrpcPlan.c" -o "$T/Plan.o"
"${CC:-cc}" -std=c11 -Wall -Wextra $FRAME -I "$P" -c "$P/PianoFastrpcWire.c" -o "$T/Wire.o"
"${CC:-cc}" -std=c11 -Wall -Wextra $FRAME -I "$P" -c "$P/PianoFastrpcPool.c" -o "$T/Pool.o"
"${CC:-cc}" -std=c11 -Wall -Wextra $FRAME -I "$P" -c "$P/PianoFastrpcFiles.c" -o "$T/Files.o"
"${CC:-cc}" -std=c11 -Wall -Wextra $FRAME -I "$P" -I "$W" -c "$P/DspVolume.c" -o "$T/DspVolume.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" -I "$W" "$P/tests/dsp_volume_host.c" "$P/DspVolume.c" "$W/FatVolume.c" -o "$T/dsp_volume_host"
"$T/dsp_volume_host" || { echo "Error: PianoFastrpc DspVolume host tests failed" >&2; exit 1; }
"${CC:-cc}" -std=c11 -Wall -Wextra $FRAME -I "$P" -DPF_VFS_HOST_TEST -c "$P/PianoFastrpcVfs.c" -o "$T/Vfs.o"
# -O1: without optimisation the SMMU templates' temporaries alone pass the limit. The kext build below checks the real frames.
"${CXX:-c++}" -std=c++20 -O1 -Wall -Wextra $FRAME -I "$P" -DPF_DMA_HOST_TEST -c "$P/PianoFastrpcDma.cpp" -o "$T/Dma.o"
"$P/tests/process-suite.sh" "$T/process" -Werror & processes=$!
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$S" "$P/tests/fastrpc_host.cpp" \
  "$T/Plan.o" "$T/Wire.o" "$T/Pool.o" "$T/Files.o" "$T/Vfs.o" "$T/Dma.o" -o "$T/fastrpc_host"
"$T/fastrpc_host" ${PIANO_FASTRPC_CALCULATOR_ELF:+"$PIANO_FASTRPC_CALCULATOR_ELF"} \
  || { echo "Error: PianoFastrpc host tests failed" >&2; exit 1; }
# check-kext-imports.py --collection comments out the process-suite line above (its object step skips host tests): no PID then
[ -z "${processes:-}" ] || wait "$processes" || { echo "Error: PianoFastrpc process tests failed (logs in $T/process)" >&2; exit 1; }
fi
host_tests_done
. "$D/tooling/k27/k27-sdk-env.sh"
python3 "$D/tooling/k27/build-native-kext.py" PianoFastrpc \
  "$P/PianoFastrpc.cpp" "$P/PianoFastrpcProcess.cpp" "$P/PianoFastrpcDma.cpp" "$P/PianoFastrpcUserClient.cpp" \
  "$P/PianoFastrpcPlan.c" "$P/PianoFastrpcWire.c" "$P/PianoFastrpcPool.c" "$P/PianoFastrpcFiles.c" "$P/PianoFastrpcVfs.c" "$P/DspVolume.c" "$W/FatVolume.c" "$D/tooling/k27/NativeKextGlue.cpp" \
  -I "$P" -I "$W" -I "$C" -I "$S" -I "$I" --obj "${K27_OBJ:-k27-native-obj}" \
  --extra-flag-for "PianoFastrpc*" -Wframe-larger-than=384 --extra-flag-for "DspVolume*" -Wframe-larger-than=384
# Compile the shared FAT reader locally. NativeUfs and PianoPower both define its C symbols.
# Imports are the NativeUfs partition API and the PianoCdsp GLINK bridge.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$D/out/native-kexts/PianoFastrpc/objects.json" "$KERNEL" \
  --library-prefix _native_ufs_part_ --library-prefix _piano_cdsp_glink_ \
  | cut -c1-160 >&2
