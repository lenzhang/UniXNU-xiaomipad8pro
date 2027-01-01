#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# passd (Wallet, Apple Pay) runs as on any Mac whenever the two things it starts from are there. It creates its payment
# coordinator once the keystore says the user has unlocked this boot and nfcd has answered about the hardware ("none" is an
# answer: a Mac without a Secure Element runs passd too). Without either one it accepts a synchronous payment query and never
# replies, and Safari hangs in it. See docs/userland.md, passd policy.
#   - both there: passd is Apple's. What an earlier run of this unit switched off is given back once, at the next login.
#   - one absent (piano-aks=0, a kernel without AppleKeyStoreState, nfcd switched off): passd is disabled for UID 501 until it is back.
#   - one unreadable: FAIL, and nothing changes.
#
# launchctl enable and disable of gui/501/com.apple.passd stay the owner's. $STATE/applied says that the suppression in force is
# this unit's, $STATE/original what it replaced. passd enabled while `applied` exists, or disabled without the receipts, is
# somebody's choice: it stands and is recorded as policy=owner. launchd's override database is written only when the state differs:
# once to suppress, once to give back. No Apple files or launchd databases are edited, and passd is never restarted from here.
set -u
umask 077
R=${PIANO_USERLAND_ROOT:-}
STATE=$R/private/var/db/piano-userland/passd-policy
DOMAIN=gui/501
TARGET=$DOMAIN/com.apple.passd
AGENT=$DOMAIN/com.unixnu.piano-passd-policy
NFCD=system/com.apple.nfcd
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
TIMEOUT=/usr/bin/timeout
if [ ! -x "$TIMEOUT" ]; then
  if command -v timeout >/dev/null 2>&1; then TIMEOUT=timeout
  elif [ -x /opt/homebrew/bin/timeout ]; then TIMEOUT=/opt/homebrew/bin/timeout
  elif [ -x /usr/local/bin/timeout ]; then TIMEOUT=/opt/homebrew/bin/timeout
  fi
fi
bounded() { LC_ALL=C "$TIMEOUT" --foreground -k 1 5 "$@"; }
read_launchctl() { bounded launchctl "$@"; }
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
    3:"Could not find domain "*|113:"Could not find domain "*|125:"Could not find domain "*|\
    125:"Could not print domain: 125: "*)   # the last one: 27.3.1 from its start until the first login, where nobody has logged in yet
      # The retired agent cannot be loaded outside its domain.
      [ "$1" = "$DOMAIN" ] || [ "$1" = "$AGENT" ] || return 1 ;;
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
    !opened { if (!NF) next; if (!/^[[:space:]]*disabled services[[:space:]]*=[[:space:]]*\{/) exit; opened = 1; next }
    $1 == "\"com.apple.passd\"" || $1 == "com.apple.passd" {
      sub(/[,;]$/, "", $3)
      if (seen++ || $2 != "=>" || $3 !~ /^(true|false|disabled|enabled)$/) bad=1
      value=$3
    }
    NF { last = $0 }
    END {
      if (!opened || last !~ /^[[:space:]]*}[[:space:]]*$/ || bad) exit 1
      if (!seen) value="default"
      if (value == "disabled") value="true"
      if (value == "enabled") value="false"
      print value
    }'
}
# The first thing passd needs that is absent, or nothing.
missing_dependency() {
  local keystore nfcd
  keystore=$(bounded ioreg -r -d 1 -c AppleKeyStore 2>&1) || { echo 'ioreg failed for AppleKeyStore' >&2; return 1; }
  case "$keystore" in
    ''|'+-o '*'!registered'*) echo AppleKeyStore; return 0 ;;
    '+-o '*) ;;
    *) echo 'invalid ioreg reply for AppleKeyStore' >&2; return 1 ;;
  esac
  nfcd=$(present "$NFCD") || return 1
  [ "$nfcd" = true ] || echo "${NFCD#*/}"
}
# launchd's own count of passd's launches this login and its last exit, for the log only: launchd paces the retries.
say_launches() {
  read_launchctl print "$TARGET" 2>/dev/null | awk '
    /^[[:space:]]*runs = [0-9]+$/ && runs == "" { runs=$3 }
    /^[[:space:]]*last exit code = / && code == "" { code=$5; sub(/:$/, "", code); if (code == "(never") code="never" }
    END {
      if (code !~ /^(never|-?[0-9]+)$/) code="unknown"
      print "runs=" (runs == "" ? "unknown" : runs) " last_exit=" code
    }' | while read -r launches; do say "passd launches: $launches"; done
}
# Enable passd and load it, as launchd does at a login of an account that never had an override.
enable_passd() {
  launchctl enable "$TARGET" || fail 'enable failed; receipt kept'
  current=$(override) || fail 'cannot verify restored override'
  [ "$current" = false ] || fail 'restored override is not enabled'
}
load_passd() {
  loaded=$(present "$TARGET") || fail 'cannot read passd state; receipt kept'
  [ "$loaded" = false ] || return 0
  bootstrapped=0
  launchctl bootstrap "$DOMAIN" "$R/System/Library/LaunchAgents/com.apple.passd.plist" || bootstrapped=$?
  # launchd answers 5 also when somebody else loaded the job in between: what counts is whether it is loaded.
  loaded=$(present "$TARGET") || fail 'cannot read passd state; receipt kept'
  [ "$loaded" = true ] || fail "Apple agent bootstrap failed (exit $bootstrapped); receipt kept"
}
read_original() {
  prior=$(cat "$STATE/original")
  case "$prior" in true|false|default) ;; *) fail 'invalid original state; receipt kept' ;; esac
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
    /usr/bin/sudo -u '#501' /bin/sh "$0" --apply
    rc=$?
    [ "$rc" -ne 75 ] || exit 0  # boot may precede gui/501
    exit "$rc"
  fi
fi
if [ ! -d "$STATE" ]; then
  [ "$MODE" != --remove ] || { say 'RESTORED no prior policy'; exit 0; }
  say 'FAIL missing state directory (install the unit first)'; exit 1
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
    read_original
    # Without an active GUI domain there is no documented CLI operation to
    # restore that domain's override. Refuse removal, retaining the entire unit
    # and receipt, so it can be retried after UID 501 logs in.
    [ "$(present "$DOMAIN")" = true ] || fail 'rollback needs gui/501; unit and receipt must be kept until login'
    if [ "$prior" = true ]; then
      launchctl disable "$TARGET" || fail 'restoring original disable failed'
      current=$(override) || fail 'cannot verify original disable'
      [ "$current" = true ] || fail 'original disable not restored'
      bootout_if_loaded "$TARGET" || fail 'original disabled job remains loaded'
    else
      enable_passd
      load_passd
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
  else
    status 'PENDING gui/501 absent; the login task applies it' || exit 1
    [ "$MODE" != --apply ] || exit 75  # EX_TEMPFAIL, no successful login receipt yet
  fi
  exit 0
fi
current=$(override) || fail 'cannot read disabled state'
if [ -f "$STATE/applied" ] && [ "$current" != true ]; then
  # Suppressed by this unit and now enabled. Report the owner's state without changing it.
  loaded=$(present "$TARGET") || fail 'cannot read passd state'
  owner="PASS disabled=false loaded=$loaded uid=501 policy=owner"
  if [ "$MODE" = --check ]; then say "$owner"; else status "$owner"; fi
  exit $?
fi
missing=$(missing_dependency) || fail 'cannot read what passd depends on'
if [ -z "$missing" ]; then
  if [ -f "$STATE/original" ] || [ -f "$STATE/applied" ]; then
    read_original
    if [ "$prior" != true ]; then
      [ "$MODE" != --check ] || fail 'passd is still held although all it needs is there'
      # First, so that a release cut off here is not read as the owner's enable. `original` stays until passd is loaded.
      rm -f "$STATE/applied" || fail 'cannot drop the applied record; state kept'
      [ "$current" != true ] || enable_passd
      load_passd
    fi
    if [ "$MODE" != --check ]; then rm -f "$STATE/applied" "$STATE/original" || fail 'cannot drop the receipts'; fi
  fi
  loaded=$(present "$TARGET") || fail 'cannot read passd state'
  if [ "$current" = true ]; then line="PASS disabled=true loaded=$loaded uid=501 policy=owner"
  else line="PASS disabled=false loaded=$loaded uid=501 policy=stock"; fi
  if [ "$MODE" = --check ]; then say "$line"; else status "$line" || exit 1; fi
  if [ "$loaded" = true ]; then say_launches; fi
  exit 0
fi
say "passd is held: $missing is absent"
pass='PASS disabled=true loaded=false uid=501 policy=passd1'
if [ "$MODE" = --check ]; then
  [ "$current" = true ] || fail 'passd is not disabled'
  loaded=$(present "$TARGET") || fail 'cannot read passd state'
  [ "$loaded" = false ] || fail 'passd remains loaded'
  printf '%s\n' "$pass" | cmp -s - "$STATE/status" || fail 'missing or invalid passd policy status'
  say "$pass"; exit 0
fi
if [ ! -f "$STATE/original" ]; then
  printf '%s\n' "$current" > "$STATE/original.new" && mv -f "$STATE/original.new" "$STATE/original" || fail 'cannot save original state'
fi
if [ "$current" != true ]; then
  launchctl disable "$TARGET" || fail 'disable failed; no bootout attempted'
  current=$(override) || fail 'cannot verify disable; no bootout attempted'
  [ "$current" = true ] || fail 'disable not persisted; no bootout attempted'
fi
bootout_if_loaded "$TARGET" || fail 'passd still loaded after bootout'
# The receipt that the suppression in force is ours. From now on an enabled passd is the owner's doing.
: > "$STATE/applied.new" && mv -f "$STATE/applied.new" "$STATE/applied" || fail 'cannot record the applied policy'
status "$pass"
