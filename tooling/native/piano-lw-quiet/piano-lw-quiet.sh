#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-lw-quiet (LT-D10): keep the password login without its audio loop.
# TODO(macos-27.3-ga): remove this temporary workaround after upgrading to a newer macOS release (Owner 2026-12-10).
# With nobody logged in, macOS 27.3's audiomxd asks for the console user's audioaccessoryd, takes "No user logged in" for a dead
# server and asks again at once: 72-86 % of a core, and about 45 % more in configd, which answers it. After a login it uses less
# than 1 %. Nothing in PianoAudio takes part in it. So audiomxd runs like any other daemon until it is seen spinning at the login
# window (SPIN per cent of a core in three samples in a row). Only then is it stopped (SIGSTOP), and it continues (SIGCONT) within a
# second of a login. A new audiomxd is judged afresh, and one that does not spin is never touched: the login window keeps its sound
# where Apple has fixed the loop. A value that cannot be read is no evidence, neither of the loop nor of a login.
# Off with boot-arg piano-lw-quiet=0. This has nothing to do with Wallet: that is piano-passd-policy.
pidfile=/private/var/run/piano-lw-quiet.pid
umask 077
SPIN=25
audio_check_in=0
sample_pid='' busy=0

valid_pid() {
  case "$1" in ''|0*|*[!0-9]*) return 1 ;; esac
}

read_pid() {
  [ -f "$pidfile" ] && [ ! -L "$pidfile" ] &&
    IFS= read -r pid < "$pidfile" && valid_pid "$pid"
}

audio_state() {
  # Look up the recorded PID directly. A name mismatch means the old PID
  # has been reused, and a failed ps with a live PID leaves the state unknown.
  if info=$(LC_ALL=C ps -x -o state= -o ucomm= -p "$1" 2>/dev/null); then
    read -r state name <<EOF
$info
EOF
    [ -n "$state" ] && [ -n "$name" ] || return 1
    if [ "$name" = audiomxd ]; then printf '%s\n' "$state"
    else printf 'gone\n'
    fi
  elif ! kill -0 "$1" 2>/dev/null; then
    printf 'gone\n'
  else
    return 1
  fi
}

cpu_time() {
  # audiomxd's CPU time so far in hundredths of a second, from ps's [hours:]minutes:seconds.
  LC_ALL=C ps -x -o time= -o ucomm= -p "$1" 2>/dev/null | awk '
    $2 == "audiomxd" && $1 ~ /^[0-9]+(:[0-9]+)*:[0-9]+([.][0-9]+)?$/ {
      n = split($1, part, ":")
      for (i = 1; i <= n; i++) total = total * 60 + part[i]
      printf "%.0f\n", total * 100
      found = 1
    }
    END { exit !found }'
}

spinning() {
  # One sample per call. True once three in a row show the loop. The clock may be set while this runs.
  if ! now=$(date +%s) || ! cpu=$(cpu_time "$1"); then sample_pid=''; busy=0; return 1; fi
  if [ "$1" != "$sample_pid" ] || [ "$now" -le "$sample_at" ]; then busy=0
  else
    share=$(((cpu - sample_cpu) / (now - sample_at)))
    if [ "$share" -ge "$SPIN" ]; then busy=$((busy + 1)); else busy=0; fi
  fi
  sample_pid=$1 sample_at=$now sample_cpu=$cpu
  [ "$busy" -ge 3 ]
}

save_pid() {
  # Publish the private record atomically before SIGSTOP so a launchd
  # restart can recover even if SIGKILL interrupts the next instruction.
  tmp=$(mktemp "$pidfile.XXXXXXXX") || return 1
  if printf '%s\n' "$1" > "$tmp" && mv -f "$tmp" "$pidfile"; then return 0; fi
  rm -f "$tmp"
  return 1
}

resume() {
  # Sweep on every desktop poll and on exit, even without a record.
  pkill -CONT -x audiomxd 2>/dev/null
  sweep=$?
  if [ -e "$pidfile" ]; then
    read_pid || return 1
    state=$(audio_state "$pid") || return 1
    case "$state" in
      T*)
        # The name sweep can miss a process. Resume the verified PID
        # directly and keep the record until the stopped state is gone.
        kill -CONT "$pid" 2>/dev/null
        state=$(audio_state "$pid") || return 1
        case "$state" in T*) return 1 ;; esac
        ;;
    esac
    rm -f "$pidfile" || return 1
    logger -t piano-lw-quiet "audiomxd $pid continued"
  fi
  [ "$sweep" -le 1 ]
}

hold_audio() {
  # True while audiomxd is stopped by us.
  if [ -e "$pidfile" ]; then
    read_pid || return 1
    state=$(audio_state "$pid") || return 1
    case "$state" in T*) return 0 ;; esac
    rm -f "$pidfile" || return 1
  fi

  pid=$(pgrep -ox audiomxd 2>/dev/null) && valid_pid "$pid" || return 1
  state=$(audio_state "$pid") || return 1
  case "$state" in gone|Z*) return 1 ;; esac
  spinning "$pid" || return 1
  save_pid "$pid" && kill -STOP "$pid" 2>/dev/null || return 1
  sample_pid='' busy=0
  logger -t piano-lw-quiet "audiomxd $pid stopped (no console user, $share% of a core)"
}

trap 'resume || resume || :' EXIT
trap 'exit 0' TERM INT HUP
args=$(sysctl -n kern.piano_bootargs 2>/dev/null || sysctl -n kern.bootargs 2>/dev/null)
case " $args " in *" piano-lw-quiet=0 "*) exit 0;; esac

while :; do
  interval=5
  u=$(stat -f %Su /dev/console 2>/dev/null) || u=''
  case "$u" in
    '') interval=1 ;;
    root|loginwindow)
      # Look for a login every second, at audiomxd every 2 s and, while it is stopped, for a replacement every 5 s.
      interval=1
      if [ "$audio_check_in" -le 0 ]; then
        if hold_audio; then audio_check_in=5; else audio_check_in=2; fi
      fi
      audio_check_in=$((audio_check_in - 1))
      ;;
    *) audio_check_in=0 sample_pid='' busy=0; resume || interval=1 ;; # /dev/console alone detects a subsequent logout.
  esac
  sleep "$interval" & wait "$!"
done
