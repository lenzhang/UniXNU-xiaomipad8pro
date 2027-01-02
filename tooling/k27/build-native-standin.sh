#!/bin/bash
# Build package/ARMPlatformStandIn (AppleARMPlatform's classes for the vma2 collection's IOMobileGraphicsFamily, see its UPSTREAM) as a
# k27 native kext: objects in out/native-kexts/ARMPlatformStandIn for tooling/k27/kext/ARMPlatformStandIn.json.
# BluetoothFamily also links the USB consumer libraries. Reuse the reviewed USB
# metaclass stand-ins and cable keys here; these classes have no hardware objects.
# DiagnosticDataStandIn.cpp: the diagnostic-data service MobileGestalt waits 5 s for in iokit-restricted sandboxes (docs/identity.md
# section 9); matched on IOResources, still no hardware.
# NvramIdentityStandIn.cpp: the unit's MLB and ROM from the device tree into NVRAM, once per boot (docs/identity.md section 11);
# the second class here with an object (matched on IOResources), no hardware. Its decision logic is package/include/
# PianoUnitIdentity.h, whose host test runs before the kext is compiled. It also puts the Dynamic Island's two values into the
# device tree with piano-island=1 (docs/island.md; package/include/PianoIsland.h, the same kind of host test).
# WifiVendorStandIn.cpp: the Wi-Fi module's maker, which BlueTool waits 5 s for at each start and stop of the Bluetooth controller.
# SepManagerStandIn.cpp: AppleSEPManager's classes and endpoint lookup for the collection's AppleCredentialManager, which
# LocalAuthentication needs for every credential context (onepluspad-2pro-macos b8a33ad's shape; with acm_fastsim=1 on the boot
# line the Enclave-wait path it satisfies never runs).
# ScalerStandIn.cpp: the three functions of AppleM2ScalerCSCDriver that IOMobileGraphicsFamily refers to (docs/drivers/gpu.md, "Mirroring").
# The collection leaves Apple's driver out, for PianoA830 publishes a service of that class name, and a class exists only once.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh"
T=$D/out/native-kexts/ARMPlatformStandIn/host-tests
mkdir -p "$T"
flags=(-Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
"${CXX:-c++}" -std=c++20 "${flags[@]}" "$D/package/ARMPlatformStandIn/tests/symbol_bindings_host.cpp" -o "$T/symbol_bindings_host"
"${CXX:-c++}" -std=c++20 "${flags[@]}" "$D/package/ARMPlatformStandIn/tests/scaler_fixed_point_host.cpp" -o "$T/scaler_fixed_point_host"
"$T/scaler_fixed_point_host"
"$T/symbol_bindings_host"
for t in unit_identity_host island_host; do
  "${CXX:-c++}" -std=c++20 "${flags[@]}" -I "$D/package/include" "$D/package/include/tests/$t.cpp" -o "$T/$t"
  "$T/$t"
done
python3 "$D/tooling/k27/build-native-kext.py" ARMPlatformStandIn "$D/package/ARMPlatformStandIn/ARMPlatformStandIn.cpp" \
  "$D/package/ARMPlatformStandIn/UsbCableKeys.cpp" "$D/package/PianoUsbHostStandIn/PianoUsbHostStandIn.cpp" \
  "$D/package/ARMPlatformStandIn/DiagnosticDataStandIn.cpp" "$D/package/ARMPlatformStandIn/NvramIdentityStandIn.cpp" \
  "$D/package/ARMPlatformStandIn/SepManagerStandIn.cpp" "$D/package/ARMPlatformStandIn/WifiVendorStandIn.cpp" \
  "$D/package/ARMPlatformStandIn/ScalerStandIn.cpp" \
  --obj "${K27_OBJ:-k27-native-obj}"
