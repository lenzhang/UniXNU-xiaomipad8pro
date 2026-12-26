#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Native piano has no AppleKeyStore unlock contract. passd can accept a synchronous
# payment query before its coordinator exists and never reply. Disable that job
# for UID 501, preserving its prior effective override for removal. No Apple files
# or launchd databases are edited. See docs/userland.md, passd policy.
#
# The policy is applied once per install and never re-applied over the owner (defaults
# audit A8, 2026-12-09). Its receipt is $STATE/applied. Once it exists, a passd that is
# enabled again means somebody ran `launchctl enable gui/501/com.apple.passd`: the owner's
# switch. That state stands; --apply only records it ("policy=owner") and --check passes on
# it. Until this change every boot (through the installer's --install) and every login (the
# Aqua agent's --apply, a task of PianoHelper now) ran `launchctl disable` again, so the owner's enable lasted until the next one.
# While the policy is in force launchd's override database is written only when the state
# differs: once to apply, once to restore.
set -u
umask 077
R=${PIANO_USERLAND_ROOT:-}
STATE=$R/private/var/db/piano-userland/passd-policy
DOMAIN=gui/501
TARGET=$DOMAIN/com.apple.passd
AGENT=$DOMAIN/com.unixnu.piano-passd-policy
MODE=${1:---apply}
say() { echo "piano-passd-policy: $*"; logger -t piano-passd-policy "$*" 2>/dev/null || true; }
status() {
  say "$*"
  printf '%s\n' "$*" > "$STATE/status.new" && mv -f "$STATE/status.new" "$STATE/status"
}
fail() {
  if [ "$MODE" = --check ]; then say "FAIL $*"; else status "FAIL $*"; fi
  exit 1
}
# Only a successful query returns a boolean. A timeout, interrupted read or
# unrecognised reply is an error, even when a previous login recorded PASS.
read_launchctl() { LC_ALL=C /usr/bin/timeout --foreground -k 1 5 launchctl "$@"; }
present() {
  local out rc label newline user
  rc=0
  out=$(read_launchctl print "$1" 2>&1) || rc=$?
  if [ "$rc" -eq 0 ]; then
    # Check the envelope only. The fields inside vary by job and OS.
    if printf '%s\n' "$out" | awk -v target="$1" '
      NR == 1 { opened = ($1 == target && $2 == "=" && $3 == "{") }
      END { exit !(opened && /^}[[:space:]]*$/) }'; then
      echo true
      return 0
    fi
    echo "invalid launchctl print reply for $1" >&2
    return 1
  fi
  # A missing target can have a "Bad request." prefix. A second diagnostic
  # or a reply identifying a different login cannot establish absence.
  newline='
'
  out=${out#"Bad request.$newline"}
  case "$out" in
    *"$newline"*) return 1 ;;
    *"domain for user gui: "*)
      user=${out##*domain for user gui: }
      [ "${user%% *}" = "${DOMAIN#gui/}" ] || return 1 ;;
  esac
  label=${1##*/}
  case "$rc:$out" in
    3:|113:|"3:3: No such process") ;;
    3:"Could not find service \"$label\""*|113:"Could not find service \"$label\""*)
      [ "$1" != "$DOMAIN" ] || return 1 ;;
    3:"Could not find domain "*|113:"Could not find domain "*|125:"Could not find domain "*)
      # The retired agent cannot be loaded outside its domain.
      [ "$1" != "$TARGET" ] || return 1 ;;
    *)
      # Keep single-line errno diagnostics, never a partial domain dump.
      case "$out" in "$rc: "*) ;; *) out= ;; esac
      echo "launchctl print $1 failed (exit $rc${out:+, $out})" >&2
      return 1 ;;
  esac
  # A logout can give the same exit code as a missing service. Only the
  # initial domain probe can yield pre-login PENDING.
  if [ "$1" = "$TARGET" ]; then
    [ "$(present "$DOMAIN")" = true ] || return 1
  fi
  echo false
}
bootout_if_loaded() {
  local loaded elapsed
  loaded=$(present "$1") || fail "cannot read $1"
  [ "$loaded" = true ] || return 0
  # A service can exit on its own, or remain registered briefly after bootout.
  launchctl bootout "$1" >/dev/null 2>&1
  elapsed=0
  while :; do
    loaded=$(present "$1") || fail "cannot read $1"
    [ "$loaded" = true ] || return 0
    [ "$elapsed" -lt 10 ] || return 1
    sleep 1
    elapsed=$((elapsed + 1))
  done
}
override() {
  local values
  values=$(read_launchctl print-disabled "$DOMAIN" 2>&1) || return 1
  # Only a complete list without our label establishes the default. Never
  # interpret a malformed value as the owner's decision to re-enable passd.
  printf '%s\n' "$values" | awk '
    NR == 1 { opened = /^disabled services[[:space:]]*=[[:space:]]*\{/; next }
    $1 == "\"com.apple.passd\"" || $1 == "com.apple.passd" {
      sub(/[,;]$/, "", $3)
      if (seen++ || $2 != "=>" || $3 !~ /^(true|false|disabled|enabled)$/) bad=1
      value=$3
    }
    END { if (!opened || !/^}[[:space:]]*$/ || bad) exit 1; print seen ? value : "default" }'
}
case "$MODE" in --install|--apply|--check|--remove) ;; *) say 'FAIL invalid mode'; exit 2 ;; esac
uid=$(id -u)
if [ "$MODE" = --apply ] && [ "$uid" != 501 ]; then
  say "SKIP uid=$uid (policy is only for UID 501)"; exit 0
fi
if [ "$MODE" = --install ]; then
  [ "$uid" = 0 ] || [ "${PIANO_USERLAND_NOCHOWN:-0}" = 1 ] || { say 'FAIL install requires root'; exit 1; }
  [ ! -L "$STATE" ] || { say 'FAIL state directory is a symlink'; exit 1; }
  mkdir -p "$STATE" && chmod 700 "$STATE" || exit 1
  if [ "${PIANO_USERLAND_NOCHOWN:-0}" != 1 ]; then
    chown 501:20 "$STATE" || exit 1
    # State is account-owned: never write predictable paths there as root.
    exec /usr/bin/sudo -u '#501' /bin/sh "$0" --apply
  fi
fi
if [ ! -d "$STATE" ]; then
  [ "$MODE" != --remove ] || { say 'RESTORED no prior policy'; exit 0; }
  say 'FAIL missing state directory (install the unit first)'; exit 1
fi
if [ "$MODE" = --remove ] && [ "$uid" = 0 ] && [ "${PIANO_USERLAND_NOCHOWN:-0}" != 1 ]; then
  exec /usr/bin/sudo -u '#501' /bin/sh "$0" --remove
fi
if [ "$MODE" = --remove ] && [ "$uid" = 0 ] && [ "${PIANO_USERLAND_NOCHOWN:-0}" != 1 ]; then
  exec /usr/bin/sudo -u '#501' /bin/sh "$0" --remove
fi
if [ "$MODE" = --remove ] && [ "$uid" = 0 ] && [ "${PIANO_USERLAND_NOCHOWN:-0}" != 1 ]; then
  exec /usr/bin/sudo -u '#501' /bin/sh "$0" --remove
fi
# Removal stops the agent before taking the lock, so it cannot re-disable passd
# after rollback.
if [ "$MODE" = --remove ]; then
  bootout_if_loaded "$AGENT" || fail 'cannot unload policy agent'
fi
if [ "$MODE" != --check ]; then
  i=0
  until mkdir "$STATE/lock" 2>/dev/null; do
    i=$((i+1)); [ "$i" -lt 25 ] || { say 'FAIL state is locked; retry without deleting its lock'; exit 1; }
    sleep 0.2
  done
  trap 'rmdir "$STATE/lock" 2>/dev/null || true' EXIT
  trap 'exit 1' HUP INT TERM
fi
if [ "$MODE" = --remove ]; then
  if [ -f "$STATE/original" ]; then
    prior=$(cat "$STATE/original")
    case "$prior" in true|false|default) ;; *) fail 'invalid original state; receipt kept' ;; esac
    # Without an active GUI domain there is no documented CLI operation to
    # restore that domain's override. Refuse removal, retaining the entire unit
    # and receipt, so it can be retried after UID 501 logs in.
    [ "$(present "$DOMAIN")" = true ] || fail 'rollback needs gui/501; unit and receipt must be kept until login'
    if [ "$prior" = true ]; then
      launchctl disable "$TARGET" || fail 'restoring original disable failed'
      current=$(override) || fail 'cannot verify original disable'
      [ "$current" = true ] || [ "$current" = disabled ] || fail 'original disable not restored'
      bootout_if_loaded "$TARGET" || fail 'original disabled job remains loaded'
    else
      launchctl enable "$TARGET" || fail 'enable failed; receipt kept'
      current=$(override) || fail 'cannot verify restored override'
      [ "$current" = false ] || [ "$current" = enabled ] || fail 'restored override is not enabled'
      loaded=$(present "$TARGET") || fail 'cannot read passd state; receipt kept'
      if [ "$loaded" = false ]; then
        launchctl bootstrap "$DOMAIN" "$R/System/Library/LaunchAgents/com.apple.passd.plist" || fail 'Apple agent bootstrap failed; receipt kept'
      fi
    fi
    status "RESTORED original=$prior uid=501" || exit 1
    rm -f "$STATE/original" || exit 1
  else status 'RESTORED policy never applied' || exit 1; fi
  rm -f "$STATE/applied" || fail 'cannot drop the applied record; state kept'
  exit 0
fi
gui=$(present "$DOMAIN") || fail 'cannot read gui/501'
if [ "$gui" = false ]; then
  if [ "$MODE" = --check ]; then say 'PENDING gui/501 absent; check again after login'
  else status 'PENDING gui/501 absent; the login task applies it'; fi
  exit $?
fi
current=$(override) || fail 'cannot read disabled state'
if [ -f "$STATE/applied" ] && [ "$current" != true ] && [ "$current" != disabled ]; then
  # Already applied and now enabled. Report the owner's state without changing it.
  loaded=$(present "$TARGET") || fail 'cannot read passd state'
  owner="PASS disabled=false loaded=$loaded uid=501 policy=owner"
  if [ "$MODE" = --check ]; then say "$owner"; else status "$owner"; fi
  exit $?
fi
pass='PASS disabled=true loaded=false uid=501 policy=passd1'
if [ "$MODE" = --check ]; then
  [ "$current" = true ] || [ "$current" = disabled ] || fail 'passd is not disabled'
  loaded=$(present "$TARGET") || fail 'cannot read passd state'
  [ "$loaded" = false ] || fail 'passd remains loaded'
  printf '%s\n' "$pass" | cmp -s - "$STATE/status" || fail 'missing or invalid passd policy status'
  say "$pass"; exit 0
fi
if [ ! -f "$STATE/original" ]; then
  prior=$(override) || fail 'cannot read original disabled state'
  case "$prior" in true|disabled) prior=true ;; false|enabled) prior=false ;; default) ;; *) fail 'unrecognized original state' ;; esac
  printf '%s\n' "$prior" > "$STATE/original.new" && mv -f "$STATE/original.new" "$STATE/original" || fail 'cannot save original state'
fi
if [ "$current" != true ] && [ "$current" != disabled ]; then
  launchctl disable "$TARGET" || fail 'disable failed; no bootout attempted'
  current=$(override) || fail 'cannot verify disable; no bootout attempted'
  [ "$current" = true ] || [ "$current" = disabled ] || fail 'disable not persisted; no bootout attempted'
fi
bootout_if_loaded "$TARGET" || fail 'passd still loaded after bootout'
# The receipt that the policy is in force here. From now on an enabled passd is the owner's doing.
: > "$STATE/applied.new" && mv -f "$STATE/applied.new" "$STATE/applied" || fail 'cannot record the applied policy'
status "$pass"
