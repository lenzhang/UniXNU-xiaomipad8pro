#!/bin/zsh -f
# SPDX-License-Identifier: MIT
# collect.zsh OUT SCENE SECONDS    runs ON the machine that shows the scene; one text file for `perf.py row`.
#
# Reads ps and named sysctls once a second. It writes no setting, stops no process, takes no stack and reaches no other machine.
# As root it also reads the flip trace, which separates pointer-only updates. A source this system does not have is written with its
# failure, never as 0. The flip ring encloses the other reads; it holds 68 s at 120 Hz (DpuFlipRing.h), so it is read every 30 s.
zmodload zsh/datetime zsh/zselect || exit 2
export LC_ALL=C
[[ $# == 3 && $2 =~ '^[a-z0-9-]+$' && $3 == <1-3600> ]] || { print -u2 "usage: collect.zsh OUT SCENE SECONDS"; exit 2 }
[[ -e $1 ]] && { print -u2 "$1 exists"; exit 2 }
exec 3>$1 || exit 2

src() {          # NAME COMMAND...
  local n=$1 t0 t1 b rc; shift
  t0=$EPOCHREALTIME; b=$("$@" 2>&1 | /usr/bin/tr -cd '\11\12\40-\176'; exit $pipestatus[1]); rc=$?; t1=$EPOCHREALTIME
  printf '@@ src %s t=%.6f ms=%d rc=%d bytes=%d\n%s\n' $n $t0 $(( (t1 - t0) * 1000 )) $rc ${#b} "$b" >&3
}
value() { src $1 /usr/sbin/sysctl -n $1 }
flips() { /usr/sbin/sysctl -b machdep.piano_dpu_flip_ring | /usr/bin/base64; return $pipestatus[1] }
ends() {
  src ps /bin/ps -axww -o pid=,ppid=,time=,rss=,comm=
  value machdep.piano_cpufreq_state
}
each_second() {
  value machdep.piano_gpu_state
  value machdep.piano_gpu_busy
  value machdep.piano_gpu_frames
  (( EUID )) || value machdep.native_gop_flip_trace
}

printf '@@ direct-perf 1 scene=%s t=%.6f\n' $2 $EPOCHREALTIME >&3
src ring flips
ends
float begin=$EPOCHREALTIME
integer i left
for (( i = 0; i <= $3; ++i )); do
  left=$(( 100 * (begin + i - EPOCHREALTIME) ))
  (( left > 0 )) && zselect -t $left
  each_second
  (( i % 30 == 29 )) && src ring flips
done
ends
src ring flips
printf '@@ end t=%.6f\n' $EPOCHREALTIME >&3
