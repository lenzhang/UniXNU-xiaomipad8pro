#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The Piano boot device tree out of the pinned maintenance image (tooling/repro/pins.json), for a runner.
#   tooling/ci/boot-dtb.sh OUTPUT.dtb
set -euo pipefail
out=${1:?OUTPUT.dtb}
cd "$(dirname "$0")/../.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
read -r asset member < <(python3 -c '
import json
pin = json.load(open("tooling/repro/pins.json"))["maintenance_image"]
print(pin["release"].replace("/tag/", "/download/") + "/" + pin["asset"], pin["member"])')
curl -fL --retry 3 -o "$work/boot.zip" "$asset"
unzip -p "$work/boot.zip" "$member" > "$work/maintenance.img"
mkdir -p "$(dirname "$out")"
python3 -B tooling/repro/boot-dtb.py "$work/maintenance.img" "$out"
