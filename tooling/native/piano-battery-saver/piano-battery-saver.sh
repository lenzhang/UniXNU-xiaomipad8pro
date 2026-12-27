#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-battery-saver: on battery, quiet the background work the user does not see; on external power, put it back
# (owner 2026-11-29). Userland only, stock tools only (notifyutil, pmset, id, cmp, launchctl, mdutil, pgrep,
# taskpolicy, logger); nothing of macOS is replaced or patched. It never touches the CPU/GPU performance mode (PianoPolicy / PianoThermal own that).
#
# The power source is macOS's own (pmset -g batt: 'Battery Power' / 'AC Power'), heard through powerd's notification
# com.apple.system.powersources.source. Battery is applied after DEBOUNCE s of a stable reading and never before MIN_UP s of
# uptime; external power at once. What battery does, each part with its own switch in battery-saver/conf (name=0 turns it off):
#   defer=1      Each process named in battery-saver/defer (one name a line; the file is absent by default: macOS's own
#                scheduler already defers its background tasks on battery, so a name goes there only with a measured saving)
#                gets "taskpolicy -b" (darwin background: CPU and I/O throttled, clients still answered) and "taskpolicy -B" back.
# The desktop picture is not touched any more (2026-12-27): until then battery replaced the user's Aerial by the still picture of
# piano-still-wallpaper. The choice is the user's. What an earlier version replaced is still put back, once:
# battery-saver/wallpaper.UID.plist holds the user's store byte for byte, and the first start, restore or change to external power
# writes it back, unless the user chose another wallpaper meanwhile (then that stays).
# Spotlight is not touched any more (2026-12-09, defaults audit row A18): until then battery ran "mdutil -i off" on
# /System/Volumes/Data and external power "mdutil -i on" again, so an indexing flag the owner set (mdutil, or System Settings'
# Spotlight switch) was rewritten at every change of the power source, and the saver finished piano-spotlight-index's deferred
# initialization. macOS's dasd and Low Power Mode defer indexing on battery by themselves; the flag is macOS's and the owner's.
# What an earlier version of this unit paused is still put back, once: its receipt (battery-saver/spotlight.volumes) names the
# volumes it turned off, and the first start, restore or change of the power source turns exactly those on again and drops the
# receipt. Nothing writes a new one.
# The kill switch is the file battery-saver/off: everything is put back and nothing is applied while it exists. A start of this
# agent (every boot, every launchd restart) first puts back whatever an earlier run left applied, so a reboot or a crash on
# battery leaves nothing applied by accident.
# State: /private/var/db/piano-userland/battery-saver/ (state, log, deferred.pids; an earlier version's wallpaper.UID.plist
# + .home and spotlight.volumes only until they are put back).
# Modes (root): no argument = the agent; --status; --restore (put everything back now); --apply [defer]
# (battery's actions now, whatever the power source and the conf: the measurement's A/B; --restore undoes it);
# --event (one evaluation of the power source, no waiting).
# Installed by the userland pipeline (configs/userland.toml unit piano-battery-saver) as /usr/local/libexec/piano-battery-saver
# with /Library/LaunchDaemons/com.unixnu.piano-battery-saver.plist.
set -u
SRC=com.apple.system.powersources.source
R=${PIANO_USERLAND_ROOT:-}
D=$R/private/var/db/piano-userland/battery-saver
STILL=$R/usr/local/share/piano/wallpaper/Index.plist
WPAGENT=com.apple.wallpaper.agent
VOLUMES='/System/Volumes/Data'
DEBOUNCE=${PIANO_SAVER_DEBOUNCE:-30}
MIN_UP=${PIANO_SAVER_MIN_UP:-120}
notify_pid='' notify_dir=''

say() {
  logger -t piano-battery-saver "$*" 2>/dev/null
  [ -d "$D" ] && printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$D/log" 2>/dev/null
  return 0
}
conf() {   # name -> 0 when battery-saver/conf says name=0, else 1
  [ -f "$D/conf" ] && grep -Eq "^[[:space:]]*$1[[:space:]]*=[[:space:]]*0[[:space:]]*$" "$D/conf" && return 1
  return 0
}
source_now() {   # battery | ac | unknown
  first=$(pmset -g batt 2>/dev/null | head -n 1)
  case "$first" in
    *"'Battery Power'"*) echo battery ;;
    *"'AC Power'"*) echo ac ;;
    *) echo unknown ;;
  esac
}
uptime_s() {   # seconds since boot; a failed read counts as long enough
  boot=$(sysctl -n kern.boottime 2>/dev/null | sed -n 's/.*{ sec = \([0-9][0-9]*\),.*/\1/p')
  now=$(date +%s)
  [ -n "$boot" ] && [ "$now" -ge "$boot" ] 2>/dev/null && echo $((now - boot)) || echo 999999
}
state() { cat "$D/state" 2>/dev/null || echo ac; }
set_state() { printf '%s\n' "$1" > "$D/state.new" && mv -f "$D/state.new" "$D/state"; }

# ---- wallpaper: only the put-back of what an earlier version replaced ----------------------------------------------------
put_file() {   # source, destination, uid, gid: whole or not at all, the account's own
  t="$2.piano-saver.$$"
  cp "$1" "$t" 2>/dev/null && chmod 644 "$t" && { [ -n "${PIANO_SAVER_NOCHOWN:-}" ] || chown "$3:$4" "$t"; } && mv -f "$t" "$2" && return 0
  rm -f "$t"
  return 1
}
reload_wallpaper() { launchctl kickstart -k "gui/$1/$WPAGENT" > /dev/null 2>&1 || say "wallpaper: uid $1: the wallpaper agent did not restart (it reads the store at its next start)"; }
wallpaper_back() {
  for s in "$D"/wallpaper.*.plist; do
    [ -f "$s" ] || continue
    uid=${s##*/wallpaper.}; uid=${uid%.plist}
    i=$(cat "$D/wallpaper.$uid.home" 2>/dev/null)
    if [ -n "$i" ] && [ -f "$i" ] && cmp -s "$i" "$STILL"; then
      gid=$(id -g "$uid" 2>/dev/null) || gid=20
      if put_file "$s" "$i" "$uid" "$gid"; then
        reload_wallpaper "$uid"
        say "wallpaper: uid $uid: the user's animated desktop is back"
      else
        say "wallpaper: uid $uid: the user's choice could not be put back; it stays in $s"
        continue
      fi
    else
      say "wallpaper: uid $uid: the wallpaper changed while on battery: the user's new choice stays"
    fi
    rm -f "$s" "$D/wallpaper.$uid.home"
  done
}

# ---- Spotlight: only the put-back of what an earlier version paused ----------------------------------------------------------------
spotlight_back() {
  [ -f "$D/spotlight.volumes" ] || return 0
  left=''
  while read -r v; do
    [ "$v" = "$VOLUMES" ] || continue  # discard old / and any unmanaged volume
    if mdutil -i on "$v" > /dev/null 2>&1; then say "spotlight: an earlier version had paused indexing on $v; it is back on (mdutil -i on)"; else
      say "spotlight: $v: mdutil -i on failed; tried again at the next change of the power source"
      left="$left$v
"
    fi
  done < "$D/spotlight.volumes"
  if [ -n "$left" ]; then printf '%s' "$left" > "$D/spotlight.volumes"; else rm -f "$D/spotlight.volumes"; fi
}

# ---- named processes (battery-saver/defer) --------------------------------------------------------------------------------------
defer_apply() {
  [ -f "$D/defer" ] || return 0
  while read -r name _; do
    case "$name" in ''|'#'*) continue ;; esac
    for pid in $(pgrep -x "$name" 2>/dev/null); do
      grep -q "^$pid " "$D/deferred.pids" 2>/dev/null && continue
      if taskpolicy -b -p "$pid" > /dev/null 2>&1; then
        printf '%s %s\n' "$pid" "$name" >> "$D/deferred.pids"
        say "defer: $name (pid $pid) in the background band (taskpolicy -b)"
      fi
    done
  done < "$D/defer"
}
defer_back() {
  [ -f "$D/deferred.pids" ] || return 0
  while read -r pid name; do
    # only a process that is still the one we changed (the same name under that pid)
    [ -n "$pid" ] && pgrep -x "$name" 2>/dev/null | grep -qx "$pid" && taskpolicy -B -p "$pid" > /dev/null 2>&1 &&
      say "defer: $name (pid $pid) back (taskpolicy -B)"
  done < "$D/deferred.pids"
  rm -f "$D/deferred.pids"
}

# ---- the two states ---------------------------------------------------------------------------------------------------------
apply_battery() {
  if conf defer; then defer_apply; fi
  set_state battery
}
# spotlight_back only ever puts back what an earlier version of this unit paused (its receipt); nothing pauses any more.
restore_all() { wallpaper_back; spotlight_back; defer_back; set_state ac; }
applied() { [ -e "$D/spotlight.volumes" ] || [ -e "$D/deferred.pids" ] || ls "$D"/wallpaper.*.plist > /dev/null 2>&1; }

evaluate() {   # $1 = wait: debounce and the first minutes of a boot; nowait: decide on this reading
  if [ -e "$D/off" ]; then
    if applied || [ "$(state)" != ac ]; then restore_all; say "kill switch ($D/off): everything put back, nothing applied"; fi
    return 0
  fi
  src=$(source_now)
  case "$src" in
    ac)
      if applied || [ "$(state)" != ac ]; then restore_all; say "external power: everything put back"; fi ;;
    battery)
      [ "$(state)" = battery ] && { if conf defer; then defer_apply; fi; return 0; }
      if [ "$1" = wait ]; then
        up=$(uptime_s); hold=$DEBOUNCE
        [ "$up" -lt "$MIN_UP" ] && [ $((MIN_UP - up)) -gt "$hold" ] && hold=$((MIN_UP - up))
        sleep "$hold"
        [ -e "$D/off" ] && return 0
        [ "$(source_now)" = battery ] || return 0   # it did not last: the queued notification decides
      fi
      apply_battery
      say "battery: the saver's actions applied (defer $(conf defer && echo 1 || echo 0))" ;;
    *) : ;;   # no reading: keep what is in force
  esac
}

cleanup() {
  [ -n "$notify_pid" ] && kill "$notify_pid" 2>/dev/null
  [ -n "$notify_dir" ] && { rm -f "$notify_dir/events"; rmdir "$notify_dir" 2>/dev/null; }
  return 0
}

mkdir -p "$D" 2>/dev/null || { echo "piano-battery-saver: cannot create $D" >&2; exit 1; }
case "${1:-}" in
  '') ;;
  --status)
    echo "state $(state); power source $(source_now); kill switch $([ -e "$D/off" ] && echo on || echo off)"
    echo "conf: defer $(conf defer && echo 1 || echo 0)"
    for f in spotlight.volumes deferred.pids; do [ -f "$D/$f" ] && { echo "== $f"; cat "$D/$f"; }; done
    for f in "$D"/wallpaper.*.plist; do [ ! -f "$f" ] || echo "saved wallpaper choice: $f"; done
    echo "== log"; tail -n "${2:-20}" "$D/log" 2>/dev/null; exit 0 ;;
  --restore) restore_all; say "restore by hand: everything put back"; exit 0 ;;
  --apply) [ -e "$D/off" ] && { echo "kill switch on: nothing applied" >&2; exit 1; }
    case "${2:-}" in
      '') apply_battery ;;
      defer) defer_apply; set_state battery ;;
      *) echo 'usage: piano-battery-saver --apply [defer]' >&2; exit 2 ;;
    esac
    say "apply by hand: ${2:-all} (whatever the power source; --restore undoes it)"; exit 0 ;;
  --event) evaluate nowait; exit 0 ;;
  *) echo 'usage: piano-battery-saver [--status [N] | --restore | --apply [defer] | --event]' >&2; exit 2 ;;
esac

trap cleanup EXIT
trap 'exit 0' HUP INT TERM
# A start puts back what an earlier run left applied (a reboot or a crash on battery), then decides afresh.
if applied || [ "$(state)" != ac ]; then restore_all; say "start: an earlier run's actions put back"; fi
say "started (pid $$): battery -> named processes deferred; external power -> back ($D/off is the kill switch)"
notify_dir=$(mktemp -d "${TMPDIR:-/tmp}/piano-saver.XXXXXXXX") || exit 1
mkfifo "$notify_dir/events" || exit 1
notifyutil -w "$SRC" < /dev/null > "$notify_dir/events" & notify_pid=$!
exec 3< "$notify_dir/events"
rm -f "$notify_dir/events" && rmdir "$notify_dir" && notify_dir=''
evaluate wait
while read -r _key _rest <&3; do
  evaluate wait
done
say "notifyutil ended: exiting (launchd starts the agent again)"
