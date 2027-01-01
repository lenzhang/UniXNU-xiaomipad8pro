#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The test images' still wallpaper, the power-saving default (docs/drivers/gpu-userspace.md, "Allocation limits and the video wallpaper,
# 2026-11-12"): staged by tooling/k27/build-desktop-images.sh and tooling/k27/build-gfx-test-images.sh (DESK_WALLPAPER=still, the
# default) as /private/var/piano/still-wallpaper.sh with its files (tooling/k27/still-wallpaper.py) in /private/var/piano/wallpaper,
# and run as root by the seed's boot job after settime.sh. SecurityAgent reads the login window's picture about 7 s after settime.sh
# (run 20261112-104004). Without the picture it plays the default aerial wallpaper, a 4096x2160 video decoded in software.
#  - /private/var/db/Wallpapers/<GeneratedUID>/Wallpaper.png and Metadata.plist, root's, as wallpaperexportd leaves them: the picture
#    the login window shows for that account, for every local account (uid 501 or more; the GeneratedUID read from its record in the
#    local directory node, which only root may read, at boot: it is not known when the seed is staged) and for root's and
#    _securityagent's own ids (the login window's fallback for its process's uid).
#  - The account's wallpaper store ~/Library/Application Support/com.apple.wallpaper/Store/Index.plist, the same stock picture pinned
#    across AllSpacesAndDisplays, Idle and SystemDefault, plus StoreIndexMigrationVersion=10 in com.apple.wallpaper.plist so
#    WallpaperAgent neither runs Sonoma content migration nor falls back to Golden Gate Aerial video on lock/wake.
#  - The picture comes from macOS 27.3's own /System/Library/Wallpapers/.default/DefaultAerial.jpg (fallback DefaultDesktop.heic),
#    converted once per boot by sips to the panel's 3200x2136 PNG (scaled to its height, the middle cropped: no stretching). Nothing
#    from Apple is staged or copied into the repository. The staged one-colour still.png is the fallback when the stock picture is
#    absent or sips cannot convert it.
#  - /Library/Desktop Pictures/Golden Gate.jpg, a link to that stock picture, is what the stores name. System Settings > Wallpaper lists
#    the pictures of that folder, and shows a question mark for a current wallpaper that it does not list, as the hidden file is.
# An absent choice is written, and our earlier ochre choice (the string "UniXNU Still" in its binary plist) or the current generated
# choice is replaced. So is, at every boot, a store or login Metadata.plist in which nobody chose anything: only our v1.0.0
# DefaultDesktop.heic seed or the macOS default. The still picture is the default of an account that never chose a wallpaper. The first
# time after an install (/private/var/db/piano-userland/still-wallpaper-v110-static) such an account's pre-cached
# aerials/videos/*.mov files are removed too. An explicit choice by the user, an Aerial picked in System Settings included, stays byte
# for byte, with or without the stamp.
#  - The system's own store, /Library/Application Support/com.apple.wallpaper/Store/Index.plist, gets the same choice when it is absent.
S=
for d in ${1:+"$1"} /private/var/piano/wallpaper /usr/local/share/piano/wallpaper; do
  [ -f "$d/still.png" ] && [ -f "$d/Metadata.plist" ] && [ -f "$d/Index.plist" ] && { S=$d; break; }
done
W=${PIANO_WALLPAPER_DB:-/private/var/db/Wallpapers}
if [ -n "${PIANO_WALLPAPER_STOCK:-}" ]; then
  STOCK=$PIANO_WALLPAPER_STOCK
elif [ -f /System/Library/Wallpapers/.default/DefaultAerial.jpg ]; then
  STOCK=/System/Library/Wallpapers/.default/DefaultAerial.jpg
else
  STOCK=/System/Library/CoreServices/DefaultDesktop.heic
fi
PICTURES=${PIANO_WALLPAPER_PICTURES:-}
[ -n "$PICTURES" ] || [ -n "${PIANO_WALLPAPER_NOCHOWN:-}" ] || PICTURES='/Library/Desktop Pictures'
DSLOCAL=${PIANO_WALLPAPER_DSLOCAL:-/private/var/db/dslocal/nodes/Default/users}
STAMP=${PIANO_WALLPAPER_STAMP:-${PIANO_USERLAND_ROOT:-}/private/var/db/piano-userland/still-wallpaper-v110-static}
RO='-o root -g wheel'
[ -n "${PIANO_WALLPAPER_NOCHOWN:-}" ] && RO=
[ -n "$S" ] || { echo "still-wallpaper: no files in ${1:+$1, }/private/var/piano/wallpaper or /usr/local/share/piano/wallpaper"; exit 0; }
install -d $RO -m 755 "$W" || exit 0
if [ -n "$PICTURES" ] && [ "${STOCK%.jpg}" != "$STOCK" ] && [ -f "$STOCK" ] && [ ! -e "$PICTURES/Golden Gate.jpg" ]; then
  { [ -d "$PICTURES" ] || install -d $RO -m 755 "$PICTURES"; } && ln -sfn "$STOCK" "$PICTURES/Golden Gate.jpg" ||
    echo "still-wallpaper: $PICTURES/Golden Gate.jpg could not be written"
fi
MIGRATE=0
[ -e "$STAMP" ] || MIGRATE=1
T="$W/.piano-still-wallpaper.$$.png"
NEED_FILE="$W/.piano-still-need.$$"
PREF_TMP="$W/.piano-still-prefs.$$.plist"
trap 'rm -f "$T" "$NEED_FILE" "$PREF_TMP"' 0 1 2 3 15
rm -f "$NEED_FILE" "$PREF_TMP"
I="$S/still.png"
CONVERTED=0
CONVERT_TRIED=0
ensure_stock_image() {
  [ "$CONVERT_TRIED" = 0 ] || return 0
  CONVERT_TRIED=1
  if [ -f "$STOCK" ]; then
    rm -f "$T"
    # scaled to the panel's height, then the middle 3200 columns (the stock picture is 16:9, the panel 3:2: no stretching)
    if sips -s format png --resampleHeight 2136 "$STOCK" --out "$T" >/dev/null 2>&1 && sips -c 2136 3200 "$T" >/dev/null 2>&1 &&
        [ -s "$T" ]; then
      I=$T
      CONVERTED=1
      echo "still-wallpaper: picture from the system volume's stock $STOCK"
    else
      echo "still-wallpaper: stock picture conversion failed; using the one-colour fallback"
    fi
  else
    echo "still-wallpaper: stock picture $STOCK missing; using the one-colour fallback"
  fi
}
SYNC=${PIANO_WALLPAPER_SYNC:-/usr/local/libexec/piano-wallpaper-sync}
replaces_choice() {
  [ -f "$1" ] || return 1
  cmp -s "$1" "$2" && return 0
  # The legacy ochre marker may be in just one entry of a mixed store. Keep explicit choices.
  if grep -a -Fq 'UniXNU Still' "$1"; then
    if ! plutil -lint "$1" >/dev/null 2>&1; then return 0; fi
    [ -x "$SYNC" ] && "$SYNC" --is-still "$1"
    return
  fi
  [ -x "$SYNC" ] && "$SYNC" --is-seed "$1"
}
ensure_wallpaper_prefs() {
  p="$1"; uo="$2"
  pdir="${p%/*}"
  [ -d "$pdir" ] || install -d $uo -m 700 "$pdir" || return 1
  ver=$(plutil -extract StoreIndexMigrationVersion raw -o - "$p" 2>/dev/null || echo 0)
  done_flag=$(plutil -extract SonomaFirstRunMigrationPerformed raw -o - "$p" 2>/dev/null || echo false)
  case "$ver:$done_flag" in
    1[0-9]*:true|1[0-9]*:1) return 0 ;;
  esac
  rm -f "$PREF_TMP"
  if [ -f "$p" ] && plutil -lint "$p" >/dev/null 2>&1; then
    cp "$p" "$PREF_TMP" || return 1
  else
    plutil -create binary1 "$PREF_TMP" || return 1
  fi
  if plutil -replace StoreIndexMigrationVersion -integer 10 "$PREF_TMP" >/dev/null 2>&1 &&
      plutil -replace SonomaFirstRunMigrationPerformed -bool YES "$PREF_TMP" >/dev/null 2>&1 &&
      plutil -convert binary1 "$PREF_TMP" >/dev/null 2>&1 &&
      install $uo -m 600 "$PREF_TMP" "$p"; then
    rm -f "$PREF_TMP"
    return 0
  fi
  rm -f "$PREF_TMP"
  return 1
}
clean_aerial_videos() {
  for vdir in \
      "$1/Library/Application Support/com.apple.wallpaper/aerials/videos" \
      "$1/Library/Containers/com.apple.wallpaper.agent/Data/Library/Application Support/com.apple.wallpaper/aerials/videos"; do
    [ -d "$vdir" ] || continue
    for mov in "$vdir"/*.mov; do
      [ -f "$mov" ] && [ ! -L "$mov" ] && rm -f "$mov"
    done
  done
}
# The login window's picture of one GeneratedUID: absent and ours are written; a different existing choice is the user's.
# Fast path: on first boot or migration, immediately stage still.png + Metadata.plist (<5 ms) before sips runs so SecurityAgent
# never sees ENOENT (black flash + Aerial fallback); on later boots when Wallpaper.png is already converted from STOCK, skip sips.
put() {
  d="$W/$1"
  m="$d/Metadata.plist"
  p="$d/Wallpaper.png"
  state=written
  if [ -e "$m" ] || [ -e "$p" ]; then
    if replaces_choice "$m" "$S/Metadata.plist"; then
      state='replaced ours'
      if [ -s "$p" ] && cmp -s "$m" "$S/Metadata.plist"; then
        if [ -f "$STOCK" ] && cmp -s "$p" "$S/still.png"; then
          printf '%s\n' "$1" >> "$NEED_FILE"
        elif [ ! -f "$STOCK" ] && ! cmp -s "$p" "$S/still.png"; then
          printf '%s\n' "$1" >> "$NEED_FILE"
        fi
        echo "$state"
        return
      fi
    else
      echo "kept the user's"
      return
    fi
  fi
  if install -d $RO -m 755 "$d" && install $RO -m 644 "$S/still.png" "$p" &&
      install $RO -m 644 "$S/Metadata.plist" "$m"; then
    printf '%s\n' "$1" >> "$NEED_FILE"
    echo "$state"
  else
    echo failed
  fi
}
saw_store=0
failed=0
wrote_store=0
r=$(put FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000); a=$(put FFFFEEEE-DDDD-CCCC-BBBB-AAAA0000005C)
[ "$r" != failed ] && [ "$a" != failed ] || failed=1
echo "still-wallpaper: root and _securityagent: login picture $r, $a"
for f in "$DSLOCAL"/*.plist; do
  [ -f "$f" ] || continue
  u=$(plutil -extract uid.0 raw -o - "$f" 2>/dev/null) || continue
  [ "$u" -ge 501 ] 2>/dev/null || continue
  g=$(plutil -extract generateduid.0 raw -o - "$f" 2>/dev/null) || continue
  [ "${#g}" -eq 36 ] && printf '%s\n' "$g" | grep -Exq '[0-9A-Fa-f]{8}(-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}' || continue
  h=$(plutil -extract home.0 raw -o - "$f" 2>/dev/null) || h=
  G=$(printf '%s' "$g" | tr a-f A-F)
  login=$(put "$G")
  [ "$login" != failed ] || failed=1
  store=unavailable
  L="$h/Library/Application Support"
  if [ -n "$h" ] && [ -d "$h/Library" ]; then
    saw_store=1
    i="$L/com.apple.wallpaper/Store/Index.plist"
    if [ -e "$i" ]; then
      if replaces_choice "$i" "$S/Index.plist"; then
        store='replaced ours'
      else
        store="kept the user's"
      fi
    fi
    if [ "$store" != "kept the user's" ]; then
      [ "$store" != unavailable ] || store=written
      gid=$(plutil -extract gid.0 raw -o - "$f" 2>/dev/null) || gid=20   # the account's primary group (staff)
      UO="-o $u -g $gid"
      [ -n "${PIANO_WALLPAPER_NOCHOWN:-}" ] && UO=
      [ -d "$L" ] || install -d $UO -m 700 "$L"
      if install -d $UO -m 755 "$L/com.apple.wallpaper" "$L/com.apple.wallpaper/Store" &&
          install $UO -m 644 "$S/Index.plist" "$i"; then
        ensure_wallpaper_prefs "$h/Library/Preferences/com.apple.wallpaper.plist" "$UO" || true
        if [ -d "$h/Library/Containers/com.apple.wallpaper.agent/Data/Library" ]; then
          ensure_wallpaper_prefs "$h/Library/Containers/com.apple.wallpaper.agent/Data/Library/Preferences/com.apple.wallpaper.plist" "$UO" || true
        fi
        [ "$MIGRATE" != 1 ] || clean_aerial_videos "$h"
        wrote_store=1
      else
        store=failed; failed=1
      fi
    fi
  fi
  echo "still-wallpaper: uid $u: login picture $login, store $store"
done
Y=${PIANO_WALLPAPER_SYSTEM:-}
[ -n "$Y" ] || [ -n "${PIANO_WALLPAPER_NOCHOWN:-}" ] || Y='/Library/Application Support/com.apple.wallpaper'
if [ -n "$Y" ] && { [ ! -e "$Y/Store/Index.plist" ] || replaces_choice "$Y/Store/Index.plist" "$S/Index.plist"; }; then
  install -d $RO -m 755 "$Y" "$Y/Store" && install $RO -m 644 "$S/Index.plist" "$Y/Store/Index.plist" ||
    echo "still-wallpaper: the system's wallpaper store could not be written"
fi
if [ -s "$NEED_FILE" ]; then
  ensure_stock_image
  while IFS= read -r id; do
    [ -n "$id" ] || continue
    install $RO -m 644 "$I" "$W/$id/Wallpaper.png" || failed=1
  done < "$NEED_FILE"
fi
if [ "$MIGRATE" = 1 ] && [ "$saw_store" = 1 ] && [ "$failed" = 0 ]; then
  install -d $RO -m 755 "${STAMP%/*}" && install $RO -m 644 /dev/null "$STAMP" || true
  if [ "$wrote_store" = 1 ] && [ -z "${PIANO_WALLPAPER_NOCHOWN:-}" ]; then
    for pid in $(ps -axo pid=,comm= 2>/dev/null | awk '/\/(WallpaperAgent|WallpaperAerialsExtension)$|^(WallpaperAgent|WallpaperAerialsExtension)$/ {print $1}'); do
      kill -TERM "$pid" 2>/dev/null || true
    done
  fi
fi
exit 0
