#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
# Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved.
#
# Emergency 1-second AuthorizationDB recovery & health check script for Xiaomi Pad 8 Pro (piano).
# Adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release restore_authdb.sh (see NOTICE):
#   - --check: non-destructive verification of live system.login.console, pristine backups,
#     vault state, and plugin presence (returns exit 0 without mutating authorizationdb)
#   - Default / --restore: restores system.login.console and system.login.screensaver from
#     pristine backups (or rewrites PianoUnlock:pin back to loginwindow:login if backups are absent),
#     verifies normalized plist SHA-256 read-back, moves PianoUnlock.bundle aside atomically,
#     and signals SecurityAgent / authorizationhosthelper / loginwindow by exact PID
#
# Usage:
#   bash restore_authdb.sh --check
#   sudo bash restore_authdb.sh [--restore] [--no-restart] [--keep-plugin] [--enable-autologin [USER]]
#   sudo bash restore_authdb.sh --if-enabled --no-restart --keep-plugin   (install.sh: nothing is written on a stock database)

set -euo pipefail

STATE_DIR="${PIANO_UNLOCK_STATE_DIR:-/private/var/db/piano-unlock}"
BACKUP_DIR="$STATE_DIR/backup"
PLUGIN_DIR="${PIANO_UNLOCK_PLUGIN_DIR:-/Library/Security/SecurityAgentPlugins}"
SECURITY_BIN="${PIANO_UNLOCK_SECURITY_BIN:-/usr/bin/security}"
DEFAULTS_BIN="${PIANO_UNLOCK_DEFAULTS_BIN:-/usr/bin/defaults}"
NOTIFYUTIL_BIN="${PIANO_UNLOCK_NOTIFYUTIL_BIN:-/usr/bin/notifyutil}"
SKIP_ROOT_CHECK="${PIANO_UNLOCK_TEST_NONROOT:-0}"

CHECK_ONLY=0
IF_ENABLED=0
NO_RESTART=0
KEEP_PLUGIN=0
ENABLE_AUTOLOGIN=0
AUTOLOGIN_USER=""

while [ "$#" -gt 0 ]; do
  case "$1" in
    --check) CHECK_ONLY=1 ;;
    --restore) CHECK_ONLY=0 ;;
    --if-enabled) IF_ENABLED=1 ;;
    --no-restart) NO_RESTART=1 ;;
    --keep-plugin) KEEP_PLUGIN=1 ;;
    --enable-autologin)
      ENABLE_AUTOLOGIN=1
      if [ "$#" -ge 2 ] && [ "${2#-}" = "$2" ]; then
        AUTOLOGIN_USER="$2"
        shift
      fi
      ;;
    -h|--help)
      sed -n '6,19p' "$0"
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
  shift
done

CONSOLE_BAK="$BACKUP_DIR/system.login.console.plist"
SCREENSAVER_BAK="$BACKUP_DIR/system.login.screensaver.plist"

if [ "$CHECK_ONLY" -eq 1 ]; then
  live_tmp="$(mktemp "${TMPDIR:-/tmp}/piano_authdb_chk.XXXXXX")"
  trap 'rm -f "$live_tmp"' EXIT
  if ! "$SECURITY_BIN" authorizationdb read "system.login.console" > "$live_tmp" 2>/dev/null || [ ! -s "$live_tmp" ]; then
    echo "FAIL: cannot read live system.login.console from authorizationdb" >&2
    exit 1
  fi
  if ! /usr/bin/plutil -lint "$live_tmp" >/dev/null 2>&1; then
    echo "FAIL: live system.login.console is not a valid plist" >&2
    exit 1
  fi
  authdb_mode="unknown"
  if grep -q "<string>PianoUnlock:pin</string>" "$live_tmp"; then
    authdb_mode="piano-unlock"
  elif grep -q "<string>loginwindow:login</string>" "$live_tmp"; then
    authdb_mode="stock"
  else
    echo "FAIL: live system.login.console lacks both loginwindow:login and PianoUnlock:pin" >&2
    exit 1
  fi

  backup_state="synthesizable"
  if [ -d "$BACKUP_DIR" ] && [ -r "$BACKUP_DIR" ]; then
    if [ -f "$CONSOLE_BAK" ]; then
      if ! /usr/bin/plutil -lint "$CONSOLE_BAK" >/dev/null 2>&1 ||
         ! grep -q "<string>loginwindow:login</string>" "$CONSOLE_BAK"; then
        echo "FAIL: pristine backup $CONSOLE_BAK is invalid or lacks loginwindow:login" >&2
        exit 1
      fi
      backup_state="pristine"
    fi
    if [ -f "$SCREENSAVER_BAK" ] && ! /usr/bin/plutil -lint "$SCREENSAVER_BAK" >/dev/null 2>&1; then
      echo "FAIL: pristine backup $SCREENSAVER_BAK is not a valid plist" >&2
      exit 1
    fi
  elif [ -e "$STATE_DIR" ] && [ ! -r "$STATE_DIR" ]; then
    backup_state="protected-0700"
  fi

  vault_state="absent"
  if [ -d "$STATE_DIR" ] && [ -r "$STATE_DIR" ]; then
    if [ -f "$STATE_DIR/vault.json" ]; then
      if [ -r "$STATE_DIR/vault.json" ]; then
        if ! grep -q '"version"' "$STATE_DIR/vault.json"; then
          echo "FAIL: $STATE_DIR/vault.json missing version field" >&2
          exit 1
        fi
        vault_state="present"
      else
        vault_state="present-0600"
      fi
    fi
  elif [ -e "$STATE_DIR" ]; then
    vault_state="protected-0700"
  fi

  plugin_state="absent"
  if [ -d "$PLUGIN_DIR/PianoUnlock.bundle" ]; then
    plugin_state="present"
  fi

  echo "OK: restore_authdb.sh --check passed (authdb=$authdb_mode backup=$backup_state vault=$vault_state plugin=$plugin_state)"
  exit 0
fi

if [ "$SKIP_ROOT_CHECK" != "1" ] && [ "$(id -u)" -ne 0 ]; then
  echo "FAIL: restore_authdb.sh must run as root (use sudo, or pass --check)" >&2
  exit 1
fi

if [ "$IF_ENABLED" -eq 1 ]; then
  live="$("$SECURITY_BIN" authorizationdb read "system.login.console" 2>/dev/null)" || live=
  if [ -z "$live" ]; then
    echo "FAIL: cannot read live system.login.console from authorizationdb" >&2
    exit 1
  fi
  case "$live" in
    *"<string>PianoUnlock:pin</string>"*) ;;
    *) echo "OK: system.login.console does not use PianoUnlock; nothing to restore"; exit 0 ;;
  esac
fi

START_MS="$(perl -MTime::HiRes=time -e 'printf "%.0f\n", time()*1000')"

normalize_plist_sha256() {
  local src="$1"
  if head -c 6 "$src" | grep -q '^bplist'; then
    /usr/bin/plutil -convert xml1 -o - "$src"
  else
    cat "$src"
  fi | perl -MDigest::SHA=sha256_hex -0777 -ne '
    s/\s*<key>(?:created|modified)<\/key>\s*<(?:real|date|string|integer)>[^<]*<\/(?:real|date|string|integer)>//g;
    s/\s+/ /g;
    s/^ //; s/ $//;
    print sha256_hex($_);
  '
}

restore_one() {
  local right="$1"
  local bak="$2"
  local cur_tmp
  cur_tmp="$(mktemp "${TMPDIR:-/tmp}/piano_authdb_cur.XXXXXX")"

  if ! "$SECURITY_BIN" authorizationdb write "$right" < "$bak" >/dev/null 2>&1 ||
     ! "$SECURITY_BIN" authorizationdb read "$right" > "$cur_tmp" 2>/dev/null; then
    rm -f "$cur_tmp"
    echo "FAIL: authorizationdb refused $right" >&2
    return 1
  fi

  local exp_sha got_sha
  exp_sha="$(normalize_plist_sha256 "$bak")"
  got_sha="$(normalize_plist_sha256 "$cur_tmp")"
  rm -f "$cur_tmp"

  if [ "$exp_sha" != "$got_sha" ]; then
    echo "FAIL: restored $right normalized SHA256 mismatch! expected=$exp_sha got=$got_sha" >&2
    return 1
  fi
  echo "OK: restored $right (normalized SHA256=$got_sha)"
}

# A damaged copy, or one that names the plugin itself, must not be written back: the live rule is mended instead.
if [ -f "$CONSOLE_BAK" ] && /usr/bin/plutil -lint "$CONSOLE_BAK" >/dev/null 2>&1 &&
   grep -q "<string>loginwindow:login</string>" "$CONSOLE_BAK" && ! grep -q "<string>PianoUnlock:pin</string>" "$CONSOLE_BAK"; then
  restore_one "system.login.console" "$CONSOLE_BAK"
else
  [ ! -e "$CONSOLE_BAK" ] || echo "WARN: $CONSOLE_BAK is damaged; the live rule is mended instead" >&2
  synth_tmp="$(mktemp "${TMPDIR:-/tmp}/piano_authdb_synth.XXXXXX")"
  "$SECURITY_BIN" authorizationdb read "system.login.console" > "$synth_tmp" 2>/dev/null
  /usr/bin/plutil -convert xml1 "$synth_tmp"
  perl -0pi -e 's/<string>PianoUnlock:pin<\/string>/<string>loginwindow:login<\/string>/g' "$synth_tmp"
  if ! grep -q "<string>loginwindow:login</string>" "$synth_tmp"; then
    rm -f "$synth_tmp"
    echo "FAIL: missing backup $CONSOLE_BAK and live system.login.console cannot be synthesized" >&2
    exit 1
  fi
  restore_one "system.login.console" "$synth_tmp"
  rm -f "$synth_tmp"
fi

if [ -f "$SCREENSAVER_BAK" ]; then
  # Piano never writes this rule: what goes wrong here must not stop the recovery of the login window.
  restore_one "system.login.screensaver" "$SCREENSAVER_BAK" || echo "WARN: system.login.screensaver was left as it is" >&2
fi

if [ -x "$NOTIFYUTIL_BIN" ]; then
  "$NOTIFYUTIL_BIN" -s com.unixnu.piano.unlock.state 0 >/dev/null 2>&1 || true
  "$NOTIFYUTIL_BIN" -p com.unixnu.piano.unlock.state >/dev/null 2>&1 || true
fi

if [ "$KEEP_PLUGIN" -eq 0 ] && [ -e "$PLUGIN_DIR/PianoUnlock.bundle" ]; then
  mkdir -p "$STATE_DIR"
  aside_dst="$STATE_DIR/aside-PianoUnlock.bundle.$(date -u +%Y%m%dT%H%M%SZ).$$"
  mv "$PLUGIN_DIR/PianoUnlock.bundle" "$aside_dst"
  echo "OK: moved PianoUnlock.bundle aside to $aside_dst"
fi

if [ "$ENABLE_AUTOLOGIN" -eq 1 ]; then
  if [ -z "$AUTOLOGIN_USER" ]; then
    AUTOLOGIN_USER="$(id -un 501 2>/dev/null || echo macos)"
  fi
  "$DEFAULTS_BIN" write /Library/Preferences/com.apple.loginwindow autoLoginUser -string "$AUTOLOGIN_USER"
  echo "OK: re-enabled autoLoginUser=$AUTOLOGIN_USER"
fi

signal_exact_proc() {
  local sig="$1"
  local comm="$2"
  local pid
  for pid in $(/usr/bin/pgrep -x "$comm" 2>/dev/null || true); do
    case "$pid" in
      ''|0|1|*[!0-9]*) continue ;;
      *) kill "-$sig" "$pid" 2>/dev/null || true ;;
    esac
  done
}

if [ "$NO_RESTART" -eq 0 ]; then
  signal_exact_proc KILL SecurityAgent
  signal_exact_proc KILL SecurityAgentHelper-arm64
  signal_exact_proc KILL authorizationhosthelper
  signal_exact_proc HUP loginwindow
  echo "OK: signaled SecurityAgent & loginwindow by exact PID"
fi

END_MS="$(perl -MTime::HiRes=time -e 'printf "%.0f\n", time()*1000')"
ELAPSED_MS=$((END_MS - START_MS))
echo "PASS: restore_authdb.sh completed in ${ELAPSED_MS} ms"
