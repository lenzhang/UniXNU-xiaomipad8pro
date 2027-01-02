#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# piano-touchid: who answers macOS when it asks for a fingerprint (docs/drivers/fingerprint-touchid.md).
#   boot     a task of PianoHelper, once per boot: our service takes the place of Apple's, which finds no sensor on this tablet, when the
#            driver is there, the sensor's own files are (from this tablet's Android, put on the ESP by the installer), and this macOS is
#            one the service knows. Anything else leaves, or brings back, Apple's service until the next start: then there is no Touch ID,
#            and nothing else is different. No failure to PianoHelper, which would try again and take Apple's service away each time.
#   back     Apple's service again, until the next start
#   off, on  the same for every start, and back. Enrolled fingers stay.
#   state    one line for the problem report: what boot found and who answers. Needs no root, changes nothing, writes no log line.
# The service itself runs when macOS asks it something, or here when a finger is enrolled. Lines go to the system log.
# Host tests (test_boot_task.py): the programs come from PATH; $PIANO_TOUCHID_ROOT is before every path.
set -u
R=${PIANO_TOUCHID_ROOT:-}
apple=com.apple.biometrickitd
ours=com.unixnu.piano-touchid
apple_job="$R/System/Library/LaunchDaemons/$apple.plist"
our_job="$R/usr/local/share/piano-touchid/$ours.plist"   # launchd of 27.3.1 loads no job from /usr/local/lib*: error 5 (tablet, 01-02)
daemon="$R/usr/local/libexec/piano-biometrickitd"
fat="$R/usr/local/libexec/piano-update/piano-esp-fat"
firmware="$R/Library/Application Support/PianoFingerprint/firmware"
on_esp=EFI/UniXNU/firmware/PianoFingerprint
off="$R/private/var/db/piano-userland/touchid-off"
enrolled="$R/private/var/db/piano-goodix/enrolled"

say() {
  echo "piano-touchid: $*"
  logger -t piano-touchid "$*" 2> /dev/null || true
}
loaded() { launchctl print "system/$1" > /dev/null 2>&1; }

# launchd takes a job away in its own time.
unload() {
  loaded "$1" || return 0
  launchctl bootout "system/$1" > /dev/null 2>&1
  tries=0
  while loaded "$1"; do
    tries=$((tries + 1))
    [ "$tries" -le 50 ] || return 1
    sleep 0.1
  done
}

back() {
  unload "$ours" || say 'our service does not stop'
  loaded "$apple" || launchctl bootstrap system "$apple_job" > /dev/null 2>&1
  if loaded "$apple"; then say "Apple's service is in place"; else say "Apple's service did not come back: it will at the next start"; fi
}

# The same rule as esp_partitions() of piano-update.sh.
esps() {
  ioreg -r -c IOMedia -d 1 -w0 -l 2> /dev/null | awk '
    function out() { if (esp && dev != "") print dev; esp = 0; dev = "" }
    /^[+]-o / { out(); if (tolower($0) ~ /^[+]-o (esp|efi|pianoesp)(@| )/) esp = 1 }
    /"Content" = "(EFI|C12A7328-F81F-11D2-BA4B-00A0C93EC93B)"/ { esp = 1 }
    /"BSD Name" = "/ { dev = $0; sub(/.*"BSD Name" = "/, "", dev); sub(/".*/, "", dev) }
    END { out() }'
}

# The sensor's files from the ESP, when they are not here yet or are others. Whole and checked, or not at all.
import() {
  [ -x "$fat" ] || return 0
  new="$firmware.new"
  rm -rf "$new"
  mkdir -p "$new" || return 0
  for partition in $(esps); do
    "$fat" get "/dev/r$partition" "$on_esp/SHA256SUMS" "$new/SHA256SUMS" > /dev/null 2>&1 || continue
    cmp -s "$new/SHA256SUMS" "$firmware/SHA256SUMS" && break
    for name in gfpia.elf piano-goodix-cap-s.bin piano-goodix-dubai-u4.bin; do
      grep -q "^[0-9a-f]\{64\}  $name\$" "$new/SHA256SUMS" &&
        "$fat" get "/dev/r$partition" "$on_esp/$name" "$new/$name" > /dev/null 2>&1 || break 2
    done
    (cd "$new" && shasum -a 256 -c SHA256SUMS) > /dev/null 2>&1 || { say "the sensor's files on the ESP are damaged"; break; }
    chmod 755 "$new" && chmod 644 "$new"/* && sync
    rm -rf "$firmware"
    mv "$new" "$firmware" && say "the sensor's files are in place"
    break
  done
  rm -rf "$new"
}

boot() {
  [ ! -e "$off" ] || { say 'switched off'; return 0; }
  ioreg -rd1 -c PianoFingerprint 2> /dev/null | grep -q '^+-o' || { say 'no driver: nothing changed'; return 0; }
  import
  "$daemon" --check > /dev/null 2>&1 || { say "not this macOS, this driver or the sensor's files: nothing changed"; return 0; }
  if ! loaded "$ours"; then
    unload "$apple" || { say "Apple's service does not stop: nothing changed"; return 0; }
    launchctl bootstrap system "$our_job" > /dev/null 2>&1
    loaded "$ours" || { say "launchd does not take our service"; back; return 0; }
  fi
  [ ! -e "$enrolled" ] || launchctl kickstart "system/$ours" > /dev/null 2>&1 || { say "our service does not start"; back; return 0; }
  say 'Touch ID is there'
}

state() {
  driver=$(ioreg -rd1 -c PianoFingerprint 2> /dev/null)
  files=none
  [ ! -e "$firmware" ] || files=damaged
  [ ! -f "$firmware/SHA256SUMS" ] || ! (cd "$firmware" && shasum -a 256 -c SHA256SUMS) > /dev/null 2>&1 || files=ok
  service=none
  if loaded "$ours"; then service=ours; elif loaded "$apple"; then service=apple; fi
  echo "switched_off=$([ -e "$off" ] && echo 1 || echo 0) driver=$(echo "$driver" | grep -c '^+-o') files=$files service=$service" \
    "$(echo "$driver" | sed -nE 's/^.*"(sensor-powered|memory-held|rpmb-reads|rpmb-writes-refused)" = /\1=/p' | tr '\n' ' ')"
}

case "${1:-}" in
  boot) boot ;;
  back) back ;;
  off) mkdir -p "${off%/*}" && : > "$off" && back ;;
  on) rm -f "$off" && boot ;;
  state) state ;;
  *) echo 'usage: piano-touchid boot | back | off | on | state' >&2; exit 64 ;;
esac
