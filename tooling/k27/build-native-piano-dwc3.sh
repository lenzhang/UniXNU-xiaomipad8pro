#!/bin/bash
# Build package/PianoDwc3 (USB device-mode debug channel: CDC-ACM console, user pipe, with piano-usb-hid=1 the input port and its
# keyboard/pointer HID devices, with piano-usb-net=1 the CDC-NCM network function and its PianoUsbNet Ethernet controller;
# docs/drivers/usb-device-debug.md) as a k27 native kext: the host tests first (package/PianoDwc3/tests/run.sh), then the objects in
# out/native-kexts/PianoDwc3 for tooling/k27/kext/PianoDwc3.json. Inert without the boot argument piano-usb.
# The cold start (UsbCold.h, piano-usb-cold) takes PianoA830's two lock words (sm8750_gcc_vote_owner, sm8750_rpmh_drv2_owner): PianoA830
# is a library of the descriptor and links first (configs/k27-native-kexts.txt); its VRM transaction is PianoBluetooth's BtRpmh.h and
# its Type-C read PianoPower's ChargerPmic.h (both included, header only).
#   environment: PIANO_K27_SDK (or legacy PIANO_K27_TREE),
#                K27_OBJ (default k27-native-obj), K27_KERNEL (the kernel the KC links: its USB log producer, the import check; required)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/k27-sdk-env.sh" headers
. "$D/tooling/k27/probe.sh"
HID=$K27_HEADER_ROOT/inc-hid NET=$K27_HEADER_ROOT/inc-net-piano
[ -f "$HID/IOKit/hid/IOHIDDevice.h" ] || { echo "Error: no IOKit/hid headers at $HID" >&2; exit 1; }
[ -f "$NET/IOKit/network/IOEthernetController.h" ] || { echo "Error: no IOKit/network headers at $NET" >&2; exit 1; }
"$D/package/common/tests/run.sh"      # PianoIrq.h: the interrupt helpers' facts and state machines
"$D/package/PianoDwc3/tests/run.sh"   # host tests: gadget core (+ NCM), NTB16, TX FIFO plan, SMMU planner, input parser, wait tiers
"$D/package/include/tests/run-hid-activity-host.sh" >&2   # the user-activity tickle after a report macOS took (ledger 25): hidSend, compiled out of this source
log_wake_source=
# CI also builds against a k27 reference kernel. Use its actual symbols, including when the kernel is an embedded fileset.
if probe_input "USB log wake (K27_KERNEL)" "$KERNEL"; then
  probe_answer log_wake "USB log wake" 'present|absent' python3 -B "$D/tooling/k27/probe-symbols.py" "$KERNEL" \
    _piano_usb_log_select _piano_usb_wake_generation
  if [ "$log_wake" = absent ]; then log_wake_source=$D/package/PianoDwc3/LogWakeFallback.cpp; fi
fi
python3 "$D/tooling/k27/build-native-kext.py" PianoDwc3 "$D/package/PianoDwc3/PianoDwc3.cpp" "$D/package/PianoDwc3/PianoUsbNet.cpp" \
  "$D/package/PianoDwc3/UsbIdentity.cpp" \
  "$D/tooling/k27/NativeKextGlue.cpp" ${log_wake_source:+"$log_wake_source"} \
  -I "$D/package/PianoDwc3" -I "$D/package/PianoKeyboard" -I "$D/package/PianoBacklight" -I "$D/package/PianoBluetooth" -I "$D/package/PianoPower" \
  -I "$HID" -I "$NET" -I "$K27_HEADER_ROOT/inc-gfx" -I "$K27_HEADER_ROOT/storage-abi/include" \
  -D U:TARGET_OS_OSX -D TARGET_OS_OSX=1 --obj "${K27_OBJ:-k27-native-obj}"
# The CI artifact bundles all objects in this directory after building both kernel lines.
fallback_object=$D/out/native-kexts/PianoDwc3/LogWakeFallback.o
if [ -z "$log_wake_source" ] && [ -f "$fallback_object" ]; then unlink "$fallback_object"; fi
# The unit identity's storage is UsbIdentity.cpp's, one external definition (its comment): the kernel recipe's -fapple-kext makes
# an inline function's static TU-local, and 6f0b5a8e's header-only static split the kext — PianoDwc3.o took the per-unit serial
# (the ADT read mutates it) while PianoUsbNet.o constant-folded the legacy MAC into getHardwareAddress (pad1, 2026-12-02: serial
# PIANO0A0B00C3 beside IOMACAddress 02:50:49:41:4e:02). Gate: the old TU-local static back in no object, exactly one UsbIdentity.o,
# and PianoUsbNet.o calling the identity externally (a folded constant would drop the reference).
for o in "$D/out/native-kexts/PianoDwc3"/*.o; do
  case ${o##*/} in UsbIdentity.o) continue ;; esac
  probe_output names "unit identity storage" nm "$o"
  case $names in *unitIdentityMutableEvE*)
    echo "Error: ${o##*/} holds a TU-local unit identity static (UsbIdentity.cpp must own the storage)" >&2; exit 1 ;;
  esac
done
probe_output names "unit identity storage" nm "$D/out/native-kexts/PianoDwc3/UsbIdentity.o"
case $names in *"T __ZN8pianousb19unitIdentityMutableEv"*) ;; *)
  echo "Error: UsbIdentity.o does not define pianousb::unitIdentityMutable()" >&2; exit 1 ;;
esac
probe_output names "unit identity storage" nm "$D/out/native-kexts/PianoDwc3/PianoUsbNet.o"
case $names in *"U __ZN8pianousb19unitIdentityMutableEv"*) ;; *)
  echo "Error: PianoUsbNet.o does not call the unit identity (a folded constant? UsbDescriptors.h changed?)" >&2; exit 1 ;;
esac
# IOHIDDevice's and IOHIDSystemActivityTickle's (PianoHidActivity.h) symbols come from IOHIDFamily and IONetworkingFamily's from
# IONetworkingFamily (libraries of the descriptor), PianoA830's lock words from PianoA830 (a library too), resolved by the KC link.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$D/out/native-kexts/PianoDwc3/objects.json" "$KERNEL" \
  --library-prefix __ZN11IOHIDDevice --library-prefix __ZNK11IOHIDDevice --library-prefix __ZTV11IOHIDDevice \
  --library-prefix _IOHIDSystemActivityTickle \
  --library-prefix __ZN20IOEthernetController --library-prefix __ZNK20IOEthernetController --library-prefix __ZTV20IOEthernetController \
  --library-prefix __ZN19IONetworkController --library-prefix __ZNK19IONetworkController --library-prefix __ZN15IONetworkMedium \
  --library-prefix __ZN18IONetworkInterface --library-prefix __ZN19IOEthernetInterface \
  --library-prefix __ZN18IOBasicOutputQueue \
  --library-prefix _sm8750_gcc_vote_owner --library-prefix _sm8750_rpmh_drv2_owner --library-prefix _piano_spmi_words | cut -c1-160
# The standalone build also checks the descriptor's extra vtables by linking PianoDwc3 with its dependencies.
# A problem slot fails the build. Skipped without the kernel, KC base or library objects.
A830=$D/out/k27/kext/PianoA830.json
GOP=$D/out/k27/kext/NativeGopDisplay.json
if [ "${PIANO_STOP_AFTER:-}" = kexts ]; then
  echo "extra vtable link skipped for object-only build" >&2
elif [ -f "$KERNEL" ] && [ -f "${KC_BASE:-$K27_BASE}" ] &&
     { [ ! -f "$D/out/native-kexts/PianoA830/objects.json" ] || [ ! -f "$D/out/native-kexts/NativeGopDisplay/objects.json" ]; }; then
  echo "extra vtable check skipped: need PianoA830 and NativeGopDisplay objects" >&2
elif [ -f "$KERNEL" ] && [ -f "${KC_BASE:-$K27_BASE}" ]; then
  mkdir -p "$D/out/k27/kext"
  python3 "$D/tooling/k27/plugin-name.py" --header "$D/package/PianoA830/adreno830/NativeAdrenoABI.h" \
    --json "$D/tooling/k27/kext/PianoA830.json" --out "$A830" --out-root "$D/out"
  python3 "$D/tooling/k27/plugin-name.py" --header "$D/package/PianoA830/adreno830/NativeAdrenoABI.h" \
    --json "$D/tooling/k27/kext/NativeGopDisplay.json" --out "$GOP" --out-root "$D/out"
  C=$D/out/k27/kext-check
  mkdir -p "$C"
  # The mini-link keeps every stock kext the keep list pulls in. Since a83a3fc8 keep AppleCredentialManager,
  # that closure includes AppleSEPManager, whose chained pointer to _gIOPlatformRootUnmountActionKey cannot
  # resolve (the k273 kernel does not export it: "no unique kernel symbol"). The real link drops AppleSEPManager
  # (ARMPlatformStandIn's stands_in_for): give the mini-link the same stand-in, so the closure matches. Built
  # before this kext (configs/k27-native-kexts.txt order); its absence would fail the link as before.
  STANDIN=""
  if [ -f "$D/out/native-kexts/ARMPlatformStandIn/objects.json" ]; then
    STANDIN="$C/ARMPlatformStandIn.json"
    python3 "$D/tooling/k27/plugin-name.py" --header "$D/package/PianoA830/adreno830/NativeAdrenoABI.h" \
      --json "$D/tooling/k27/kext/ARMPlatformStandIn.json" --out "$STANDIN" --out-root "$D/out"
  else
    echo "extra vtable check without ARMPlatformStandIn (no objects yet: the keep closure may pull AppleSEPManager)" >&2
  fi
  python3 "$D/tooling/k27/plugin-name.py" --header "$D/package/PianoA830/adreno830/NativeAdrenoABI.h" \
    --json "$D/tooling/k27/kext/PianoDwc3.json" --out "$C/PianoDwc3.json" --out-root "$D/out"
  # A failed list must not read as a descriptor without extra vtables: the assignment takes the exit status, a for loop's $( ) does not.
  classes=$(python3 - "$C" <<'EOF'
import json, sys
from pathlib import Path
out = Path(sys.argv[1])
spec = json.loads((out / 'PianoDwc3.json').read_text())
for extra in spec.pop('extra_vtables', []):
    (out / f'PianoDwc3-{extra["class"]}.json').write_text(json.dumps(dict(spec, vtable=extra), indent=1))
    print(extra['class'])
EOF
  ) || probe_failed "extra vtables of PianoDwc3.json" "python3 failed (its stderr is above)"
  for cls in $classes; do
    NATIVE="$STANDIN $GOP $A830 $C/PianoDwc3-$cls.json" "$D/tooling/kc/build-kc-k27.sh" "$KERNEL" "$C/kc-$cls.bin" > "$C/kc-$cls.out" 2>&1 || { tail -5 "$C/kc-$cls.out"; exit 1; }
    line=$(grep -h "vtable check $cls vs" "$C/kc-$cls.log" "$C/kc-$cls.out" | head -1)
    rm -f "$C/kc-$cls.bin" "$C/kc-$cls.nm"
    echo "${line:-vtable check $cls: no result}"
    case $line in *": 0 problem slots") ;; *) grep -h "vtable slot" "$C/kc-$cls.log" | head; exit 1 ;; esac
  done
fi
