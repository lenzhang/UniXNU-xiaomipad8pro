#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build package/PianoA830 (the Adreno830 A830 kernel GPU driver with piano's board glue, docs/drivers/gpu.md) as a k27 native kext:
#   1. the board inputs: package/PianoA830/board/PianoGpuInputs.h must match piano's boot DT and the recorded live-DT values
#      (tooling/k27/gen-piano-gpu-inputs.py --check);
#   2. the firmware: piano's own gen80000 images, pin-checked and copied into the ignored out/native-kexts/PianoA830/firmware, embedded
#      from there (tooling/k27/stage-piano-gpu-firmware.py; PIANO_GPU_NO_FIRMWARE=1 builds without: S0 then refuses to start);
#   3. Adreno830's host tests (ASan/UBSan) with piano's firmware pins, upstream and ADRENO830_MACOS (tooling/k27/run-a830-host-tests.py;
#      PIANO_A830_HOST_TESTS=0 skips them, =1 forces them, default: when the sources changed);
#   4. the objects with the k27 kernel recipe (-DADRENO830_MACOS: WindowServer as the render server, macOS client lists, no staged
#      IOAcceleratorES), the weak definitions coalesced (tooling/k27/coalesce-weak.py) into out/native-kexts/PianoA830/objects.json,
#      and every import checked against the k27 kernel's symbols (tooling/k27/check-kext-imports.py);
#   5. out/k27/kext/PianoA830.json (tooling/k27/kext/PianoA830.json with @OUT@ filled in), printed last, for a test KC:
#      PIANO_EXTRA_KEXTS=$(tooling/k27/build-native-piano-a830.sh | tail -1) tooling/k27/build-native-image.sh
# Inert without the boot argument piano-gpu (1 read-only survey, 2 staged bring-up S1..S10 polled).
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE), K27_OBJ (default k27-native-obj), MACOS_SDK (the
#                SDK whose Kernel.framework has IOKit/graphics/IOAccelerator.h), PIANO_GPU_FW (the firmware source directory)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
: "${KERNEL:?set K27_KERNEL to the linked kernel for the import check}"
P=$D/package/PianoA830; A=$P/adreno830; B=$P/board; K=$P/kits
O=$D/out/native-kexts/PianoA830
mkdir -p "$O" "$D/out/k27/kext"
python3 "$D/tooling/k27/gen-piano-gpu-inputs.py" --check ${PIANO_DTB:+--boot-dtb "$PIANO_DTB"}
# The firmware known-set tables (firmware/known-sets/README.md): the board consults the active set (boot piano-fwset) when an
# embedded image is not the build-pinned file (board/PianoA830Board.cpp). From firmware/known-sets alone; check-kext-fwsets.py
# fails the build on anything but the real sets (a host-test fixture set must never reach a kext).
python3 "$D/tooling/firmware/make-fwset-header.py" --out-dir "$O/gen"
python3 "$D/tooling/firmware/check-kext-fwsets.py" "$O/gen"
"$D/package/include/tests/run.sh" >&2   # PianoScmLock.h: the secure-call lock the board takes (docs/scm-lock.md)
python3 "$D/tooling/k27/stage-piano-gpu-firmware.py" ${PIANO_GPU_NO_FIRMWARE:+--no-firmware}
# PIANO_A830_HOST_TESTS: 1 always, 0 never, auto (default) when the driver sources, the kits or the test runner changed since the last
# pass (out/native-kexts/PianoA830/host-tests/stamp): the image build links PianoA830 every time.
HT=${PIANO_A830_HOST_TESTS:-auto}
# (&&: a list that failed is no stamp; in $( ) errexit is off, and the same half list twice would skip the tests)
STAMP=$( { find "$A" "$K" "$B/tests" -type f | sort | xargs shasum -a 256 &&
           shasum -a 256 "$D/tooling/k27/run-a830-host-tests.py" "$D/scripts/ci/self-tests.py" "$B/piano-gpu-firmware.json"; } \
         | shasum -a 256 | cut -c1-16)
if [ "$HT" = 1 ] || { [ "$HT" = auto ] && [ "$(cat "$O/host-tests/stamp" 2>/dev/null)" != "$STAMP" ]; }; then
  python3 "$D/tooling/k27/run-a830-host-tests.py" ${PIANO_GPU_NO_FIRMWARE:+--no-firmware} --out "$O/host-tests" \
    || { echo "Error: Adreno830 host tests failed ($O/host-tests/*.log)" >&2; exit 1; }
  echo "$STAMP" > "$O/host-tests/stamp"
fi
k27_graphics_headers
# The kernel sources: Adreno830's archive lists (scripts/build-adreno830.py INHERITED, GEN8, PLATFORM and the two kits), without the
# iPadOS staged accelerator (NativeAdrenoAccelerator.cpp), plus the board and the kext glue.
INHERITED="NativeAdrenoPublish NativeAdrenoUserClient NativeAdrenoSurfaceSync NativeAdrenoSubmit NativeAdrenoRing NativeAdrenoVm NativeAdrenoMemory NativeAdrenoCpu
  NativeAdrenoSmmuMemory NativeAdrenoSmmuContext NativeAdrenoGmuContext NativeAdrenoGpuContext NativeAdrenoGmuMemory NativeAdrenoTimer
  NativeAdrenoPwrup NativeAdrenoFirmware NativeAdrenoFirmwareDefaults NativeAdrenoSha256 NativeAdrenoKernelTime"
GEN8="Adreno830Status Adreno830Start A830Smmu A830GmuFirmware A830Gmu A830Votes A830Hfi A830Cp A830Rings A830Zap A830Irq A830Fence A830SelfTest
  A830PowerState A830Recovery A830Dcvs A830Perfctr"
SRC=()
for s in $INHERITED $GEN8; do SRC+=("$A/$s.cpp"); done
SRC+=("$A"/platform/sm8750/Sm8750{GpuPower,Rpmh,SocInfo,AossQmp,Tsens}.c "$D/package/PianoPower/Sm8750Scm.c" "$K/AdrenoPM4/AdrenoPM4.c" "$K"/ArmSmmu4K/ArmSmmu4K*.c)
SRC+=("$B/PianoA830.cpp" "$B/PianoA830Mirror.cpp" "$B/PianoA830Board.cpp" "$B/PianoA830Survey.cpp" "$D/tooling/k27/NativeKextGlue.cpp")
SRC+=("$O/gen/PianoFwSets.c")
[ -f "$O/gen/PianoA830Firmware.c" ] && SRC+=("$O/gen/PianoA830Firmware.c")
rm -rf "$O/obj"
python3 "$D/tooling/k27/build-native-kext.py" PianoA830 "${SRC[@]}" -I "$A" -I "$A/platform/sm8750" -I "$D/package/PianoPower" -I "$K/ArmSmmu4K" -I "$K/AdrenoPM4" \
  -I "$B" -I "$O/gen" -I "$GFX" -I "$D/package/include" -D ADRENO830_MACOS --extra-flag=-Wframe-larger-than=384 --obj "${K27_OBJ:-k27-native-obj}" --out "$O/obj"
rm -f "$O"/*.o
# The k27 kernel exports armcpu_spi_attach/armcpu_spi_count (docs/power-irq.md §2.1), but with one definition per symbol the
# coalescer keeps A830Irq.cpp's weak defaults and the KC's native linker binds kArmCpu to them (the fence line INTID 332 then
# never attaches): externalize the two so kc-build.py resolve_native() takes the kernel's symbols. armcpu_spi_mask (the lines off
# for the GPU's sleep) has no default in the driver at all; check-kext-imports.py below fails the build when the kernel lacks one of them.
# The same rule applies to the display hand-off, which NativeGopDisplay exports, and to the DRV-2 owner word and the kernel RPMh helpers
# for applying proxy votes and recording finished votes in the sleep and wake sets (k27 0205, 0224).
python3 "$D/tooling/k27/coalesce-weak.py" "$O/obj/objects.json" "$O" --externalize armcpu_spi_attach --externalize armcpu_spi_count \
  --externalize sm8750_rpmh_drv2_owner --externalize piano_rpmh_record_active_locked --externalize piano_rpmh_active_word_locked \
  --externalize piano_rpmh_retain_active_locked --externalize piano_rpmh_pending_active_locked \
  --externalize native_gop_handoff_call --externalize native_gop_handoff_memory --externalize native_gop_handoff_closed
python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" \
  --library-prefix _native_gop_handoff_call --library-prefix _native_gop_handoff_memory --library-prefix _native_gop_handoff_closed \
  --library-prefix __ZN16AppleARMIODevice \
  --library-prefix __ZNK9IOSurface13getUnlockSeedEv --library-prefix __ZNK9IOSurface19getMemoryDescriptorEv \
  --library-prefix __ZN13IOSurfaceRoot13lookupSurfaceEjP4task --library-prefix __ZN13IOSurfaceRoot27generateUniqueAcceleratorIDEPv \
  --library-prefix __ZN9IOSurface25deviceCacheForAcceleratorEPvjj --library-prefix __ZNK9IOSurface21getCurrentDeviceCacheEv \
  --library-prefix __ZNK9IOSurface7releaseEv --library-prefix __ZNK20IOSurfaceDeviceCache7releaseEv \
  --library-prefix __ZN20IOSurfaceDeviceCache14setControlFuncEPvPFvS0_PS_jyyE \
  --library-prefix __ZN20IOSurfaceSharedEvent15signalCompletedEy --library-prefix __ZNK20IOSurfaceSharedEvent6retainEv \
  --library-prefix __ZNK20IOSurfaceSharedEvent7releaseEv \
  --library-prefix __ZN20IOSurfaceDeviceCache10setCurrentEv --library-prefix __ZN20IOSurfaceDeviceCache20processorDataUpdatedEb \
  --library-prefix __ZNK9IOSurface14getPixelFormatEv --library-prefix __ZNK9IOSurface8getWidthEv \
  --library-prefix __ZNK9IOSurface9getHeightEv --library-prefix __ZNK9IOSurface13getBaseOffsetEv \
  --library-prefix __ZNK9IOSurface14getBytesPerRowEv --library-prefix __ZNK9IOSurface13getPlaneCountEv \
  --library-prefix __ZNK9IOSurface14getPlaneOffsetEj --library-prefix __ZNK9IOSurface19getPlaneBytesPerRowEj \
  --library-prefix __ZNK9IOSurface13getPlaneWidthEj --library-prefix __ZNK9IOSurface14getPlaneHeightEj \
  --library-prefix __ZNK9IOSurface23getPlaneBytesPerElementEj --library-prefix __ZNK9IOSurface20getPlaneElementWidthEj \
  --library-prefix __ZNK9IOSurface21getPlaneElementHeightEj --library-prefix __ZNK9IOSurface25getCompressionTypeOfPlaneEj \
  --library-prefix __ZNK9IOSurface14getAllocOffsetEv --library-prefix __ZNK9IOSurface12getAllocSizeEv \
  --library-prefix __ZN20IOSurfaceSharedEvent14retainFromTaskEP4taskj \
  --library-prefix __ZN20IOSurfaceSharedEvent13waitCompletedEyy
python3 "$D/tooling/k27/plugin-name.py" --header "$A/NativeAdrenoABI.h" \
  --json "$D/tooling/k27/kext/PianoA830.json" --out "$D/out/k27/kext/PianoA830.json" --out-root "$D/out"
echo "$D/out/k27/kext/PianoA830.json"
