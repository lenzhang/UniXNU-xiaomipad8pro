#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-lw-quiet (LT-D10, owner 2026-11-25 09:28: keep the password login, fix the login-window CPU loop).
# TODO(macos-27.3-ga): remove this temporary workaround after upgrading to a newer macOS release.
# Temporary workaround for macOS 27.3 beta login-window BTAudioRoutingRequest/audioaccessoryd spin (Owner 2026-12-10).
# At the login window (nobody owns /dev/console) Apple's audiomxd spins in a BTAudioRoutingRequest retry loop (UpdateAudioState ->
# "No user logged in" -> "audioaccessoryd died" -> again), ~1.3 cores on piano with configd answering its console-user queries; the
# same loop is seen on a Mac mini's login window (its audiomxd log quarantined for volume). This daemon keeps audiomxd stopped
# (SIGSTOP) while no user is logged in and continues it (SIGCONT) the moment one is; a launchd restart of audiomxd (new pid) is
# handled the same way. Tablet A/B 2026-11-25 09:5x: audiomxd 73 % + configd 45 % -> 0; the login completes, audiomxd resumes,
# sound plays. Off with boot-arg piano-lw-quiet=0.
pidfile=/private/var/run/piano-lw-quiet.pid
umask 077
audio_check_in=0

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
  fi
  [ "$sweep" -le 1 ]
}

hold_audio() {
  if [ -e "$pidfile" ]; then
    read_pid || return 1
    state=$(audio_state "$pid") || return 1
    case "$state" in T*) return 0 ;; esac
    rm -f "$pidfile" || return 1
  fi

  pid=$(pgrep -ox audiomxd 2>/dev/null) && valid_pid "$pid" || return 1
  state=$(audio_state "$pid") || return 1
  case "$state" in gone|Z*) return 1 ;; esac
  save_pid "$pid" && kill -STOP "$pid" 2>/dev/null || return 1
  logger -t piano-lw-quiet "audiomxd $pid stopped (no console user)"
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
      # Keep console checks responsive to login, and probe for a replacement
      # audiomxd less often once the current process is stopped.
      interval=2
      if [ "$audio_check_in" -le 0 ]; then
        if hold_audio; then audio_check_in=5
        else audio_check_in=0
        fi
      fi
      if [ "$audio_check_in" -eq 0 ]; then interval=1
      else
        [ "$interval" -le "$audio_check_in" ] || interval=$audio_check_in
        audio_check_in=$((audio_check_in - interval))
      fi
      ;;
    *) audio_check_in=0; resume || interval=1 ;; # /dev/console alone detects a subsequent logout.
  esac
  sleep "$interval" & wait "$!"
done
