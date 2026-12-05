#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds the piano-boot Magisk module: system/bin/piano-boot + system/bin/bootflag.sh (mode 0755, the staged byte-identical copy
# of tooling/switch/bootflag.sh), module.prop, customize.sh and Magisk's standard module installer.
#   build-magisk-module.sh OUT.zip
# Install (root): adb push OUT.zip /data/local/tmp/ && adb shell su -c 'magisk --install-module /data/local/tmp/OUT.zip'
# The module is active from the next Android boot (Magisk mounts system/bin then); until then run the copies by path.
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd); R=$(cd "$H/../../.." && pwd)
out=${1:?usage: build-magisk-module.sh OUT.zip}
case "$out" in /*) ;; *) out=$PWD/$out ;; esac
cmp -s "$H/bootflag.sh" "$R/tooling/switch/bootflag.sh" || { echo "bootflag.sh copy differs from tooling/switch/bootflag.sh" >&2; exit 1; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/system/bin" "$T/META-INF/com/google/android"
install -m 0755 "$H/piano-boot" "$H/bootflag.sh" "$T/system/bin/"
cat > "$T/module.prop" <<'P'
id=piano-boot
name=Piano boot flag
version=v2.1
versionCode=3
author=piano
description=piano-boot: show/switch the next/default boot OS (macOS, HyperOS, Ubuntu) via the SDAM flag (read-only on the stock kernel)
P
cat > "$T/customize.sh" <<'P'
set_perm "$MODPATH/system/bin/piano-boot" 0 2000 0755
set_perm "$MODPATH/system/bin/bootflag.sh" 0 2000 0755
P
cat > "$T/META-INF/com/google/android/update-binary" <<'P'
#!/sbin/sh
umask 022
ui_print() { echo "$1"; }
OUTFD=$2
ZIPFILE=$3
mount /data 2>/dev/null
[ -f /data/adb/magisk/util_functions.sh ] || { ui_print "Magisk v20.4+ is required"; exit 1; }
. /data/adb/magisk/util_functions.sh
[ "$MAGISK_VER_CODE" -lt 20400 ] && { ui_print "Magisk v20.4+ is required"; exit 1; }
install_module
exit 0
P
echo '#MAGISK' > "$T/META-INF/com/google/android/updater-script"
rm -f "$out"
(cd "$T" && TZ=UTC touch -t 202601010000 $(find . -type f) && zip -X -q -r "$out" module.prop customize.sh META-INF system)
echo "$out"
