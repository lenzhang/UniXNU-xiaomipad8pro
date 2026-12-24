#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
#
# piano-iconcache-sync: GPU-driver-keyed invalidation for persistent IconServices and Dock icon caches.
#
# macOS IconServices (/Library/Caches/com.apple.iconservices.store and per-user com.apple.iconservices)
# keys persisted flattened NaturalStack bitmaps on the OS build and asset-catalog UUID, not on the third-party
# Metal plugin binary (NativeAdrenoMetal.bundle / libpiano_a830_direct.dylib). When an earlier GPU driver
# build fails or renders transparent fallback icons, those poisoned entries persist across driver upgrades
# and reboots.
#
# Once per boot (LaunchOnlyOnce), compute a SHA-256 fingerprint of the installed Piano Metal driver binaries.
# When the fingerprint matches /private/var/db/piano-userland/iconcache-sync/driver.sha256, exit 0 untouched.
# When no Piano Metal driver is present, exit 0 untouched. When the fingerprint changes (or on first record),
# clear the persistent IconServices store contents, per-user IconServices/Dock caches, post
# com.apple.iconservicesd.clearCache.immediately, restart loaded cache holders via launchctl kickstart -k,
# and record the new fingerprint.
#
#
# A driver binary that was put in place during this boot is an install in progress (the userland installer loads this
# job as soon as it is installed, before the reboot that brings the new driver's trust cache). The running system
# cannot load that driver yet, so icons rendered until the reboot may be blank; a purge now would be refilled with
# them and the recorded fingerprint would keep them for good. Such a run changes nothing and records nothing: the
# next boot's run sees the same unrecorded fingerprint and invalidates then.
#
# Kill switch: /private/var/db/piano-userland/iconcache-sync/off leaves caches untouched.
set -u
umask 022

R=${PIANO_USERLAND_ROOT:-}
STATE=$R/private/var/db/piano-userland/iconcache-sync
STAMP=$STATE/driver.sha256

say() {
  logger -t piano-iconcache-sync "$*" 2>/dev/null || :
}

# The installed driver binaries, one path per line.
driver_files() {
  # Step 93 carries both units: the running kernel loads only its own ABI's
  # bundle, but either unit may be the one whose bytes just changed.
  for name in NativeAdrenoMetal NativeAdrenoMetal6; do
    for bundle in \
      "$R/System/Library/Extensions/$name.bundle" \
      "$R/Library/GPUBundles/$name.bundle" \
      "$R/Library/Application Support/MetalDrivers/$name.bundle" \
      "$R/private/var/ngpu/app-library/Frameworks/$name.bundle" \
      "$R/private/var/ngpu/addons/$name.bundle" \
      "$R/private/var/piano/direct-pure/$name.bundle"
    do
      for bin in NativeAdrenoMetal libpiano_a830_direct.dylib; do
        f=$bundle/Contents/MacOS/$bin
        [ -f "$f" ] && printf '%s\n' "$f"
      done
    done
  done
  return 0
}

# True when a driver binary was put in place during this boot: boot time < its inode change time <= now. A change
# time in the future means the clock is not set yet (early boot): that is a boot run, not an install.
driver_changed_this_boot() {
  boot=$(sysctl -n kern.boottime 2>/dev/null | sed -n 's/^{ sec = \([0-9][0-9]*\),.*/\1/p')
  now=$(date +%s 2>/dev/null)
  case "$boot" in ''|*[!0-9]*) return 1 ;; esac
  case "$now" in ''|*[!0-9]*) return 1 ;; esac
  driver_files | {
    while IFS= read -r f; do
      c=$(stat -f %c "$f" 2>/dev/null) || continue
      case "$c" in ''|*[!0-9]*) continue ;; esac
      if [ "$c" -gt "$boot" ] && [ "$c" -le "$now" ]; then
        exit 0
      fi
    done
    exit 1
  }
}

driver_fingerprint() {
  entries=''
  nl='
'
  old_ifs=$IFS
  IFS='
'
  for f in $(driver_files); do
    bin=${f##*/}
    h=$(shasum -a 256 "$f" 2>/dev/null | awk '{print $1}') || continue
    [ -n "$h" ] || continue
    row="$bin:$h"
    case "$nl$entries$nl" in
      *"$nl$row$nl"*) ;;
      *) entries="${entries}${entries:+$nl}$row" ;;
    esac
  done
  IFS=$old_ifs
  [ -n "$entries" ] || return 1
  printf '%s\n' "$entries" | LC_ALL=C sort | shasum -a 256 | awk '{print $1}'
}

recorded_fingerprint() {
  [ -f "$STAMP" ] && [ ! -L "$STAMP" ] || return 1
  awk 'NR == 1 {print $1}' "$STAMP" 2>/dev/null
}

clear_store_contents() {
  caches=$R/Library/Caches
  store=$caches/com.apple.iconservices.store
  [ ! -L "$caches" ] || return 0
  [ -d "$store" ] && [ ! -L "$store" ] || return 0
  for item in "$store"/* "$store"/.[!.]* "$store"/..?*; do
    [ -e "$item" ] || [ -L "$item" ] || continue
    rm -rf -- "$item" 2>/dev/null || :
  done
}

clear_user_caches() {
  vroot=$R/private/var/folders
  [ -d "$vroot" ] && [ ! -L "$vroot" ] || return 0
  for b1 in "$vroot"/*; do
    [ -d "$b1" ] && [ ! -L "$b1" ] || continue
    for b2 in "$b1"/*; do
      [ -d "$b2" ] && [ ! -L "$b2" ] || continue
      cdir=$b2/C
      [ -d "$cdir" ] && [ ! -L "$cdir" ] || continue
      for entry in \
        "$cdir"/com.apple.iconservices \
        "$cdir"/com.apple.iconservices.* \
        "$cdir"/com.apple.iconservicesagent \
        "$cdir"/com.apple.iconservicesagent.* \
        "$cdir"/com.apple.dock.iconcache \
        "$cdir"/com.apple.dock.iconcache.*
      do
        [ -e "$entry" ] || [ -L "$entry" ] || continue
        rm -rf -- "$entry" 2>/dev/null || :
      done
    done
  done
}

kickstart_if_loaded() {
  launchctl print "$1" >/dev/null 2>&1 || return 0
  launchctl kickstart -k "$1" >/dev/null 2>&1 || :
}

restart_holders() {
  notifyutil -p com.apple.iconservicesd.clearCache.immediately >/dev/null 2>&1 || :
  kickstart_if_loaded system/com.apple.iconservices.iconservicesd
  kickstart_if_loaded system/com.apple.iconservices.iconservicesagent

  uids=''
  if [ -n "${PIANO_ICONCACHE_UID:-}" ]; then
    uids=$PIANO_ICONCACHE_UID
  else
    cuid=$(stat -f %u "$R/dev/console" 2>/dev/null || echo '')
    case "$cuid" in
      ''|*[!0-9]*) ;;
      *) [ "$cuid" -ge 501 ] 2>/dev/null && uids=$cuid ;;
    esac
    case " $uids " in *" 501 "*) ;; *) uids="${uids}${uids:+ }501" ;; esac
  fi

  for u in $uids; do
    launchctl print "gui/$u" >/dev/null 2>&1 || continue
    kickstart_if_loaded "gui/$u/com.apple.iconservices.iconservicesagent"
    kickstart_if_loaded "gui/$u/com.apple.Dock.agent"
    kickstart_if_loaded "gui/$u/com.apple.campo"
    kickstart_if_loaded "gui/$u/com.apple.Spotlight"
  done
}

case "${1:-}" in
  '') ;;
  --status)
    cur=$(driver_fingerprint 2>/dev/null || echo none)
    prev=$(recorded_fingerprint 2>/dev/null || echo none)
    ks=off
    [ -e "$STATE/off" ] && ks=on
    printf 'piano-iconcache-sync: driver=%s recorded=%s kill_switch=%s\n' "$cur" "$prev" "$ks"
    exit 0
    ;;
  *)
    echo 'usage: piano-iconcache-sync [--status]' >&2
    exit 2
    ;;
esac

if [ -e "$STATE/off" ]; then
  say "kill switch ($STATE/off): nothing changed"
  exit 0
fi

cur=$(driver_fingerprint 2>/dev/null || echo '')
[ -n "$cur" ] || exit 0

prev=$(recorded_fingerprint 2>/dev/null || echo '')
[ "$cur" != "$prev" ] || exit 0

if driver_changed_this_boot; then
  say "GPU driver ${prev:-none} -> $cur was installed during this boot: caches are invalidated at the next boot"
  exit 0
fi

[ ! -L "$STATE" ] || { echo "piano-iconcache-sync: $STATE is a symlink" >&2; exit 1; }
mkdir -p "$STATE" || { echo "piano-iconcache-sync: cannot create $STATE" >&2; exit 1; }

clear_store_contents
clear_user_caches
restart_holders

if ! { printf '%s\n' "$cur" > "$STAMP.new" && mv -f "$STAMP.new" "$STAMP"; }; then
  echo "piano-iconcache-sync: cannot write $STAMP" >&2
  exit 1
fi
say "invalidated stale IconServices and Dock caches for GPU driver ${prev:-none} -> $cur"
exit 0
