#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# piano-ux-goals.sh: the tablet's everyday speed against fixed targets, one line per scene (README.md). About 3 minutes, on the tablet,
# as root, a user logged in, the panel lit and unlocked, nobody touching it.
#   piano-ux-goals.sh [--only NAME[,NAME ...]] [--trust] [--after-boot] [--finger] [--keep FOLDER] [--against FILE]
#   scenes: apps drag scroll animations touch menus wake unlock
#   --trust       puts uxact's CDHash in the kernel's run-time trust cache (it stays there until the tablet starts again), so that it may
#                 send scroll, click and key events. Without it, and without an Accessibility grant, those scenes are VOID.
#   --after-boot  the first start of each app is the first since the tablet started: it is graded too
#   --finger      touch: somebody taps the window, instead of the injected finger
#   --keep        the flip traces and marks go to this folder
#   --against     a print-out of an earlier run (or its --keep folder): under each scene stands what it was then
# unlock runs only when it is named: somebody has to unlock the screen.
# It opens and closes its own windows, a folder and five or more apps. An app of the list that is open is asked to quit and opened again
# at the end; with unsaved work it is left alone (VOID). No AppleScript, no stack tools, no names or contents of windows.
# Exit: 0 all OK, 1 a MISS, 2 no MISS but something VOID, 64 usage.
set -u
PATH=${UX_STUBS:+$UX_STUBS:}/usr/bin:/bin:/usr/sbin:/sbin
export LC_ALL=C
HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
ONLY="" TRUST=0 BOOT="" FINGER=0 KEEP="" AGAINST=""
usage() { sed -n '5,17p' "$0" | cut -c3-; exit 64; }
while [ $# -gt 0 ]; do
  case $1 in
    --only) ONLY=${2:-}; [ -n "$ONLY" ] || usage; shift ;;
    --trust) TRUST=1 ;;
    --after-boot) BOOT=boot ;;
    --finger) FINGER=1 ;;
    --keep) KEEP=${2:-}; [ -n "$KEEP" ] || usage; shift ;;
    --against) AGAINST=${2:-}; [ -d "$AGAINST" ] && AGAINST=$AGAINST/results; [ -r "$AGAINST" ] || { echo "--against: cannot read ${2:-nothing}"; exit 64; }; shift ;;
    *) usage ;;
  esac
  shift
done
for s in $(echo "$ONLY" | tr , ' '); do
  case $s in apps|drag|scroll|animations|touch|menus|wake|unlock) ;; *) echo "no scene $s"; usage ;; esac
done
wanted() { if [ -z "$ONLY" ]; then [ "$1" != unlock ]; else case ",$ONLY," in *",$1,"*) ;; *) return 1 ;; esac; fi; }

# The targets, for the panel at 120 Hz (README.md has the source of each).
DRAG="115 80" SCROLL="110 50" ANIMATION="100 50"        # pictures a second at least, a gap in ms below
SMALL="0.6 1.5" BIG="1.0 3.0"                           # seconds: second start, first start after a boot
TOUCH="40 60"                                           # ms: median, 95th percentile
WAKE=500 UNLOCK=500 MENU=100                            # ms

[ "$(id -u)" = 0 ] || { echo "run it as root"; exit 64; }
U=$(stat -f %Su /dev/console); ID=$(id -u "$U" 2>/dev/null) || ID=0
[ "$ID" -ge 500 ] || { echo "nobody is logged in"; exit 64; }
UXT=$HERE/uxtrace
[ -x "$UXT" ] && [ -x "$HERE/uxact-plain" ] || { echo "uxtrace or uxact-plain is missing: build.sh makes them"; exit 64; }

W=$(mktemp -d /private/var/tmp/piano-ux-goals.XXXXXX) || exit 64
chmod 755 "$W"
AWAKE="" REC="" JOB="" FEEL=""
# By process number: only what runs from this run's own folder, and the drag tool.
stop_own() { local own; for own in $(pgrep -f "$1"); do kill -TERM "$own" 2>/dev/null; done; }
finish() {
  trap '' INT TERM HUP PIPE
  # The session's half closes what it opened when it is told to stop.
  stop_own "^$W/uxact"; stop_own "^$DRAGTOOL"
  for _ in 1 2 3 4 5 6 7 8 9 10; do pgrep -f "^$W/uxact" > /dev/null 2>&1 || break; sleep 0.3; done
  local pid
  for pid in $JOB $FEEL $REC $AWAKE; do kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; done    # all gone before their folder is
  # What was open before is opened again, in the background.
  sed -n 's/^R //p' "$W"/*.m 2>/dev/null | sort -u | while IFS= read -r pid; do session open -g "$pid" < /dev/null && echo "opened again: $(basename "$pid" .app)"; done
  if [ -n "$KEEP" ]; then mkdir -p "$KEEP" && cp "$W"/*.p "$W"/*.m "$W"/*.err "$W"/*.cpu? "$W"/results "$KEEP"/ 2>/dev/null; fi
  rm -f "$W"/{list,folder,empty}/{.DS_Store,*} "$W"/{.DS_Store,*} 2>/dev/null; rmdir "$W/list" "$W/folder" "$W/empty" "$W" 2>/dev/null   # its own folder, no recursive delete
}
DRAGTOOL=${UX_DRAG:-/usr/local/bin/piano-window-drag}
trap finish EXIT
trap 'exit 130' INT TERM HUP PIPE

session() { launchctl asuser "$ID" sudo -n -u "$U" "$@"; }
# act SECONDS MARKS ARGUMENTS: the session's half, stopped after so many seconds
act() {
  local secs=$1 marks=$2 n=0; shift 2
  session "$ACT" "$@" >> "$marks" 2>> "$marks.err" & JOB=$!
  while kill -0 "$JOB" 2>/dev/null; do
    sleep 0.2; n=$((n + 1))
    if [ $n -gt $((secs * 5)) ]; then stop_own "^$W/uxact"; echo "V left-open $1 did not end within $secs s and was stopped" >> "$marks"; break; fi
  done
  wait "$JOB" 2>/dev/null; JOB=""
}
cpustate() { sysctl -n machdep.piano_cpufreq_state > "$1" 2>/dev/null || rm -f "$1"; }
record() {
  : > "$W/$1.m"
  cpustate "$W/$1.cpu0"
  # What a finger does to the clocks comes with the posted events: PianoTouch from 2026-12-31 on.
  if [ "$FELT" = 1 ]; then "$UXT" report "$W/$1.m" 2>/dev/null & FEEL=$!; fi
  "$UXT" record "$W/$1.p" 2> "$W/$1.err" & REC=$!
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do [ -e "$W/$1.p.ready" ] || ! kill -0 "$REC" 2>/dev/null && break; sleep 0.1; done
  sleep 0.3
}
recorded() {
  sleep 0.2
  kill -TERM "$REC" 2>/dev/null; wait "$REC" 2>/dev/null; REC=""
  [ -z "$FEEL" ] || { kill -TERM "$FEEL" 2>/dev/null; wait "$FEEL" 2>/dev/null; FEEL=""; }
  cpustate "$W/$1.cpu1"
  [ ! -s "$W/$1.cpu0" ] || "$UXT" cpu "cpu:${1#scroll-}" "$W/$1.cpu0" "$W/$1.cpu1" >> "$W/results.cpu"
}
# A scene's line, and with --against what it was in the earlier run.
show() {
  local name rest
  while read -r name rest; do
    printf '%-18s %s\n' "$name" "$rest" | tee -a "$W/results"
    [ -z "$AGAINST" ] || awk -v n="$name" '$1 == n && $2 ~ /^(OK|MISS|VOID)$/ { sub(/^[^ ]+ +/, ""); sub(/ \| .*/, ""); was = $0 }
      END { printf "  before:          %s\n", (was == "" ? "not in that run" : was) }' "$AGAINST"
  done
}
grade() { local mode=$1 name=$2; shift 2; "$UXT" grade "$mode" "$name" "$@" | show; }

: > "$W/results"
ACT=$W/uxact-plain; cp "$HERE/uxact-plain" "$ACT"; chmod 755 "$ACT"
if [ -s "$HERE/uxact.cdhash" ] && [ -x "$HERE/uxact" ]; then
  HASH=$(tr -dc 0-9a-f < "$HERE/uxact.cdhash")
  if [ $TRUST = 1 ] && ! sysctl -n machdep.piano_dev_trustcache 2>/dev/null | grep -q "$HASH"; then
    sysctl -w "machdep.piano_dev_trustcache_add=$HASH" > /dev/null || echo "the kernel did not take the CDHash"
  fi
  # A new copy: a file that was refused once stays refused.
  cp "$HERE/uxact" "$W/uxact"; chmod 755 "$W/uxact"
  if session "$W/uxact" check 2>/dev/null | grep -q '^check post=1 ax=1'; then ACT=$W/uxact; fi
fi
CHECK=$(session "$ACT" check 2>/dev/null | grep '^check')
[ -n "$CHECK" ] || { echo "the session's half does not run as $ID"; exit 64; }
HZ=$(sysctl -n machdep.piano_dpu_idle_state 2>/dev/null | sed -n 's/.*selected_hz=\([0-9]*\).*/\1/p' | head -1)
[ -n "$HZ" ] || HZ=${CHECK##*hz=}
FELT=0; ! sysctl -w machdep.piano_touch_inject=report > /dev/null 2>&1 || FELT=1
UP=$(( $(date +%s) - $(sysctl -n kern.boottime | sed 's/.*{ sec = \([0-9]*\).*/\1/') ))
echo "$(sysctl -n kern.bootargs | tr ' ' '\n' | grep '^piano-version=') | panel $HZ Hz | up $((UP / 60)) min | load $(sysctl -n vm.loadavg | awk '{print $2}') |$(pmset -g batt | sed -n "s/.*'\(.*\)'.*/ \1/p" | head -1) | $CHECK"
[ $FELT = 1 ] || echo "this PianoTouch does not take \"report\": posted clicks and swipes run without the clocks a finger brings, so slower than by hand"
[ -z "$AGAINST" ] || echo "before: $(grep -m1 '^piano-version=' "$AGAINST" || echo "$AGAINST")"
case $CHECK in *locked=1*) LOCKED=1 ;; *) LOCKED=0 ;; esac
[ $LOCKED = 0 ] || [ "$ONLY" = unlock ] || { echo "the screen is locked: unlock it first"; exit 64; }
if [ -n "$BOOT" ] && [ $UP -gt 1800 ]; then echo "--after-boot: the tablet has been up for $((UP / 60)) min, so the first starts are not graded"; BOOT=""; fi
if [ "$ONLY" != unlock ]; then caffeinate -d -i -u -t 420 & AWAKE=$!; sleep 1; fi

apps() {
  local list="" label class path extra=""
  mkdir -p "$W/folder"; chown "$ID" "$W/folder"
  for path in "/Applications/wpsoffice.app" "/Applications/Microsoft Word.app" "/Applications/Google Chrome.app" "/Applications/WeChat.app"; do
    [ -d "$path" ] && { extra=$path; break; }
  done
  set -- "app:finder=$W/folder" "app:safari=/Applications/Safari.app" "app:settings=/System/Applications/System Settings.app" \
    "app:notes=/System/Applications/Notes.app" "app:calendar=/System/Applications/Calendar.app" "app:photos=/System/Applications/Photos.app" \
    "app:terminal=/System/Applications/Utilities/Terminal.app"
  [ -z "$extra" ] || set -- "$@" "app:third-party=$extra"
  list="finder safari settings notes calendar photos terminal third-party"
  record apps; act 240 "$W/apps.m" apps "$@"; recorded apps
  [ -z "$extra" ] || echo "M 0 note app:third-party this app is $(basename "$extra" .app)" >> "$W/apps.m"
  [ -n "$extra" ] || echo "V app:third-party none of WPS, Word, Chrome and WeChat is installed" >> "$W/apps.m"
  for label in $list; do
    class=$SMALL; case $label in safari|photos|third-party) class=$BIG ;; esac
    # shellcheck disable=SC2086  # two numbers
    grade app "app:$label" $class "$W/apps.p" "$W/apps.m" $BOOT
  done
}

drag() {
  local line steps
  # shellcheck disable=SC2086
  if [ ! -x "$DRAGTOOL" ]; then echo "V drag no $DRAGTOOL" > "$W/drag.m"; : > "$W/drag.p"; grade rate drag $DRAG "$HZ" "$W/drag.p" "$W/drag.m"; return; fi
  record drag
  session "$DRAGTOOL" --seconds 10 --no-label-update > "$W/drag.tool" 2>&1 & JOB=$!
  wait "$JOB"; JOB=""
  # The middle of the ten seconds: the window opening and closing are not the drag.
  "$UXT" mark over drag | awk '{ printf "M %.3f begin drag\nM %.3f end drag\n", $2 - 9000, $2 - 700 }' > "$W/drag.m"
  recorded drag
  steps=$(sed -n 's/.*step_hz=\([0-9.]*\).*/\1/p' "$W/drag.tool" | tail -1)
  [ -n "$steps" ] || echo "V drag the drag tool printed no result" >> "$W/drag.m"
  # shellcheck disable=SC2086
  line=$("$UXT" grade rate drag $DRAG "$HZ" "$W/drag.p" "$W/drag.m")
  echo "$line${steps:+; the window was moved $steps times a second}" | show
}

scroll() {
  mkdir -p "$W/list"
  ( cd "$W/list" && awk 'BEGIN { for (i = 1; i <= 600; i++) { f = sprintf("item %04d.txt", i); printf "" > f; close(f) } }' )
  chown -R "$ID" "$W/list"
  awk 'BEGIN { print "<!doctype html><meta charset=utf-8><title>piano-ux-goals</title><style>body{font:17px -apple-system;margin:40px auto;width:760px}div{border-radius:12px;box-shadow:0 2px 8px #0003;padding:16px;margin:18px 0}</style>"
    for (i = 1; i <= 900; i++) printf "<div style=\"background:hsl(%d 60%% 92%%)\"><h3>Part %d</h3><p>A page of the speed test. Every part has a heading, a line of text and a shadow, so that each picture has something new to draw while it moves.</p></div>\n", i * 37 % 360, i }' > "$W/page.html"
  awk 'BEGIN { for (i = 1; i <= 6000; i++) print i ". A line of the speed test, long enough to look like text that somebody wrote." }' > "$W/text.txt"
  chmod 644 "$W/page.html" "$W/text.txt"
  local name path file speed range
  while IFS='|' read -r name path file speed range; do
    record "scroll-$name"; act 40 "$W/scroll-$name.m" scroll "scroll:$name" "$path" "$file" "$speed" "$range" 4 < /dev/null; recorded "scroll-$name"
    # shellcheck disable=SC2086
    grade rate "scroll:$name" $SCROLL "$HZ" "$W/scroll-$name.p" "$W/scroll-$name.m"
  done <<EOF
safari|/Applications/Safari.app|$W/page.html|30|40000
finder|/System/Library/CoreServices/Finder.app|$W/list|24|7000
settings|/System/Applications/System Settings.app|-|7|400
textedit|/System/Applications/TextEdit.app|$W/text.txt|30|40000
EOF
}

animations() {
  local name
  record animations; act 60 "$W/animations.m" animations 2; recorded animations
  for name in mission-in mission-out minimise restore full-in full-out; do
    # shellcheck disable=SC2086
    grade anim "anim:$name" $ANIMATION "$HZ" "$W/animations.p" "$W/animations.m" 1500
  done
}

touch_() {
  local other=""
  record touch
  if [ $FINGER = 1 ]; then act 30 "$W/touch.m" touch 20 finger
  elif [ "$(sysctl -n machdep.piano_touch_mode 2>/dev/null)" = 1 ]; then echo "V touch the glass is a trackpad now (machdep.piano_touch_mode=1)" >> "$W/touch.m"
  elif sysctl -n machdep.piano_touch_inject > /dev/null 2>&1; then
    act 25 "$W/touch.m" touch 17 & local window=$!
    sleep 2
    "$UXT" touch 30 1600 1068 > "$W/touch-injected.m"
    wait "$window"
    cat "$W/touch-injected.m" >> "$W/touch.m"
  else
    act 20 "$W/pointer.m" pointer 24
  fi
  recorded touch
  if [ -s "$W/pointer.m" ]; then
    # shellcheck disable=SC2086
    other=$("$UXT" grade delay touch $TOUCH "$W/touch.p" "$W/pointer.m" still | grep -E '(OK|MISS)' | sed 's/^touch *[A-Z]* *//; s/ (<= [0-9]*)//g; s/ |.*//')
    echo "V touch no injection in this PianoTouch and no --finger${other:+; a posted click, without the driver: $other}" > "$W/touch.m"
  fi
  # shellcheck disable=SC2086
  grade delay touch $TOUCH "$W/touch.p" "$W/touch.m" still
}

menus() {
  local name
  mkdir -p "$W/empty"; chown "$ID" "$W/empty"
  record menus; act 60 "$W/menus.m" menus 5 "$W/empty"; recorded menus
  for name in bar context monitor; do grade delay "menu:$name" $MENU 0 "$W/menus.p" "$W/menus.m"; done
}

wake() {
  # A display that goes dark locks the session at once with this setting, and the scene cannot unlock it.
  case $(session sysadminctl -screenLock status 2>&1) in
    *immediate*) echo "V wake the screen locks as soon as the display goes dark: it would stay locked" > "$W/wake.m"; : > "$W/wake.p"; grade wake wake $WAKE "$W/wake.p" "$W/wake.m"; return ;;
  esac
  kill "$AWAKE" 2>/dev/null; wait "$AWAKE" 2>/dev/null
  caffeinate -i -s -t 90 & AWAKE=$!
  record wake; "$UXT" wake 3 >> "$W/wake.m" & JOB=$!; wait "$JOB"; JOB=""; recorded wake
  grade wake wake $WAKE "$W/wake.p" "$W/wake.m"
}

unlock() {
  record unlock; echo "unlock the screen now (60 s)"; act 70 "$W/unlock.m" unlock 60; recorded unlock
  grade delay unlock $UNLOCK 0 "$W/unlock.p" "$W/unlock.m" once
}

T0=$(date +%s)
for s in apps drag scroll animations touch menus wake unlock; do
  wanted $s || continue
  case $s in touch) touch_ ;; *) $s ;; esac
done
[ -n "$ONLY" ] || echo "unlock             VOID  run --only unlock and unlock the screen by hand" | show
cat "$W/results.cpu" 2>/dev/null
grep -h '^V left-open' "$W"/*.m 2>/dev/null | sed 's/^V left-open/NOT CLEAN:/'
awk -v s=$(( $(date +%s) - T0 )) '{ n[$2]++ } END { printf "%d OK, %d MISS, %d VOID in %d s\n", n["OK"], n["MISS"], n["VOID"], s; exit n["MISS"] ? 1 : n["VOID"] ? 2 : 0 }' "$W/results"
