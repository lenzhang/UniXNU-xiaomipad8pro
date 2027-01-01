#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# piano-update: the macOS side of the tablet's self-update (docs/tablet-update.md). The kernel and the boot menu are written by the
# maintenance Linux; this asks for it, and puts the matching userland in place after the restart.
#
#   piano-update check                      is there a newer version on the home server?
#   sudo piano-update stage-system [--version TAG] [--from DIR|URL] [--apple] [--restart]   pre-download release + update ESP before restart
#   sudo piano-update install               restart, install the newest version, restart
#   sudo piano-update install --from FILE|URL    the same from one package file (tooling/pipeline/publish --tar)
#   sudo piano-update install --pack directmetal [--from DIR]   put in a DirectMetal pack whose code this tablet trusts at its start
#   sudo piano-update previous              go back to the version before
#   sudo piano-update setup UNIT URL        once per tablet, the line tooling/pipeline/serve prints; asks for the Wi-Fi's name and password
#   piano-update status                     what runs, and how the last update ended
#   piano-update boot                       the startup job (com.unixnu.piano-update)
#   sudo piano-update island [on|off]       macOS's Dynamic Island from the next restart on; without a word: how it is now
#
# install and previous take --no-restart: the update then happens at the next restart.
# Installed as /usr/local/bin/piano-update. Host tests (tooling/update/tests/test_piano_update.py): PIANO_USERLAND_ROOT stands for /.
set -u
umask 077
R=${PIANO_USERLAND_ROOT:-}
P=$R/private/var/piano
ESP_MNT=${PIANO_ESP_ROOT:-}
ESP_BARE=''         # not empty: the EFI volume without a copy of the staged update (up to 1 GB)
OWN_ESP_MNT=''
OWN_ESP_RAW=''
OWN_ESP_FAT=''
OWN_SHARED_MNT=''
U=$R/Volumes/Shared/piano-update
STATE=$R/private/var/db/piano-userland
KEY=$R/Library/Preferences/com.unixnu.piano.update-key.pub
MIN_BATTERY=30      # percent without a charger, as onepluspad-2pro-macos 8ba1bacd (tools/installer/tablet.py) asks before it writes

cleanup_mounts() {
  if [ -n "$OWN_ESP_MNT" ] && [ -d "$OWN_ESP_MNT" ]; then
    if [ -n "$OWN_ESP_RAW" ]; then
      case $OWN_ESP_MNT in "$P"/.esp-mount.*) rm -rf "$OWN_ESP_MNT" >/dev/null 2>&1 || : ;; esac
    else
      umount "$OWN_ESP_MNT" >/dev/null 2>&1 || umount -f "$OWN_ESP_MNT" >/dev/null 2>&1 || :
      rmdir "$OWN_ESP_MNT" >/dev/null 2>&1 || :
    fi
  fi
  if [ -n "$OWN_SHARED_MNT" ] && [ -d "$OWN_SHARED_MNT" ]; then
    umount "$OWN_SHARED_MNT" >/dev/null 2>&1 || diskutil unmount force "$OWN_SHARED_MNT" >/dev/null 2>&1 || :
    rmdir "$OWN_SHARED_MNT" >/dev/null 2>&1 || :
  fi
}
trap cleanup_mounts EXIT

die() { echo "piano-update: $*" >&2; exit 1; }
log() { echo "piano-update: $*"; logger -t piano-update "$*" 2>/dev/null || :; }
root() { [ "$(id -u)" = 0 ] || die "run as root: sudo piano-update $1"; }
get() { plutil -extract "$2" raw -o - "$1" 2>/dev/null; }      # get FILE KEY.PATH

argument() {    # argument NAME: its value in the running system's boot line
  sysctl -n kern.bootargs | tr ' ' '\n' | sed -n "s/^$1=//p" | tail -1
}

running() {     # the running version; nothing: installed from the Mac
  argument piano-version
}

released() {    # released VERSION: it runs, and the installer on the tablet put it there (tooling/installer/assembly.py), whose boot line
  [ "$1" = "$(running)" ] && [ -n "$(argument piano-userland)" ]      # names the programs that belong to it. No key signs a release.
}

stage() {       # stage DIR: the userland stage's name, the hash of its own list
  [ -f "$1/SHA256SUMS" ] && shasum -a 256 "$1/SHA256SUMS" | cut -d' ' -f1
}

python3_usable() {
  cand=$1
  [ -n "$cand" ] && [ -x "$cand" ] || return 1
  if [ "$cand" = /usr/bin/python3 ] && [ -x /usr/bin/xcode-select ] && ! /usr/bin/xcode-select -p >/dev/null 2>&1; then
    return 1
  fi
  return 0
}

find_python3() {
  for cand in "${PIANO_PYTHON3:-}" /opt/homebrew/bin/python3 /usr/local/bin/python3 \
              /Library/Frameworks/Python.framework/Versions/Current/bin/python3 \
              "$(command -v python3 2>/dev/null || :)" /usr/bin/python3; do
    if python3_usable "$cand"; then
      printf '%s\n' "$cand"
      return 0
    fi
  done
  return 1
}

esp_fat_tool() {
  for cand in "${PIANO_ESP_FAT:-}" "$R/usr/local/libexec/piano-update/piano-esp-fat"; do
    [ -n "$cand" ] && [ -x "$cand" ] && { printf '%s\n' "$cand"; return 0; }
  done
  here_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
  for cand in "$here_dir/../native/piano-esp-fat/piano-esp-fat" "$here_dir/piano-esp-fat"; do
    [ -x "$cand" ] && { printf '%s\n' "$cand"; return 0; }
  done
  return 1
}

esp_sync_put() {
  sync_file=$1
  [ -n "$OWN_ESP_RAW" ] && [ -n "$OWN_ESP_FAT" ] && [ -n "$OWN_ESP_MNT" ] || return 0
  case $sync_file in
    "$OWN_ESP_MNT"/*)
      sync_rel=${sync_file#"$OWN_ESP_MNT"/}
      "$OWN_ESP_FAT" put "$OWN_ESP_RAW" "$sync_file" "$sync_rel"
      ;;
  esac
}

esp_rm_path() {
  rm_target=$1
  [ -n "$rm_target" ] || return 0
  rm -rf "$rm_target" 2>/dev/null || :
  [ -n "$OWN_ESP_RAW" ] && [ -n "$OWN_ESP_FAT" ] && [ -n "$OWN_ESP_MNT" ] || return 0
  case $rm_target in
    "$OWN_ESP_MNT"/*)
      rm_rel=${rm_target#"$OWN_ESP_MNT"/}
      "$OWN_ESP_FAT" rm --recursive "$OWN_ESP_RAW" "$rm_rel" >/dev/null 2>&1 || :
      ;;
  esac
}

# What was staged for an update goes once it is applied (up to 1 GB of archives), but for Cache/uefi: 7.5 MB of UEFI modules under
# their SHA-256, the same from version to version. stage_system.py checks each one again and drops those its recipe does not name.
esp_clean_cache() {
  [ -n "$ESP_MNT" ] || return 0
  esp_cache=$ESP_MNT/EFI/UniXNU/Cache
  if [ -d "$esp_cache" ]; then
    find "$esp_cache" -mindepth 1 -maxdepth 1 ! -name uefi -exec rm -rf {} + 2>/dev/null || :
    rmdir "$esp_cache" 2>/dev/null || :
  fi
  [ -n "$OWN_ESP_RAW" ] && [ -n "$OWN_ESP_FAT" ] && [ -n "$OWN_ESP_MNT" ] && [ "$ESP_MNT" = "$OWN_ESP_MNT" ] || return 0
  # An older piano-esp-fat has no --keep: then all of it goes, as before.
  "$OWN_ESP_FAT" rm --recursive --keep uefi "$OWN_ESP_RAW" EFI/UniXNU/Cache >/dev/null 2>&1 ||
    "$OWN_ESP_FAT" rm --recursive "$OWN_ESP_RAW" EFI/UniXNU/Cache >/dev/null 2>&1 || :
}

# EFI partitions from the kernel's device table. Not diskutil: it asks storagekitd, and when that service loses a disk notification
# early in a boot, diskutil never answers and the update stands still (W-467).
esp_partitions() {
  ioreg -r -c IOMedia -d 1 -w0 -l 2>/dev/null | awk '
    function out() { if (esp && dev != "") print dev; esp = 0; dev = "" }
    /^[+]-o / { out(); if (tolower($0) ~ /^[+]-o (esp|efi|pianoesp)(@| )/) esp = 1 }
    /"Content" = "(EFI|C12A7328-F81F-11D2-BA4B-00A0C93EC93B)"/ { esp = 1 }
    /"BSD Name" = "/ { dev = $0; sub(/.*"BSD Name" = "/, "", dev); sub(/".*/, "", dev) }
    END { out() }'
}

mount_hidden_esp() {
  if [ -n "$ESP_MNT" ] && [ -d "$ESP_MNT/EFI/UniXNU" ]; then
    return 0
  fi
  for cand in "$R/Volumes/ESP" "$R/Volumes/EFI"; do
    if [ -d "$cand/EFI/UniXNU" ]; then
      ESP_MNT=$cand
      return 0
    fi
  done
  if [ -n "${PIANO_ESP_DEVICE:-}" ]; then
    esp_cands=$PIANO_ESP_DEVICE
  elif [ -z "$R" ]; then
    [ "$(id -u)" = 0 ] || return 1
    esp_cands=$(esp_partitions)
  else
    return 1
  fi
  [ -n "$esp_cands" ] || return 1
  mkdir -p "$P" 2>/dev/null || return 1
  OWN_ESP_MNT=$(mktemp -d "$P/.esp-mount.XXXXXXXX") || return 1
  fat_tool=$(esp_fat_tool || :)
  for esp_ident in $esp_cands; do
    case $esp_ident in
      /*)
        blk_dev=$esp_ident
        raw_dev=$(printf '%s' "$esp_ident" | sed 's#^/dev/disk#/dev/rdisk#')
        [ -e "$raw_dev" ] || raw_dev=$esp_ident
        ;;
      *)
        blk_dev=/dev/$esp_ident
        raw_dev=/dev/r$esp_ident
        ;;
    esac
    # Under piano-esp-fat's own lock: a repair in the middle of its write would take the new clusters for lost ones.
    [ -x /sbin/fsck_msdos ] && lockf -k /private/var/run/piano-esp-fat.lock /sbin/fsck_msdos -y "$raw_dev" >/dev/null 2>&1 || :
    # The boot files go through piano-esp-fat (ordered writes, a power cut leaves the old or the new file) wherever it is installed.
    # Since W-548 mount_msdos works too, through FSKit: only for a system without the tool.
    if [ -z "$fat_tool" ] && [ ! -f "$blk_dev" ] && mount_msdos -o nobrowse "$blk_dev" "$OWN_ESP_MNT" >/dev/null 2>&1; then
      if [ -d "$OWN_ESP_MNT/EFI/UniXNU" ]; then
        ESP_MNT=$OWN_ESP_MNT
        OWN_ESP_RAW=''
        return 0
      fi
      umount "$OWN_ESP_MNT" >/dev/null 2>&1 || umount -f "$OWN_ESP_MNT" >/dev/null 2>&1 || :
    fi
    if [ -n "$fat_tool" ] && "$fat_tool" exists "$raw_dev" EFI/UniXNU >/dev/null 2>&1; then
      mkdir -p "$OWN_ESP_MNT/EFI/UniXNU" || break
      if [ -z "$ESP_BARE" ]; then
        "$fat_tool" extract --if-exists "$raw_dev" EFI/UniXNU/Update "$OWN_ESP_MNT/EFI/UniXNU/Update" >/dev/null 2>&1 || :
        "$fat_tool" extract --if-exists "$raw_dev" piano-update "$OWN_ESP_MNT/piano-update" >/dev/null 2>&1 || :
      fi
      ESP_MNT=$OWN_ESP_MNT
      OWN_ESP_RAW=$raw_dev
      OWN_ESP_FAT=$fat_tool
      return 0
    fi
  done
  rmdir "$OWN_ESP_MNT" >/dev/null 2>&1 || :
  OWN_ESP_MNT=''
  return 1
}

esp_get() {     # esp_get PATH FILE: a copy of one file of the EFI volume mount_hidden_esp found
  if [ -n "$OWN_ESP_RAW" ]; then "$OWN_ESP_FAT" get "$OWN_ESP_RAW" "$1" "$2"; else cp "$ESP_MNT/$1" "$2"; fi
}

esp_put() {     # esp_put FILE PATH: FILE in the place of that one of the EFI volume, whole or not at all
  if [ -n "$OWN_ESP_RAW" ]; then "$OWN_ESP_FAT" put "$OWN_ESP_RAW" "$1" "$2"
  else cp "$1" "$ESP_MNT/$2.new" && sync && mv -f "$ESP_MNT/$2.new" "$ESP_MNT/$2" && sync; fi
}

boot_trust() {  # boot_trust FILE: the trust cache the next start of macOS gets, the one beside the kernel its menu entry names
  mount_hidden_esp && esp_get EFI/UniXNU/unixnu.toml "$1.menu" || return 1
  awk '
    /^[ \t]*\[/ {
      section = ""
      if ($0 ~ /^[ \t]*\[\[[ \t]*entry[ \t]*\]\]/) { section = "entry"; n++ }
      if ($0 ~ /^[ \t]*\[[ \t]*boot[ \t]*\]/) section = "boot"
      next
    }
    section != "" && match($0, /^[ \t]*(default|id|type|path|args)[ \t]*=[ \t]*["\047]/) {
      quote = substr($0, RSTART + RLENGTH - 1, 1)
      value = substr($0, RSTART + RLENGTH)
      value = substr(value, 1, index(value, quote) - 1)
      key = $0; gsub(/^[ \t]*|[ \t]*=.*/, "", key)
      if (section == "boot") { if (key == "default") first = value; next }
      if (key == "id") at[value] = n
      field[n, key] = value
    }
    END {
      i = at[first]
      if (field[i, "type"] != "xnu") i = at["macos"]      # another system starts by itself
      path = field[i, "path"]; gsub(/\\+/, "/", path)
      if (field[i, "type"] != "xnu" || path == "" || ("/" path "/") ~ /\/\.\.\//) exit 1
      print (path ~ /^\// ? substr(path, 2) : "EFI/UniXNU/" path)
      n = split(field[i, "args"], words, " ")
      for (i = 1; i <= n; i++) if (sub(/^piano-version=/, "", words[i])) { print words[i]; exit }
    }' "$1.menu" > "$1.entry" || return 1
  { read -r kernel; read -r version || version=; } < "$1.entry"
  now=$(running)
  # another version's entry: an update or a way back is under way, or this is a USB stick's EFI volume
  [ -z "$now" ] || [ -z "$version" ] || [ "$now" = "$version" ] || return 1
  esp_get "$kernel.trustcache" "$1"
}

# macOS's own Dynamic Island (docs/island.md). Off is what the device tree of a release says. On is one word more in the boot menu's macOS
# entry, which ARMPlatformStandIn reads at the next start (package/include/PianoIsland.h); an update carries what a user added there.
ISLAND_ON=piano-island=1
MENU=EFI/UniXNU/unixnu.toml
LINE_BYTES=1008     # tooling/adt/boot_args.py LONG_LINE_MAX; DarwinBoot takes 1023

# island_menu FILE [on|off]: the menu with that choice; without one, the choice it has. Fails on a menu it cannot change safely.
island_menu() {
  LC_ALL=C awk -v word="$ISLAND_ON" -v want="${2:-}" -v most="$LINE_BYTES" '
    function string(line) {      # the basic string after "key =": sets before, value, after
      if (!match(line, /^[ \t]*[a-z]+[ \t]*=[ \t]*["\047]/)) return 0
      before = substr(line, 1, RLENGTH); value = substr(line, RLENGTH + 1)
      end = index(value, substr(before, RLENGTH))
      if (!end) return 0
      after = substr(value, end); value = substr(value, 1, end - 1)
      return 1
    }
    FNR == 1 { pass++; section = ""; n = 0 }
    /^[ \t]*\[/ {
      section = ""
      if ($0 ~ /^[ \t]*\[\[[ \t]*entry[ \t]*\]\]/) { section = "entry"; n++ }
      if ($0 ~ /^[ \t]*\[[ \t]*boot[ \t]*\]/) section = "boot"
    }
    pass == 1 && section != "" && /^[ \t]*(default|id|type)[ \t]*=/ && string($0) {
      if (section == "boot" && before ~ /default/) first = value
      if (section == "entry" && before ~ /id/) at[value] = n
      if (section == "entry" && before ~ /type/) type[n] = value
    }
    pass == 2 && FNR == 1 {
      mine = (first in at) ? at[first] : 0
      if (type[mine] != "xnu") mine = ("macos" in at) ? at["macos"] : 0      # another system starts by itself
      if (type[mine] != "xnu") { bad = 1; exit }
    }
    pass == 2 && section == "entry" && n == mine && /^[ \t]*args[ \t]*=/ {
      if (!string($0) || value == "" || value ~ /\\/) { bad = 1; exit }
      count = split(value, words, " "); kept = ""; on = had = 0
      for (i = 1; i <= count; i++) {
        if (words[i] ~ /^piano-island(=|$)/) { on = (words[i] == word); had = 1 }
        else kept = kept (kept == "" ? "" : " ") words[i]
      }
      found++
      if (want == "on" && !on) { kept = kept " " word; if (length(kept) > most) { bad = 1; exit } $0 = before kept after }
      if (want == "off" && had) $0 = before kept after
    }
    pass == 2 && want != "" { print }
    END { if (bad || found != 1) exit 1; if (want == "") print (on ? "on" : "off") }' "$1" "$1"
}

island() {      # island [on|off]
  root island
  case ${1:-} in on|off|'') ;; *) die 'usage: piano-update island [on|off]' ;; esac
  # What prepares an update holds a copy of the menu and would write it back without the choice.
  if [ -n "${1:-}" ] && pgrep -f stage_system.py >/dev/null 2>&1; then die 'an update is being prepared: try again afterwards'; fi
  tmp=$(mktemp -d) || die 'no room for a temporary folder'
  trap 'rm -rf "$tmp"; cleanup_mounts' EXIT
  ESP_BARE=1
  mount_hidden_esp && esp_get "$MENU" "$tmp/menu" && was=$(island_menu "$tmp/menu") || die 'the boot menu cannot be read'
  now=off       # what this start has, as Piano Monitor reads it (tooling/native/piano-island/IslandStrip.h)
  if ioreg -p IODeviceTree -r -n product -d 1 2>/dev/null | grep -q '"partially-occluded-display"'; then now=on; fi
  if [ -n "${1:-}" ]; then
    island_menu "$tmp/menu" "$1" > "$tmp/new" && [ "$(island_menu "$tmp/new")" = "$1" ] || die 'the boot menu has no room for the choice'
    cmp -s "$tmp/menu" "$tmp/new" || { esp_put "$tmp/new" "$MENU" && esp_get "$MENU" "$tmp/back" && cmp -s "$tmp/new" "$tmp/back"; } ||
      die 'the boot menu could not be written'
    was=$1
  fi
  if [ "$was" = "$now" ]; then echo "the Dynamic Island is $now"; else echo "the Dynamic Island is $now; $was from the next restart on"; fi
}

stage_helper_path() {
  helper=$R/usr/local/libexec/piano-update/stage_system.py
  if [ ! -f "$helper" ]; then
    here_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
    [ -f "$here_dir/stage_system.py" ] && helper=$here_dir/stage_system.py
  fi
  [ -f "$helper" ] && printf '%s\n' "$helper"
}

recover_migrated_shared_files() {
  mig=$1
  [ -f "$mig" ] || return 0
  dest=$R/Users/Shared/Recovered-From-Shared
  mkdir -p "$dest" && tar -xf "$mig" -C "$dest" && esp_rm_path "$mig" &&
    log "recovered files from merged Shared partition into $dest"
}

grow_macos_container_if_needed() {
  [ -z "$R" ] && [ "$(id -u)" = 0 ] || return 0
  py=$(find_python3) || return 0
  grow_target=$("$py" - <<'PY' 2>/dev/null
import plistlib, subprocess
raw = subprocess.check_output(['/usr/sbin/diskutil', 'apfs', 'list', '-plist'], stderr=subprocess.DEVNULL, timeout=60)
pl = plistlib.loads(raw)
for c in pl.get('Containers', ()):
    vols = c.get('Volumes', ())
    if not any(v.get('Roles') == ['System'] or v.get('MountPoint') == '/' for v in vols):
        continue
    stores = c.get('PhysicalStores', ())
    if len(stores) != 1:
        break
    ident = stores[0].get('DeviceIdentifier', '')
    info = plistlib.loads(subprocess.check_output(['/usr/sbin/diskutil', 'info', '-plist', ident], stderr=subprocess.DEVNULL, timeout=60))
    part_sz = int(info.get('TotalSize') or info.get('Size') or 0)
    cap_sz = int(c.get('CapacityCeiling') or 0)
    if part_sz > cap_sz + (64 << 20):
        whole = info.get('ParentWholeDisk') or ''
        print(f"{whole} {c.get('ContainerReference')}")
    break
PY
)
  [ -n "$grow_target" ] || return 0
  whole_disk=${grow_target%% *}
  cont_ref=${grow_target#* }
  [ -n "$whole_disk" ] && printf 'y\n' | diskutil repairDisk "$whole_disk" >/dev/null 2>&1 || :
  if [ -n "$cont_ref" ] && diskutil apfs resizeContainer "$cont_ref" 0 >/dev/null 2>&1; then
    log "expanded APFS container $cont_ref online to fill merged storage"
  fi
}

post_update_housekeeping() {
  cur_ver=${1:-$(running)}
  mount_hidden_esp >/dev/null 2>&1 || :
  if [ -n "$ESP_MNT" ] && [ -d "$ESP_MNT/EFI/UniXNU" ]; then
    recover_migrated_shared_files "$ESP_MNT/EFI/UniXNU/Update/shared-migrated.tar"
    esp_clean_cache
    esp_rm_path "$ESP_MNT/piano-update"
    [ -n "$cur_ver" ] && esp_rm_path "$ESP_MNT/EFI/UniXNU/Update/$cur_ver"
  fi
  if [ -d "$R/Volumes/Shared/EFI/UniXNU" ]; then
    # One-boot v1.0/v1.1 -> v1.2 ESP bridge after shared_data was deleted & merged: clean up, unmount, and restore PIANOESP label.
    recover_migrated_shared_files "$R/Volumes/Shared/EFI/UniXNU/Update/shared-migrated.tar"
    rm -rf "$R/Volumes/Shared/piano-update" "$R/Volumes/Shared/EFI/UniXNU/Cache" 2>/dev/null || :
    [ -n "$cur_ver" ] && rm -rf "$R/Volumes/Shared/EFI/UniXNU/Update/$cur_ver" 2>/dev/null || :
    if [ -z "$R" ]; then
      bridge_dev=$(df /Volumes/Shared 2>/dev/null | awk 'NR==2 {print $1}')
      diskutil unmount /Volumes/Shared >/dev/null 2>&1 || umount /Volumes/Shared >/dev/null 2>&1 || :
      helper=$(stage_helper_path || :)
      py=$(find_python3 || :)
      if [ -n "$bridge_dev" ] && [ -n "$helper" ] && [ -n "$py" ]; then
        raw_dev=$(printf '%s' "$bridge_dev" | sed 's#^/dev/disk#/dev/rdisk#')
        "$py" "$helper" --relabel-esp "$raw_dev" PIANOESP >/dev/null 2>&1 || :
      fi
    fi
  elif [ -d "$R/Volumes/Shared" ]; then
    # User intentionally kept their Shared volume: always remove temporary pre-download caches and applied tarballs;
    # remove /Volumes/Shared/piano-update itself once hidden ESP Update is active and no LAN setup config.json lives there.
    rm -rf "$R/Volumes/Shared/piano-cache" "$R/Volumes/Shared/piano-update/package.tar" 2>/dev/null || :
    [ -n "$cur_ver" ] && rm -rf "$R/Volumes/Shared/piano-update/$cur_ver" 2>/dev/null || :
    if [ -n "$ESP_MNT" ] && [ -d "$ESP_MNT/EFI/UniXNU/Update" ] && [ ! -f "$R/Volumes/Shared/piano-update/config.json" ]; then
      rm -rf "$R/Volumes/Shared/piano-update" 2>/dev/null || :
    fi
  fi
  grow_macos_container_if_needed
}

shared() {
  # Prefer hidden ESP (EFI/UniXNU/Update, mounted -o nobrowse so zero drive icons appear on Desktop);
  # fall back to legacy Shared (mounted -o nobrowse when possible) for v1.0/v1.1 upgrades and host tests.
  if mount_hidden_esp && [ -d "$ESP_MNT/EFI/UniXNU/Update" ]; then
    U=$ESP_MNT/EFI/UniXNU/Update
    return 0
  fi
  if [ -d "$R/Volumes/Shared/piano-update" ]; then
    U=$R/Volumes/Shared/piano-update
    return 0
  fi
  if mount_hidden_esp && [ ! -d "$R/Volumes/Shared" ]; then
    U=$ESP_MNT/EFI/UniXNU/Update
    [ -d "$U" ]
    return $?
  fi
  if [ ! -d "$R/Volumes/Shared" ] && [ -z "$OWN_SHARED_MNT" ]; then
    mkdir -p "$P" 2>/dev/null || :
    mnt=$(mktemp -d "$P/.shared-mount.XXXXXXXX" 2>/dev/null || echo '')
    if [ -n "$mnt" ] && diskutil mount nobrowse -mountPoint "$mnt" Shared >/dev/null 2>&1; then
      OWN_SHARED_MNT=$mnt
    else
      [ -n "$mnt" ] && rmdir "$mnt" 2>/dev/null || :
      diskutil mount Shared >/dev/null 2>&1 || :
    fi
  fi
  if [ -n "$OWN_SHARED_MNT" ] && [ -d "$OWN_SHARED_MNT/piano-update" ]; then
    U=$OWN_SHARED_MNT/piano-update
    return 0
  fi
  U=$R/Volumes/Shared/piano-update
  [ -d "$U" ]
}

put_json() {    # put_json FILE KEY VALUE ...: FILE becomes an object of strings, in one rename (a.b: inside a)
  file=$1; shift
  new=$(mktemp) && plutil -create xml1 "$new" >/dev/null || return 1
  while [ $# -ge 2 ]; do
    case $1 in *.*) plutil -extract "${1%%.*}" xml1 -o /dev/null "$new" >/dev/null 2>&1 || plutil -insert "${1%%.*}" -dictionary "$new" ;; esac
    plutil -insert "$1" -string "$2" "$new" || return 1
    shift 2
  done
  plutil -convert json -o "$file.new" "$new" && rm -f "$new" && mv -f "$file.new" "$file" && esp_sync_put "$file"
}

fetch() {       # fetch URL FILE: prints the server's address, which the maintenance system uses (it has no name service)
  curl -4 -sS -f --connect-timeout 10 -o "$2" -w '%{remote_ip}' "$1"
}

numeric() {     # numeric URL ADDRESS: URL with its host replaced
  printf '%s\n' "$1" | sed "s#^\\(https*://\\)[^/:]*#\\1$2#"
}

offered() {     # offered URL: fetches the unit's package to $tmp/package and its manifest to $tmp/manifest; prints the server's address
  fetch "$1/$(get "$U/config.json" unit)/package.json" "$tmp/package" && get "$tmp/package" manifest > "$tmp/manifest"
}

setup() {
  root setup
  [ $# = 2 ] || die 'usage: piano-update setup UNIT URL'
  shared || mkdir -p "$U" || die 'the volume Shared is not there'
  tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
  address=$(fetch "$2/update-key.pub" "$tmp/key") || die "$2 does not answer"
  openssl ec -pubin -in "$tmp/key" -noout 2>/dev/null || die 'the server sent no key'
  printf 'Wi-Fi name: '; read -r ssid
  printf 'Wi-Fi password: '; stty -echo 2>/dev/null; read -r psk; stty echo 2>/dev/null; echo
  mac=$(ifconfig "$(networksetup -listallhardwareports | awk '/Wi-Fi/ {getline; print $2}')" | awk '$1 == "ether" {print $2}')
  put_json "$U/config.json" unit "$1" name "$2" url "$(numeric "$2" "$address")" wifi.ssid "$ssid" wifi.psk "$psk" wifi.mac "$mac" ||
    die 'the configuration could not be written'
  chmod 0644 "$U/config.json"       # check runs without root; the volume keeps no owners anyway
  install -m 0644 "$tmp/key" "$KEY"
  echo "set up as $1; the update key is $(shasum -a 256 "$KEY" | cut -c1-16)"
}

check() {
  shared && [ -f "$U/config.json" ] || die 'not set up: sudo piano-update setup (docs/tablet-update.md)'
  tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
  offered "$(get "$U/config.json" name)" > /dev/null || die 'the update server does not answer'
  new=$(get "$tmp/manifest" version) || die 'the update server has no package for this tablet'
  if [ "$new" = "$(running)" ]; then echo "up to date: $new"; else echo "available: $new $(get "$tmp/manifest" subject)"; fi
}

power() {       # a restart in the middle of a write is the one thing the plan cannot repair for boot_a
  info=$(pmset -g batt)
  case $info in *"'AC Power'"*) return 0 ;; esac
  percent=$(printf '%s\n' "$info" | sed -n 's/.*[^0-9]\([0-9][0-9]*\)%.*/\1/p' | head -1)
  [ -z "$percent" ] || [ "$percent" -ge "$MIN_BATTERY" ] || die "the battery is at $percent %: connect the charger"
}

ask() {         # the next start is the maintenance system (firmware/selector/bootflag.h request 11)
  sysctl -w machdep.piano_bootflag=11 >/dev/null 2>&1
  case $(sysctl -n machdep.piano_bootflag) in 176|180|184|188) return 0 ;; esac
  esp_rm_path "$U/request.json"
  return 1
}

pack() {        # pack ARGUMENTS: in macOS. Never creates a maintenance request, sets the boot flag or changes a file of the EFI volume.
  tmp=$(mktemp -d) || die 'no room for a temporary folder'
  trap 'rm -rf "$tmp"; cleanup_mounts' EXIT
  boot_trust "$tmp/trust" || rm -f "$tmp/trust"
  PIANO_BOOT_TRUST=$tmp/trust /bin/sh "$R/usr/local/libexec/piano-update/install-pack.sh" "$@"
}

request() {     # request ACTION [--no-restart] [--from PLACE]
  action=$1; shift
  root "$action"
  for option in "$@"; do
    case "$option" in --pack|--pack=*)
      [ "$action" = install ] || die '--pack requires install'
      pack "$@"; exit $? ;;
    esac
  done
  from='' now=1
  while [ $# -gt 0 ]; do
    case $1 in --no-restart) now=0 ;; --from) from=${2:-}; [ -n "$from" ] || die '--from needs a file or an address'; shift ;;
      *) die "unknown argument $1" ;; esac
    shift
  done
  shared && [ -f "$U/config.json" ] || die 'not set up: sudo piano-update setup (docs/tablet-update.md)'
  power
  tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
  if [ "$action" = previous ]; then
    put_json "$U/request.json" action previous
  elif [ -n "$from" ]; then
    case $from in http://*|https://*) curl -sS -f -o "$U/package.tar" "$from" || die "$from does not answer" ;;
      *) cp "$from" "$U/package.tar" || die "$from cannot be read" ;; esac
    esp_sync_put "$U/package.tar" && put_json "$U/request.json" action install file package.tar
  else
    name=$(get "$U/config.json" name)
    address=$(offered "$name") || die 'the update server does not answer'
    if [ "$(get "$tmp/manifest" version)" = "$(running)" ]; then echo "up to date: $(running)"; exit 0; fi
    put_json "$U/request.json" action install url "$(numeric "$name" "$address")"
  fi || die 'the request could not be written'
  ask || die 'this tablet'\''s boot_a or kernel does not know the maintenance request yet (docs/tablet-update.md, first installation)'
  sync
  if [ $now = 1 ]; then log "restarting for $action"; shutdown -r now; else echo 'the next restart does it'; fi
}

status() {
  v=$(running)
  echo "running: ${v:-installed from the Mac}"
  shared && [ -f "$U/state.json" ] || return 0
  text=$(get "$U/state.json" result.text)
  if [ -n "$text" ]; then echo "last update: $text"; else echo 'last update: done'; fi
}

result() {      # result TEXT: for status and the menu-bar item
  cp "$U/state.json" "$U/state.new" && plutil -replace result.text -string "$1" "$U/state.new" &&
    mv -f "$U/state.new" "$U/state.json" && esp_sync_put "$U/state.json"
}

apply() {       # apply VERSION: install the userland that came with it. Shared belongs to everybody, so nothing of it is trusted unseen.
  work=$(mktemp -d "$P/.piano-update.XXXXXXXX") || return 1
  if cp "$U/$1/userland-update.tar" "$U/$1/apply-update.sh" "$work/" && if released "$1"; then
    # apply-update.sh holds the digest of the archive it takes
    [ "$(shasum -a 256 "$work/apply-update.sh" | cut -d' ' -f1)" = "$(argument piano-userland)" ]
  else
    cp "$U/$1/package.json" "$work/" &&
      get "$work/package.json" manifest > "$work/text" && printf '%s' "$(cat "$work/text")" > "$work/manifest" &&
      get "$work/package.json" signature | base64 -D > "$work/signature" &&
      openssl dgst -sha256 -verify "$KEY" -signature "$work/signature" "$work/manifest" >/dev/null &&
      [ "$(get "$work/manifest" version)" = "$1" ] &&
      [ "$(shasum -a 256 "$work/userland-update.tar" | cut -d' ' -f1)" = "$(get "$work/manifest" userland.archive.sha256)" ] &&
      [ "$(shasum -a 256 "$work/apply-update.sh" | cut -d' ' -f1)" = "$(get "$work/manifest" userland.apply.sha256)" ]
  fi; then sh "$work/apply-update.sh" "$work/userland-update.tar"
  else echo "$U/$1 is incomplete, or damaged, or not what this version names"; false; fi
  done=$?
  rm -rf "$work"
  return $done
}

# The stage before this one is still here: the way of `previous` and of the boot guard, for which the boot partition has no archive. As
# apply-update.sh does it: wait for the install lock, which the boot job holds at each start (W-586), publish the stage whole, then install
# it; a start after a cut completes it. The installer is that of the stage before the exchange. Fails only with nothing published.
go_back() {
  (
    exec 9>> "$STATE/install.lock"
    /usr/bin/lockf -s -t "${PIANO_USERLAND_LOCK_WAIT:-300}" 9 || { echo "another install did not give $STATE/install.lock free"; exit 1; }
    : > "$STATE/live.log"           # an installer that had the lock until now may have written here
    (cd "$P/userland.prev" && shasum -a 256 -c -s SHA256SUMS) || { echo "$P/userland.prev is damaged"; exit 1; }
    rm -f "$P/userland.prev/manifest.packs.tsv"     # a pack may not be trusted by this kernel
    if [ -d "$P/userland" ]; then   # renameatx_np with RENAME_SWAP, as in install.sh: at no moment is there no stage
      from=$P/userland.prev
      /usr/bin/perl -e 'exit(syscall(488, -2, $ARGV[0], -2, $ARGV[1], 2) == 0 ? 0 : 1)' "$P/userland.prev" "$P/userland"
    else                            # an update was cut between its two renames
      from=$P/userland
      mv "$P/userland.prev" "$P/userland"
    fi || { echo "$P/userland.prev could not take the place of $P/userland"; exit 1; }
    PIANO_USERLAND_LOCK_HELD=$STATE/install.lock PIANO_USERLAND_STAGE=$P/userland sh "$from/install.sh" --live
    exit 0
  ) > "$STATE/live.log" 2>&1 < /dev/null
}

why() {         # the first line of live.log that speaks of a failure, else its last one
  line=$(sed 's/^piano-userland: //; /^--live done: /d; /^$/d' "$STATE/live.log" | LC_ALL=C awk '
    { last = $0 }
    tolower($0) ~ /fail|could not|cannot|missing|mismatch|refused|incomplete|another install|damaged|invalid|malformed|torn|no copy|unsafe|symbolic link in/ { print; said = 1; exit }
    END { if (!said) print last }' | LC_ALL=C cut -c1-240)
  echo "${line:-it gave no reason} (all of it: ${STATE#"$R"}/live.log)"
}

cured() {       # what change said of an earlier try is over
  case $(get "$U/state.json" result.text) in 'the programs of '*) result '' ;; esac
}

reboot_sums() { # lines of SHA256SUMS whose files take effect only from the next start on (Metal bundles and @startup jobs)
  grep -E '  files/(gpu-nativeadrenometal[^/]*/|piano-helper/|piano-usb-shell/com\.unixnu\.pianousb-shell\.plist$|piano-boot-switch/org\.unixnu\.piano\.boot-healthy\.plist$)' "$1" 2>/dev/null || :
}

live_ready() {  # both stages are full manifests, startup layout did not ask for a reboot, and no reboot-only file changed
  [ -f "$P/userland.prev/SHA256SUMS" ] && [ -f "$P/userland/SHA256SUMS" ] &&
    grep -q '  manifest\.tsv$' "$P/userland.prev/SHA256SUMS" && grep -q '  manifest\.tsv$' "$P/userland/SHA256SUMS" || return 1
  if [ -f "$STATE/startup-reboot-pending" ]; then
    boot_uuid=$(sysctl -n kern.bootsessionuuid 2>/dev/null || :)
    [ -z "$boot_uuid" ] || [ "$(cat "$STATE/startup-reboot-pending" 2>/dev/null)" != "$boot_uuid" ] || return 1
  fi
  [ "$(reboot_sums "$P/userland.prev/SHA256SUMS")" = "$(reboot_sums "$P/userland/SHA256SUMS")" ]
}

change() {      # change VERSION STAGE [LIVE_OK]: make STAGE the installed userland; restart only when a reboot-only file changed
  trap '' TERM HUP                        # install.sh --live may refresh this task via SIGUSR1 before releasing install.lock
  : > "$STATE/live.log"                   # of this installation, and not of the one before
  failed=
  if [ "$(stage "$P/userland.prev")" != "$2" ] || ! go_back; then
    if said=$(apply "$1" 2>&1); then      # the installer runs on by itself and holds the lock
      lockf -k -s -t "${PIANO_USERLAND_LOCK_WAIT:-300}" "$STATE/install.lock" true ||
        echo 'the installer did not come to its end in time' >> "$STATE/live.log"
    else
      failed=1
      echo "${said:-apply-update.sh failed without a word}" >> "$STATE/live.log"
    fi
    [ -z "$said" ] || echo "$said"
  fi
  if [ "$(stage "$P/userland")" != "$2" ]; then
    log "the userland of $1 could not be installed: $(why)"
    result "the programs of $1 could not be installed: $(why)"
    return 1
  fi
  if [ -z "$failed" ] && grep -q -- '--live done: ok' "$STATE/live.log"; then cured
  else      # as after a cut: install.sh --boot completes it at the next start, and says so in a new last.txt
    rm -f "$STATE/last.txt"
    log "the userland of $1 is in place, its live installation failed: $(why)"
    result "the programs of $1 are in place, but not everything went well; the next start completes it: $(why)"
  fi
  if [ "${3:-0}" = 1 ] && live_ready; then
    esp_rm_path "${U:?}/$1"
    esp_rm_path "$U/package.tar"
    esp_clean_cache
    log "the userland of $1 is in place (applied live without restart)"
    return 0
  fi
  esp_rm_path "${U:?}/$1"
  esp_rm_path "$U/package.tar"
  esp_clean_cache
  sysctl -w machdep.piano_bootguard_clear=1 >/dev/null 2>&1
  log "the userland of $1 is in place: restarting"
  shutdown -r now
  return 2
}

reconcile_boot() { # reconcile_boot: check state.json and apply any pending userland stage; sets applied_live=1 or returns 2 on restart
  version=$(running) have=$(stage "$P/userland")
  [ -n "$version" ] || return 0
  default=$(get "$U/state.json" default.version)
  if [ "$version" = "$default" ]; then want=$(get "$U/state.json" default.stage); else want=$(get "$U/state.json" rollback.stage); fi
  if [ "$version" != "$default" ] && [ "$(cut -d' ' -f1 "$U/healthy" 2>/dev/null)" != "$default" ]; then
    # the firmware fell back: the default never reached a desktop. The next restart makes this version the default again.
    put_json "$U/request.json" action previous && ask
    result "$default did not start; $version runs instead"
    log "$default did not start: the next restart makes $version the default"
  fi
  # A full update of the version that is there takes a pack's driver out again: its kernel need not trust that one.
  if [ -n "$want" ] && { [ "$have" != "$want" ] ||
      { [ -f "$P/userland/manifest.packs.tsv" ] && [ -f "$U/$version/apply-update.sh" ]; }; }; then
    live_ok=0
    [ "$version" = "$default" ] && live_ok=1
    change "$version" "$want" "$live_ok"
    rc=$?
    [ "$rc" = 2 ] && return 2
    [ "$rc" = 0 ] && applied_live=1
  fi
  return 0
}

# The numbers of this tablet's own touch panel, which the installer took from its Android (tooling/installer/panel_numbers.py), to the touch
# driver: fingers land by them, and the Focus Pen writes only with them. Without them fingers use the linear map, so nothing here is fatal.
panel_numbers() {
  [ -x "$R/usr/local/bin/piano-pen" ] && mount_hidden_esp || return 0
  numbers=$(mktemp "${TMPDIR:-/tmp}/piano-touch.XXXXXXXX") || return 0
  if ! esp_get EFI/UniXNU/piano-touch.numbers "$numbers" 2>/dev/null; then
    log "no numbers of the touch panel on the EFI partition: fingers use the linear map, the pen cannot write"
  elif said=$("$R/usr/local/bin/piano-pen" numbers "$numbers" 2>&1); then
    log "the touch driver has the numbers of this tablet's panel"
  else
    log "the touch driver did not take the numbers of this tablet's panel: $said"
  fi
  # The Focus Pen Pro's. Without them it writes by the other pen's.
  if esp_get EFI/UniXNU/piano-touch-pro.numbers "$numbers" 2>/dev/null && ! said=$("$R/usr/local/bin/piano-pen" numbers "$numbers" 2>&1); then
    log "the touch driver did not take the Focus Pen Pro's numbers: $said"
  fi
  rm -f "$numbers"
}

# Switched off from macOS, the tablet charges in HyperOS's own charging mode instead of starting macOS when a charger comes (W-516). The
# driver takes the installer's number (tooling/installer/off_charge.py) for this start and checks it; $CHARGE_STARTS is the user's own no.
CHARGE_STARTS=$R/private/var/piano/start-on-charger
off_charge() {
  sysctl -n machdep.native_ufs_off_charge >/dev/null 2>&1 && mount_hidden_esp || return 0
  number=$(mktemp "${TMPDIR:-/tmp}/off-charge.XXXXXXXX") || return 0
  esp_get EFI/UniXNU/off-charge "$number" 2>/dev/null
  value=$(head -n 1 "$number" | grep -Ex '[0-9]{1,10}')
  rm -f "$number"
  if [ -e "$CHARGE_STARTS" ]; then value=0; fi
  if ! sysctl -w "machdep.native_ufs_off_charge=${value:=0}" >/dev/null 2>&1; then
    log "charging while switched off: the storage driver refused it (its reason is in the kernel's log); a charger starts macOS"
  elif [ "$value" = 0 ]; then log "charging while switched off: not on this tablet, or not wanted; a charger starts macOS"
  else log "charging while switched off: with HyperOS's charging picture"; fi
}

# The start before this one should have brought the new graphics driver (change). Where it was cut short, install.sh --boot completed the
# work only now, under a desktop with the old driver, and the new one needs one more start. Once for each userland.
driver_restart() {
  lockf -k "$STATE/install.lock" true
  [ -s "$STATE/driver-restart" ] && [ "$(cat "$STATE/driver-restart")" = "$(sysctl -n kern.bootsessionuuid 2>/dev/null)" ] || return 0
  have=$(stage "$P/userland")
  [ "$(cat "$STATE/driver-restarted" 2>/dev/null)" != "$have" ] || return 0
  echo "$have" > "$STATE/driver-restarted"
  log 'the new graphics driver was completed only after the desktop had started: restarting once more'
  shutdown -r now
}

boot() {
  # Mount Shared and apply any pending userland update early during system startup, before the user logs into the desktop:
  # unpacking and running install.sh --live after login lags the session, and a restart (when needed) must not interrupt it.
  applied_live=0 checked_early=0
  tries=30      # ESP / legacy Shared may still be checked while the system starts
  until shared || [ -n "$ESP_MNT" ] || [ -d "$R/Volumes/Shared" ]; do tries=$((tries - 1)); [ $tries -gt 0 ] || break; sleep 2; done
  panel_numbers      # first: before the login window is touched
  off_charge
  if [ -d "$U" ]; then
    checked_early=1
    reconcile_boot
    [ $? = 2 ] && return 0
  fi
  # The desktop is there when launchd starts the agents of the login window or of a session: onepluspad-2pro-macos's own mark
  # (8ba1bacd, image/org.erhai.boot-healthy.plist). Until then a restart counts against this version (docs/boot-guard.md).
  until pgrep -f 'PianoHelper session' >/dev/null; do sleep 1; done
  sysctl -w machdep.piano_bootguard_clear=1 >/dev/null 2>&1
  [ -d "$U" ] || shared || { post_update_housekeeping ""; exit 0; }
  if [ "$checked_early" = 0 ]; then
    reconcile_boot
    [ $? = 2 ] && return 0
  fi
  version=$(running) have=$(stage "$P/userland")
  if [ -z "$version" ]; then echo "- $have" > "$U/healthy"; esp_sync_put "$U/healthy"; post_update_housekeeping ""; exit 0; fi
  default=$(get "$U/state.json" default.version)
  if [ "$version" = "$default" ]; then want=$(get "$U/state.json" default.stage); else want=$(get "$U/state.json" rollback.stage); fi
  if [ "$version" = "$default" ] && { [ -z "$want" ] || [ "$have" = "$want" ]; }; then
    echo "$version $have" > "$U/healthy"
    esp_sync_put "$U/healthy"
    esp_rm_path "${U:?}/$version"
    esp_rm_path "$U/package.tar"
    post_update_housekeeping "$version"
    if [ "$applied_live" = 1 ]; then
      log "$version is healthy (applied live without restart)"
    else
      log "$version is healthy"
      lockf -k -s -t "${PIANO_USERLAND_LOCK_WAIT:-300}" "$STATE/install.lock" true    # install.sh --boot of this start
      if grep -q -- '--boot done: ok' "$STATE/last.txt" 2>/dev/null; then cured; fi
    fi
  fi
  driver_restart
}

housekeeping() {
  root housekeeping
  if [ "${1:-}" = --delayed ]; then
    sleep 3
    lockf -k "$STATE/install.lock" true 2>/dev/null || :
    panel_numbers    # installed live by the piano-update before this one, which may know nothing of them
  fi
  post_update_housekeeping "$(running)"
}

stage_system() { # stage_system [--version TAG] [--from DIR|URL] [--apple] [--no-esp] [--esp-root DIR] [--restart]
  root stage-system
  power
  do_restart=0
  set -- "$@" --sentinel
  while [ "$1" != --sentinel ]; do
    arg=$1; shift
    if [ "$arg" = --restart ]; then
      do_restart=1
    else
      set -- "$@" "$arg"
    fi
  done
  shift
  helper=$R/usr/local/libexec/piano-update/stage_system.py
  if [ ! -f "$helper" ]; then
    here_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
    [ -f "$here_dir/stage_system.py" ] && helper=$here_dir/stage_system.py
  fi
  [ -f "$helper" ] || die 'missing stage_system.py helper'
  py=$(find_python3) || die 'python3 is not available (install Python 3 or Xcode Command Line Tools)'
  "$py" "$helper" "$@" || exit $?
  if [ "$do_restart" = 1 ]; then
    ask || die 'this tablet'\''s boot_a or kernel does not know the maintenance request yet (docs/tablet-update.md, first installation)'
    sync
    log 'restarting into pre-staged maintenance environment'
    shutdown -r now
  fi
}

case ${1:-} in
  check|status|boot) "$1" ;;
  housekeeping) shift; housekeeping "$@" ;;
  island) shift; island "$@" ;;
  stage-system) shift; stage_system "$@" ;;
  install|previous) request "$@" ;;
  setup) shift; setup "$@" ;;
  change) root change; change "$2" "$3"; [ $? != 1 ] ;;
  *) sed -n '6,20s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
