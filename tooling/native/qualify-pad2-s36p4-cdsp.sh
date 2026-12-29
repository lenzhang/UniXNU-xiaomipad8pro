#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copy into the step36p4 kit scripts directory before running.
set -euo pipefail
export LC_ALL=C COPYFILE_DISABLE=1
umask 077

out=$(cd "$(dirname "$0")/.." && pwd -P)
repo=$(cd "$out/../.." && pwd -P)
image="$out/ram-s36p4-cdsp-pad2/boot-piano-macos-ram-A-bundled.img"
lock=/tmp/pad2.lock
serial=private:pad2
dsp_dir=/private/var/tmp/piano-s36p4-dsp
installed_uuid=6A4182C7-0D0C-3F53-8F6F-AAF61511394E
s3_sums=6e57301d5a90526a6c64d98e81d532a356979de68dc669eff5b913852e88491b

fail() { printf '%s\n' "$*" >&2; exit 1; }
remote() { timeout "$1" /tmp/pssh.sh pad2 "${@:2}"; }
desk_login() {
    local login="$repo/tooling/native/desk-login.sh" state_rc=0
    # shellcheck disable=SC2016  # The console UID is evaluated on pad2.
    local aqua='test "$(/usr/bin/stat -f %u /dev/console)" = 501 &&
        /bin/launchctl print gui/501 >/dev/null &&
        /usr/bin/pgrep -u 501 -x Finder >/dev/null &&
        /usr/bin/pgrep -x WindowServer >/dev/null'
    timeout 15 /bin/bash "$login" --state --uid 501 --ssh '/tmp/pssh.sh pad2' || state_rc=$?
    case "$state_rc" in
        0|3) wait_remote 30 "$aqua" ;;
        4)
            (cd "$repo" && DESK_LOGIN_BRIGHTEN=18 timeout 120 /bin/bash "$login" --now --timeout 110 --uid 501 \
                --device /dev/cu.usbmodemPIANOprivate:pad25 --secret "$secret" --ssh '/tmp/pssh.sh pad2') &&
                wait_remote 30 "$aqua"
            ;;
        *)
            # Finder may still be starting. Wait for Aqua without typing or using the camera.
            wait_remote 30 "$aqua"
            ;;
    esac
}

root() {
    local quoted
    printf -v quoted '%q' "$2"
    remote "$1" "exec sudo -S -p '' /bin/bash -c $quoted" < "$secret"
}

wait_remote() {
    local deadline=$((SECONDS + $1))
    until remote 20 "$2" </dev/null; do
        (( SECONDS < deadline )) || return 1
        sleep 3
    done
}

in_fastboot() {
    fastboot -s "$serial" devices 2>/dev/null |
        awk -v serial="$serial" 'tolower($1) == serial && $2 == "fastboot" { found = 1 } END { exit !found }'
}

park_pad2() {
    if in_fastboot; then return 0; fi
    python3 "$repo/tooling/native/usb-console.py" --serial private:pad2 --capture 10 \
        --send 'reset fastboot' --log-dir "$run/park-$1" || :
    local deadline=$((SECONDS + 90))
    until in_fastboot; do
        (( SECONDS < deadline )) || return 1
        sleep 2
    done
}

check_host() {
    /bin/bash -n "$0"
    (cd "$out" && /usr/bin/shasum -a 256 -c qualification.SHA256SUMS)
    /usr/bin/codesign --verify --strict "$out/tools/fastrpc-probe"
    /usr/bin/codesign --verify --strict "$out/tools/libcdsprpc.dylib"
    python3 -I "$repo/tooling/persist/check-fastrpc-boot-pair.py" \
        --adt "$out/ram-inputs/pad2.adt" --fd "$out/fd-s36p4/fd-s36p4.fd" --boot-image "$image"
    echo 'Host-only CDSP qualification preflight passed.'
}

record_drivers() {
    root 25 '/usr/sbin/sysctl -n machdep.piano_cdsp_state machdep.piano_fastrpc_state'
}

wait_drivers() {
    local deadline=$((SECONDS + 180)) state
    while :; do
        if state=$(record_drivers 2>> "$run/drivers.log"); then
            printf '%s\n%s\n' "$(date -u +%FT%TZ)" "$state" >> "$run/drivers.log"
            if grep -Eq '^piano-cdsp .* up=1([[:space:]]|$)' <<< "$state" &&
               grep -Eq '^piano-fastrpc .* up=1([[:space:]]|$)' <<< "$state"; then
                return 0
            fi
        fi
        (( SECONDS < deadline )) || return 1
        sleep 3
    done
}

finish() {
    local status=$? recovered=1
    trap - EXIT
    trap '' INT TERM HUP
    if [[ $dsp_owned == 1 ]]; then
        if ! root 25 "/bin/rm -f '$dsp_dir/libcalculator_skel.so' && /bin/rmdir '$dsp_dir'" >> "$run/cleanup.log" 2>&1; then
            status=1
            printf 'Could not remove the DSP fixture from %s.\n' "$dsp_dir" >&2
        fi
    fi
    if [[ -n $spool ]]; then
        remote 25 "/bin/rm -rf -- '$spool'" >> "$run/cleanup.log" 2>&1 || status=1
    fi
    if [[ $boot_started == 1 ]]; then
        if ! remote 20 "$returned" </dev/null >> "$run/return.log" 2>&1; then
            if ! in_fastboot; then
                root 25 '/sbin/shutdown -r now' >> "$run/return.log" 2>&1 || :
                if ! wait_remote 80 "$returned" >> "$run/return.log" 2>&1; then
                    park_pad2 return >> "$run/return.log" 2>&1 || :
                fi
            fi
            if in_fastboot; then
                timeout 60 fastboot -s "$serial" reboot >> "$run/return.log" 2>&1 || :
            fi
        fi
        if ! wait_remote 300 "$returned" >> "$run/return.log" 2>&1; then
            recovered=0
            status=1
            echo 'Installed step3.2 and s3 were not confirmed. The pad2 lock was retained.' >&2
        fi
    fi
    if [[ $recovered == 1 ]]; then
        /bin/rm -f "$lock/owner" && /bin/rmdir "$lock" || status=1
    fi
    printf 'Qualification exit %s. Evidence %s\n' "$status" "$run"
    exit "$status"
}

case "${1:-}:$#" in
    --check:1) check_host; exit ;;
    --run:1) ;;
    *) printf 'Usage: %s --check | --run\n' "$0" >&2; exit 64 ;;
esac
[[ ${PIANO_TEST_NO_REAL_DEVICE:-0} != 1 ]] || fail 'Host-only mode is active.'
check_host
ram_uuid=$(/usr/bin/dwarfdump --uuid "$out/K-s36p4.macho" | awk 'NR == 1 { print $2 }')
[[ $ram_uuid =~ ^[[:xdigit:]-]+$ ]] || fail 'Missing RAM kernel UUID.'
[[ -x /tmp/pssh.sh ]] || fail 'Pad2 SSH helper is unavailable.'
command -v timeout >/dev/null || fail 'The host timeout utility is unavailable.'
command -v fastboot >/dev/null || fail 'The host fastboot utility is unavailable.'
common_git=$(git -C "$repo" rev-parse --path-format=absolute --git-common-dir)
secret="$(dirname "$common_git")/private/login.secret"
[[ -s $secret ]] || fail 'The pad2 sudo credential is unavailable.'
run=$(mktemp -d "$out/logs/pad2-cdsp.XXXXXXXX")
spool='' boot_started=0 dsp_owned=0 returned=''
mkdir "$lock" 2>/dev/null || fail 'Pad2 is reserved by another run.'
trap finish EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP
printf 'step3.6.4 pad2 CDSP qualification, PID %s, %s\n' "$$" "$run" > "$lock/owner"

installed="test \"\$(sysctl -n kern.uuid)\" = '$installed_uuid' &&
    test \"\$(shasum -a 256 /private/var/piano/userland/SHA256SUMS | cut -d ' ' -f 1)\" = '$s3_sums'"
pre_boot=$(remote 30 "$installed && sysctl -n kern.bootsessionuuid" </dev/null) ||
    fail 'Start from installed step3.2 with the s3 userland stage.'
[[ $pre_boot =~ ^[[:xdigit:]-]+$ ]] || fail 'Pad2 returned an invalid boot session UUID.'
returned="$installed && test \"\$(sysctl -n kern.bootsessionuuid)\" != '$pre_boot' &&
    sysctl kern.uuid kern.bootsessionuuid"
boot_started=1
park_pad2 boot > "$run/park.log" 2>&1 || fail 'Pad2 did not enter fastboot.'
timeout 180 fastboot -s "$serial" boot "$image" > "$run/boot.log" 2>&1
wait_remote 240 "test \"\$(sysctl -n kern.uuid)\" = '$ram_uuid' &&
    test \"\$(sysctl -n kern.bootsessionuuid)\" != '$pre_boot' &&
    sysctl kern.uuid kern.bootsessionuuid kern.piano_bootargs" > "$run/ram.log" 2>&1 ||
    fail 'The step3.6.4 RAM boot did not come up.'
for arg in data-persist=2 piano-cdsp=1 piano-fastrpc=1 "piano-fastrpc-libdir=$dsp_dir"; do
    grep -Eq "(^|[[:space:]])$arg([[:space:]]|$)" "$run/ram.log" || fail "Missing effective boot argument $arg."
done

desk_login > "$run/desktop.log" 2>&1 || fail 'Pad2 Aqua session did not become ready.'

allocated=$(remote 30 'umask 077; mktemp -d /private/tmp/piano-s36p4.XXXXXXXX' </dev/null)
[[ $allocated =~ ^/private/tmp/piano-s36p4\.[[:alnum:]]{8}$ ]] || fail 'Unexpected pad2 staging directory.'
spool=$allocated
tar -cf - -C "$out/tools" fastrpc-probe libcdsprpc.dylib libcalculator_skel.so |
    remote 60 "tar -xf - -C '$spool'"
awk '$2 ~ /^tools\/(fastrpc-probe|libcdsprpc\.dylib|libcalculator_skel\.so)$/ {
    sub(/^tools\//, "", $2); print $1 "  " $2
}' "$out/qualification.SHA256SUMS" |
    remote 30 "cd '$spool' && shasum -a 256 -c -" > "$run/transfer.log"
root 25 "/bin/mkdir -m 0755 '$dsp_dir'"
dsp_owned=1
root 25 "/usr/bin/install -m 0644 '$spool/libcalculator_skel.so' '$dsp_dir/libcalculator_skel.so'"

wait_drivers || fail 'CDSP and FastRPC did not both reach up=1.'
remote 120 "cd '$spool' && ./fastrpc-probe calculator" </dev/null 2>&1 | tee "$run/probe.log"
grep -Fxq 'calculator_add(2, 3) = 5' "$run/probe.log"
record_drivers > "$run/after-probe.log"
remote 20 '/usr/sbin/ioreg -p IODeviceTree -n chosen -d1 -w0' </dev/null |
    grep '"piano-fastrpc-dma"' > "$run/loader-dma.log"
python3 -I - "$run/loader-dma.log" "$run/after-probe.log" <<'PYTHON'
from pathlib import Path
import re
import struct
import sys

loader, state = (Path(path).read_text() for path in sys.argv[1:])
region = re.search(r'"piano-fastrpc-dma"\s*=\s*<([\da-f]{32})', loader, re.I)
pool = re.search(r'^pool base=(0x[\da-f]+) bytes=(0x[\da-f]+)\b', state, re.I | re.M)
if not region or not pool:
    sys.exit('FastRPC loader reservation or driver pool was absent.')
base, size = struct.unpack('<QQ', bytes.fromhex(region[1]))
if (base, size) != tuple(int(field, 16) for field in pool.groups()) or not (
    0 < base and size == 25 * 1024**2 and base + size <= 1 << 32
):
    sys.exit('FastRPC driver pool did not use the loader-owned 25 MiB region below 4 GiB.')
print(f'FastRPC driver used the loader reservation at {base:#x} ({size >> 20} MiB).')
PYTHON
echo 'Pad2 CDSP and FastRPC are up and calculator returned 5.'
