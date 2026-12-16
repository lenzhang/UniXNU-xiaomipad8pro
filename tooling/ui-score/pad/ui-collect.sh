#!/bin/sh
# SPDX-License-Identifier: MIT
# ui-collect.sh: the pad-side collector of tooling/ui-score. Pushed to /tmp/ui-score/ by the host driver and run as root
# (sudo; the host feeds the login secret on stdin). Reads only: sysctls, ps, the unified log, the crash report folders.
# The one write is the documented reset of machdep.piano_gpu_cp_timing (any value restarts its 256-submission window).
#
#   ui-collect.sh snap                 counters as "== section" blocks on stdout
#   ui-collect.sh ring                 the flip ring (machdep.piano_dpu_flip_ring) base64 on stdout
#   ui-collect.sh sampler DIR NAMES    every second until DIR/stop exists: clock, display state, CPU time of the named
#                                      processes; every 2 s the cp timing line, then a reset (DIR/samples.txt)
#   ui-collect.sh cpreset              reset the cp timing window
#   ui-collect.sh log START END        kernel/WindowServer lines of interest between two "YYYY-mm-dd HH:MM:SS" wall times
#   ui-collect.sh bootlines            the boot's last DPU recovery / flip-mode / flips lines
#   ui-collect.sh crashes              crash, hang and spin reports (system and every user) with their mtimes
#   ui-collect.sh asuser CMD...        CMD in the console user's GUI session, as that user
PATH=/usr/bin:/bin:/usr/sbin:/sbin
D=/tmp/ui-score
PROBE=$D/uiprobe

consoleuid() { /usr/bin/stat -f %u /dev/console; }

asuser() {
  u=$(consoleuid)
  [ "$u" -gt 0 ] || { echo "asuser: no console user (login window)" >&2; return 9; }
  /bin/launchctl asuser "$u" /usr/bin/sudo -n -u "#$u" -- "$@"
}

opt() { /usr/sbin/sysctl -n "$1" 2>/dev/null || echo "absent"; }

case "$1" in
snap)
  echo "== clock"; $PROBE clock
  echo "== date"; /bin/date '+%Y-%m-%d %H:%M:%S'
  echo "== console"; /usr/bin/stat -f %Su /dev/console
  echo "== idle_state"; opt machdep.piano_dpu_idle_state
  echo "== cp_timing"; opt machdep.piano_gpu_cp_timing
  echo "== gpu_recovery"; opt machdep.piano_gpu_recovery
  echo "== gpu_busy"; opt machdep.piano_gpu_busy
  echo "== gpu_state"; opt machdep.piano_gpu_state
  echo "== dpu_snapshot"; opt machdep.piano_dpu_snapshot
  echo "== flip_trace"; opt machdep.native_gop_flip_trace
  echo "== flip_lossless"; opt machdep.native_gop_flip_lossless
  echo "== frame_info_send"; opt machdep.native_gop_frame_info_send
  echo "== video_vt"; opt machdep.piano_video_vt
  echo "== audio"; /usr/sbin/sysctl -a 2>/dev/null | /usr/bin/grep -E '^machdep\.piano_audio' | /usr/bin/cut -c1-600
  echo "== ps"; /bin/ps -axo pid=,ppid=,time=,etime=,comm= | /usr/bin/grep -E 'WindowServer|loginwindow|Dock$|Finder$|WallpaperAgent|WallpaperAerials|VTDecoderXPC|Safari$|TextEdit$|Preview$|Photos$|Music$|QuickTime|Maps$|Calendar$|Reminders$|Mail$|Terminal$|System Settings$|App Store$|Photo Booth$|FaceTime$|Notes$'
  echo "== end"
  ;;
ring)
  /usr/sbin/sysctl -b machdep.piano_dpu_flip_ring | /usr/bin/base64
  ;;
cpreset)
  /usr/sbin/sysctl -w machdep.piano_gpu_cp_timing=1 >/dev/null 2>&1 && echo reset-ok || echo reset-refused
  ;;
sampler)
  dir=$2; shift 2
  mkdir -p "$dir"; rm -f "$dir/stop"
  out=$dir/samples.txt; : > "$out"
  /usr/sbin/sysctl -w machdep.piano_gpu_cp_timing=1 >/dev/null 2>&1 && echo "cpreset ok" >> "$out" || echo "cpreset refused" >> "$out"
  i=0
  while [ ! -e "$dir/stop" ]; do
    echo "S $($PROBE clock)" >> "$out"
    st=$(/usr/sbin/sysctl -n machdep.piano_dpu_idle_state 2>/dev/null)
    # the composed-frame counter (frames=) rides along: the video tour's per-step presented fps (the flip ring keeps only latches of
    # a NEW surface and undercounts the desktop)
    echo "I $(echo "$st" | /usr/bin/cut -c1-120) $(echo "$st" | /usr/bin/grep -oE '(^| )frames=[0-9]+' | /usr/bin/tr -d ' ')" >> "$out"
    /bin/ps -axo pid=,time=,comm= > "$dir/ps.tmp"
    for n in WindowServer "$@"; do
      /usr/bin/awk -v n="$n" '{c=$0; sub(/^ *[0-9]+ +[^ ]+ +/, "", c); m=c; sub(/.*\//, "", m); if (m == n) {o = n; gsub(/ /, "_", o); print "P " o " " $1 " " $2}}' "$dir/ps.tmp" >> "$out"
    done
    if [ $((i % 2)) -eq 1 ]; then
      echo "C $(/usr/sbin/sysctl -n machdep.piano_gpu_cp_timing 2>/dev/null | /usr/bin/tr '\n' '|')" >> "$out"
      /usr/sbin/sysctl -w machdep.piano_gpu_cp_timing=1 >/dev/null 2>&1
    fi
    i=$((i + 1))
    /bin/sleep 1
  done
  echo "C $(/usr/sbin/sysctl -n machdep.piano_gpu_cp_timing 2>/dev/null | /usr/bin/tr '\n' '|')" >> "$out"
  echo "S $($PROBE clock)" >> "$out"
  echo "END" >> "$out"
  ;;
log)
  /usr/bin/log show --style compact --start "$2" --end "$3" --predicate '(process BEGINSWITH "kernel" AND (eventMessage CONTAINS "NativeGopDisplay: flip mode:" OR eventMessage CONTAINS "PianoDpu: flips:" OR eventMessage CONTAINS "PianoDpu: recovery:" OR eventMessage CONTAINS "NativeGopDisplay: frame info:" OR eventMessage CONTAINS "NativeGopDisplay: flip refused" OR eventMessage CONTAINS "PianoVideoVT row66" OR eventMessage CONTAINS "PianoVideoVT start codec" OR eventMessage CONTAINS "dfrm refused" OR eventMessage CONTAINS "measured load refused" OR eventMessage CONTAINS "cycle refused" OR eventMessage CONTAINS "GPU RECOVER" OR eventMessage CONTAINS "gpu fault" OR eventMessage CONTAINS "PianoDpu: idle:" OR eventMessage CONTAINS "decodes this VT session in software" OR eventMessage CONTAINS "flicker")) OR (process == "WindowServer" AND (eventMessage CONTAINS "exit" OR eventMessage CONTAINS "Server is starting")) OR (process == "spindump") OR (eventMessage CONTAINS "is not responding")' 2>&1 | /usr/bin/grep -v '^Filtering\|^Timestamp' | /usr/bin/cut -c1-700
  ;;
bootlines)
  # the boot's last cumulative DPU recovery / flip-mode lines (the baseline of a run's deltas)
  /usr/bin/log show --style compact --last boot --predicate 'process BEGINSWITH "kernel" AND (eventMessage CONTAINS "PianoDpu: recovery:" OR eventMessage CONTAINS "NativeGopDisplay: flip mode:" OR eventMessage CONTAINS "PianoDpu: flips:")' 2>&1 | /usr/bin/grep -v '^Filtering\|^Timestamp' | /usr/bin/cut -c1-700 | /usr/bin/tail -40
  ;;
crashes)
  for d in /Library/Logs/DiagnosticReports /Users/*/Library/Logs/DiagnosticReports; do
    [ -d "$d" ] || continue
    /usr/bin/find "$d" -maxdepth 2 -type f \( -name '*.ips' -o -name '*.crash' -o -name '*.hang' -o -name '*.spin' -o -name '*.diag' \) \
      -exec /usr/bin/stat -f '%m %N' {} \; 2>/dev/null
  done
  ;;
asuser)
  shift; asuser "$@"
  ;;
*)
  echo "usage: ui-collect.sh snap|ring|sampler DIR NAMES|cpreset|log START END|crashes|asuser CMD" >&2; exit 2
  ;;
esac
