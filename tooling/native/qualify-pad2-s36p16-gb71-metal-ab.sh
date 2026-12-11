#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# --check is a host preflight. --run is invoked locally as root on the prepared pad2.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
source "$here/qualify-pad2-s36p15-gb71-sg.sh"

read_ab_pins() {
    local extra
    read -r AB_STAGE_SUM < "$1"
    [[ $AB_STAGE_SUM =~ ^[0-9a-f]{64}$ ]] || return 1
    read -r NAM_SHA NAM_CD ICD_SHA ICD_CD DIRECT_SHA DIRECT_CD extra < <(sed -n '2p' "$1")
    [[ -z $extra && $NAM_SHA =~ ^[0-9a-f]{64}$ && $NAM_CD =~ ^[0-9a-f]{40}$ &&
       $ICD_SHA =~ ^[0-9a-f]{64}$ && $ICD_CD =~ ^[0-9a-f]{40}$ &&
       $DIRECT_SHA =~ ^[0-9a-f]{64}$ && $DIRECT_CD =~ ^[0-9a-f]{40}$ ]]
}

run_metal_pair() {
    local pro=$1 rc=0 phase
    local gb71_direct_compute
    for gb71_direct_compute in 0 1; do
        if [[ $gb71_direct_compute == 0 ]]; then phase=jump1-turnip; else phase=jump2-direct; fi
        printf '%s PIANO_METAL_DIRECT_COMPUTE=%s\n' "$phase" "$gb71_direct_compute"
        bench_phase "$phase" "$pro" --gpu Metal || rc=1
        verify_metal_workloads "$evidence/$phase.console.txt" || rc=1
    done
    return "$rc"
}

upload_metal_pair() {
    local phase url rc=0
    for phase in jump1-turnip jump2-direct; do
        if [[ -s $gb71_results_dir/$phase.gb7 ]] &&
           run_cli "$evidence/$phase.upload.txt" 120 --load "$gb71_results_dir/$phase.gb7" --upload &&
           url=$(grep -Eo 'https://browser[.]geekbench[.]com/v7/(gpu|compute)/[0-9]+' "$evidence/$phase.upload.txt" | tail -1); then
            printf '%s\n' "$url" > "$evidence/$phase.url"
            printf '%s url=%s\n' "$phase" "$url"
        else
            rc=1
        fi
    done
    return "$rc"
}

check_ab() {
    local parent out work
    parent=$(cd "$here/.." && pwd -P)
    if [[ ${parent##*/} == tooling ]]; then
        out="$(dirname "$parent")/out/step36p16"
    else
        out=$parent
    fi
    (cd "$out" && /usr/bin/shasum -a 256 -c qualification.SHA256SUMS)
    read_ab_pins "$out/scripts/gb71-metal-ab.pins"
    [[ $(sha "$out/ul-s36p16/live/staging/SHA256SUMS") == "$AB_STAGE_SUM" ]]
    (
        work=$(mktemp -d "$out/tmp/gb71-official.XXXXXXXX")
        trap 'rm -rf "$work"' EXIT
        /usr/bin/ditto -x -k "$out/benchmarks/$GB_ZIP" "$work"
        verify_gb_bundle "$work/Geekbench 7.app"
    )
    /bin/bash -n "$0"
    printf 'Host-only Step 3.6.16 Geekbench 7.1 Metal A/B preflight passed.\n'
}

cleanup_ab() {
    local rc=$?
    trap - EXIT
    trap '' INT TERM HUP
    stop_child "${cli_pid:+-$cli_pid}"
    stop_child "${sampler:-}"
    stop_child "${awake:-}"
    restore_settings >> "$evidence/restore-settings.log" 2>&1 || rc=1
    rmdir "$reservation" || rc=1
    printf 'Evidence retained in %s\n' "$evidence"
    exit "$rc"
}

run_ab() {
    [[ ${PIANO_TEST_NO_REAL_DEVICE:-0} != 1 ]] || fail 'Host-only mode is active.'
    [[ $# == 2 || ( $# == 3 && $3 == --no-upload ) ]] || fail 'Usage: --run ZIP PINS [--no-upload]'
    local zip=$1 pins=$2 mode=${3:-upload} pro=0 rc=0 gb71_results_dir
    local mem_min=24717201408
    [[ $EUID == 0 ]] || fail 'Run from the signed-in pad2 desktop with sudo.'
    [[ $("$SYSCTL" -n hw.memsize) -ge $mem_min ]] || fail 'pad2 memory floor failed.'
    AQUA_UID=$(/usr/bin/stat -f %u /dev/console)
    [[ $AQUA_UID -gt 0 ]] || fail 'An Aqua desktop session is required.'
    read_ab_pins "$pins" || fail 'Invalid release pins.'
    [[ $(sha "$STAGE/SHA256SUMS") == "$AB_STAGE_SUM" ]] || fail 'Install the Step 3.6.16 live stage first.'
    [[ $(sha "$zip") == "$GB_SHA" ]] || fail 'Official Geekbench 7.1 archive digest mismatch.'

    local reservation=/private/var/run/piano-gb71-metal-ab
    evidence=$(mktemp -d /private/var/tmp/piano-gb71-metal-ab.XXXXXXXX)
    spool=$evidence
    mkdir "$reservation" || fail 'A Metal A/B run already holds the local reservation.'
    sampler='' cli_pid='' awake=''
    trap cleanup_ab EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM HUP
    desktop_gate > "$evidence/desktop.txt"
    verify_macho "${NAM%/*}/libpiano_a830_direct.dylib" "$DIRECT_SHA" "$DIRECT_CD"
    /usr/bin/ditto -x -k "$zip" "$spool"
    verify_gb_bundle "$spool/Geekbench 7.app"
    cli="$spool/Geekbench 7.app/Contents/Resources/geekbench7"
    # The Aqua user needs to traverse the extraction directory to launch Geekbench.
    chmod 0711 "$spool"
    run_cli "$evidence/help.txt" 30 --help || :
    if grep -q -- '--no-upload' "$evidence/help.txt"; then pro=1; fi
    if [[ $mode == --no-upload && $pro == 0 ]]; then
        fail 'This Geekbench session does not support offline runs.'
    fi

    prepare_direct_wifi || fail 'Could not establish the direct Wi-Fi default route.'
    if [[ $mode == upload ]]; then
        /usr/bin/curl --noproxy '*' -fsS --max-time 8 https://www.cloudflare.com/cdn-cgi/trace \
            > "$evidence/sg-trace.txt" || fail 'Could not verify the Singapore Wi-Fi egress.'
        grep -qx 'loc=SG' "$evidence/sg-trace.txt" || fail 'The Wi-Fi egress is outside Singapore.'
        grep -E '^(colo|loc)=' "$evidence/sg-trace.txt"
    fi
    set_bench_power > "$evidence/bench-conditions.txt" 2>&1
    prepare_metal_leg >> "$evidence/bench-conditions.txt" 2>&1
    [[ $("$SYSCTL" -n "$PERF_MAX") == 1 && $("$SYSCTL" -n "$GPU_IDLE_HOLD") == 1500 ]] ||
        fail 'The requested performance lease and GPU idle hold did not take effect.'
    /usr/bin/caffeinate -di -w $$ &
    awake=$!
    printf 'utc\tphase\tuptime_ms\tc0_mhz\tc1_mhz\tc0_4320_ms\tc1_4320_ms\tc0_4320_delta_ms\tc1_4320_delta_ms\tprime_picks\tspill_picks\tprime_delta\tspill_delta\tskin_mC\tc0_hot_dC\tc1_hot_dC\tgpu_raw_dC\tgpu_filt_dC\n' > "$evidence/telemetry.tsv"
    if (( pro == 1 )); then
        # Geekbench runs as Aqua and creates the result files; the root journal stays private.
        gb71_results_dir="$evidence/results"
        mkdir "$gb71_results_dir"
        chown "$AQUA_UID" "$gb71_results_dir"
    fi
    run_metal_pair "$pro" || rc=1
    if (( pro == 1 )) && [[ $mode == upload ]]; then
        upload_metal_pair || rc=1
    fi
    return "$rc"
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    case "${1:-}:$#" in
        --check:1) check_ab ;;
        --run:*) shift; run_ab "$@" ;;
        *) printf 'Usage: %s --check | --run ZIP PINS [--no-upload]\n' "$0" >&2; exit 64 ;;
    esac
fi
