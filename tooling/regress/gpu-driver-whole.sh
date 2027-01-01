#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026-2027, Leo Zhang
# W-563: does the running system have one whole graphics driver, and is it the kit's? A few seconds, reads only, needs root.
#
#   gpu-driver-whole.sh pad1|pad2    run it on that tablet, through the ssh helper in PIANO_PSSH (default /tmp/pssh.sh)
#   gpu-driver-whole.sh here         run it on this tablet (root)
#
# "ROW PASS|FAIL|WAIT name: detail" per check; WAIT: the whole previous driver is shown and the kit's starts with the next restart,
# which is right between the two starts of an update and wrong after them. Exit 0: all passed, 3: waiting, 1: a check failed.
set -uo pipefail
case ${1:-} in
  pad1|pad2) exec "${PIANO_PSSH:-/tmp/pssh.sh}" "$1" 'sudo bash -s here' < "$0" ;;
  here) ;;
  *) echo "usage: $0 pad1|pad2|here" >&2; exit 2 ;;
esac

R=${PIANO_USERLAND_ROOT:-}      # a scratch root, for the host test
NGPU=/private/var/ngpu STATE=$R/private/var/db/piano-userland
MANIFEST=$R/private/var/piano/userland/manifest.tsv
FAILED=0 WAITING=0
row() {
  case $1 in FAIL) FAILED=1 ;; WAIT) WAITING=1 ;; esac
  printf 'ROW %s %s: %s\n' "$1" "$2" "$3"
}
sum() { /usr/bin/shasum -a 256 "$1" 2>/dev/null | /usr/bin/cut -d ' ' -f 1; }
seen() {      # the place where the running system sees a file of NGPU
  case $1 in
    $NGPU/addons/*) echo "$R/System/Library/Extensions/${1#"$NGPU"/addons/}" ;;
    $NGPU/app-library/*) echo "$R/System/Volumes/Preboot/Cryptexes/App/System/Library/${1#"$NGPU"/app-library/}" ;;
  esac
}
[ -r "$MANIFEST" ] || { row FAIL kit "no $MANIFEST"; exit 1; }

n=0 kit=0 old=0 next=0 other='' inodes=' '
while read -r want dest; do
  n=$((n + 1)) view=$(seen "$dest")
  have=$(sum "$view")
  [ "$(sum "$R$dest")" != "$want" ] || next=$((next + 1))
  [ "$have" != "$want" ] || kit=$((kit + 1))
  before=$(sum "$R$NGPU.shown${dest#"$NGPU"}")
  { [ -z "$before" ] || [ "$have" != "$before" ]; } || old=$((old + 1))
  [ "$have" = "$want" ] || other="$other ${dest##*/}=${have:0:12}"
  inodes="$inodes$(/usr/bin/stat -f %i "$view" 2>/dev/null) "
done < <(/usr/bin/awk -F '\t' '!/^#/ && $2 == "file" && $9 ~ "^/private/var/ngpu/(addons|app-library/Frameworks)/" {print $7, $9}' "$MANIFEST")
[ "$n" -gt 0 ] || { row FAIL kit 'the kit has no graphics driver'; exit 1; }

if [ "$next" = "$n" ]; then row PASS on-disk "$n of $n files are the kit's"; else row FAIL on-disk "$next of $n files are the kit's"; fi
if [ "$kit" = "$n" ]; then row PASS view "$n of $n files that programs see are the kit's"
elif [ "$old" = "$n" ]; then row WAIT view "the whole driver before; differs from the kit:$other"
else row FAIL view "a mixture: $kit of $n are the kit's, $old the driver's before;$other"; fi

pid=${WINDOWSERVER_PID:-$(/usr/bin/pgrep -x WindowServer | /usr/bin/head -1)}
images=0 strange=''
while read -r inode name; do
  images=$((images + 1))
  case $inodes in *" $inode "*) ;; *) strange="$strange $name($inode)" ;; esac
done < <([ -z "$pid" ] || /usr/sbin/lsof -n -P -p "$pid" -F in 2>/dev/null |
  /usr/bin/awk '/^f/ {i=""} /^i/ {i=substr($0, 2)} /^n.*NativeAdrenoMetal[0-9]*\.bundle\/Contents\/MacOS\// {sub(/.*\//, ""); print i, $0}' | /usr/bin/sort -u)
if [ "$images" = 0 ]; then row FAIL windowserver "no image of the driver found in WindowServer (pid ${pid:-none})"
elif [ -n "$strange" ]; then row FAIL windowserver "images that are not the files in the view:$strange"
else row PASS windowserver "its $images images of the driver are the files in the view"; fi

echo "kit    $(sum "${MANIFEST%/*}/SHA256SUMS" | /usr/bin/cut -c 1-16), installed $(/bin/cat "$STATE/last.txt" 2>/dev/null | /usr/bin/head -1)"
echo "start  $(/usr/sbin/sysctl -n kern.boottime 2>/dev/null)"
[ -z "$pid" ] || echo "window $(/bin/ps -o lstart= -p "$pid")"
echo "now    $(/bin/date)"
for copy in "$R$NGPU" "$R$NGPU".*; do
  [ ! -d "$copy" ] || echo "folder $copy, inode $(/usr/bin/stat -f '%i, changed %Sc' "$copy")"
done
[ ! -s "$STATE/driver-restarted" ] || echo "one more restart was needed for kit $(/usr/bin/cut -c 1-16 "$STATE/driver-restarted")"
[ "$FAILED" = 0 ] || exit 1
[ "$WAITING" = 0 ] || exit 3
