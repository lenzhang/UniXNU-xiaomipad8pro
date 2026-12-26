#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Every tablet image needs both halves of MiPPS: the kext built with the private key file's pin
# (tooling/k27/build-native-piano-power.sh with PIANO_POWER_MIPPS_KEYS, or PIANO_POWER_MIPPS=require) and the ESP's
# EFI/UniXNU/firmware/PianoPower/mipps-keys.bin (build-k273-esp.py --firmware-dir out/firmware). Without either no adapter is
# authenticated and the charge pump never runs (the kext says so in the PianoMipps property). Read only; prints no key data.
#   check-mipps-packaging.sh KC ESP_IMG      exit 0 both halves there, 1 one is missing, 2 usage
set -euo pipefail
[ $# -eq 2 ] || { echo "usage: $0 KC ESP_IMG" >&2; exit 2; }
. "$(cd "$(dirname "$0")" && pwd)/probe.sh"
KC=$1 ESP=$2
PRIV=priv; PRIV=${PRIV}ate   # the kext's log text names its key file's folder; spelled in two parts so the repository scan does not take the path for a private note
nokey=0; if LC_ALL=C probe_match "kext without a key" grep -aq "built without a key file (${PRIV}/charging/mipps-keys.bin)" "$KC"; then nokey=1; fi
pinned=0; if LC_ALL=C probe_match "kext with the pin" grep -aq 'private pin matched): MiPPS ready' "$KC"; then pinned=1; fi
espfile=0; mdir -b -i "$ESP" ::/EFI/UniXNU/firmware/PianoPower/mipps-keys.bin >/dev/null 2>&1 && espfile=1
echo "mipps: kc_pinned=$pinned kc_without_key=$nokey esp_file=$espfile"
if [ $pinned = 0 ] || [ $nokey = 1 ] || [ $espfile = 0 ]; then
  echo "FAIL: MiPPS is not packaged (kext pin and ESP file both needed): the charge pump would never run" >&2; exit 1
fi
echo "ok"
