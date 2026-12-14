#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host check of plugin 0012 (tooling/metal/turnip-a830/plugin/0012-plugin-open-without-disk-cache.patch), on the build Mac over the
# hostsim, through the plugin's own deviceForPort (cache_fallback_host.mm):
#   tooling/metal/turnip-a830/test-cache-fallback-host.sh BUNDLE SHIM [BASELINE_BUNDLE]
# BUNDLE: the NativeAdrenoMetal.bundle with 0012 (tooling/metal/build-turnip-a830.sh); SHIM: the hostsim's macOS IOKit shim
# (check-turnip-a830-host.py's out/turnip-a830/hostsim/macos/libhostiokit.dylib); BASELINE_BUNDLE: optional, a plugin without 0012
# (the installed 0011 build ee106443) for the known-negative.
#   sandboxed:  sandbox-exec denies every file write in the user cache directory, the user temp directory and /private/var/tmp
#               (all five of the plugin's candidates, as Chrome's gpu.sb does for the GPU helper): the plugin says
#               "no writable cache directory: opening without the m2v disk cache", gets its device, makes the pipeline twice, the
#               dispatch completes, and nothing is written in its first candidate;
#   writable:   no sandbox: the plugin opens in its first candidate (<user cache>com.apple.metal/cache_fallback_host/m2v) without the
#               fallback line, and the runtime writes its entries there (the disk cache of every process that may write: unchanged);
#   baseline:   (with BASELINE_BUNDLE) the same sandbox on the plugin without 0012: "no device: " and no device (the gate 14.7 found).
#   halfmodes:  (A5, iconservicesagent) m2v writable 0755 with m2v/v1 read-only 0555, no profile: a shallow probe (m2v/.probe-<pid>)
#               would be accepted here -- a shell touch proves it -- while the plugin must refuse the candidate at the depth the
#               runtime writes, fall through to the next candidate, and leave the read-only directory as it found it;
#   halfdeny:   the same refusal from a profile (deny file-write* at m2v/v1 only) with nothing pre-made: the plugin makes m2v,
#               is refused at v1, removes the empty m2v it made, and opens on the next candidate.
#   ir3 cache (frontend 0027 / 0163, tooling/metal/turnip-a830/frontend/ShaderCacheEnv.h): the directory Turnip's on-disk shader cache
#               is given, read from the environment after the plugin's open (the helper prints MESA_SHADER_CACHE_DIR and
#               MESA_SHADER_CACHE_DISABLE): sandboxed -> DISABLE=true, no DIR, no ir3 directory made, and nothing under $HOME/.cache (HOME
#               is a fresh directory per run); writable -> DIR=<the m2v directory the device opened on>/ir3, made 0700, and Turnip (built with
#               -Dshader-cache=enabled) makes mesa_shader_cache inside it; halfmodes / halfdeny -> the DIR of the candidate that opened.
#   guard:      the same guard alone, over the real header and no plugin (cache_fallback_host --shader-cache-env ROOT), in the cases a
#               bundle cannot make on demand: a writable root; a root the sandbox denies; a root whose ir3 alone the sandbox denies; a root
#               the file system makes read-only; a read-only ir3 already there; a missing root; the owner's own MESA_SHADER_CACHE_DIR /
#               MESA_SHADER_CACHE_DISABLE left as they were. Each: no $HOME/.cache, and no ir3 made where the answer is DISABLE.
#   --guard-only (instead of BUNDLE SHIM): only the guard cases; no bundle, hostsim or Turnip needed.
# Exit 0 when all hold. Output: OUT (default /tmp/cache-fallback-host-$$).
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
if [ "${1:-}" = --guard-only ]; then GUARD_ONLY=1; BUNDLE=; SHIM=; BASELINE=
else GUARD_ONLY=0; BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}; BASELINE=${3:-}; fi
OUT=${OUT:-/tmp/cache-fallback-host-$$}; mkdir -p "$OUT"
real() { python3 -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$1"; }
OUT=$(real "$OUT")
SB=$OUT/deny-cache.sb
S=$D/tooling/metal/turnip-a830
xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -O1 -std=c++17 -x objective-c++ "$S/cache_fallback_host.mm" -I "$S/frontend" \
  -o "$OUT/cache_fallback_host" -framework Foundation -framework Metal
CACHE=$(real "$(getconf DARWIN_USER_CACHE_DIR)"); TEMP=$(real "$(getconf DARWIN_USER_TEMP_DIR)")
FIRST=$CACHE/com.apple.metal/cache_fallback_host/m2v
printf '(version 1)\n(allow default)\n(deny file-write* (subpath "%s") (subpath "%s") (subpath "/private/var/tmp"))\n' \
  "$CACHE" "$TEMP" > "$SB"
run() {   # run LABEL SANDBOXED(0|1) BUNDLE ARGS...: the plugin's device path over the hostsim, stdout OUT/LABEL.txt, stderr OUT/LABEL.err
  local label=$1 boxed=$2 bundle=$3 status=0; shift 3
  # The environment is set by env(1) inside the sandbox: dyld drops DYLD_INSERT_LIBRARIES at sandbox-exec (a platform binary), and
  # without the shim the host's own AGXAccelerator answers (0xe00002c7).
  # HOME is a fresh empty directory per run: Mesa's own fallback (the cache in $HOME/.cache) would show there.
  mkdir -p "$OUT/home-$label"
  local cmd=(/usr/bin/env -u METAL2VULKAN_SHADER_CACHE_OPTIONAL -u MESA_SHADER_CACHE_DIR -u MESA_SHADER_CACHE_DISABLE
             -u MESA_GLSL_CACHE_DIR -u MESA_GLSL_CACHE_DISABLE -u XDG_CACHE_HOME HOME="$OUT/home-$label"
             DYLD_INSERT_LIBRARIES=$SHIM HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096
             HOSTSIM_VA=16 MESA_LOG= "$OUT/cache_fallback_host" "$bundle/Contents/MacOS/NativeAdrenoMetal" "$@")
  if [ "$boxed" = 1 ]; then cmd=(sandbox-exec -f "$SB" "${cmd[@]}"); fi
  "${cmd[@]}" > "$OUT/$label.txt" 2> "$OUT/$label.err" || status=$?
  echo "$label: rc $status"
  if [ "$status" -ne 0 ]; then fail=1; fi
}
fail=0
want() {   # want FILE TEXT: TEXT is in FILE
  if grep -qF -- "$2" "$1"; then echo "PASS $(basename "$1"): $2"; else echo "FAIL $(basename "$1"): no '$2'"; fail=1; fi
}
wantnot() {
  if grep -qF -- "$2" "$1"; then echo "FAIL $(basename "$1"): has '$2'"; fail=1; else echo "PASS $(basename "$1"): no '$2'"; fi
}
wantre() {   # wantre FILE REGEX: a line of FILE matches the extended regular expression
  if grep -qE -- "$2" "$1"; then echo "PASS $(basename "$1"): /$2/"; else echo "FAIL $(basename "$1"): no /$2/"; fail=1; fi
}
nohome() {   # nohome LABEL: Mesa's $HOME/.cache fallback was not probed by the run LABEL
  if [ -e "$OUT/home-$1/.cache" ]; then echo "FAIL $1: made $OUT/home-$1/.cache"; fail=1
  else echo "PASS $1: nothing under \$HOME/.cache"; fi
}
# The ir3 directory guard alone (cache_fallback_host --shader-cache-env ROOT), over the real header.
#   guard LABEL ROOT [SANDBOX_PROFILE [ENV=VALUE...]]
guard() {
  local label=$1 root=$2 profile=${3:-} status=0; shift 3 || shift $#
  mkdir -p "$OUT/home-guard-$label"
  local cmd=(/usr/bin/env -u MESA_SHADER_CACHE_DIR -u MESA_SHADER_CACHE_DISABLE -u MESA_GLSL_CACHE_DIR -u MESA_GLSL_CACHE_DISABLE
             -u XDG_CACHE_HOME HOME="$OUT/home-guard-$label" "$@" "$OUT/cache_fallback_host" --shader-cache-env "$root")
  if [ -n "$profile" ]; then cmd=(sandbox-exec -f "$profile" "${cmd[@]}"); fi
  "${cmd[@]}" > "$OUT/guard-$label.txt" 2> "$OUT/guard-$label.err" || status=$?
  echo "guard-$label: rc $status"
  if [ "$status" -ne 0 ]; then fail=1; fi
  nohome "guard-$label"
}
G=$OUT/guard; rm -rf "$G"; mkdir -p "$G"
denysb() {   # denysb FILE PATH...: allow everything but writes under each PATH
  local file=$1; shift; { printf '(version 1)\n(allow default)\n'; for path in "$@"; do printf '(deny file-write* (subpath "%s"))\n' "$path"; done; } > "$file"
}
# writable: ir3 made 0700 in the root and named by MESA_SHADER_CACHE_DIR; the cache stays on.
mkdir -p "$G/writable"; guard writable "$G/writable"
want "$OUT/guard-writable.txt" "ENV MESA_SHADER_CACHE_DIR=$G/writable/ir3"
want "$OUT/guard-writable.txt" 'ENV MESA_SHADER_CACHE_DISABLE=(unset)'
if [ "$(stat -f %Lp "$G/writable/ir3" 2>/dev/null)" = 700 ]; then echo "PASS guard-writable: ir3 made 0700"; else echo "FAIL guard-writable: no 0700 ir3"; fail=1; fi
# a second open finds the directory it made and keeps it
guard writable-again "$G/writable"
want "$OUT/guard-writable-again.txt" "ENV MESA_SHADER_CACHE_DIR=$G/writable/ir3"
# the sandbox denies the root: asked first (no violation, no create), the cache off, Mesa told not to look elsewhere
mkdir -p "$G/boxed"; denysb "$OUT/deny-guard-boxed.sb" "$G/boxed"; guard boxed "$G/boxed" "$OUT/deny-guard-boxed.sb"
want "$OUT/guard-boxed.txt" 'ENV MESA_SHADER_CACHE_DISABLE=true'
want "$OUT/guard-boxed.txt" 'ENV MESA_SHADER_CACHE_DIR=(unset)'
want "$OUT/guard-boxed.txt" 'the sandbox denies creating files in the cache root'
if [ -e "$G/boxed/ir3" ]; then echo "FAIL guard-boxed: made $G/boxed/ir3"; fail=1; else echo "PASS guard-boxed: no ir3 made"; fi
# the sandbox denies only ir3 (a profile that names it): the make is refused, the cache off, nothing left behind
mkdir -p "$G/boxed-ir3"; denysb "$OUT/deny-guard-boxed-ir3.sb" "$G/boxed-ir3/ir3"; guard boxed-ir3 "$G/boxed-ir3" "$OUT/deny-guard-boxed-ir3.sb"
want "$OUT/guard-boxed-ir3.txt" 'ENV MESA_SHADER_CACHE_DISABLE=true'
want "$OUT/guard-boxed-ir3.txt" 'ENV MESA_SHADER_CACHE_DIR=(unset)'
if [ -e "$G/boxed-ir3/ir3" ]; then echo "FAIL guard-boxed-ir3: made $G/boxed-ir3/ir3"; fail=1; else echo "PASS guard-boxed-ir3: no ir3 made"; fi
# the file system denies the root (no sandbox): the sandbox says yes, the make fails, the cache off
mkdir -p "$G/readonly-root"; chmod 0555 "$G/readonly-root"; guard readonly-root "$G/readonly-root"
want "$OUT/guard-readonly-root.txt" 'ENV MESA_SHADER_CACHE_DISABLE=true'
want "$OUT/guard-readonly-root.txt" 'ENV MESA_SHADER_CACHE_DIR=(unset)'
chmod 0755 "$G/readonly-root"
# an ir3 already there and read-only: the cache off, the directory left as it was
mkdir -p "$G/readonly-ir3/ir3"; chmod 0555 "$G/readonly-ir3/ir3"; guard readonly-ir3 "$G/readonly-ir3"
want "$OUT/guard-readonly-ir3.txt" 'ENV MESA_SHADER_CACHE_DISABLE=true'
want "$OUT/guard-readonly-ir3.txt" 'ENV MESA_SHADER_CACHE_DIR=(unset)'
if [ -d "$G/readonly-ir3/ir3" ] && [ "$(stat -f %Lp "$G/readonly-ir3/ir3")" = 555 ]; then echo "PASS guard-readonly-ir3: left as found"
else echo "FAIL guard-readonly-ir3: changed"; fail=1; fi
chmod 0755 "$G/readonly-ir3/ir3"
# a root that is not there: nothing is made for it
guard missing "$G/no-such-root"
want "$OUT/guard-missing.txt" 'ENV MESA_SHADER_CACHE_DISABLE=true'
want "$OUT/guard-missing.txt" 'ENV MESA_SHADER_CACHE_DIR=(unset)'
if [ -e "$G/no-such-root" ]; then echo "FAIL guard-missing: made the root"; fail=1; else echo "PASS guard-missing: the root not made"; fi
# the owner's own settings stand: neither overridden nor disabled, no ir3 made
mkdir -p "$G/owner-dir"; guard owner-dir "$G/owner-dir" "" MESA_SHADER_CACHE_DIR=/owner/chose/this
want "$OUT/guard-owner-dir.txt" 'ENV MESA_SHADER_CACHE_DIR=/owner/chose/this'
want "$OUT/guard-owner-dir.txt" 'ENV MESA_SHADER_CACHE_DISABLE=(unset)'
mkdir -p "$G/owner-off"; guard owner-off "$G/owner-off" "" MESA_SHADER_CACHE_DISABLE=1
want "$OUT/guard-owner-off.txt" 'ENV MESA_SHADER_CACHE_DISABLE=1'
want "$OUT/guard-owner-off.txt" 'ENV MESA_SHADER_CACHE_DIR=(unset)'
if [ -e "$G/owner-dir/ir3" ] || [ -e "$G/owner-off/ir3" ]; then echo "FAIL guard-owner: made an ir3"; fail=1; else echo "PASS guard-owner: no ir3 made"; fi
if [ "$GUARD_ONLY" = 1 ]; then echo "output: $OUT"; [ $fail = 0 ] && echo "RESULT PASS" || echo "RESULT FAIL"; exit $fail; fi
LINE='NativeAdrenoMetal: cache_fallback_host: no writable cache directory: opening without the m2v disk cache'
rm -rf "$CACHE/com.apple.metal/cache_fallback_host"
run sandboxed 1 "$BUNDLE"
want "$OUT/sandboxed.txt" 'RESULT PASS'
want "$OUT/sandboxed.txt" 'device: Adreno'
want "$OUT/sandboxed.err" "$LINE"
want "$OUT/sandboxed.err" 'NativeAdrenoMetal: cache_fallback_host: device Adreno'
wantnot "$OUT/sandboxed.err" 'without a disk cache refused'
want "$OUT/sandboxed.txt" 'ENV MESA_SHADER_CACHE_DISABLE=true'
want "$OUT/sandboxed.txt" 'ENV MESA_SHADER_CACHE_DIR=(unset)'
nohome sandboxed
if [ -e "$CACHE/com.apple.metal/cache_fallback_host" ]; then echo "FAIL sandboxed: wrote $CACHE/com.apple.metal/cache_fallback_host"; fail=1
else echo "PASS sandboxed: nothing written in the first candidate"; fi
run writable 0 "$BUNDLE"
want "$OUT/writable.txt" 'RESULT PASS'
want "$OUT/writable.err" 'NativeAdrenoMetal: cache_fallback_host: device Adreno'
wantnot "$OUT/writable.err" 'no writable cache directory'
wantre "$OUT/writable.txt" '^ENV MESA_SHADER_CACHE_DIR=.*/com\.apple\.metal/cache_fallback_host/m2v/ir3$'
want "$OUT/writable.txt" 'ENV MESA_SHADER_CACHE_DISABLE=(unset)'
nohome writable
if [ -d "$FIRST/ir3" ] && [ "$(stat -f %Lp "$FIRST/ir3")" = 700 ]; then echo "PASS writable: $FIRST/ir3 made 0700"; else echo "FAIL writable: no 0700 $FIRST/ir3"; fail=1; fi
# Turnip built with -Dshader-cache=enabled: its physical device made Mesa's cache directory in the one it was handed.
if [ -d "$FIRST/ir3/mesa_shader_cache" ]; then echo "PASS writable: Mesa's disk cache made $FIRST/ir3/mesa_shader_cache"
else echo "FAIL writable: no $FIRST/ir3/mesa_shader_cache (Turnip built without the disk cache, or the directory not handed to it)"; fail=1; fi
entries=0
if [ -d "$FIRST/v1" ]; then entries=$(find "$FIRST/v1" -type f | wc -l | tr -d ' '); fi
if [ "${entries:-0}" -gt 0 ]; then echo "PASS writable: $entries entries in $FIRST/v1 (the disk cache)"; else echo "FAIL writable: no entries in $FIRST/v1"; fail=1; fi
if [ -n "$BASELINE" ]; then
  rm -rf "$CACHE/com.apple.metal/cache_fallback_host"
  run baseline 1 "$BASELINE" --expect-no-device
  want "$OUT/baseline.txt" 'no device'
  want "$OUT/baseline.txt" 'RESULT PASS'
  want "$OUT/baseline.err" 'NativeAdrenoMetal: cache_fallback_host: no device: '
  wantnot "$OUT/baseline.err" 'no writable cache directory'
fi
rm -rf "$CACHE/m2v" "$CACHE/com.apple.metal/cache_fallback_host"; mkdir -p "$FIRST/v1"
chmod 0755 "$FIRST"; chmod 0555 "$FIRST/v1"   # $FIRST is the first candidate's m2v: v1 (the runtime's depth) read-only
if (umask 077; touch "$FIRST/.probe-shallow") 2>/dev/null; then
  rm -f "$FIRST/.probe-shallow"
  echo "PASS halfmodes: the shallow m2v/.probe would be accepted here (the old false-accept, A5)"
else echo "FAIL halfmodes: m2v 0755 refused a shallow probe file"; fail=1; fi
run halfmodes 0 "$BUNDLE"
want "$OUT/halfmodes.txt" 'RESULT PASS'
want "$OUT/halfmodes.err" 'NativeAdrenoMetal: cache_fallback_host: device Adreno'
wantre "$OUT/halfmodes.txt" '^ENV MESA_SHADER_CACHE_DIR=.*/m2v/ir3$'
wantnot "$OUT/halfmodes.txt" 'cache_fallback_host/m2v/ir3'   # not the refused candidate's
nohome halfmodes
wantnot "$OUT/halfmodes.err" ' refused: '   # the rejected candidate never reaches the runtime's open (the shallow probe handed it over)
hentries=0
if [ -d "$CACHE/m2v/v1" ]; then hentries=$(find "$CACHE/m2v/v1" -type f | wc -l | tr -d ' '); fi
if [ "${hentries:-0}" -gt 0 ]; then echo "PASS halfmodes: fell through to $CACHE/m2v ($hentries entries)"
else echo "FAIL halfmodes: no entries in $CACHE/m2v/v1 (no fall-through)"; fail=1; fi
if find "$FIRST/v1" -type f 2>/dev/null | grep -q .; then echo "FAIL halfmodes: entries in the read-only v1"; fail=1
else echo "PASS halfmodes: nothing written in the read-only v1"; fi
if [ "$(find "$FIRST" "$CACHE/m2v" -name '.probe-*' 2>/dev/null | wc -l | tr -d ' ')" = 0 ]
then echo "PASS halfmodes: no probe files left behind"
else echo "FAIL halfmodes: probe files left behind"; fail=1; fi
chmod -R u+w "$FIRST" 2>/dev/null; rm -rf "$FIRST" "$CACHE/m2v"
# halfdeny: the refusal from a profile with nothing pre-made -- the plugin's own fresh m2v must be removed after the
# rejected attempt, then the device opens on the next candidate (iconservicesagent's expected shape, one level allowed).
rm -rf "$CACHE/m2v" "$CACHE/com.apple.metal/cache_fallback_host"
printf '(version 1)\n(allow default)\n(deny file-write* (subpath "%s/v1"))\n' "$FIRST" > "$OUT/deny-v1.sb"
SB=$OUT/deny-v1.sb
run halfdeny 1 "$BUNDLE"
SB=$OUT/deny-cache.sb
want "$OUT/halfdeny.txt" 'RESULT PASS'
want "$OUT/halfdeny.err" 'NativeAdrenoMetal: cache_fallback_host: device Adreno'
wantre "$OUT/halfdeny.txt" '^ENV MESA_SHADER_CACHE_DIR=.*/m2v/ir3$'
wantnot "$OUT/halfdeny.txt" 'cache_fallback_host/m2v/ir3'
nohome halfdeny
wantnot "$OUT/halfdeny.err" ' refused: '
if [ -e "$FIRST/m2v" ]; then echo "FAIL halfdeny: the rejected attempt left $FIRST/m2v behind"; fail=1
else echo "PASS halfdeny: the rejected attempt left no stale empty dir"; fi
dentries=0
if [ -d "$CACHE/m2v/v1" ]; then dentries=$(find "$CACHE/m2v/v1" -type f | wc -l | tr -d ' '); fi
if [ "${dentries:-0}" -gt 0 ]; then echo "PASS halfdeny: fell through to $CACHE/m2v ($dentries entries)"
else echo "FAIL halfdeny: no entries in $CACHE/m2v/v1 (no fall-through)"; fail=1; fi
rm -rf "$CACHE/m2v" "$CACHE/com.apple.metal/cache_fallback_host"
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || echo "RESULT FAIL"
exit $fail
