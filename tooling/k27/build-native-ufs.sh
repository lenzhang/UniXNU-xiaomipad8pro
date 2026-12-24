#!/bin/bash
# Build package/NativeUfs (ShengUfs b11de87 + the SM8750/piano deltas) as a k27 native kext (objects for tooling/k27/kext/NativeUfs.json).
#   tooling/k27/build-native-ufs.sh        environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), UNIXNU_RESEARCH, K27_OBJ,
#                                          K27_KERNEL (the kernel the KC links: read for the CPU latency hold, required)
# Objects: out/native-kexts/NativeUfs.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh" headers
. "$D/tooling/k27/probe.sh"
R=${UNIXNU_RESEARCH:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research}
INC=$(mktemp -d); trap 'rm -rf "$INC"' EXIT
ln -s "$R/UniXNU-sm8750-common/kits/Sm8750Platform" "$INC/Sm8750Platform"
# The development build (NATIVE_UFS_UNVERIFIED_ROOT) needs neither VerifiedRoot nor NativeVirtioBlock's VerifiedBlockPolicy.h.
# UniXNU-piano 2026-11-29 (ufs-qos): the CPU latency hold (k27 0061's piano_cpuidle_latency_hold) is compiled in only when the kernel
# the KC links exports it (the KC linker takes no weak imports; PianoTouch's rule, tooling/k27/build-native-piano-touch.sh).
QOS=0
if probe_input "CPU latency hold (K27_KERNEL)" "$KERNEL"; then
  probe_answer hold "CPU latency hold" 'present|absent' python3 -B "$D/tooling/k27/probe-symbols.py" "$KERNEL" _piano_cpuidle_latency_hold
  if [ "$hold" = present ]; then QOS=1; fi
fi
if [ "$QOS" = 1 ]; then echo "NativeUfs: CPU latency hold compiled in ($(basename "$KERNEL") exports piano_cpuidle_latency_hold)" >&2
else echo "NativeUfs: no CPU latency hold ($(basename "$KERNEL") has no piano_cpuidle_latency_hold)" >&2; fi
python3 "$D/tooling/k27/build-native-kext.py" NativeUfs "$D/package/NativeUfs/NativeUfs.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  "$D/package/NativeUfs/StartupDiskEsp.cpp" "$D/package/PianoPower/FatVolume.c" \
  -I "$D/package/NativeUfs" -I "$D/package/PianoPower" -I "$INC" -I "$K27_HEADER_ROOT/storage-abi/include" ${K27_PRIVATE_HEADERS:+-I "$K27_PRIVATE_HEADERS"} \
  -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 -D NATIVE_UFS_SM8750=1 -D 'UFS_ROOT_PARTITION="linux_rootfs"' -D NATIVE_UFS_UNVERIFIED_ROOT=1 \
  -D NATIVE_UFS_CPU_QOS=$QOS \
  --obj "${K27_OBJ:-k27-native-obj}"
