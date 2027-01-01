#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# piano-energy.sh: what the whole tablet takes from its battery in fixed scenes, one line per scene (README.md). About 9 minutes, on the
# tablet, as root over Wi-Fi, a user logged in, the screen unlocked, nobody touching it, the charger and every cable to a computer out.
#   piano-energy.sh [--only NAME[,NAME ...]] [--trust] [--hz HZ[,HZ ...]] [--brightness 0..1] [--seconds 60] [--settle 20] [--video FILE]
#                   [--sleep MINUTES] [--against FILE] [--keep FOLDER]
#   scenes: desktop page scroll drag video (each at every rate) dark; only when named: dark-nowifi (ssh hangs for two minutes)
#   --trust       puts uxact's CDHash in the kernel's run-time trust cache (until the tablet starts again): without it scroll is VOID
#   --hz          the panel's rates, 60, 120, 144; default the one that is set
#   --brightness  the same in all lit scenes, default 0.5; the old one, automatic brightness and the rate come back at the end
#   --video       a file on the tablet instead of the clip that build.sh made (1080p, 30 pictures a second, H.264)
#   --sleep       a real sleep of so many minutes at the end, by the gauges' charge; 20 or more, ssh hangs for as long
#   --against     a print-out of an earlier run (or its folder): under each scene stands what it was then
# It refuses only with the charger in (then the battery gives nothing or a part, and every number is void) and below 20 %.
# Exit: 0 every scene measured, 1 something VOID, 2 refused, 64 usage.
set -u
PATH=${ENERGY_BIN:+$ENERGY_BIN:}/usr/bin:/bin:/usr/sbin:/sbin
export LC_ALL=C
HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
ONLY=desktop,page,scroll,drag,video,dark TRUST=0 RATES="" LEVEL=0.5 SECS=60 SETTLE=20 VIDEO=$HERE/clip-1080p30.mp4 SLEEP=0 AGAINST="" KEEP=""
usage() { sed -n '5,17p' "$0" | cut -c3-; exit 64; }
whole() { case $1 in ''|*[!0-9]*) return 1 ;; esac; [ "$1" -ge "$2" ] && [ "$1" -le "$3" ]; }
while [ $# -gt 0 ]; do
  [ "$1" = --trust ] || [ $# -gt 1 ] || usage
  case $1 in
    --trust) TRUST=1; shift; continue ;;
    --only) ONLY=$2 ;;
    --hz) RATES=$(echo "$2" | tr , ' ') ;;
    --brightness) LEVEL=$2; echo "$2" | grep -Eqx '0?\.[0-9]+|[01]|1\.0*' || usage ;;
    --seconds) SECS=$2; whole "$2" 1 3600 || usage ;;
    --settle) SETTLE=$2; whole "$2" 0 600 || usage ;;
    --video) VIDEO=$2; [ -r "$2" ] || { echo "--video: cannot read $2"; exit 64; } ;;
    --sleep) SLEEP=$2; whole "$2" 1 600 || usage ;;
    --against) AGAINST=$2; [ ! -d "$2" ] || AGAINST=$2/results; [ -r "$AGAINST" ] || { echo "--against: cannot read $2"; exit 64; } ;;
    --keep) KEEP=$2 ;;
    *) usage ;;
  esac
  shift 2
done
for s in $(echo "$ONLY" | tr , ' '); do
  case $s in desktop|page|scroll|drag|video|dark|dark-nowifi) ;; *) echo "no scene $s"; usage ;; esac
done
for s in $RATES; do whole "$s" 24 240 || usage; done
wanted() { case ",$ONLY," in *",$1,"*) ;; *) return 1 ;; esac; }

[ "$(id -u)" = 0 ] || { echo "run it as root"; exit 64; }
ET=$HERE/energytrace UXT=$HERE/uxtrace DRAGTOOL=${ENERGY_DRAG:-/usr/local/bin/piano-window-drag}
[ -x "$ET" ] && [ -x "$UXT" ] && [ -x "$HERE/energyact" ] && [ -x "$HERE/uxact-plain" ] || { echo "a program of this folder is missing: build.sh makes them"; exit 64; }
of() { echo "$1" | tr ' ' '\n' | sed -n "s/^$2=//p" | head -1; }
BATTERY=$("$ET" battery) || exit 2
[ "$(of "$BATTERY" external)" = 0 ] || { echo "the charger is plugged in: it feeds the tablet, so what the battery gives is not the tablet's power and the numbers are void. Unplug it (a cable to a computer too)."; exit 2; }
[ "$(of "$BATTERY" soc)" -ge 20 ] || { echo "the battery is at $(of "$BATTERY" soc) %: charge it to 20 % or more first"; exit 2; }
U=$(stat -f %Su /dev/console); ID=$(id -u "$U" 2>/dev/null) || ID=0

W=$(mktemp -d /private/var/tmp/piano-energy.XXXXXX) || exit 64
chmod 755 "$W"
AWAKE="" JOB="" FEEL="" TAKE="" GUARD="" WIFI="" OLD_LEVEL="" OLD_AUTO="" OLD_HZ="" ARMED=0
session() { launchctl asuser "$ID" sudo -n -u "$U" "$@"; }
stop_own() { local own; for own in $(pgrep -f "$1"); do kill -TERM "$own" 2>/dev/null; done; }
gone() { [ -z "$1" ] || { kill "$1"; wait "$1"; } 2>/dev/null; }
# The scene's window, from the session's half, which closes what it opened when it is told to stop. With SECONDS it has so long to end by
# itself first: uxact then quits Safari as Command-Q does; told to stop, it only kills it, and the next start may bring its windows back.
stop_scene() {
  gone "$FEEL"; FEEL=""
  [ -n "$JOB" ] || return 0
  for _ in $(seq 1 $((${1:-0} * 4))); do kill -0 "$JOB" 2>/dev/null || break; sleep 0.25; done
  stop_own "^$W/[a-z]*act"; stop_own "^$DRAGTOOL"
  for _ in $(seq 1 30); do kill -0 "$JOB" 2>/dev/null || break; sleep 0.3; done
  gone "$JOB"; JOB=""
}
lit_back() {
  if [ -n "$OLD_HZ" ]; then session "$W/energyact" rate "$OLD_HZ" 2>/dev/null || echo "NOT CLEAN: the panel's rate was $OLD_HZ Hz and did not come back"; OLD_HZ=""; fi
  if [ -n "$OLD_LEVEL" ]; then session "$W/energyact" brightness "$OLD_LEVEL" 2>/dev/null || echo "NOT CLEAN: the brightness was $OLD_LEVEL and did not come back"; OLD_LEVEL=""; fi
  if [ -n "$OLD_AUTO" ]; then "$ET" auto "$OLD_AUTO" || echo "NOT CLEAN: automatic brightness did not come back"; OLD_AUTO=""; fi
}
wifi_back() {
  [ -n "$WIFI" ] || return 0
  networksetup -setairportpower "$WIFI" on > /dev/null || echo "NOT CLEAN: Wi-Fi did not come back on"
  WIFI=""; gone "$GUARD"; GUARD=""
}
finish() {
  trap '' INT TERM HUP PIPE
  gone "$TAKE"
  stop_scene; wifi_back; lit_back
  [ $ARMED = 0 ] || sysctl -w machdep.piano_sleep_max_next=0 > /dev/null 2>&1
  gone "$AWAKE"
  local app
  sed -n 's/^R //p' "$W"/*.m 2>/dev/null | sort -u | while IFS= read -r app; do session open -g "$app" < /dev/null && echo "opened again: $(basename "$app" .app)"; done
  if [ -n "$KEEP" ]; then mkdir -p "$KEEP" && cp "$W"/*.e "$W"/*.m "$W"/results "$KEEP"/ 2>/dev/null; fi
  # Its own folder, by the names of its files.
  ( cd "${W:?}" && rm -f energyact uxact uxact-plain page.html results share ./*.e ./*.e.ready ./*.m ); rmdir "$W"
}
trap finish EXIT
trap 'exit 130' INT TERM HUP PIPE

: > "$W/results"
say() { echo "$*"; echo "$*" >> "$W/results"; }
# A scene's line, and with --against what it was in the earlier run and whether the change is more than both errors.
show() {
  local line; line=$(cat); say "$line"
  [ -n "$AGAINST" ] || return 0
  echo "$line" | awk -v old="$AGAINST" '
    { name = $1; now = $2; e = substr($4, 3); ok = $3 == "mW" }
    END {
      while ((getline l < old) > 0) if (split(l, w, " ") > 2 && w[1] == name && (w[2] == "VOID" || w[3] == "mW")) { was = w[2]; d = substr(w[4], 3) }
      if (was == "" || was == "VOID") print "  before:        " (was == "" ? "not in that run" : "VOID")
      else if (!ok) printf "  before:        %d mW +-%d\n", was, d
      else { c = now - was; r = sqrt(e * e + d * d)
             printf "  before:        %d mW +-%d: now %+d mW +-%.0f, %s\n", was, d, c, r, (c > r || -c > r) ? (c < 0 ? "less" : "more") : "no difference that this can see" }
    }'
}
void() { printf '%-16s VOID  %s\n' "$1" "$2" | show; }
# gate NAME: may it be measured now?
gate() {
  local b; b=$("$ET" battery) || { void "$1" "the gauges do not answer"; return 1; }
  [ "$(of "$b" external)" = 0 ] || { void "$1" "the charger is plugged in: the numbers are void"; return 1; }
  [ "$(of "$b" soc)" -ge 20 ] || { void "$1" "the battery fell below 20 %"; return 1; }
}
# take NAME LEAST-PICTURES CHECK: settle, the readings, CHECK while the scene still stands, the line. Beside the script, so that TERM ends it at once.
take() {
  if [ "$SETTLE" != 0 ]; then sleep "$SETTLE" & TAKE=$!; wait "$TAKE"; fi
  "$ET" sample "$SECS" "$W/$1.e" & TAKE=$!
  wait "$TAKE"; TAKE=""
  ! $3 "$1" || "$ET" row "$1" "$W/$1.e" "$2" | show
}
panel() { sysctl -n machdep.piano_dpu_idle_state 2>/dev/null | tr ' ' '\n' | sed -n "s/^$1=//p" | head -1; }

install -m 0755 "$HERE/energyact" "$HERE/uxact-plain" "$W"/ || exit 64
ACT=$W/uxact-plain LOCKED="nobody is logged in" CHECK=""
if [ "$ID" -ge 500 ]; then
  CHECK=$(session "$W/energyact" check 2>/dev/null)
  case $CHECK in locked=0*) LOCKED="" ;; locked=1*) LOCKED="the screen is locked" ;; *) LOCKED="the session's half does not run" ;; esac
  if [ -s "$HERE/uxact.cdhash" ] && [ -x "$HERE/uxact" ]; then
    HASH=$(tr -dc 0-9a-f < "$HERE/uxact.cdhash")
    if [ $TRUST = 1 ] && ! sysctl -n machdep.piano_dev_trustcache 2>/dev/null | grep -q "$HASH"; then
      sysctl -w "machdep.piano_dev_trustcache_add=$HASH" > /dev/null || echo "the kernel did not take the CDHash"
    fi
    install -m 0755 "$HERE/uxact" "$W/uxact"       # a new copy: a file that was refused once stays refused
    if session "$W/uxact" check 2>/dev/null | grep -q '^check post=1'; then ACT=$W/uxact; fi
  fi
fi
FELT=0; ! sysctl -w machdep.piano_touch_inject=report > /dev/null 2>&1 || FELT=1
UP=$(( $(date +%s) - $(sysctl -n kern.boottime | sed 's/.*{ sec = \([0-9]*\).*/\1/') ))
MODE=$(pmset -g 2>/dev/null | awk '$1 ~ /^(powermode|lowpowermode|highpowermode)$/ { printf " %s %s", $1, $2 }')
say "$(sysctl -n kern.bootargs | tr ' ' '\n' | grep '^piano-version=') | up $((UP / 60)) min | load $(sysctl -n vm.loadavg | awk '{print $2}') | battery $(of "$BATTERY" soc) %, $(of "$BATTERY" temp) C | brightness $LEVEL |$MODE | ${CHECK:-$LOCKED}"
[ -z "$AGAINST" ] || echo "before: $(grep -m1 '^piano-version=' "$AGAINST" || echo "$AGAINST")"

# scene NAME HZ LEAST-PICTURES PROGRAM ARGUMENTS: the session's half opens it and says "begin"
scene() {
  local name=$1 hz=$2 least=$3 label=$1@$2 marks=$W/$1@$2.m n=0 alive why; shift 3
  gate "$label" || return 0
  : > "$marks"
  session "$@" >> "$marks" 2> /dev/null & JOB=$!
  [ "$name" != drag ] || "$UXT" mark begin drag >> "$marks"
  while alive=1; kill -0 "$JOB" 2>/dev/null || alive=0; ! grep -q '^M [0-9.]* begin' "$marks"; do   # in this order: it may begin and end between
    if grep -q '^V' "$marks" || [ $alive = 0 ] || [ $n -gt 150 ]; then
      why=$(sed -n 's/^V [^ ]* //p' "$marks" | head -1); void "$label" "${why:-it did not begin}"; stop_scene; return 0
    fi
    sleep 0.2; n=$((n + 1))
  done
  # What a finger does to the clocks: with each swipe, and all the time while a window is dragged (a mark that far ahead).
  if [ $FELT = 1 ]; then
    [ "$name" != drag ] || "$UXT" mark begin drag | awk -v s=$((SETTLE + SECS)) '{ printf "M %.3f begin drag\n", $2 + s * 1000 }' >> "$marks"
    case $name in drag|scroll) "$UXT" report "$marks" 2>/dev/null & FEEL=$! ;; esac
  fi
  take "$label" "$least" still_there
  case $name in page|scroll) stop_scene 20 ;; *) stop_scene ;; esac
  ! grep -q '^V left-open' "$marks" || echo "NOT CLEAN: $label: an app or window did not close"
}
# Before a lit scene's line: its window was there to the end, the brightness and the rate are as they were set.
still_there() {
  local now rate
  kill -0 "$JOB" 2>/dev/null || { void "$1" "its window was gone before the end"; return 1; }
  rate=$(panel selected_hz); [ -z "$rate" ] || [ "$rate" = "${1#*@}" ] || { void "$1" "the panel ran at $rate Hz"; return 1; }
  now=$(session "$W/energyact" brightness 2>/dev/null)
  awk -v a="${now:-9}" -v b="$LEVEL" 'BEGIN { exit !(a - b < 0.02 && b - a < 0.02) }' || { void "$1" "the brightness moved from $LEVEL to ${now:-unknown}"; return 1; }
}
none() { local s; for s in $LIT; do void "$s$1" "$2"; done; }

lit() {
  local hz s old long=$((SETTLE + SECS + 60)) own=$((SETTLE + SECS + 6))
  [ -z "$LOCKED" ] || { none "" "$LOCKED"; return; }
  caffeinate -u -t 2 & wait $!
  caffeinate -d -i -w $$ & AWAKE=$!
  if [ "$("$ET" auto)" = 1 ]; then OLD_AUTO=1; "$ET" auto 0 || echo "automatic brightness does not go off"; fi
  OLD_LEVEL=$(session "$W/energyact" brightness 2>/dev/null)
  [ -n "$OLD_LEVEL" ] && session "$W/energyact" brightness "$LEVEL" 2>/dev/null || { none "" "the brightness cannot be set"; return; }
  old=$(session "$W/energyact" rate)
  awk 'BEGIN { print "<!doctype html><meta charset=utf-8><title>piano-energy</title><style>body{font:17px -apple-system;margin:40px auto;width:760px}div{border-radius:12px;box-shadow:0 2px 8px #0003;padding:16px;margin:18px 0}</style>"
    for (i = 1; i <= 900; i++) printf "<div style=\"background:hsl(%d 60%% 92%%)\"><h3>Part %d</h3><p>A page of the energy test. Every part has a heading, a line of text and a shadow, so that each picture has something new to draw while it moves.</p></div>\n", i * 37 % 360, i }' > "$W/page.html"
  chmod 644 "$W/page.html"
  for hz in ${RATES:-$old}; do
    if [ "$hz" != "$(session "$W/energyact" rate)" ]; then
      OLD_HZ=$old
      session "$W/energyact" rate "$hz" 2>/dev/null || { none "@$hz" "the panel does not go to $hz Hz"; continue; }
      sleep 2
    fi
    for s in $LIT; do
      case $s in
        desktop) scene desktop "$hz" 0 "$W/energyact" desktop $long ;;
        page) scene page "$hz" 0 "$ACT" scroll page /Applications/Safari.app "$W/page.html" 0 0 $own ;;
        scroll) scene scroll "$hz" 10 "$ACT" scroll scroll /Applications/Safari.app "$W/page.html" 30 40000 $own ;;
        drag) if [ -x "$DRAGTOOL" ]; then scene drag "$hz" 10 "$DRAGTOOL" --seconds $long --no-label-update; else void "drag@$hz" "no $DRAGTOOL"; fi ;;
        video) if [ -r "$VIDEO" ]; then scene video "$hz" 10 "$W/energyact" video "$VIDEO" $long; else void "video@$hz" "no clip: build.sh makes it"; fi ;;
      esac
    done
  done
}

# The display off, the tablet awake: `caffeinate -i` keeps piano-sleepd, which waits 15 s on battery, from putting it to sleep.
go_dark() {
  caffeinate -i -w $$ & AWAKE=$!
  sleep 1; pmset displaysleepnow > /dev/null
  for _ in $(seq 1 40); do [ "$(panel display)" != off ] || return 0; sleep 0.25; done
  void "$1" "the display did not go off"; return 1
}
still_dark() { [ "$(panel display)" = off ] || { void "$1" "the display came on"; return 1; }; }
light() { caffeinate -u -t 3 & wait $!; gone "$AWAKE"; AWAKE=""; }
dark() {
  gate dark || return 0
  ! go_dark dark || take dark 0 still_dark
  light
}
dark_nowifi() {
  local long=$((SETTLE + SECS + 90)) port
  gate dark-nowifi || return 0
  port=$(networksetup -listallhardwareports | awk '/^Hardware Port: Wi-Fi/ { getline; print $2 }')
  [ -n "$port" ] || { void dark-nowifi "no Wi-Fi interface"; return 0; }
  [ "$(networksetup -getairportpower "$port" | awk '{ print $NF }')" = On ] || { void dark-nowifi "Wi-Fi is off already"; return 0; }
  echo "Wi-Fi goes off now and comes back within $long s; the results go to $KEEP"
  trap '' HUP PIPE                       # an ssh over Wi-Fi may end: the run does not
  # Should this script be killed, Wi-Fi comes back all the same.
  ( nap=""; trap 'kill $nap; exit' TERM; sleep "$long" & nap=$!; wait $nap; networksetup -setairportpower "$port" on ) > /dev/null 2>&1 & GUARD=$!
  WIFI=$port; networksetup -setairportpower "$port" off > /dev/null
  ! go_dark dark-nowifi || take dark-nowifi 0 still_dark
  wifi_back; light
}
# What Wi-Fi takes with the display off: the two lines' difference.
wifi_share() {
  awk '$3 == "mW" && $1 == "dark" { a = $2; x = substr($4, 3); n++ } $3 == "mW" && $1 == "dark-nowifi" { b = $2; y = substr($4, 3); n++ }
    END { if (n == 2) printf "Wi-Fi, associated and idle but for this ssh, adds %d mW +-%.0f with the display off\n", a - b, sqrt(x * x + y * y)
          else print "what Wi-Fi adds with the display off: --only dark,dark-nowifi" }' "$W/results" > "$W/share"
  say "$(cat "$W/share")"
}

# machdep.piano_sleep: "suspends 3 (aborted 0), ... total 1234 ms; ... cxsd 0 entries"
sleep_state() {
  echo "$("$ET" battery) wall=$(date +%s) $(sysctl -n machdep.piano_sleep 2>/dev/null | tr ',;' '\n\n' |
    awk '$1 == "suspends" { s = $2 } $1 == "total" { t = $2 } $1 == "cxsd" { c = $2 } END { printf "suspends=%s asleep_ms=%s cxsd=%s", s, t, c }')"
}
suspends() { of "$(sleep_state)" suspends; }
# The kernel's timer wakes it after 600 s at the latest (machdep.piano_sleep_max_next), so a longer sleep is several.
real_sleep() {
  local left=$((SLEEP * 60)) part from
  gate sleep || return 0
  echo "the tablet sleeps for $SLEEP min now; ssh hangs or ends; the results go to $KEEP"
  trap '' HUP PIPE
  go_dark sleep || { light; return 0; }
  sleep_state > "$W/sleep.e"
  while [ $left -ge 10 ]; do
    part=$((left > 600 ? 600 : left)); from=$(suspends)
    ARMED=1; sysctl -w "machdep.piano_sleep_max_next=$part" > /dev/null 2>&1 || break     # never asleep without the timer
    pmset sleepnow > /dev/null
    for _ in $(seq 1 60); do [ "$(suspends)" = "$from" ] || break; sleep 1; done
    [ "$(suspends)" != "$from" ] || break
    ARMED=0; left=$((left - part))
  done
  sleep 6                                # the driver reads the gauges every 5 s
  sleep_state >> "$W/sleep.e"
  "$ET" slept sleep $((SLEEP * 60)) "$W/sleep.e" | show
  light
}

[ -n "$KEEP" ] || KEEP=/private/var/tmp/piano-energy-$(date +%Y%m%d-%H%M%S)
LIT=""; for s in desktop page scroll drag video; do ! wanted $s || LIT="$LIT $s"; done
if [ -n "$LIT" ]; then lit; lit_back; gone "$AWAKE"; AWAKE=""; fi
! wanted dark || dark
! wanted dark-nowifi || dark_nowifi
if wanted dark || wanted dark-nowifi; then wifi_share; fi
[ "$SLEEP" = 0 ] || real_sleep
echo "readings: $KEEP"
! grep -q '^[^ ]* *VOID ' "$W/results"
