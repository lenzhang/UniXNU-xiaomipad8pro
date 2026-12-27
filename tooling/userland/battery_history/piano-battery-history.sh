#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos image/project-links.sh and image/disabled-jobs
# at 8ba1bacd308cd8c9f370867ffa0f331450a854c4. See UPSTREAM.
#
# Retire the system overrides once. Earlier Data volumes predate receipts.
# Recognize the old desktop set (build-desktop-images.sh, persistent-boot.md
# section 11.8) and the old two-job powerlog set. An isolated opt-out stays.
# Record the entire decision before changing either label, so a partial
# upgrade cannot lose the other half or take back a later owner choice.
set -eu
umask 077
db=/private/var/db/piano-userland/battery-history
jobs=/System/Library/LaunchDaemons
main=com.apple.PerfPowerServices
extended=com.apple.PerfPowerServicesExtended

snapshot() {
    overrides=$(launchctl print-disabled system) || return 1
    states=$(printf '%s\n' "$overrides" | awk '
        $2 == "=>" {
            gsub(/"/, "", $1)
            sub(/[,;]$/, "", $3)
            if ($3 == "disabled" || $3 == "true") print $1, "off"
            if ($3 == "enabled" || $3 == "false") print $1, "on"
        }
        /^[[:space:]]*}/ { complete = 1 }
        END { if (!complete) exit 1 }')
}

has_state() {
    printf '%s\n' "$states" | grep -qxF "$1 $2"
}

[ ! -f "$db/restored" ] || exit 0
snapshot
mkdir -p "$db"
trap 'rm -f "$db/pending.new"' EXIT
if [ ! -f "$db/pending" ]; then
    : > "$db/pending.new"
    if has_state "$main" off; then
        if has_state "$extended" off; then
            printf '%s\n' "$main" "$extended" > "$db/pending.new"
        elif has_state com.apple.watchdogd off && has_state com.apple.mobileactivationd off &&
             has_state com.apple.security.xprotectd off; then
            printf '%s\n' "$main" > "$db/pending.new"
        fi
    fi
    mv -f "$db/pending.new" "$db/pending"
fi

# Each enable stands on its own. If a later enable fails, the first label
# already belongs to the owner again. A cold launchd loads enabled jobs.
pending=0
result=0
for label in "$main" "$extended"; do
    grep -qxF "$label" "$db/pending" || continue
    [ ! -f "$db/$label" ] || continue
    target=system/$label
    if has_state "$label" off; then
        if ! launchctl enable "$target"; then
            pending=1
            continue
        fi
        snapshot
        if ! has_state "$label" on; then
            echo "$target did not enable" >&2
            pending=1
            continue
        fi
    fi
    : > "$db/$label"
    # launchd skipped a disabled plist at boot. Load it in this domain
    # without restarting a running service or forcing an on-demand start.
    if [ -f "$jobs/$label.plist" ] && ! launchctl print "$target" >/dev/null 2>&1; then
        launchctl bootstrap system "$jobs/$label.plist" || result=1
    fi
done
[ "$pending" = 0 ] || exit 1
mv -f "$db/pending" "$db/restored"
exit "$result"
