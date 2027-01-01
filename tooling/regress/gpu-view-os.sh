#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2027 Leo Zhang.
# W-581: does every program get the graphics driver from the OS cryptex's folder, and does an app that refuses foreign images stay open?
# About 20 s, needs root; it starts APP (and ends that one again) and reads the rest.
#
#   gpu-view-os.sh pad1|pad2 [APP]   run it on that tablet, through the ssh helper in PIANO_PSSH (default /tmp/pssh.sh)
#   gpu-view-os.sh here [APP]        run it on this tablet (root). APP: an app there, for example the installer of the input method
#
# "ROW PASS|FAIL|INFO name: detail" per check. Exit 1: a check failed. `start` names the pair that runs. Only the new kernel with the new
# files has the new place: with any other pair `place` and `app` FAIL (that is the control, on the old kernel) and `agree` must still PASS.
set -uo pipefail
case ${1:-} in
  pad1|pad2) exec "${PIANO_PSSH:-/tmp/pssh.sh}" "$1" "sudo bash -s here $(printf %q "${2:-}")" < "$0" ;;
  here) ;;
  *) echo "usage: $0 pad1|pad2|here [APP]" >&2; exit 2 ;;
esac

R=${PIANO_USERLAND_ROOT:-}      # a scratch root, for the host test
APP=/System/Volumes/Preboot/Cryptexes/App/System/Library/Frameworks
OS=/System/Volumes/Preboot/Cryptexes/OS/System/Library/Frameworks
EXT=/System/Library/Extensions
FAILED=0
row() { [ "$1" != FAIL ] || FAILED=1; printf 'ROW %s %s: %s\n' "$1" "$2" "$3"; }
real() { local p; p=$(/bin/realpath "$R$1" 2>/dev/null) && echo "${p#"$R"}"; }
file() { /usr/bin/stat -L -f %d:%i "$R$1" 2>/dev/null; }      # the mount and the file

bundle=$(cd "$R$EXT" 2>/dev/null && /usr/bin/find . -maxdepth 1 -name 'NativeAdrenoMetal*.bundle' | /usr/bin/sort | /usr/bin/tail -1)
in=${bundle#./}/Contents/MacOS
if /sbin/mount | /usr/bin/grep -qF " on $OS "; then view=new; else view=old; fi
if [ -L "$R/private/var/ngpu/app-library/FrameworksInOS/${bundle#./}" ]; then files=new; else files=old; fi
row INFO start "$view place shown by the kernel, $files files"

# What dyld calls each image, by the two ways that lead to it: one place.
place='' agree=''
for n in NativeAdrenoMetal libpiano_a830_compiler.dylib libpiano_a830_direct.dylib; do
  a=$(real "$EXT/$in/$n") b=$(real "$APP/$in/$n")
  case $a in "$OS"/*) ;; *) place="$place $n=${a:-nowhere}" ;; esac
  { [ -n "$a" ] && [ "$a" = "$b" ]; } || agree="$agree $n: ${a:-nowhere} and ${b:-nowhere}"
done
if [ -z "$place" ]; then row PASS place "the driver is in $OS"; else row FAIL place "not in the OS cryptex:$place"; fi
# The compiler beside the driver, and the one Metal's service is told of: one file on one mount, or the service ends itself.
main=$(real "$EXT/$in/libpiano_a830_direct.dylib")
beside=$(file "${main%/*}/libpiano_a830_compiler.dylib") told=$(file "$EXT/$in/libpiano_a830_compiler.dylib")
{ [ -n "$told" ] && [ "$told" = "$beside" ]; } || agree="$agree compiler: '$told' and '$beside'"
if [ -z "$agree" ]; then row PASS agree "the kernel and the files name one driver"; else row FAIL agree "$agree"; fi

if [ -n "${2:-}" ]; then
  uid=$(/usr/bin/stat -f %u /dev/console) name=$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$2/Contents/Info.plist")
  before=$(/usr/bin/pgrep -f "$2/Contents/MacOS/$name")
  /bin/launchctl asuser "$uid" /usr/bin/sudo -u "#$uid" /usr/bin/open -n "$2"
  sleep 2; first=$(/usr/bin/pgrep -f "$2/Contents/MacOS/$name" | /usr/bin/grep -vxF -- "$before" | /usr/bin/head -1)
  sleep 8
  if [ -n "$first" ] && kill -0 "$first" 2>/dev/null; then
    row PASS app "$name is open after 10 s"
    kill "$first"
  else row FAIL app "$name was gone within 10 s (pid ${first:-never seen})"; fi
fi

# Every program since the start, WindowServer first: no one may have the driver from another place than the rest.
read -r n m other < <(/usr/sbin/lsof -n -P -Fcn 2>/dev/null | /usr/bin/awk -v os="$OS/" '/^c/ {c = substr($0, 2)}
  /^n.*\/Contents\/MacOS\/NativeAdrenoMetal$/ {if (index($0, os)) n++; else {m++; other = other " " c}}
  END {print n + 0, m + 0, other}')
if [ "$n" = 0 ] || [ "$m" = 0 ]; then row PASS programs "$n from the OS cryptex, $m from the App cryptex"
else row FAIL programs "two places: $n from the OS cryptex, $m from the App cryptex: $other"; fi

since=$(/bin/date -r "$(/usr/sbin/sysctl -n kern.boottime | /usr/bin/sed 's/^{ sec = \([0-9]*\).*/\1/')" '+%F %T')
new=$(/usr/bin/find "$R/Library/Logs/DiagnosticReports" "$R"/Users/*/Library/Logs/DiagnosticReports -name '*.ips' -newermt "$since" 2>/dev/null)
compiler=$(/usr/bin/grep -c /MTLCompilerService <<< "$new") wechat=$(/usr/bin/grep -c /WeChatHelper <<< "$new")
if [ "$compiler" = 0 ]; then row PASS service "no crash report of Metal's compiler service since the start"
else row FAIL service "$compiler crash reports of Metal's compiler service since the start"; fi
row INFO wechat "$wechat WeChatHelper crash reports since the start; $(/usr/bin/pgrep -x WeChatAppEx | /usr/bin/wc -l | /usr/bin/tr -d ' ') WeChatAppEx processes (small programs)"
/sbin/dmesg 2>/dev/null | /usr/bin/grep 'piano-gpu-addon:' | /usr/bin/tail -2
exit "$FAILED"
