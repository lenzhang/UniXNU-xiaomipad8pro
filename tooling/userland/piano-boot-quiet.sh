#!/bin/sh
# shellcheck disable=SC3043 # local is supported by macOS sh and dash.
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
#
# piano-boot-quiet: reversible, receipt-backed remediation for the macOS 27.3
# post-boot CPU/process/power startup storm on Xiaomi Pad 8 Pro (piano, SM8750).
#
# Follows the tooling/userland/piano-passd-policy.sh pattern:
#   - Uses only documented launchctl disable/enable/bootout/bootstrap and pmset.
#   - Never edits Apple binaries, system plists, or launchd databases directly.
#   - Records every prior override (true|false|default) once in a receipt before
#     changing anything, so repeated --apply is idempotent and --rollback restores
#     the exact prior effective state (with user/<uid> fallback when gui/<uid> is
#     absent).
#   - Explicitly skips force-enabled system jobs from persistent disable (trying
#     best-effort runtime bootout for com.apple.mobileactivationd only, which is
#     already disabled in disabled.plist yet loaded due to launchd force-enabled).
#   - Preserves Weather, desktop widgets, and core OS and hardware services.
#   - Gives back what a list no longer names: the receipt entry is retired to its recorded original
#     (a job that was off before this policy stays off), the eight R1 calendar jobs (2026-12-09)
#     are each enabled again once, and so are the R2 services, with a load.
#
# Usage:
#   piano-boot-quiet.sh [--profile recommended|minimal] [--include-home] [--uid 501]
#                       --dry-run | --apply | --status | --rollback
#   --boot applies once at launch, then waits for Aqua if the GUI policy is pending.
#
# Test seam (host unit tests only):
#   PIANO_USERLAND_ROOT=<dir>  prefix for state dir and /System/Library/Launch*
#   PIANO_BOOT_QUIET_NO_ROOT=1 skip root check in host tests
set -u
umask 077

R=${PIANO_USERLAND_ROOT:-}
STATE=$R/private/var/db/piano-userland/boot-quiet
RECEIPT=$STATE/receipt.tsv
R1_RECEIPT=$STATE/r1-restore.tsv
R2_RECEIPT=$STATE/r2-restore.tsv
POWERNAP_ORIG=$STATE/powernap.orig
LOCK=$STATE/policy.lock
POLICY_VER=bootquiet1
SESSION=com.unixnu.piano.slim.session
SYNC=com.unixnu.piano.boot-quiet.sync

MODE=''
PROFILE=recommended
INCLUDE_HOME=0
TARGET_UID=501
GUI_PENDING=0
NOTIFY_PID=''
NOTIFY_DIR=''

# ---------------------------------------------------------------------------
# Managed job lists (verified non-force-enabled on macOS 27.x; the 2026-12-01
# additions fairplayd and mediaanalysisd are checked with --dry-run/--status on the
# tablet: a force-enabled label shows as DRIFT loaded and moves to the bootout list)
#
# Audit note (2026-12-02, Gates 5/6 of the Apple-ecosystem REA): none of the safe
# desktop-UX jobs is ever listed in the buckets below — before and after that audit
# they stay enabled — and the daily desktop-UX unit (piano-desktop-ux) enables and
# loads them: com.apple.GameController.gamecontrollerd (system) and the gui/501 agents
# com.apple.GamePolicyAgent, com.apple.WindowManager.agent (its plist file is
# com.apple.WindowManager.plist), com.apple.usernoted and com.apple.chronod (owner
# policy keeps chronod and weatherd on in any case).
# Off by other parts of piano, not here: passd (piano-passd-policy), watchdogd,
# xprotectd and fskitd (the seed).
# The Spotlight indexers (com.apple.metadata.mds, .index, .scan) are likewise never
# disabled here; piano-spotlight-index clears the VM-era seed's disable of them.
# ---------------------------------------------------------------------------

# Bucket 1 (system domain): jobs with a demonstrated respawn loop because a kernel side is missing. Missing hardware alone is
# no reason: nfcd and accessoryupdaterd had no loop, a stock Mac without the hardware runs both, and they left on 2026-12-27
# (R2_SYS). keep_reason() below says why each label of the lists is still on one.
# com.apple.fairplayd (2026-12-01): no FairPlay kernel side on piano (FairPlayIOKit is
# not in the KC, no AvpFairPlay VirtIO device, no FairPlay keystore, mobileactivationd
# exec-denied), so it exits at start and launchd re-demands it every 10 s for a client
# message nobody receives (360 spawns/h). Disabled, its Mach services are not advertised
# and clients fail at once. FairPlay works neither before nor after.
SYS_BROKEN='
com.apple.prngseedd
com.apple.lskdd
com.apple.fairplayd
'

# Tier 2A (system domain): telemetry. The owner decides; nothing here depends on a driver.
# 2026-12-09 (the boot-quiet phase 2 REA, restore batch R1): the four one-shot calendar jobs
# usbctelemetryd, csrutil.report, logkextloadsd and systemstats.daily left this list (R1_SYS).
SYS_TELEMETRY='
com.apple.SubmitDiagInfo
com.apple.powerdatad
'

# Best-effort runtime bootout only: force-enabled in launchd (disabled.plist is
# ignored at boot, causing 10 s EPERM loop against kernel k27-deny-exec).
SYS_FORCE_ENABLED_BOOTOUT='
com.apple.mobileactivationd
'

# Bucket 1 (gui/<uid> domain), both profiles.
# com.apple.mediaanalysisd (2026-12-01): Live Text, Visual Look Up and the Photos analysis. The crash that put it here was our
# Metal driver's (newBufferWithIOSurface: answered nil) and is fixed since that evening. It stays until a tablet gives the
# right answers to the six Vision requests of W-223: the service stores what they answer in the Photos library.
GUI_BROKEN='
com.apple.mediaanalysisd
'

# Tier 2A (gui/<uid> domain): ad privacy and search feedback. The owner decides.
# 2026-12-09 (R1): the three one-shot calendar jobs pluginkit.pkreporter, appleseed.seedusaged
# and loginwindow.LWWeeklyMessageTracer left this list (R1_GUI).
GUI_TELEMETRY='
com.apple.ap.adprivacyd
com.apple.parsec-fbf
'

# Tier 2B is gone (2026-12-27): the 21 Siri, Apple Intelligence, Spotlight knowledge, App Store, Tips, News, Game Center and
# people agents were off from 2026-11-28 as "bloat", without a crash report or a driver reason. launchd starts them on demand,
# in both profiles. retire_stale() gives an installed system the state the receipt recorded for each.

# LABEL: why the policy still holds it (--dry-run prints it).
keep_reason() {
  case "$1" in
    com.apple.prngseedd) echo 'no Secure Enclave driver: exits and is started again every 10 s' ;;
    com.apple.fairplayd) echo 'no FairPlay kernel side: exits and is started again every 10 s' ;;
    com.apple.lskdd) echo 'exit 92 every 10 s when last read (2026-11-28); one start decides' ;;
    com.apple.mobileactivationd) echo 'our kernel refuses its exec: started again every 10 s' ;;
    com.apple.mediaanalysisd) echo 'waits for right Vision answers on a tablet (W-223)' ;;
    com.apple.SubmitDiagInfo|com.apple.powerdatad) echo "telemetry: the owner's decision" ;;
    com.apple.ap.adprivacyd|com.apple.parsec-fbf) echo "ads and search feedback: the owner's decision" ;;
    com.apple.homed) echo 'asked for with --include-home' ;;
    *) echo 'no reason recorded' ;;
  esac
}

# ---------------------------------------------------------------------------
# Restore batch R1 (2026-12-09, the boot-quiet phase 2 REA): the eight one-shot calendar jobs
# that left the lists above. launchctl disable persists in launchd's override database, so
# taking a label out of a list does not by itself give the job back.
# Each of the eight is enabled again once, by reenable_r1() below, in the domain it was disabled
# in: disabled -> launchctl enable; not disabled -> nothing; no bootstrap (launchd loads and
# schedules a calendar job itself, at its next boot or login). r1-restore.tsv is the receipt that
# makes it once: one line per label (DOMAIN LABEL state), written when the label is settled, so
# the step never looks at that label again and the owner's own later choice stands. A label the
# unit's receipt names leaves that receipt with the step.
# Origin: receipt.tsv records only the override found at the unit's first apply (true|false|default),
# not who set it, and the pre-unit "disabled" of these eight is our own seed's (disabled.plist of
# the seed era) or an earlier piano unit's: the owner never had a UI for these launchd jobs. So on
# the first R1 run every R1 label is ours and a disabled override is enabled whatever the receipt's
# original says; only a change the owner makes after its r1-restore.tsv line exists is theirs.
# A "kept" line written by the earlier helper (which read the receipt's true as the owner's choice)
# is reopened once, the same way.
# ---------------------------------------------------------------------------
R1_SYS='
com.apple.usbctelemetryd
com.apple.csrutil.report
com.apple.logkextloadsd
com.apple.systemstats.daily
'

R1_GUI='
com.apple.pluginkit.pkreporter
com.apple.appleseed.seedusaged
com.apple.loginwindow.LWWeeklyMessageTracer
com.apple.speech.speechdatainstallerd
'

# Restore batch R2 (2026-12-18): com.apple.duetexpertd left GUI_BLOAT because it hosts
# com.apple.proactive.appDirectory for Siri AI's Apps (Launchpad) grid. Like R1, an existing
# disabled override (whether recorded by an earlier boot-quiet run or inherited from the VM-era
# seed's disabled.plist) is ours and is enabled once in r2-restore.tsv; unlike the R1 calendar
# jobs, if its domain is already live and the job is not loaded, it is also bootstrapped at once
# so com.apple.proactive.appDirectory answers immediately without a logout or reboot.
# Both domains (2026-12-26): R2_SYS holds system labels, R2_GUI those of UID 501. One label a line, one line per label ever
# in r2-restore.tsv: a label is given back once, and a choice the owner makes afterwards stands. A label is taken back
# into the policy by moving its line to a list above (then the regress row and the test name it too).
# nfcd and accessoryupdaterd (2026-12-27): the old seed had system jobs off before this policy first ran (the R1 note above),
# so a recorded `true` is not a person's choice for these two either.
# The SMB RPC services (2026-12-27): the VM-era seed had them off too (docs/boot-time.md section 4). They need no hardware, and
# the collection keeps smbfs now. com.apple.msrpc.echosvc is not here: Apple's own job file has it disabled on every Mac.
R2_SYS='
com.apple.nfcd
com.apple.accessoryupdaterd
com.apple.msrpc.lsarpc
com.apple.msrpc.mdssvc
com.apple.msrpc.netlogon
com.apple.msrpc.srvsvc
com.apple.msrpc.wkssvc
'
R2_GUI='
com.apple.duetexpertd
'
# The clients of an R2 service. One that looked the service up while it was disabled holds an invalidated
# NSXPCConnection and never retries: measured on a tablet 2026-12-19, Siri AI (com.apple.campo, started 11:00
# with duetexpertd disabled) answered every Apps-grid request with NSCocoaErrorDomain 4099 and no new lookup for
# 41 minutes after duetexpertd was enabled and running; one kickstart of com.apple.campo filled the grid at once.
# So when R2 brings a service into a GUI session that is already up, its loaded clients are restarted once.
R2_GUI_CLIENTS='
com.apple.campo
'

say() {
  printf 'piano-boot-quiet: %s\n' "$*"
  logger -t piano-boot-quiet "$*" 2>/dev/null || true
}

usage() {
  cat >&2 <<'EOF'
Usage: piano-boot-quiet.sh [--profile recommended|minimal] [--include-home] [--uid N] --dry-run|--apply|--status|--rollback
EOF
  exit 2
}

while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run|--apply|--status|--rollback|--boot)
      [ -z "$MODE" ] || usage
      MODE=$1
      ;;
    --profile)
      shift; [ $# -gt 0 ] || usage
      case "$1" in recommended|minimal) PROFILE=$1 ;; *) usage ;; esac
      ;;
    --include-home) INCLUDE_HOME=1 ;;
    --uid)
      shift; [ $# -gt 0 ] || usage
      case "$1" in ''|*[!0-9]*) usage ;; *) TARGET_UID=$1 ;; esac
      ;;
    -h|--help) usage ;;
    *) usage ;;
  esac
  shift
done
[ -n "$MODE" ] || usage

GUI_DOMAIN="gui/$TARGET_UID"

# Emit "DOMAIN LABEL" lines for the selected profile.
target_list() {
  for l in $SYS_BROKEN $SYS_TELEMETRY; do
    [ -n "$l" ] && printf 'system %s\n' "$l"
  done
  for l in $GUI_BROKEN $GUI_TELEMETRY; do
    [ -n "$l" ] && printf '%s %s\n' "$GUI_DOMAIN" "$l"
  done
  if [ "$INCLUDE_HOME" = 1 ]; then
    printf '%s %s\n' "$GUI_DOMAIN" "com.apple.homed"
  fi
}

# Every label any profile or option may apply ("DOMAIN LABEL"), whatever this run selected.
all_labels() {
  for l in $SYS_BROKEN $SYS_TELEMETRY; do
    [ -n "$l" ] && printf 'system %s\n' "$l"
  done
  for l in $GUI_BROKEN $GUI_TELEMETRY com.apple.homed; do
    [ -n "$l" ] && printf '%s %s\n' "$GUI_DOMAIN" "$l"
  done
}

# DOM LABEL: true when a list still names LABEL for DOM's kind (system or a user's GUI).
is_listed() {
  local sys=0
  [ "$1" = system ] && sys=1
  all_labels | awk -v s="$sys" -v l="$2" '(($1 == "system") == (s == 1)) && $2 == l { f=1 } END { exit !f }'
}

plist_path() {
  if [ "$1" = system ]; then
    printf '%s/System/Library/LaunchDaemons/%s.plist\n' "$R" "$2"
  else
    printf '%s/System/Library/LaunchAgents/%s.plist\n' "$R" "$2"
  fi
}

domain_present() { launchctl print "$1" >/dev/null 2>&1; }
job_loaded() { launchctl print "$1/$2" >/dev/null 2>&1; }

# Return normalized override state: true | false | default. Non-zero on launchctl error.
read_override() {
  local dom="$1" label="$2" values
  values=$(launchctl print-disabled "$dom" 2>/dev/null) || return 1
  printf '%s\n' "$values" | awk -v k="\"$label\"" '
    $1 == k && $2 == "=>" {
      v=$3
      if (v == "true" || v == "disabled") { print "true"; found=1; exit 0 }
      if (v == "false" || v == "enabled") { print "false"; found=1; exit 0 }
      print "unknown"; found=1; exit 0
    }
    END { if (!found) print "default" }
  '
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

require_root() {
  [ "${PIANO_BOOT_QUIET_NO_ROOT:-0}" = 1 ] && return 0
  if [ "$(id -u)" != 0 ]; then
    say "FAIL $MODE requires root (run with sudo)"
    exit 1
  fi
}

ensure_state_dir() {
  [ ! -L "$STATE" ] || { say "FAIL state directory is a symlink: $STATE"; exit 1; }
  mkdir -p "$STATE" && chmod 700 "$STATE" || { say "FAIL cannot create $STATE"; exit 1; }
}

acquire_lock() {
  ensure_state_dir
  [ ! -L "$LOCK" ] || exit 1
  exec 9>> "$LOCK"
  /usr/bin/lockf -s -t 5 9 || { say "FAIL state is locked ($LOCK)"; exit 1; }
}

cleanup() {
  if [ -n "$NOTIFY_PID" ]; then
    kill "$NOTIFY_PID" 2>/dev/null || true
    wait "$NOTIFY_PID" 2>/dev/null || true
  fi
  if [ -n "$NOTIFY_DIR" ]; then
    rm -f "$NOTIFY_DIR/events"
    rmdir "$NOTIFY_DIR"
  fi
}

trap cleanup EXIT
trap 'exit 1' HUP INT TERM

receipt_has() {
  [ -f "$RECEIPT" ] && awk -v d="$1" -v l="$2" '$1 == d && $2 == l { f=1; exit 0 } END { exit !f }' "$RECEIPT"
}

receipt_add() {
  # Append domain<TAB>label<TAB>original once (atomic rewrite).
  receipt_has "$1" "$2" && return 0
  {
    [ -f "$RECEIPT" ] && cat "$RECEIPT"
    printf '%s\t%s\t%s\n' "$1" "$2" "$3"
  } > "$RECEIPT.new" && mv -f "$RECEIPT.new" "$RECEIPT"
}

# DOM LABEL: the original the receipt recorded (true|false|default), or nothing.
receipt_orig() {
  [ -f "$RECEIPT" ] || return 0
  awk -v d="$1" -v l="$2" '$1 == d && $2 == l { print $3; exit }' "$RECEIPT"
}

# DOM LABEL: take that entry out of the receipt (atomic rewrite; nothing to do without an entry).
receipt_drop() {
  [ -f "$RECEIPT" ] || return 0
  awk -v d="$1" -v l="$2" '!($1 == d && $2 == l)' "$RECEIPT" > "$RECEIPT.drop" && mv -f "$RECEIPT.drop" "$RECEIPT"
}

write_status() {
  printf '%s\n' "$*" > "$STATE/status.new" && mv -f "$STATE/status.new" "$STATE/status"
}

# ---------------------------------------------------------------------------
# --dry-run
# ---------------------------------------------------------------------------
do_dry_run() {
  local dom label gui_up=0 cur ld pn
  domain_present "$GUI_DOMAIN" && gui_up=1
  say "DRY-RUN profile=$PROFILE uid=$TARGET_UID home=$INCLUDE_HOME gui_present=$gui_up"
  target_list | while read -r dom label; do
    if [ "$dom" != system ] && [ "$gui_up" = 0 ]; then
      printf '  PLAN  %-10s %-48s prior=PENDING (gui absent; %s)\n' "$dom" "$label" "$(keep_reason "$label")"
      continue
    fi
    cur=$(read_override "$dom" "$label" 2>/dev/null || echo "err")
    if job_loaded "$dom" "$label"; then ld=loaded; else ld=unloaded; fi
    printf '  PLAN  %-10s %-48s prior=%-7s state=%-8s -> disable%s (%s)\n' \
      "$dom" "$label" "$cur" "$ld" "$([ "$ld" = loaded ] && echo '+bootout' || echo '')" "$(keep_reason "$label")"
  done
  for label in $SYS_FORCE_ENABLED_BOOTOUT; do
    [ -n "$label" ] || continue
    if job_loaded system "$label"; then ld=loaded; else ld=unloaded; fi
    printf '  BEST  %-10s %-48s force-enabled state=%-8s -> runtime bootout only (%s)\n' system "$label" "$ld" "$(keep_reason "$label")"
  done
  if [ -f "$RECEIPT" ]; then
    while IFS='	' read -r dom label orig; do
      [ -n "$dom" ] || continue
      is_listed "$dom" "$label" || r2_waits "$dom" "$label" ||
        printf '  RETIRE %-9s %-48s no list names it -> %s\n' "$dom" "$label" "$(retire_goal "$orig")"
    done < "$RECEIPT"
  fi
  printf '  R1     one-time enable: %s of 8 label(s) still to look at (launchctl enable only; no bootstrap)\n' "$(r1_open)"
  printf '  R2     one-time enable: %s of %s label(s) still to look at (launchctl enable + bootstrap into a live domain)\n' \
    "$(r2_open)" "$(r2_labels | awk 'END { print NR }')"
  pn=$(read_ac_powernap)
  printf '  PMSET AC powernap=%s\n' "$pn"
  if [ -f "$POWERNAP_ORIG" ]; then say "RETIRE pending AC Power Nap override"; fi
  say "DRY-RUN complete (zero changes made)"
}

# ---------------------------------------------------------------------------
# --apply
# ---------------------------------------------------------------------------
do_apply() {
  local scope=${1:-all} dom label gui_up=0 cur after errs=0 applied=0 pending=0 fe_note=''
  require_root
  acquire_lock
  if [ "$MODE" = --boot ] && [ -f "$STATE/retiring" ]; then
    say 'automatic apply paused for installer rollback'
    GUI_PENDING=0
    return 0
  fi

  domain_present "$GUI_DOMAIN" && gui_up=1

  # The one-time enable of the R1/R2 labels comes first: each is looked at once, then never again.
  reenable_r1 || { say "FAIL cannot write $R1_RECEIPT"; exit 1; }
  errs=$((errs + R1_ERRS))
  pending=$((pending + R1_WAIT))
  [ "$R1_GIVEN" -gt 0 ] && fe_note="$fe_note r1=$R1_GIVEN"

  reenable_r2 || { say "FAIL cannot write $R2_RECEIPT"; exit 1; }
  errs=$((errs + R2_ERRS))
  pending=$((pending + R2_WAIT))
  [ "$R2_GIVEN" -gt 0 ] && fe_note="$fe_note r2=$R2_GIVEN"

  retire_stale || { say "FAIL cannot rewrite the receipt for retired labels"; exit 1; }
  errs=$((errs + RETIRE_ERRS))
  pending=$((pending + RETIRE_WAIT))
  [ "$RETIRED" -gt 0 ] && fe_note="$fe_note retired=$RETIRED"

  # Use a temp file for list iteration so variable mutations stay in this shell.
  target_list > "$STATE/targets.tmp" || { say "FAIL cannot build target list"; exit 1; }

  while read -r dom label; do
    [ -n "$dom" ] || continue
    if [ "$dom" = system ] && [ "$scope" = gui ]; then continue; fi
    if [ "$dom" != system ] && [ "$gui_up" = 0 ]; then
      pending=$((pending + 1))
      continue
    fi
    cur=$(read_override "$dom" "$label") || {
      say "FAIL $dom/$label: cannot read current disabled override"
      errs=$((errs + 1))
      continue
    }
    case "$cur" in
      true|false|default) ;;
      *)
        say "FAIL $dom/$label: unrecognized override '$cur'"
        errs=$((errs + 1))
        continue
        ;;
    esac
    if ! receipt_add "$dom" "$label" "$cur"; then
      say "FAIL $dom/$label: cannot write receipt"
      errs=$((errs + 1))
      continue
    fi
    if [ "$cur" != true ]; then
      if ! launchctl disable "$dom/$label" >/dev/null 2>&1; then
        say "FAIL $dom/$label: launchctl disable failed"
        errs=$((errs + 1))
        continue
      fi
      after=$(read_override "$dom" "$label") || after=err
      if [ "$after" != true ]; then
        say "FAIL $dom/$label: disable did not persist (got '$after')"
        errs=$((errs + 1))
        continue
      fi
    fi
    if job_loaded "$dom" "$label"; then
      if ! launchctl bootout "$dom/$label" >/dev/null 2>&1; then
        # Check if it already exited/unloaded concurrently.
        if job_loaded "$dom" "$label"; then
          say "FAIL $dom/$label: bootout failed and job remains loaded"
          errs=$((errs + 1))
          continue
        fi
      fi
    fi
    applied=$((applied + 1))
  done < "$STATE/targets.tmp"
  rm -f "$STATE/targets.tmp"

  if [ "$scope" = all ]; then
    quiet_system_extras
  fi

  # Retry on an existing login pass too. Missing AC alone must never start
  # the login listener or prevent GUI work.
  GUI_PENDING=$pending
  retire_powernap || errs=$((errs + 1))
  [ ! -f "$POWERNAP_ORIG" ] || pending=$((pending + 1))
  if [ "$errs" -gt 0 ]; then
    write_status "FAIL applied=$applied pending=$pending errors=$errs profile=$PROFILE policy=$POLICY_VER"
    say "FAIL applied=$applied pending=$pending errors=$errs (receipt retained for retry/rollback)"
    return 1
  fi
  if [ "$pending" -gt 0 ]; then
    write_status "PENDING applied=$applied pending=$pending profile=$PROFILE uid=$TARGET_UID policy=$POLICY_VER" || return 1
    say "PENDING applied=$applied gui_pending=$GUI_PENDING (waiting for login or apply)$fe_note"
    return 0
  fi
  write_status "PASS applied=$applied pending=0 profile=$PROFILE uid=$TARGET_UID policy=$POLICY_VER" || return 1
  say "PASS applied=$applied profile=$PROFILE uid=$TARGET_UID$fe_note"
}

quiet_system_extras() {
  local label
  # Best-effort runtime bootout for force-enabled looping jobs.
  for label in $SYS_FORCE_ENABLED_BOOTOUT; do
    [ -n "$label" ] || continue
    if job_loaded system "$label"; then
      if launchctl bootout "system/$label" >/dev/null 2>&1 && ! job_loaded system "$label"; then
        fe_note="$fe_note $label=booted_out"
      else
        fe_note="$fe_note $label=force_enabled_kept"
      fi
    else
      fe_note="$fe_note $label=already_unloaded"
    fi
  done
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

do_boot() {
  local key
  do_apply || return 1
  exec 9>&-
  [ "$GUI_PENDING" -gt 0 ] || return 0

  # The existing Aqua agent posts SESSION once per login. SYNC closes the
  # race between the first GUI check and registering the listener.
  NOTIFY_DIR=$(mktemp -d "${TMPDIR:-/tmp}/piano-boot-quiet.XXXXXXXX") || return 1
  mkfifo "$NOTIFY_DIR/events" || return 1
  notifyutil -w "$SESSION" -w "$SYNC" -p "$SYNC" > "$NOTIFY_DIR/events" &
  NOTIFY_PID=$!
  exec 3< "$NOTIFY_DIR/events"
  rm -f "$NOTIFY_DIR/events" && rmdir "$NOTIFY_DIR" && NOTIFY_DIR=''
  while read -r key _ <&3; do
    case "$key" in "$SESSION"|"$SYNC") ;; *) continue ;; esac
    domain_present "$GUI_DOMAIN" || continue
    do_apply gui || return 1
    exec 9>&-
    [ "$GUI_PENDING" = 0 ] && return 0
  done
  say "FAIL login notification listener ended with $GUI_DOMAIN pending"
  return 1
}

# ---------------------------------------------------------------------------
# --status
# ---------------------------------------------------------------------------
do_status() {
  local dom label cur ld ok=0 drift=0 pending=0 pn last='' r1_wait r2_wait
  if [ ! -f "$RECEIPT" ]; then
    # The records are root's (0700). Read as the console user, an applied policy has no visible receipt:
    # say that, not NOT_APPLIED (measured on a tablet 2026-12-19).
    if [ -d "$STATE" ] && [ ! -r "$STATE" ]; then
      say "UNREADABLE $STATE: the policy's records are root's; run --status with sudo"
      exit 2
    fi
    say "NOT_APPLIED no receipt at $RECEIPT"
    exit 1
  fi
  while IFS='	' read -r dom label orig; do
    [ -n "$dom" ] || continue
    if ! is_listed "$dom" "$label"; then
      r2_waits "$dom" "$label" && continue   # counted by r2_open below
      say "RETIRE pending $dom/$label: no list names it; next apply: $(retire_goal "$orig")"
      pending=$((pending + 1))
      continue
    fi
    if [ "$dom" != system ] && ! domain_present "$dom"; then
      pending=$((pending + 1))
      continue
    fi
    cur=$(read_override "$dom" "$label" 2>/dev/null || echo err)
    if job_loaded "$dom" "$label"; then ld=loaded; else ld=unloaded; fi
    if [ "$cur" = true ] && [ "$ld" = unloaded ]; then
      ok=$((ok + 1))
    else
      say "DRIFT $dom/$label override=$cur state=$ld (expected true/unloaded)"
      drift=$((drift + 1))
    fi
  done < "$RECEIPT"
  r1_wait=$(r1_open)
  [ "$r1_wait" -eq 0 ] || say "R1 pending: the one-time enable of $r1_wait label(s) waits for the next apply or login pass"
  r2_wait=$(r2_open)
  [ "$r2_wait" -eq 0 ] || say "R2 pending: the one-time enable of $r2_wait label(s) waits for the next apply or login pass"
  check_r2
  drift=$((drift + R2_DRIFT))
  pn=$(read_ac_powernap)
  if [ -f "$POWERNAP_ORIG" ]; then
    say "RETIRE pending AC Power Nap override"
    pending=$((pending + 1))
  fi
  if [ "$drift" -gt 0 ]; then
    say "FAIL ok=$ok drift=$drift pending=$pending ac_powernap=$pn"
    exit 1
  fi
  if [ -f "$STATE/status" ]; then read -r last _ < "$STATE/status" || :; fi
  if [ "$last" = FAIL ]; then
    say "FAIL last policy run failed; inspect $STATE/status"
    exit 1
  fi
  if [ "$pending" -gt 0 ] || [ "$r1_wait" -gt 0 ] || [ "$r2_wait" -gt 0 ] || [ "$last" = PENDING ]; then
    say "PENDING ok=$ok ac_powernap=$pn (waiting for login or apply)"
    exit 0
  fi
  say "PASS ok=$ok drift=0 ac_powernap=$pn receipt=$RECEIPT"
}

# ---------------------------------------------------------------------------
# Restoring one receipt entry (--rollback, and retire_stale during --apply/--boot)
# ---------------------------------------------------------------------------
# DOM LABEL ORIG: put the job's override back to ORIG (true|false|default) and, for an
# enabled original in a live domain, load it again. 0 restored; 1 failed (said why);
# 2 neither DOM nor user/<uid> exists yet (silent: the caller decides).
restore_entry() {
  local dom="$1" label="$2" orig="$3" eff_dom="$1" after plist
  if [ "$dom" != system ] && ! domain_present "$dom"; then
    eff_dom=user/${dom#gui/}
    domain_present "$eff_dom" || return 2
  fi
  case "$orig" in
    true)
      if ! launchctl disable "$eff_dom/$label" >/dev/null 2>&1; then
        say "FAIL $eff_dom/$label: restoring original disabled state failed"
        return 1
      fi
      after=$(read_override "$eff_dom" "$label" 2>/dev/null || echo err)
      if [ "$after" != true ]; then
        say "FAIL $eff_dom/$label: original disabled state did not verify (got '$after')"
        return 1
      fi
      ;;
    false|default)
      if ! launchctl enable "$eff_dom/$label" >/dev/null 2>&1; then
        say "FAIL $eff_dom/$label: launchctl enable failed"
        return 1
      fi
      after=$(read_override "$eff_dom" "$label" 2>/dev/null || echo err)
      if [ "$after" != false ]; then
        say "FAIL $eff_dom/$label: restored enabled state did not verify (got '$after')"
        return 1
      fi
      # Re-bootstrap into live domain when plist exists and domain is active (system or gui).
      plist=$(plist_path "$dom" "$label")
      # Enabled is what lasts: a load that fails now does not hold up the other labels, as in reenable_r2.
      if [ "$eff_dom" = "$dom" ] && [ -f "$plist" ] && ! job_loaded "$eff_dom" "$label"; then
        launchctl bootstrap "$eff_dom" "$plist" >/dev/null 2>&1 || job_loaded "$eff_dom" "$label" ||
          say "WARN $eff_dom/$label: enabled, but not loaded now; launchd loads it at the next boot or login"
      fi
      ;;
    *)
      say "FAIL $dom/$label: corrupt receipt original='$orig'"
      return 1
      ;;
  esac
  return 0
}

# A receipt entry whose label no list names any more (taken out of this script, as
# com.apple.siriactionsd on 2026-12-01) is given its recorded original back and leaves
# the receipt, so removing a label from a list undoes it on installed systems too. An
# entry whose user domain does not exist yet waits for the login pass (RETIRE_WAIT). The
# R1 labels are the one-time enable's (reenable_r1 below): an entry it has not settled
# stays in the receipt untouched, and is never bootstrapped by hand.
# A label recorded as `true` was off before this policy: nothing is given back and nothing is written, so it stays off, or
# on where somebody enabled it since.
retire_goal() {
  if [ "$1" = true ]; then echo "left as it is (off before this policy)"; else echo "back to $1"; fi
}

RETIRED=0
RETIRE_WAIT=0
RETIRE_ERRS=0
retire_stale() {
  local dom label orig rc
  RETIRED=0; RETIRE_WAIT=0; RETIRE_ERRS=0
  [ -f "$RECEIPT" ] || return 0
  : > "$RECEIPT.keep" || return 1
  while IFS='	' read -r dom label orig; do
    [ -n "$dom" ] || continue
    if is_listed "$dom" "$label"; then
      printf '%s\t%s\t%s\n' "$dom" "$label" "$orig" >> "$RECEIPT.keep" || return 1
      continue
    fi
    if r1_is_open "$dom" "$label" || r2_waits "$dom" "$label"; then
      printf '%s\t%s\t%s\n' "$dom" "$label" "$orig" >> "$RECEIPT.keep" || return 1
      continue
    fi
    if [ "$orig" = true ]; then
      say "left $dom/$label as it is: it was off before this policy (launchctl enable $dom/$label turns it on)"
      continue
    fi
    restore_entry "$dom" "$label" "$orig"
    rc=$?
    case "$rc" in
      0)
        RETIRED=$((RETIRED + 1))
        say "retired $dom/$label: no list names it any more; restored its recorded state '$orig'"
        continue
        ;;
      2) RETIRE_WAIT=$((RETIRE_WAIT + 1)) ;;
      *) RETIRE_ERRS=$((RETIRE_ERRS + 1)) ;;
    esac
    printf '%s\t%s\t%s\n' "$dom" "$label" "$orig" >> "$RECEIPT.keep" || return 1
  done < "$RECEIPT"
  mv -f "$RECEIPT.keep" "$RECEIPT"
}

# r1-restore.tsv names DOM LABEL, whatever its state; "open" (an empty state, or "kept" from the
# earlier helper, which reenable_r1 reopens) is a label the one-time enable has not settled yet.
r1_has() {
  [ -f "$R1_RECEIPT" ] && awk -v d="$1" -v l="$2" '$1 == d && $2 == l { f=1; exit 0 } END { exit !f }' "$R1_RECEIPT"
}

r1_is_open() {
  [ -f "$R1_RECEIPT" ] && awk -v d="$1" -v l="$2" '$1 == d && $2 == l && ($3 == "" || $3 == "kept") { f=1; exit 0 } END { exit !f }' "$R1_RECEIPT"
}

# The R1 labels the one-time enable still has to settle: the open lines of r1-restore.tsv, or all
# of them before that receipt exists.
r1_open() {
  local n=0 dom label state
  if [ -f "$R1_RECEIPT" ]; then
    while IFS='	' read -r dom label state; do
      [ -n "$dom" ] && { [ -z "$state" ] || [ "$state" = kept ]; } && n=$((n + 1))
    done < "$R1_RECEIPT"
  else
    for label in $R1_SYS $R1_GUI; do n=$((n + 1)); done
  fi
  printf '%s\n' "$n"
}

# R1_GIVEN labels enabled again this run; R1_WAIT labels waiting for the login pass; R1_ERRS failures.
R1_GIVEN=0
R1_WAIT=0
R1_ERRS=0
reenable_r1() {
  local dom label list state eff cur after
  R1_GIVEN=0; R1_WAIT=0; R1_ERRS=0
  # Every label of the lists gets its line once, open (no state) until it is settled. The unit's
  # receipt cannot tell the owner's pre-unit disable from ours, so none is kept (see the R1 note
  # above); a "kept" line of the earlier helper is reopened.
  : > "$R1_RECEIPT.new" || return 1
  [ ! -f "$R1_RECEIPT" ] || awk -F '\t' -v OFS='\t' '$3 == "kept" { $3 = "" } { print }' "$R1_RECEIPT" >> "$R1_RECEIPT.new"
  for dom in system "$GUI_DOMAIN"; do
    case "$dom" in system) list=$R1_SYS ;; *) list=$R1_GUI ;; esac
    for label in $list; do
      r1_has "$dom" "$label" && continue
      printf '%s\t%s\t\n' "$dom" "$label" >> "$R1_RECEIPT.new" || return 1
    done
  done
  mv -f "$R1_RECEIPT.new" "$R1_RECEIPT" || return 1
  : > "$R1_RECEIPT.keep" || return 1
  while IFS='	' read -r dom label state; do
    [ -n "$dom" ] || continue
    if [ -n "$state" ]; then
      printf '%s\t%s\t%s\n' "$dom" "$label" "$state" >> "$R1_RECEIPT.keep"
      continue
    fi
    eff=$dom
    if [ "$dom" != system ] && ! domain_present "$dom"; then
      # gui/<uid> and user/<uid> share the per-UID override table; with neither, the login pass.
      eff=user/${dom#gui/}
      if ! domain_present "$eff"; then
        R1_WAIT=$((R1_WAIT + 1))
        printf '%s\t%s\t\n' "$dom" "$label" >> "$R1_RECEIPT.keep"
        continue
      fi
    fi
    cur=$(read_override "$eff" "$label") || cur=err
    case "$cur" in
      false|default) ;;
      true)
        after=err
        if launchctl enable "$eff/$label" >/dev/null 2>&1; then
          after=$(read_override "$eff" "$label" 2>/dev/null) || after=err
        fi
        if [ "$after" != false ]; then
          say "FAIL $eff/$label: the one-time enable did not take (got '$after')"
          R1_ERRS=$((R1_ERRS + 1))
          printf '%s\t%s\t\n' "$dom" "$label" >> "$R1_RECEIPT.keep"
          continue
        fi
        R1_GIVEN=$((R1_GIVEN + 1))
        say "restored $eff/$label: disabled before; enabled again, launchd schedules it"
        ;;
      *)
        say "FAIL $eff/$label: unrecognized override '$cur' (one-time enable)"
        R1_ERRS=$((R1_ERRS + 1))
        printf '%s\t%s\t\n' "$dom" "$label" >> "$R1_RECEIPT.keep"
        continue
        ;;
    esac
    # Settled: the line records what the override was, and the unit's own receipt entry leaves.
    receipt_drop "$dom" "$label"
    printf '%s\t%s\t%s\n' "$dom" "$label" "$cur" >> "$R1_RECEIPT.keep"
  done < "$R1_RECEIPT"
  mv -f "$R1_RECEIPT.keep" "$R1_RECEIPT"
}

r2_has() {
  [ -f "$R2_RECEIPT" ] && awk -v d="$1" -v l="$2" '$1 == d && $2 == l { f=1; exit 0 } END { exit !f }' "$R2_RECEIPT"
}

# "DOMAIN LABEL" for every R2 label.
r2_labels() {
  local label
  for label in $R2_SYS; do printf 'system %s\n' "$label"; done
  for label in $R2_GUI; do printf '%s %s\n' "$GUI_DOMAIN" "$label"; done
}

# The R2 labels the one-time enable has not settled: their line in r2-restore.tsv is open, or not written yet.
r2_waiting() {
  r2_labels | awk -v f="$R2_RECEIPT" '
    BEGIN { while ((getline line < f) > 0) { split(line, a, "\t"); if (a[3] != "") settled[a[1] " " a[2]] = 1 } }
    !($0 in settled)'
}

r2_waits() { r2_waiting | grep -qxF "$1 $2"; }

r2_open() { r2_waiting | awk 'END { print NR }'; }

R2_GIVEN=0
R2_WAIT=0
R2_ERRS=0
R2_KICK=0
reenable_r2() {
  local dom label state eff cur after plist
  R2_GIVEN=0; R2_WAIT=0; R2_ERRS=0; R2_KICK=0
  : > "$R2_RECEIPT.new" || return 1
  [ ! -f "$R2_RECEIPT" ] || cat "$R2_RECEIPT" >> "$R2_RECEIPT.new"
  r2_labels | while read -r dom label; do
    r2_has "$dom" "$label" && continue
    printf '%s\t%s\t\n' "$dom" "$label" || exit 1
  done >> "$R2_RECEIPT.new" || return 1
  mv -f "$R2_RECEIPT.new" "$R2_RECEIPT" || return 1
  : > "$R2_RECEIPT.keep" || return 1
  while IFS='	' read -r dom label state; do
    [ -n "$dom" ] || continue
    if [ -n "$state" ]; then
      printf '%s\t%s\t%s\n' "$dom" "$label" "$state" >> "$R2_RECEIPT.keep"
      continue
    fi
    eff=$dom
    if [ "$dom" != system ] && ! domain_present "$dom"; then
      eff=user/${dom#gui/}
      if ! domain_present "$eff"; then
        R2_WAIT=$((R2_WAIT + 1))
        printf '%s\t%s\t\n' "$dom" "$label" >> "$R2_RECEIPT.keep"
        continue
      fi
    fi
    cur=$(read_override "$eff" "$label") || cur=err
    case "$cur" in
      false|default) ;;
      true)
        after=err
        if launchctl enable "$eff/$label" >/dev/null 2>&1; then
          after=$(read_override "$eff" "$label" 2>/dev/null) || after=err
        fi
        if [ "$after" != false ]; then
          say "FAIL $eff/$label: the one-time enable did not take (got '$after')"
          R2_ERRS=$((R2_ERRS + 1))
          printf '%s\t%s\t\n' "$dom" "$label" >> "$R2_RECEIPT.keep"
          continue
        fi
        plist=$(plist_path "$dom" "$label")
        if [ "$eff" = "$dom" ] && [ -f "$plist" ] && ! job_loaded "$dom" "$label"; then
          # Enabled is what lasts: launchd loads the job itself at its next boot or login, so a load that fails now
          # is reported and does not hold up the other labels (a failed system pass would skip the login pass).
          launchctl bootstrap "$dom" "$plist" >/dev/null 2>&1 || job_loaded "$dom" "$label" ||
            say "WARN $dom/$label: enabled, but not loaded now; launchd loads it at the next boot or login"
        fi
        # The session is up: its clients may hold a dead connection to the service (R2_GUI_CLIENTS).
        [ "$dom" != system ] && [ "$eff" = "$dom" ] && R2_KICK=1
        R2_GIVEN=$((R2_GIVEN + 1))
        say "restored $eff/$label: disabled before; enabled again, as macOS has it"
        ;;
      *)
        say "FAIL $eff/$label: unrecognized override '$cur' (one-time enable)"
        R2_ERRS=$((R2_ERRS + 1))
        printf '%s\t%s\t\n' "$dom" "$label" >> "$R2_RECEIPT.keep"
        continue
        ;;
    esac
    receipt_drop "$dom" "$label"
    printf '%s\t%s\t%s\n' "$dom" "$label" "$cur" >> "$R2_RECEIPT.keep"
  done < "$R2_RECEIPT"
  mv -f "$R2_RECEIPT.keep" "$R2_RECEIPT" || return 1
  [ "$R2_KICK" = 1 ] && restart_r2_clients
  return 0
}

# Restart the loaded clients of the R2 services in the live GUI session (see R2_GUI_CLIENTS). A client that
# is not loaded starts later and looks the service up fresh; a failed restart is reported, never fatal.
restart_r2_clients() {
  local client
  for client in $R2_GUI_CLIENTS; do
    job_loaded "$GUI_DOMAIN" "$client" || continue
    if launchctl kickstart -k "$GUI_DOMAIN/$client" >/dev/null 2>&1; then
      say "restarted $GUI_DOMAIN/$client: it looks the restored service up again"
    else
      say "WARN $GUI_DOMAIN/$client: restart failed; it keeps its old connection until it next starts"
    fi
  done
}

# DRIFT lines for the R2 labels: a service this policy says it restored must not read disabled again (an older
# copy of this helper that still lists it, or anything else, turned it off). A label whose one-time enable is still
# open is pending, not drift. The installed regression rows are boot-quiet-r2-* (tooling/regress/checks.tsv).
R2_DRIFT=0
check_r2() {
  local dom label cur
  R2_DRIFT=0
  [ -f "$R2_RECEIPT" ] || return 0
  while read -r dom label; do
    if [ "$dom" != system ] && ! domain_present "$dom"; then continue; fi
    r2_waits "$dom" "$label" && continue
    cur=$(read_override "$dom" "$label" 2>/dev/null || echo err)
    if [ "$cur" = true ] || [ "$cur" = err ]; then
      say "DRIFT $dom/$label override=$cur (R2 restored it: expected enabled)"
      R2_DRIFT=$((R2_DRIFT + 1))
    fi
  done <<EOF
$(r2_labels)
EOF
}

# ---------------------------------------------------------------------------
# --rollback
# ---------------------------------------------------------------------------
do_rollback() {
  local dom label orig restored=0 errs=0 rc
  require_root
  acquire_lock

  if [ ! -f "$RECEIPT" ] && [ ! -f "$POWERNAP_ORIG" ]; then
    say "RESTORED no prior policy receipt found"
    exit 0
  fi

  if [ -f "$RECEIPT" ]; then
    : > "$STATE/pending-rollback.tsv" || return 1
    while IFS='	' read -r dom label orig; do
      [ -n "$dom" ] || continue
      restore_entry "$dom" "$label" "$orig"
      rc=$?
      if [ "$rc" != 0 ]; then
        [ "$rc" = 2 ] && say "FAIL $dom/$label: neither $dom nor user/${dom#gui/} available; keeping receipt"
        printf '%s\t%s\t%s\n' "$dom" "$label" "$orig" >> "$STATE/pending-rollback.tsv" || return 1
        errs=$((errs + 1))
        continue
      fi
      restored=$((restored + 1))
    done < "$RECEIPT"

    if [ -s "$STATE/pending-rollback.tsv" ]; then
      mv -f "$STATE/pending-rollback.tsv" "$RECEIPT" || return 1
    else
      rm -f "$STATE/pending-rollback.tsv" "$RECEIPT" || return 1
    fi
  fi

  retire_powernap || errs=$((errs + 1))

  if [ "$errs" -gt 0 ]; then
    write_status "FAIL rollback restored=$restored errors=$errs"
    say "FAIL rollback restored=$restored errors=$errs (unrestored entries kept in receipt)"
    exit 1
  fi
  write_status "RESTORED count=$restored policy=$POLICY_VER"
  say "RESTORED count=$restored"
}

case "$MODE" in
  --boot)     do_boot ;;
  --dry-run)  do_dry_run ;;
  --apply)    do_apply ;;
  --status)   do_status ;;
  --rollback) do_rollback ;;
esac
