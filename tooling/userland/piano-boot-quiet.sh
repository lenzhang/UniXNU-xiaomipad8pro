#!/bin/sh
# shellcheck disable=SC3043 # local is supported by macOS sh and dash.
# SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Copyright (c) 2026 yzddMr6 and contributors (the list, its record, the accounts' override files and the rule for a running job)
# Origin: yzddmr6/onepluspad-2pro-macos image/project-links.sh at 8ba1bacd308cd8c9f370867ffa0f331450a854c4
#
# piano-boot-quiet: keeps launchd's overrides at the list of jobs that do harm on this tablet (tooling/userland/services/
# disabled-jobs) at every boot. An update does not rewrite the Data volume's overrides, which only a new install seeds.
#   - A listed job is disabled and removed, in the system domain or, with gui/, for every account with a home in /Users.
#   - The list as last applied is kept (applied.tsv), so a job a later list or a new driver releases is enabled and loaded again.
#   - A system from before that record gets back, once, what our earlier seeds and policies had off (restored-jobs).
#   - Everything else in launchd's overrides is the user's and is never written.
# It also takes away the empty folder /AppleInternal that our installer made up to 1.3.7: a Mac has none, and some of macOS's programs
# take the folder alone for an Apple test system (W-530).
# Each override found before the first change is in receipt.tsv, which --rollback puts back.
# fairplayd and lskdd: the collection keeps FairPlayIOKit, which both open, and SoftwareAES answers its key selectors. Their
# lines in disabled-jobs name its IOKit class, so they are held only while the kernel publishes no FairPlayIOKit service.
#
# Usage: piano-boot-quiet.sh --boot | --apply | --dry-run | --status | --rollback
#   --boot is --apply, but leaves everything alone while an installer is taking the policy off.
#
# Test seam (host unit tests only):
#   PIANO_USERLAND_ROOT=<dir>  prefix for the state, the lists, the override files, /Users and /System/Library/Launch*
#   PIANO_BOOT_QUIET_NO_ROOT=1 skip root check in host tests
set -u
umask 077

R=${PIANO_USERLAND_ROOT:-}
JOBS=$R/usr/local/libexec/piano-disabled-jobs
RESTORED=$R/usr/local/libexec/piano-restored-jobs
DB=$R/private/var/db/com.apple.xpc.launchd
STATE=$R/private/var/db/piano-userland/boot-quiet
APPLIED=$STATE/applied.tsv
RECEIPT=$STATE/receipt.tsv
POWERNAP_ORIG=$STATE/powernap.orig
LOCK=$STATE/policy.lock
OLD_UID=501   # the one account of the earlier seeds and policies
TAB=$(printf '\t')
NL='
'

say() {
  printf 'piano-boot-quiet: %s\n' "$*"
  logger -t piano-boot-quiet "$*" 2>/dev/null || true
}

usage() {
  echo 'Usage: piano-boot-quiet.sh --boot|--apply|--dry-run|--status|--rollback' >&2
  exit 2
}

[ $# = 1 ] || usage
MODE=$1

require_root() {
  [ "${PIANO_BOOT_QUIET_NO_ROOT:-0}" = 1 ] && return 0
  if [ "$(id -u)" != 0 ]; then
    say "FAIL $MODE requires root (run with sudo)"
    exit 1
  fi
}

acquire_lock() {
  [ ! -L "$STATE" ] || { say "FAIL state directory is a symlink: $STATE"; exit 1; }
  mkdir -p "$STATE" && chmod 700 "$STATE" || { say "FAIL cannot create $STATE"; exit 1; }
  [ ! -L "$LOCK" ] || exit 1
  exec 9>> "$LOCK"
  /usr/bin/lockf -s -t 5 9 || { say "FAIL state is locked ($LOCK)"; exit 1; }
  # Other boot tasks write the same override files (piano-account-agents), each a whole file at a time: one after the other.
  exec 8>> "${STATE%/*}/launchd-overrides.lock" && /usr/bin/lockf -s 8 || { say "FAIL cannot lock launchd's overrides"; exit 1; }
}

write_status() {
  printf '%s\n' "$*" > "$STATE/status.new" && mv -f "$STATE/status.new" "$STATE/status"
}

# FILE CONTENT: replace a record, if it differs.
record() {
  [ -f "$1" ] && [ "$(cat "$1")" = "$2" ] && return 0
  printf '%s' "${2:+$2$NL}" > "$1.new" && mv -f "$1.new" "$1"
}

# ---------------------------------------------------------------------------
# The lists. A target is "DOMAIN<tab>LABEL", with the domain system or gui/<uid>; a set of targets is one a line.
# ---------------------------------------------------------------------------
# FILE...: "JOB CLASS" for each line, without the comments.
list_jobs() { sed -e 's/#.*//' "$@" | awk 'NF { print $1, $2 }'; }

# The accounts: every home in /Users that is not the system's.
uids() {
  local home uid
  for home in "$R"/Users/*; do
    uid=$(stat -f %u "$home" 2>/dev/null) && [ "$uid" -ge 501 ] && echo "$uid"
  done | sort -u
}

# JOB UIDS
targets() {
  local uid
  case $1 in
    gui/*) for uid in $2; do printf 'gui/%s\t%s\n' "$uid" "${1#gui/}"; done ;;
    *) printf 'system\t%s\n' "$1" ;;
  esac
}

# What the list holds on this system now: a job with an IOKit class only while the kernel has no service of that class.
held_targets() {
  local job class accounts
  accounts=$(uids)
  list_jobs "$JOBS" | while read -r job class; do
    [ -z "$class" ] || [ -z "$(ioreg -rc "$class" -d 1 </dev/null)" ] || continue
    targets "$job" "$accounts"
  done
}

# What we had off before this run: the record, or on a system without one what our earlier seeds and policies turned off. There
# every listed and restored label is ours whatever the receipt says of it: it recorded the override our seed had already set. Not
# ours any more is a label the earlier helpers gave back (a settled line of r1- or r2-restore.tsv). Of the other labels the
# receipt names, one it found disabled was so before the policy, and stays.
previous_targets() {
  local job _
  if [ -f "$APPLIED" ]; then cat "$APPLIED"; return; fi
  {
    list_jobs "$JOBS" "$RESTORED" | while read -r job _; do targets "$job" "$OLD_UID"; done
    [ ! -f "$RECEIPT" ] || awk -F '\t' '$3 != "true" { print $1 "\t" $2 }' "$RECEIPT"
  } | awk -F '\t' -v r1="$STATE/r1-restore.tsv" -v r2="$STATE/r2-restore.tsv" '
    function settled(f,  line, a) {
      while ((getline line < f) > 0) { split(line, a, "\t"); if (a[3] != "" && a[3] != "kept") seen[a[1] "\t" a[2]] = 1 }
    }
    BEGIN { settled(r1); settled(r2) }
    !seen[$0]++'
}

# TARGETS DOMAIN LABEL
has() { case "$NL$1$NL" in *"$NL$2$TAB$3$NL"*) return 0 ;; esac; return 1; }

# The targets of PREVIOUS that HELD has no more.
released_targets() {
  printf '%s\n' "$2" | while IFS=$TAB read -r dom label; do
    [ -z "$dom" ] || has "$1" "$dom" "$label" || printf '%s\t%s\n' "$dom" "$label"
  done
}

# ---------------------------------------------------------------------------
# launchd
# ---------------------------------------------------------------------------
domain_present() { launchctl print "$1" >/dev/null 2>&1; }
job_loaded() { launchctl print "$1/$2" >/dev/null 2>&1; }

plist_path() {
  if [ "$1" = system ]; then
    printf '%s/System/Library/LaunchDaemons/%s.plist\n' "$R" "$2"
  else
    printf '%s/System/Library/LaunchAgents/%s.plist\n' "$R" "$2"
  fi
}

# DOMAIN: where launchctl reaches its overrides now. gui/<uid> and user/<uid> share one table. Fails without a session.
live_domain() {
  case $1 in
    gui/*)
      if domain_present "$1"; then echo "$1"
      elif domain_present "user/${1#gui/}"; then echo "user/${1#gui/}"
      else return 1
      fi ;;
    *) echo "$1" ;;
  esac
}

# DOMAIN: its overrides, "LABEL true|false" a line (true: disabled), from launchd or, without a session, from the account's file.
# Fails when launchd does not answer.
overrides() {
  local live values
  if live=$(live_domain "$1"); then
    values=$(launchctl print-disabled "$live" 2>/dev/null) || return 1
  else
    values=$(/usr/libexec/PlistBuddy -c Print "$DB/disabled.${1#gui/}.plist" 2>/dev/null) || return 0
  fi
  printf '%s\n' "$values" | awk '
    $2 == "=>" || $2 == "=" { gsub(/"/, "", $1); print $1, ($3 == "true" || $3 == "disabled") ? "true" : "false" }'
}

# TARGETS: read the overrides of their domains into TABLE, "DOMAIN<tab>LABEL true|false" a line; "DOMAIN<tab>!" for one that does
# not answer.
read_tables() {
  TABLE=$NL$(printf '%s\n' "$1" | awk -F '\t' 'NF && !seen[$1]++ { print $1 }' | while read -r dom; do
    values=$(overrides "$dom") || { printf '%s\t!\n' "$dom"; continue; }
    printf '%s\n' "$values" | awk -v d="$dom" 'NF { print d "\t" $0 }'
  done)$NL
}

# DOMAIN LABEL: the override TABLE has: true (disabled) | false | default. Fails when launchd did not answer.
read_override() {
  case $TABLE in
    *"$NL$1$TAB!$NL"*) return 1 ;;
    *"$NL$1$TAB$2 true$NL"*) echo true ;;
    *"$NL$1$TAB$2 false$NL"*) echo false ;;
    *) echo default ;;
  esac
}

# DOMAIN LABEL true|false. An account's session reads its overrides from disabled.<uid>.plist when launchd creates the session,
# and launchctl can only change those of a session that exists. So the file is written first, and launchd told as well when the
# session is already up.
set_override() {
  local dom="$1" label="$2" value="$3" verb=enable live file
  [ "$value" = false ] || verb=disable
  case $dom in
    gui/*)
      file=$DB/disabled.${dom#gui/}.plist
      (umask 022   # launchd's own files are 0644, and either command makes a missing one
      /usr/libexec/PlistBuddy -c "Set :$label $value" "$file" || /usr/libexec/PlistBuddy -c "Add :$label bool $value" "$file") \
        >/dev/null 2>&1
      [ "$(/usr/libexec/PlistBuddy -c "Print :$label" "$file" 2>/dev/null)" = "$value" ] ||
        { say "FAIL $dom/$label: cannot write $file"; return 1; } ;;
  esac
  live=$(live_domain "$dom") || return 0
  if ! launchctl "$verb" "$live/$label" >/dev/null 2>&1 || ! overrides "$dom" | grep -qxF "$label $value"; then
    say "FAIL $live/$label: launchctl $verb did not take"
    return 1
  fi
}

# DOMAIN LABEL: load an enabled job into a domain that is up. What lasts is the override: launchd loads the job itself at the next
# boot or login, so a load that fails now is only reported.
load_job() {
  local plist
  plist=$(plist_path "$1" "$2")
  [ -f "$plist" ] && domain_present "$1" && ! job_loaded "$1" "$2" || return 0
  launchctl bootstrap "$1" "$plist" >/dev/null 2>&1 || job_loaded "$1" "$2" ||
    say "WARN $1/$2: enabled, but not loaded now; launchd loads it at the next boot or login"
}

# ---------------------------------------------------------------------------
# --boot, --apply
# ---------------------------------------------------------------------------
# DOMAIN LABEL: a job we no longer hold. One somebody enabled meanwhile is as it should be.
give_back() {
  local cur
  cur=$(read_override "$1" "$2") || { say "FAIL $1/$2: cannot read its override"; return 1; }
  [ "$cur" = true ] || return 0
  set_override "$1" "$2" false || return 1
  load_job "$1" "$2"
  GIVEN=$((GIVEN + 1))
  say "enabled $1/$2"
  # Siri AI looked the Apps grid's service up while it was disabled: it holds a dead connection and never asks again (measured on
  # a tablet 2026-12-19: no new lookup in 41 minutes; one restart filled the grid).
  if [ "$2" = com.apple.duetexpertd ] && job_loaded "$1" com.apple.campo; then
    launchctl kickstart -k "$1/com.apple.campo" >/dev/null 2>&1 || say "WARN $1/com.apple.campo: restart failed"
  fi
  return 0
}

# DOMAIN LABEL: disabled, and gone from launchd.
hold() {
  local cur state
  cur=$(read_override "$1" "$2") || { say "FAIL $1/$2: cannot read its override"; return 1; }
  case "$NL$RECEIPTS" in
    *"$NL$1$TAB$2$TAB"*) ;;
    *)
      RECEIPTS=$RECEIPTS$1$TAB$2$TAB$cur$NL
      record "$RECEIPT" "${RECEIPTS%"$NL"}" || { say "FAIL $1/$2: cannot write the receipt"; return 1; } ;;
  esac
  if [ "$cur" != true ]; then
    set_override "$1" "$2" true || return 1
    say "disabled $1/$2"
  fi
  state=$(launchctl print "$1/$2" 2>/dev/null) || return 0
  # Stopping a running watchdogd panics the kernel: it goes at the next boot. The others go now, running or not: launchd loads
  # mobileactivationd at every boot whatever its override says.
  case $2:$state in com.apple.watchdogd:*'state = running'*) say "$1/$2 runs until the next boot"; return 0 ;; esac
  launchctl bootout "$1/$2" >/dev/null 2>&1 || ! job_loaded "$1" "$2" || { say "FAIL $1/$2: bootout failed"; return 1; }
}

do_apply() {
  local held previous released applied dom label orig count=0 errs=0 kept=''
  require_root
  rmdir "$R/System/Volumes/Data/AppleInternal" 2>/dev/null && say 'removed the empty /AppleInternal'   # with something in it, it stays
  acquire_lock
  if [ "$MODE" = --boot ] && [ -f "$STATE/retiring" ]; then
    say 'automatic apply paused for installer rollback'
    return 0
  fi
  [ -r "$JOBS" ] && [ -r "$RESTORED" ] || { say "FAIL cannot read $JOBS and $RESTORED"; write_status 'FAIL no list'; return 1; }
  held=$(held_targets)
  previous=$(previous_targets)
  released=$(released_targets "$held" "$previous")
  read_tables "$held$NL$released"
  applied=$held
  RECEIPTS=''
  [ ! -f "$RECEIPT" ] || RECEIPTS=$(cat "$RECEIPT")$NL
  GIVEN=0

  while IFS=$TAB read -r dom label; do
    [ -n "$dom" ] || continue
    give_back "$dom" "$label" && continue
    errs=$((errs + 1))
    applied=$applied${applied:+$NL}$dom$TAB$label   # still ours: the next boot tries again
  done <<EOF
$released
EOF
  while IFS=$TAB read -r dom label; do
    [ -n "$dom" ] || continue
    count=$((count + 1))
    hold "$dom" "$label" || errs=$((errs + 1))
  done <<EOF
$held
EOF
  # The receipt keeps what --rollback has to put back: the jobs that are still ours.
  while IFS=$TAB read -r dom label orig; do
    [ -n "$dom" ] || continue
    if has "$applied" "$dom" "$label"; then
      kept=$kept${kept:+$NL}$dom$TAB$label$TAB$orig
    elif [ "$orig" = true ] && ! has "$previous" "$dom" "$label"; then
      say "left $dom/$label as it is: it was off before this policy (launchctl enable $dom/$label turns it on)"
    fi
  done <<EOF
$RECEIPTS
EOF
  if ! record "$RECEIPT" "$kept" || ! record "$APPLIED" "$applied"; then
    say "FAIL cannot write the records in $STATE"
    errs=$((errs + 1))
  fi
  retire_powernap || errs=$((errs + 1))
  if [ "$errs" -gt 0 ]; then
    write_status "FAIL held=$count enabled=$GIVEN errors=$errs"
    say "FAIL held=$count enabled=$GIVEN errors=$errs"
    return 1
  fi
  write_status "PASS held=$count enabled=$GIVEN" || return 1
  say "PASS held=$count enabled=$GIVEN"
}

read_ac_powernap() {
  local custom
  custom=$(pmset -g custom 2>/dev/null) || { echo unknown; return; }
  printf '%s\n' "$custom" | awk '
    /^[[:space:]]*AC Power:/ { in_ac=1; next }
    /^[[:space:]]*[^:]+:[[:space:]]*$/ { in_ac=0 }
    in_ac && $1 == "powernap" { print $2; found=1; exit 0 }
    END { if (!found) print "unknown" }
  '
}

# Earlier versions forced AC Power Nap off. Restore the saved value only
# while the old override is still in effect. A later user change wins.
retire_powernap() {
  local orig_pn pn
  [ -f "$POWERNAP_ORIG" ] || return 0
  orig_pn=$(cat "$POWERNAP_ORIG") || return 1
  case "$orig_pn" in
    0|1) ;;
    *) say 'FAIL invalid powernap receipt'; return 1 ;;
  esac
  pn=$(read_ac_powernap)
  case "$pn" in
    1) ;;
    0)
      if [ "$orig_pn" = 1 ]; then
        pmset -c powernap 1 >/dev/null 2>&1 && [ "$(read_ac_powernap)" = 1 ] ||
          { say 'FAIL AC Power Nap restore failed'; return 1; }
      fi
      ;;
    *)
      say 'AC Power Nap unavailable, keeping receipt for retry'
      [ "$MODE" != --rollback ] || return 1
      return 0
      ;;
  esac
  rm -f "$POWERNAP_ORIG"
}

# ---------------------------------------------------------------------------
# --dry-run, --status
# ---------------------------------------------------------------------------
do_dry_run() {
  local held released dom label state
  held=$(held_targets)
  released=$(released_targets "$held" "$(previous_targets)")
  read_tables "$held$NL$released"
  printf '%s\n' "$released" | while IFS=$TAB read -r dom label; do
    [ -z "$dom" ] || [ "$(read_override "$dom" "$label")" != true ] || printf '  ENABLE  %s/%s\n' "$dom" "$label"
  done
  printf '%s\n' "$held" | while IFS=$TAB read -r dom label; do
    [ -n "$dom" ] || continue
    if job_loaded "$dom" "$label"; then state=loaded; else state='not loaded'; fi
    printf '  DISABLE %s/%s (now %s, %s)\n' "$dom" "$label" "$(read_override "$dom" "$label" || echo unreadable)" "$state"
  done
  [ ! -f "$POWERNAP_ORIG" ] || echo '  RETIRE  the AC Power Nap override'
  say 'DRY-RUN complete (zero changes made)'
}

do_status() {
  local held released dom label cur state last='' ok=0 drift=0 pending=0
  # The records are root's (0700). Read as the console user, an applied policy has no visible record: say that.
  if [ -d "$STATE" ] && [ ! -r "$STATE" ]; then
    say "UNREADABLE $STATE: the policy's records are root's; run --status with sudo"
    exit 2
  fi
  [ -f "$APPLIED" ] || { say "NOT_APPLIED no record at $APPLIED"; exit 1; }
  held=$(held_targets)
  released=$(released_targets "$held" "$(cat "$APPLIED")")
  read_tables "$held$NL$released"
  while IFS=$TAB read -r dom label; do
    [ -n "$dom" ] || continue
    cur=$(read_override "$dom" "$label") || cur=unreadable
    if job_loaded "$dom" "$label"; then state=loaded; else state='not loaded'; fi
    if [ "$cur:$state" = 'true:not loaded' ]; then ok=$((ok + 1)); continue; fi
    say "DRIFT $dom/$label override=$cur, $state (expected true, not loaded)"
    drift=$((drift + 1))
  done <<EOF
$held
EOF
  while IFS=$TAB read -r dom label; do
    [ -n "$dom" ] && [ "$(read_override "$dom" "$label")" = true ] || continue
    say "PENDING $dom/$label: the next boot enables it"
    pending=$((pending + 1))
  done <<EOF
$released
EOF
  read -r last _ < "$STATE/status" || :
  if [ "$drift" -gt 0 ] || [ "$last" = FAIL ]; then
    say "FAIL ok=$ok drift=$drift pending=$pending last=$last (the last run: $STATE/status)"
    exit 1
  fi
  say "PASS ok=$ok drift=0 pending=$pending"
}

# ---------------------------------------------------------------------------
# --rollback: every override back to what the receipt found; the installer runs it when the policy is taken off.
# ---------------------------------------------------------------------------
do_rollback() {
  local dom label orig restored=0 errs=0 kept=''
  require_root
  acquire_lock
  if [ ! -f "$RECEIPT" ] && [ ! -f "$POWERNAP_ORIG" ]; then
    say "RESTORED no prior policy receipt found"
    exit 0
  fi
  if [ -f "$RECEIPT" ]; then
    while IFS=$TAB read -r dom label orig; do
      [ -n "$dom" ] || continue
      case $orig in
        true) set_override "$dom" "$label" true ;;
        false|default) set_override "$dom" "$label" false && load_job "$dom" "$label" ;;
        *) say "FAIL $dom/$label: corrupt receipt original='$orig'"; false ;;
      esac && { restored=$((restored + 1)); continue; }
      errs=$((errs + 1))
      kept=$kept${kept:+$NL}$dom$TAB$label$TAB$orig
    done < "$RECEIPT"
    if [ -n "$kept" ]; then record "$RECEIPT" "$kept"; else rm -f "$RECEIPT"; fi || return 1
  fi
  retire_powernap || errs=$((errs + 1))
  if [ "$errs" -gt 0 ]; then
    write_status "FAIL rollback restored=$restored errors=$errs"
    say "FAIL rollback restored=$restored errors=$errs (unrestored entries kept in receipt)"
    exit 1
  fi
  write_status "RESTORED count=$restored"
  say "RESTORED count=$restored"
}

case "$MODE" in
  --boot|--apply) do_apply ;;
  --dry-run)  do_dry_run ;;
  --status)   do_status ;;
  --rollback) do_rollback ;;
  *) usage ;;
esac
