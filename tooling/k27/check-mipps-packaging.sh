#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# A private, single-unit tablet image needs both halves of MiPPS: the kext built with the private key file's pin
# (tooling/k27/build-native-piano-power.sh with PIANO_POWER_MIPPS_KEYS, or PIANO_POWER_MIPPS=require) and the ESP's
# EFI/UniXNU/firmware/PianoPower/mipps-keys.bin (build-k273-esp.py --firmware-dir out/firmware). Without either no adapter is
# authenticated and only ordinary PPS is available (the kext says so in the PianoMipps property). Read only; prints no key data.
# This checks the private packaging only. The public build (W-525) embeds no pin and reads the user's own key from the ESP at
# run time; kc_without_key=1 flags that a public kext was paired with an ESP file here, which is not a private package.
#   check-mipps-packaging.sh KC ESP_IMG      exit 0 both halves there, 1 one is missing, 2 usage
set -euo pipefail
[ $# -eq 2 ] || { echo "usage: $0 KC ESP_IMG" >&2; exit 2; }
. "$(cd "$(dirname "$0")" && pwd)/probe.sh"
KC=$1 ESP=$2
nokey=0; if LC_ALL=C probe_match "kext without a key" grep -aq "self-checked, this tablet's own" "$KC"; then nokey=1; fi
pinned=0; if LC_ALL=C probe_match "kext with the pin" grep -aq 'private pin matched): MiPPS ready' "$KC"; then pinned=1; fi
espfile=0; mdir -b -i "$ESP" ::/EFI/UniXNU/firmware/PianoPower/mipps-keys.bin >/dev/null 2>&1 && espfile=1
echo "mipps: kc_pinned=$pinned kc_without_key=$nokey esp_file=$espfile"
if [ $pinned = 0 ] || [ $nokey = 1 ] || [ $espfile = 0 ]; then
  echo "FAIL: MiPPS is not packaged (kext pin and ESP file both needed): proprietary charging unavailable" >&2; exit 1
fi
echo "ok"
