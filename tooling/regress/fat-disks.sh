#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang
# W-548: do exFAT and FAT disks work, and does the hidden boot partition stay hidden? About 1 minute, no root, no lock handling.
#
#   fat-disks.sh pad1|pad2     run it on that tablet, through the ssh helper in PIANO_PSSH (default /tmp/pssh.sh)
#   fat-disks.sh here          run it on this computer
#
# It makes three small disk images in a folder of its own (HFS+ is the control), opens each twice and compares what it wrote, then
# detaches and deletes them. Nothing else changes. One line "ROW PASS|FAIL name: detail" per check. Exit 0: all passed.
set -uo pipefail
case ${1:-} in
  pad1|pad2) exec "${PIANO_PSSH:-/tmp/pssh.sh}" "$1" 'bash -s here' < "$0" ;;
  here) ;;
  *) echo "usage: $0 pad1|pad2|here" >&2; exit 2 ;;
esac

W=$(mktemp -d /tmp/fat-disks.XXXXXX) || exit 2
NAME=W548CHK FAILED=0
row() { [ "$1" = PASS ] || FAILED=1; printf 'ROW %s %s: %s\n' "$1" "$2" "$3"; }
check() { if [ "$1" = 0 ]; then row PASS "$2" "$3"; else row FAIL "$2" "$3"; fi; }
bounded() { perl -e 'alarm shift; exec @ARGV or exit 127' "$@"; }       # bounded SECONDS COMMAND...
device() { awk '/^\/dev\// { print $1; exit }' "$W/attached"; }           # the whole disk of the last attach
mounted() { mount | grep -F " on /Volumes/$NAME (" | sed 's/.* (\([^,)]*\).*/\1/'; }
detach() {
  local d; d=$(device); [ -n "$d" ] || return 0
  bounded 15 hdiutil detach "$d" -quiet || bounded 15 hdiutil detach "$d" -force -quiet || return 1
  : > "$W/attached"
}
: > "$W/attached"
trap 'detach; rm -rf "$W"' EXIT
trap 'exit 1' HUP INT TERM
runs() { launchctl print system/com.apple.filesystems.fskitd 2>/dev/null | awk '$1 == "runs" { print $3; exit }'; }
alerts() { pgrep -x UserNotificationCenter | wc -l | tr -d ' '; }         # runs only while a system alert is on the screen
# The BSD names of the EFI system partitions.
boot_partitions() {
  ioreg -r -c IOMedia -d 1 -w0 -l 2>/dev/null | awk '
    /^[+]-o / { name = ""; esp = 0 }
    /"Content" = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"/ { esp = 1 }
    /"BSD Name" = "/ { name = $0; sub(/.*"BSD Name" = "/, "", name); sub(/".*/, "", name) }
    esp && name != "" { print name; esp = 0 }'
}

[ ! -e "/Volumes/$NAME" ] || { echo "/Volumes/$NAME is there already: nothing done" >&2; exit 2; }
echo "system $(sw_vers -buildVersion), kernel $(sysctl -n kern.uuid), up since $(sysctl -n kern.boottime | sed 's/.*} //')"
lsvfs | awk '$1 == "lifs" { found = 1 } END { exit !found }'; check $? lifs "file systems: $(lsvfs | awk 'NR > 2 { print $1 }' | sort -u | tr '\n' ' ')"
before=$(runs); alerts_before=$(alerts)
[ -n "$before" ]; check $? fskitd "launchd has the job, runs ${before:-none}"

dd if=/dev/urandom of="$W/data" bs=1m count=8 2>/dev/null
want=$(shasum -a 256 < "$W/data")
for fs in HFS+ ExFAT MS-DOS; do
  image=$W/$fs.dmg
  bounded 30 hdiutil create -quiet -size 40m -fs "$fs" -volname $NAME "$image" 2> "$W/error" ||
    { row FAIL "$fs" "the image could not be made: $(tail -1 "$W/error")"; continue; }
  ok=1 why='' kind=''
  for pass in write read; do
    bounded 20 hdiutil attach "$image" > "$W/attached" 2> "$W/error" || { ok=0 why="attach ($pass): $(tail -1 "$W/error")"; break; }
    kind=$(mounted)
    [ -n "$kind" ] || { ok=0 why="attached ($pass), not mounted"; break; }
    if [ $pass = write ]; then
      mkdir "/Volumes/$NAME/文件夹" && cp "$W/data" "/Volumes/$NAME/文件夹/long file name 中文.bin" && sync || { ok=0 why='write failed'; break; }
    fi
    [ "$(shasum -a 256 < "/Volumes/$NAME/文件夹/long file name 中文.bin")" = "$want" ] || { ok=0 why="$pass: the file differs"; break; }
    detach || { ok=0 why="detach ($pass) failed"; break; }
    [ ! -e "/Volumes/$NAME" ] || sleep 1
  done
  detach || why="$why; still attached"
  if [ $ok = 1 ]; then row PASS "$fs" "8 MB written, detached, attached again, the same (type $kind)"; else row FAIL "$fs" "$why"; fi
done

after=$(runs)
[ -n "$after" ] && [ "$((after - ${before:-0}))" -le 1 ]; check $? 'fskitd stays up' "runs ${before:-none} -> ${after:-none}"
hidden=''
for part in $(boot_partitions); do hidden="$hidden$(mount | grep "^/dev/$part on ")"; done
[ -z "$hidden" ]; check $? 'boot partition hidden' "${hidden:-$(boot_partitions | wc -l | tr -d ' ') EFI partition(s), none mounted}"
[ "$(alerts)" -le "$alerts_before" ]; check $? 'no new alert' "system alerts on the screen: $alerts_before -> $(alerts)"
echo "volumes: $(ls /Volumes | tr '\n' '|')"
[ $FAILED = 0 ] && echo 'RESULT PASS' || echo 'RESULT FAIL'
exit $FAILED
