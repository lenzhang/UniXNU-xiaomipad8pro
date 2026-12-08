#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The boot installer queues the factory owner (even before Setup Assistant) and
# existing local login accounts. launchd runs this system job only for a nonempty
# queue. All ServiceManagement calls run in the corresponding user's GUI domain.
# A request that fails is parked under failed/ with its time and exit code, so the
# queue empties; the next install or boot queues one new request for that account.
set -eu
umask 077
R=${PIANO_USERLAND_ROOT:-}
state=$R/private/var/db/piano-userland/login-items
app=$R/Applications/PianoMonitor.app
bin=$app/Contents/MacOS/PianoMonitor
jobs=$app/Contents/Library/LaunchAgents
fail() { echo "piano-first-login: $*" >&2; exit 1; }
mode=${1:---run}
case "$mode" in --queue|--run|--check|--revert) ;; *) fail 'unknown operation' ;; esac
if [ "$mode" = --revert ] && [ ! -d "$state" ]; then exit 0; fi
if [ "$mode" = --check ]; then
    [ -d "$state/pending" ] || fail 'first-login queue missing'
else
    mkdir -p "$state/pending" "$state/done" "$state/started" "$state/failed"
fi
# Serialize a launchd activation with a live layer swap. The synchronous installer
# path already holds fd 9 and calls us with the same lock identity.
install_lock=${state%/*}/install.lock
if [ "$mode" = --run ] && [ "${PIANO_USERLAND_LOCK_HELD:-}" != "$install_lock" ]; then
    exec 9>>"$install_lock"
    lockf -s -t 30 9 || fail 'installer busy'
fi
exec 8<"$state"
lockf -t 30 8 || fail 'queue busy'
accounts() {
    if [ -z "$R" ]; then
        records=$(dscl . -list /Users UniqueID) || return 1
        printf '%s\n' "$records" | awk '$NF ~ /^[0-9]+$/ && $NF >= 501 && $NF < 60000 && $1 !~ /^_/ {print $NF}'
    fi
    echo 501
}
user_app() {
    launchctl asuser "$uid" sudo -H -u "#$uid" "$bin" "$@"
}
ready() { launchctl print "gui/$uid" >/dev/null 2>&1; }
# park FILE UID WHAT CODE: launchd reruns this job while the queue directory is
# non-empty, so a request whose registration fails would repeat it every
# ThrottleInterval (15 s) for good. Keep the request under failed/ with the time
# and the exit code, report it once, and leave the queue empty. started/<uid>
# stays: a partially registered account is still reverted by --revert.
park() {
    if { printf 'failed %s exit %s\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$4"; cat "$1"; } > "$state/failed/$2.new" &&
       mv -f "$state/failed/$2.new" "$state/failed/$2" && rm -f "$1"; then
        note="request parked in failed/$2 until the next install or boot"
    else
        note="could not write failed/$2; the request stays queued"
    fi
    echo "piano-first-login: $3 for uid $2 (exit $4); $note" >&2
    logger -t piano-first-login "$3 for uid $2 (exit $4); $note" 2> /dev/null || true
}
case "$mode" in
--queue|--check)
    manifest=${2:?manifest required}
    # A legacy row can be typed "file" in an old overlay. Refuse coexistence
    # even if launchd would allow two definitions of the same service.
    [ ! -e "$R/Library/LaunchAgents/com.unixnu.piano-monitor.plist" ] || fail 'legacy Monitor wrapper still present'
    for f in "$jobs"/*.plist; do
        # r5u3: a bundled job the manifest turns off may run as its plain /Library/LaunchAgents agent.
        awk -F '\t' -v p="${f#"$R"}" '$3 == 1 && $9 == p {on=1} END {exit !on}' "$manifest" || continue
        [ ! -e "$R/Library/LaunchAgents/${f##*/}" ] || fail "legacy job still present: ${f##*/}"
    done
    desired=$(awk -F '\t' '$3 == 1 && $9 == "/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor" {print "main"}
      $3 == 1 && $9 ~ /^\/Applications\/PianoMonitor\.app\/Contents\/Library\/LaunchAgents\// {n=split($9,p,"/"); print p[n]}' "$manifest" | sort)
    if [ "$mode" = --check ]; then
        for f in "$state/pending"/* "$state/failed"/* "$state/done"/*; do
            [ -f "$f" ] || continue
            # A queued request outranks a done registration, which outranks a parked failure.
            case "$f" in
                "$state/done/"*) [ ! -f "$state/pending/${f##*/}" ] || continue ;;
                "$state/failed/"*) [ ! -f "$state/done/${f##*/}" ] || continue ;;
            esac
            # failed/<uid> starts with its "failed <time> exit <code>" line.
            case "$f" in "$state/failed/"*) queued=$(tail -n +2 "$f") ;; *) queued=$(cat "$f") ;; esac
            [ "$queued" = "$desired" ] || fail "stale profile: $f"
            case "$f" in "$state/pending/"*|"$state/failed/"*)
                # A parked failure reads as pending here on purpose: the installer
                # waits for this exact line and treats any other as a hard failure.
                uid=${f##*/}
                if ready; then fail "registration pending for uid $uid"; fi
                echo "Piano Monitor: queued for first login of uid $uid" ;;
            "$state/done/"*)
                uid=${f##*/}
                if ready; then
                    set -- --verify-login-items
                    while IFS= read -r name; do [ -z "$name" ] || set -- "$@" "$name"; done < "$f"
                    user_app "$@" || fail "registration check failed for uid $uid"
                fi ;;
            esac
        done
        [ -f "$state/done/501" ] || [ -f "$state/pending/501" ] || [ -f "$state/failed/501" ] ||
            fail 'owner has no registration or queued request'
        exit 0
    fi
    uids=$(accounts) || fail 'cannot enumerate login accounts'
    for uid in $uids; do
        if [ -f "$state/done/$uid" ] && [ "$(cat "$state/done/$uid")" = "$desired" ] && [ ! -f "$state/started/$uid" ]; then
            rm -f "$state/pending/$uid"
            continue
        fi
        printf '%s\n' "$desired" > "$state/request.new"
        mv -f "$state/request.new" "$state/pending/$uid"
        rm -f "$state/failed/$uid"
    done ;;
--run)
    for f in "$state/pending"/*; do
        [ -f "$f" ] || continue
        uid=${f##*/}
        ready || continue
        set -- --configure-login-items
        while IFS= read -r name; do [ -z "$name" ] || set -- "$@" "$name"; done < "$f"
        : > "$state/started/$uid"
        result=$(user_app "$@") || { park "$f" "$uid" 'registration failed' $?; continue; }
        # The bundle CLI has exited before Launch Services looks for a running
        # instance. A failed first open is parked with the request and retried
        # at the next install or boot.
        if [ "$result" = main-enabled ] && ! grep -qx main "$state/done/$uid" 2>/dev/null; then
            launchctl asuser "$uid" sudo -H -u "#$uid" /usr/bin/open -g "$app" ||
                { park "$f" "$uid" 'first open failed' $?; continue; }
        fi
        mv -f "$f" "$state/done/$uid"
        rm -f "$state/started/$uid"
    done ;;
--revert)
    for f in "$state/started"/* "$state/done"/*; do
        [ -f "$f" ] || continue
        uid=${f##*/}
        ready || fail "log in as uid $uid before reverting its registrations"
        user_app --revert-login-items || fail "unregister failed for uid $uid"
        rm -f "$state/done/$uid" "$state/started/$uid"
    done
    rm -f "$state/pending/"* "$state/failed/"* ;;
esac
