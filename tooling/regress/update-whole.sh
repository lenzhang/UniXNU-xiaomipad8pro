#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026-2027, Leo Zhang
# W-586: did the last update arrive whole? Kernel and programs of one version, nothing left on the boot partition. Seconds, reads only.
#
#   update-whole.sh pad1|pad2    run it on that tablet, through the ssh helper in PIANO_PSSH (default /tmp/pssh.sh)
#   update-whole.sh here         run it on this tablet (root)
#
# Update to A, to B and back to A, and run it after each. "ROW PASS|FAIL name: detail" per check. Exit 0: all passed.
set -uo pipefail
case ${1:-} in
  pad1|pad2) exec "${PIANO_PSSH:-/tmp/pssh.sh}" "$1" 'sudo bash -s here' < "$0" ;;
  here) ;;
  *) echo "usage: $0 pad1|pad2|here" >&2; exit 2 ;;
esac

R=${PIANO_USERLAND_ROOT:-}      # a scratch root, for the host test
STAGE=$R/private/var/piano/userland LIVE=$R/private/var/db/piano-userland/live.log
FAT=${PIANO_ESP_FAT:-/usr/local/libexec/piano-update/piano-esp-fat}
UPDATE=EFI/UniXNU/Update
FAILED=0
row() {
  [ "$1" = PASS ] || FAILED=1
  printf 'ROW %s %s: %s\n' "$1" "$2" "$3"
}
TMP=$(mktemp -d) || exit 1
trap 'rm -rf "$TMP"' EXIT

esp=''
for dev in ${PIANO_ESP_DEVICE:-$(/usr/sbin/ioreg -r -c IOMedia -d 1 -w0 -l | /usr/bin/awk -F '"' '$2 == "BSD Name" {print "/dev/r" $4}')}; do
  if "$FAT" get "$dev" "$UPDATE/state.json" "$TMP/state.json" > /dev/null 2>&1; then esp=$dev; break; fi
done
[ -n "$esp" ] || { row FAIL state "no $UPDATE/state.json on a boot partition"; exit 1; }
state() { /usr/bin/plutil -extract "$1" raw -o - "$TMP/state.json" 2>/dev/null; }

running=$(sysctl -n kern.bootargs | tr ' ' '\n' | sed -n 's/^piano-version=//p' | tail -1)
version=$(state default.version)
[ -n "$version" ] || { row FAIL state "$UPDATE/state.json names no version"; exit 1; }
if [ -n "$running" ] && [ "$running" = "$version" ]; then row PASS kernel "$running"; else row FAIL kernel "${running:-no version} runs, the update was to $version"; fi

have=$(/usr/bin/shasum -a 256 "$STAGE/SHA256SUMS" 2>/dev/null | cut -d ' ' -f 1)
if [ -n "$have" ] && [ "$have" = "$(state default.stage)" ]; then row PASS stage "${have:0:12}, of $version"
else row FAIL stage "${have:0:12}, $version has $(state default.stage | cut -c 1-12)"; fi

n=0 other=''
while IFS=$'\t' read -r want dest; do
  n=$((n + 1))
  [ "$(/usr/bin/shasum -a 256 "$R$dest" 2>/dev/null | cut -d ' ' -f 1)" = "$want" ] || other="$other $dest"
done < <(/usr/bin/awk -F '\t' '!/^#/ && NF == 10 && $2 != "link" {print $7 "\t" $9}' "$STAGE/manifest.tsv" 2>/dev/null)
if [ "$n" -gt 0 ] && [ -z "$other" ]; then row PASS files "$n of $n are the stage's"; else row FAIL files "of $n, these differ:$other"; fi

text=$(state result.text)
if [ -z "$text" ]; then row PASS status "done"; else row FAIL status "$text"; fi
free=$("$FAT" info "$esp" | sed -n 's/.*"free_bytes": \([0-9]*\).*/\1/p')
if "$FAT" exists "$esp" "$UPDATE/$version" > /dev/null 2>&1; then row FAIL boot-partition "$UPDATE/$version is still there; $((${free:-0} >> 20)) MiB free"
else row PASS boot-partition "nothing left of $version; $((${free:-0} >> 20)) MiB free"; fi
echo "live.log: $(tail -1 "$LIVE" 2>/dev/null)"
exit "$FAILED"
