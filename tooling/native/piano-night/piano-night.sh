#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
#
# piano-night: what a night cost, and what it was spent on. Two readings and no process between them, so it costs nothing asleep.
#
#   sudo bash piano-night.sh start [DIR]    in the evening, on battery; then turn the screen off as always
#   sudo bash piano-night.sh read [DIR]     in the morning: the second reading, then the report
#   bash piano-night.sh report [DIR]        the report again, also on another machine from a copied DIR
#
# DIR is /private/var/tmp/piano-night. What it reads: the battery's gauge, the kernel's sleep counters, macOS's own power log
# (pmset -g log) and piano-sleepd's log. It changes no setting. README.md explains the lines.
set -u
export LC_ALL=C PATH="$PATH:/usr/sbin:/usr/bin:/bin"
USAGE="usage: piano-night.sh start|read|report [DIR]"
case ${1:-} in start | read | report) CMD=$1 ;; *) echo "$USAGE" >&2; exit 2 ;; esac
DIR=${2:-/private/var/tmp/piano-night}
SLEEPD_LOG=${PIANO_NIGHT_SLEEPD_LOG:-/var/log/piano-sleepd.log}

die() { echo "piano-night: $*" >&2; exit 1; }
size() { if [ -f "$1" ]; then wc -c < "$1" | tr -d ' '; else echo 0; fi; }

snap() {   # snap NAME: one reading into DIR/NAME
  mkdir -p "$DIR/$1" || die "cannot write $DIR"
  date '+%s %Y-%m-%d %H:%M:%S' > "$DIR/$1/time"
  ioreg -r -c AppleSmartBattery -d 1 > "$DIR/$1/battery"
  for n in kern.bootsessionuuid machdep.piano_sleep machdep.piano_sleep_sched; do
    sysctl -n "$n" > "$DIR/$1/$n" 2> /dev/null || true
  done
  pmset -g custom > "$DIR/$1/custom" 2> /dev/null
  pmset -g assertions > "$DIR/$1/assertions" 2> /dev/null
  grep -Eq '"AppleRawCurrentCapacity" = [0-9]' "$DIR/$1/battery" || die "no battery reading (AppleSmartBattery)"
}

bat() { sed -n "s/^.*\"$2\" = \([A-Za-z0-9-]*\).*$/\1/p" "$DIR/$1/battery" | head -1; }                # bat start CurrentCapacity
ksleep() { sed -n "s/^.*$2.*$/\1/p" "$DIR/$1/machdep.piano_sleep" 2> /dev/null | head -1; }           # ksleep start 'total \([0-9]*\) ms'
battery_custom() { awk '/^[^ ].*:/ {on = /Battery Power/} on' "$DIR/$1/custom"; }
nap() { battery_custom "$1" | awk '$1 == "powernap" {print $2}'; }

report() {
  [ -s "$DIR/start/time" ] && [ -s "$DIR/end/time" ] || die "no start and read in $DIR"
  read -r t0 d0 h0 < "$DIR/start/time"
  read -r t1 d1 h1 < "$DIR/end/time"
  same=1; [ "$(cat "$DIR/start/kern.bootsessionuuid" 2> /dev/null)" = "$(cat "$DIR/end/kern.bootsessionuuid" 2> /dev/null)" ] || same=0
  awk -v t0="$t0" -v t1="$t1" -v from="$d0 $h0" -v to="$d1 $h1" -v same=$same \
    -v m0="$(bat start AppleRawCurrentCapacity)" -v m1="$(bat end AppleRawCurrentCapacity)" -v full="$(bat end AppleRawMaxCapacity)" \
    -v p0="$(bat start CurrentCapacity)" -v p1="$(bat end CurrentCapacity)" -v x0="$(bat start ExternalConnected)" -v x1="$(bat end ExternalConnected)" \
    -v n0="$(ksleep start 'suspends \([0-9]*\)')" -v n1="$(ksleep end 'suspends \([0-9]*\)')" \
    -v a0="$(ksleep start '(aborted \([0-9]*\))')" -v a1="$(ksleep end '(aborted \([0-9]*\))')" \
    -v s0="$(ksleep start 'total \([0-9]*\) ms')" -v s1="$(ksleep end 'total \([0-9]*\) ms')" \
    -v c0="$(ksleep start 'cxsd *[0-9]* entries \([0-9.]*\) s')" -v c1="$(ksleep end 'cxsd *[0-9]* entries \([0-9.]*\) s')" \
    -v d0="$(ksleep start 'ddr *[0-9]* entries \([0-9.]*\) s')" -v d1="$(ksleep end 'ddr *[0-9]* entries \([0-9.]*\) s')" \
    -v w0="$(ksleep start 'wakes: \([^;]*\);')" -v w1="$(ksleep end 'wakes: \([^;]*\);')" -v nap="$(nap end)" 'BEGIN {
      h = (t1 - t0) / 3600
      if (h <= 0) { print "VOID: the clock went backwards"; exit }
      printf "from %s to %s: %.2f h\n", from, to, h
      if (!same) print "!! the tablet was restarted in between: the sleep counters are those since the restart"
      if (x0 == "Yes" || x1 == "Yes") print "!! a charger was in at the start or the end: no battery figure"
      used = m0 - m1
      printf "battery: %s %% -> %s %%, %d -> %d mAh: %d mAh (+-4) = %.2f %% an hour, %.0f mA on average\n", p0, p1, m0, m1, used,
        full ? used / full * 100 / h : 0, used / h
      if (!same) n0 = a0 = s0 = c0 = d0 = 0
      asleep = (s1 - s0) / 1000; n = n1 - n0
      printf "asleep: %.1f %% of the time (%.2f h) in %d sleeps, %d given up\n", asleep / (t1 - t0) * 100, asleep / 3600, n, a1 - a0
      if (asleep > 0) printf "low power while asleep: CX off %.1f %%, memory in self-refresh %.1f %%\n", (c1 - c0) / asleep * 100, (d1 - d0) / asleep * 100
      if (!same) w0 = ""
      k = split(w0, a, " "); for (i = 1; i < k; i += 2) was[a[i]] = a[i + 1]
      k = split(w1, a, " "); line = ""
      for (i = 1; i < k; i += 2) if (a[i + 1] - was[a[i]] > 0) line = line sprintf(" %s %d", a[i], a[i + 1] - was[a[i]])
      print "woken by (kernel):" (line == "" ? " nothing" : line)
      print "Power Nap on battery: " (nap == "" ? "not listed" : nap == 0 ? "off" : "on")
    }'

  # macOS's own log. "Sleep" and the two wakes end with the seconds to the next of them. Between the two readings only.
  awk -v from="$d0 $h0" -v to="$d1 $h1" '
    { at = $1 " " $2 }
    at < from || at > to { next }
    / Using AC/ { ac = 1 }
    $4 == "Sleep" || $4 == "Wake" && $5 != "Requests" || $4 == "DarkWake" {
      secs = ($NF == "secs") ? $(NF - 1) : -1
      pct = $0; sub(/^.*[Cc]harge: */, "", pct); sub(/[^0-9].*$/, "", pct)
      if ($4 == "Sleep") { sleeps++; if (match($0, /due to .[^\047]*\047/)) why[substr($0, RSTART + 8, RLENGTH - 9)]++; next }
      r = $0; sub(/^.*due to */, "", r); sub(/ Using .*$/, "", r)
      wakes++; n[$4 " " r]++; if (secs >= 0) { sum[$4 " " r] += secs; awake += secs } else open = 1
      list[wakes] = sprintf("  %s  %-8s %-44s %s %4s %%", $2, $4, r, secs >= 0 ? sprintf("%5d s", secs) : "  to now", pct)
      next
    }
    /Wake Requests/ {
      if (match($0, /\[\*process=[^ ]* request=[^ ]*/)) { q = substr($0, RSTART + 10, RLENGTH - 10); sub(/request=/, "", q); ask[q]++ }
      next
    }
    $4 == "Assertions" && /Released Prevent(UserIdle)?(SystemSleep|DisplaySleep|SystemSleep)/ {
      if (!match($0, / [0-9][0-9]*:[0-9][0-9]:[0-9][0-9]  *id:/)) next
      split(substr($0, RSTART + 1, 8), t, ":"); held = t[1] * 3600 + t[2] * 60 + t[3]
      who = $0; sub(/^.*PID [0-9]*\(/, "", who); sub(/\).*$/, "", who)
      what = $0; sub(/^.*Released /, "", what); sub(/ .*$/, "", what)
      if (held > most[who " " what]) most[who " " what] = held
    }
    END {
      if (ac) print "!! macOS saw a charger in between"
      printf "wakes (macOS): %d, awake for %d s%s\n", wakes, awake, open ? " before the last one" : ""
      for (i in n) printf "  %3d x %-44s %6d s\n", n[i], i, sum[i] | "sort -rn"; close("sort -rn")
      for (i in ask) printf "  next wake asked for by %s: %d times\n", i, ask[i] | "sort"; close("sort")
      for (i = 1; i <= wakes; i++) if (i <= 60) print list[i]
      if (wakes > 60) printf "  ... and %d more (%s)\n", wakes - 60, "pmset-log"
      print "longest holds against sleep that ended in between (they bind only while awake):"
      for (i in most) printf "  %6d s  %s\n", most[i], i | "sort -rn | head -8"; close("sort -rn | head -8")
    }' "$DIR/pmset-log"

  # piano-sleepd, screen off on battery: each "stays awake" holds until the next line.
  awk '
    { split($2, t, ":"); now = t[1] * 3600 + t[2] * 60 + t[3] }
    held != "" { d = now - since; if (d < 0) d += 86400; sum[held] += d; held = "" }
    { sub(/^[^ ]* [^ ]* piano-sleepd: /, "") }
    /^stays awake: / { held = substr($0, 14); gsub(/ \([0-9]*\)/, "", held); since = now }
    /^has had its ten minutes: / { w = substr($0, 26); gsub(/ \([0-9]*\)/, "", w); if (!(w in done)) { done[w] = 1; tired = tired "  ten minutes used up by " w "\n" } }
    END {
      print "kept awake behind the dark screen (piano-sleepd):"
      for (i in sum) { any = 1; printf "  %6d s  %s\n", sum[i], i | "sort -rn" }; close("sort -rn")
      if (held != "") { any = 1; print "  to now   " held }
      if (!any) print "  nothing"
      printf "%s", tired
    }' "$DIR/sleepd-log"
}

case $CMD in
  start)
    [ "$(id -u)" = 0 ] || die "start it with sudo (it notes where piano-sleepd's log ends)"
    snap start
    size "$SLEEPD_LOG" > "$DIR/start/sleepd-size"
    echo "piano-night: $(bat start CurrentCapacity) %, $(bat start AppleRawCurrentCapacity) mAh, Power Nap on battery: $(nap start)"
    [ "$(bat start ExternalConnected)" = No ] || echo "!! a charger is in: pull it out and start again"
    echo "holds against sleep now:"
    grep -E 'pid [0-9]+\(.*(SystemSleep|DisplaySleep|NoIdleSleep)' "$DIR/start/assertions" | sed -E 's/\[0x[0-9a-f]*\] //' || echo "   none"
    echo "turn the screen off as always; in the morning: sudo bash $0 read${2:+ $2}"
    ;;
  read)
    [ "$(id -u)" = 0 ] || die "read it with sudo"
    [ -s "$DIR/start/time" ] || die "no start in $DIR"
    snap end
    pmset -g log > "$DIR/pmset-log"
    was=$(cat "$DIR/start/sleepd-size")
    [ "$(size "$SLEEPD_LOG")" -ge "$was" ] || was=0          # it begins anew at 512 KiB
    if [ -f "$SLEEPD_LOG" ]; then tail -c "+$((was + 1))" "$SLEEPD_LOG" | tr -d '\000' > "$DIR/sleepd-log"; else : > "$DIR/sleepd-log"; fi
    report
    echo "kept in $DIR"
    ;;
  report) report ;;
esac
