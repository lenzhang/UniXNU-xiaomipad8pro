#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run --check on the build host. An attended --run reserves pad2 for the whole session.
set -euo pipefail
export LC_ALL=C COPYFILE_DISABLE=1
umask 077

S32_UUID=6A4182C7-0D0C-3F53-8F6F-AAF61511394E
S3_SUMS=6e57301d5a90526a6c64d98e81d532a356979de68dc669eff5b913852e88491b
NAM_SHA=59070ea281e0216a846b2d01037abce38e4fc4941ea791fade04a4f0b47f2954
NAM_CD=a85f0206d77c3f03e2371383a6430d555617a298
ICD_SHA=64e9758693a33efe38e50f6526ed5bc397f4d2634cb1122820b7630a146fd81b
ICD_CD=bcb6d426099e3020620bedf95326b09bd1828d86
GB_SHA=9361240d2cf448d5f0833d8b86aa323b9ff5d2a8f73f3cd81b321271fe4a18a8
GB_CD=89979c67d229e4c91c3d20b6b628a4e13439d7e8
GB_ZIP=Geekbench-7.1.0-Mac.zip
NAM=/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal
STAGE=/private/var/piano/userland
STATE=/private/var/db/piano-userland
SYSCTL=/usr/sbin/sysctl
PMSET=/usr/bin/pmset
PROXY=http://127.0.0.1:7890
BOOT_ARGS=(data-persist=2 piano-arm-isa-report=1 piano-dpu-dyn-refresh=1 piano-oryon-prime-first=1
           piano-cpufreq-hispeed1=4320 piano-cdsp=0 piano-fastrpc=0 piano-gpu-fullopp=1)
BENCH_TUNABLES=(machdep.piano_cpufreq_fullopp=1 machdep.piano_cpufreq_perf=1
               machdep.piano_cpufreq_launch_clamp=0 machdep.piano_gpu_input_floor=1100
               machdep.piano_gpu_ac_floor=1100 machdep.piano_gpu_sweep_ceiling=1100)
AQUA_UID=501
SERIAL=private:pad2

fail() { echo "$*" >&2; exit 1; }
sha() { /usr/bin/shasum -a 256 "$1" | /usr/bin/cut -d ' ' -f 1; }
utc() { /bin/date -u '+%Y-%m-%dT%H:%M:%SZ'; }
valid_spool() { [[ $1 =~ ^/private/tmp/piano-s36p5\.[[:alnum:]]{8}$ ]]; }

verify_gb_bundle() {
    local app=$1 signature
    [[ $(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$app/Contents/Info.plist") == 7.1.0 ]]
    [[ $(/usr/libexec/PlistBuddy -c 'Print :CFBundleVersion' "$app/Contents/Info.plist") == 703456 ]]
    /usr/bin/codesign --verify --deep --strict \
        -R='anchor apple generic and certificate leaf[subject.OU] = "SRW94G4YYQ" and identifier "com.primatelabs.parkdale"' "$app"
    signature=$(/usr/bin/codesign -dvvv --arch arm64 "$app" 2>&1)
    grep -qx "CDHash=$GB_CD" <<< "$signature"
}

require_boot_arg() {
    local line=$1 spec=$2
    awk -v expected="$spec" '
        BEGIN { split(expected, kv, "=") }
        { for (i=1; i<=NF; i++) {
            split($i, word, "=")
            if (word[1] == kv[1]) last=$i
        } }
        END { exit !(last == expected) }
    ' <<< "$line"
}

wait_idle() {
    # install.lock persists as a file. Probe its advisory lock under root.
    local deadline=$((SECONDS + 180))
    while [[ -e $STATE/install.lock ]]; do
        if (exec 9>>"$STATE/install.lock"; /usr/bin/lockf -s -t 0 9); then return 0; fi
        (( SECONDS < deadline )) || return 1
        sleep 2
    done
}

apply_stage() {
    local bundle=$1 expected=$2 attempt deadline
    for attempt in {1..6}; do
        wait_idle || fail 'Timed out waiting for the userland installer lock.'
        if /bin/sh "$bundle/apply-update.sh" "$bundle/userland-update.tar" > "$evidence/apply-${bundle##*/}.log" 2>&1; then
            break
        fi
        if (( attempt == 6 )) || ! grep -q 'another install is active' "$evidence/apply-${bundle##*/}.log"; then
            cat "$evidence/apply-${bundle##*/}.log" >&2
            return 1
        fi
        sleep 2
    done
    deadline=$((SECONDS + 240))
    while (( SECONDS < deadline )); do
        if [[ $(sha "$STAGE/SHA256SUMS") == "$expected" ]] &&
           tail -n 3 "$STATE/live.log" | grep -q -- '--live done: ok'; then
            wait_idle || return 1
            tail -n 12 "$STATE/live.log" > "$evidence/live-${bundle##*/}.log"
            return 0
        fi
        sleep 2
    done
    tail -n 30 "$STATE/live.log" > "$evidence/live-${bundle##*/}.log" || :
    return 1
}

ram_gate() {
    local args value
    [[ $("$SYSCTL" -n hw.activecpu) == 8 ]]
    args=$("$SYSCTL" -n kern.piano_bootargs)
    printf '%s\n' "$args"
    for value in "${BOOT_ARGS[@]}"; do
        require_boot_arg "$args" "$value" || fail "Unexpected merged boot arguments for $value."
    done
    if value=$("$SYSCTL" -n machdep.piano_oryon_prime_first 2>/dev/null); then
        [[ $value == 1 ]] || fail "Unexpected Prime-first readback $value."
        printf 'machdep.piano_oryon_prime_first=%s\n' "$value"
    else
        echo 'Prime-first verified through the merged boot tunable and registered counters.'
    fi
    "$SYSCTL" machdep.piano_prime_pset_picks machdep.piano_prime_spill_picks
    "$SYSCTL" machdep.piano_cpufreq_state machdep.piano_gpu_state
}

verify_macho() {
    local path=$1 digest=$2 cdhash=$3 signature
    [[ $(sha "$path") == "$digest" ]] || fail "Unexpected SHA-256 for $path."
    signature=$(/usr/bin/codesign -dvvv --arch arm64e "$path" 2>&1) || return
    grep -qx "CDHash=$cdhash" <<< "$signature"
}

desktop_gate() {
    [[ $(/usr/bin/stat -f %u /dev/console) == "$AQUA_UID" ]]
    /bin/launchctl print "gui/$AQUA_UID" >/dev/null
    /usr/bin/pgrep -u "$AQUA_UID" -x Finder >/dev/null
    local windowserver
    windowserver=$(/usr/bin/pgrep -xo WindowServer)
    printf 'WindowServer PID %s\n' "$windowserver"
    verify_macho "$NAM" "$NAM_SHA" "$NAM_CD"
    verify_macho "${NAM%/*}/libvulkan_freedreno.dylib" "$ICD_SHA" "$ICD_CD"
    /usr/bin/vmmap -w "$windowserver" > "$evidence/windowserver.vmmap"
    grep -F "$NAM" "$evidence/windowserver.vmmap"
}

# A sample carries validity, both domains, 4320 MHz residency and temperatures.
# The c0 OPP table has no 4320 MHz bin. Its contribution is zero when reported.
telemetry_fields() {
    awk '
        function value(line,key,   f,n,i) {
            n=split(line,f,/[[:space:]]+/)
            for(i=1;i<=n;i++) if(index(f[i], key "=")==1) return substr(f[i],length(key)+2)
            return "NA"
        }
        function residency(line,   f,n,i,v) {
            v=value(line,"res_ms")
            if(v=="NA") return v
            n=split(v,f,",")
            for(i=1;i<=n;i++) if(index(f[i],"4320:")==1) return substr(f[i],6)
            return 0
        }
        NR==1 {
            n=split($0,part,"|")
            for(i=2;i<=n;i++) {
                if(part[i] ~ /^[[:space:]]*c0[[:space:]]/) c0=part[i]
                if(part[i] ~ /^[[:space:]]*c1[[:space:]]/) c1=part[i]
            }
            skin=value($0,"skin_valid")=="1" ? value($0,"skin_mC") : "NA"
            printf "%s %s %s %s %s %s %s %s ", value($0,"uptime_ms"), value(c0,"now_mhz"),
                   value(c1,"now_mhz"), residency(c0), residency(c1), skin,
                   value(c0,"hot_dC"), value(c1,"hot_dC")
        }
        NR==2 { print value($0,"raw_dC"), value($0,"filt_dC") }
    ' <<< "$1"$'\n'"$2"
}

delta() {
    if [[ $1 =~ ^[0-9]+$ && $2 =~ ^[0-9]+$ ]] && (( $1 >= $2 )); then
        printf '%s' "$(($1 - $2))"
    else
        printf 'NA'
    fi
}

sample_loop() {
    local phase=$1 stamp cpu gpu picks spill uptime f0 f1 r0 r1 skin die0 die1 gpu_raw gpu_filt
    local prev_picks=NA prev_spill=NA prev0=NA prev1=NA
    while :; do
        cpu=$("$SYSCTL" -n machdep.piano_cpufreq_state) || cpu=unavailable
        gpu=$("$SYSCTL" -n machdep.piano_gpu_state) || gpu=unavailable
        picks=$("$SYSCTL" -n machdep.piano_prime_pset_picks) || picks=NA
        spill=$("$SYSCTL" -n machdep.piano_prime_spill_picks) || spill=NA
        read -r uptime f0 f1 r0 r1 skin die0 die1 gpu_raw gpu_filt <<< "$(telemetry_fields "$cpu" "$gpu")"
        stamp=$(utc)
        (IFS=$'\t'; echo "$stamp$IFS$phase$IFS$uptime$IFS$f0$IFS$f1$IFS$r0$IFS$r1$IFS$(delta "$r0" "$prev0")$IFS$(delta "$r1" "$prev1")$IFS$picks$IFS$spill$IFS$(delta "$picks" "$prev_picks")$IFS$(delta "$spill" "$prev_spill")$IFS$skin$IFS$die0$IFS$die1$IFS$gpu_raw$IFS$gpu_filt") >> "$evidence/telemetry.tsv"
        printf '%s\t%s\tCPU\t%s\n%s\t%s\tGPU\t%s\n' "$stamp" "$phase" "$cpu" "$stamp" "$phase" "$gpu" >> "$evidence/telemetry-raw.tsv"
        prev0=$r0 prev1=$r1 prev_picks=$picks prev_spill=$spill
        sleep 2
    done
}

power_modes() {
    awk '
        /^Battery Power:/ { source="-b" }
        /^AC Power:/ { source="-c" }
        /^UPS Power:/ { source="-u" }
        source && $1 == "powermode" && $2 ~ /^[0-9]+$/ { print source, $2 }
    ' "$1"
}

save_settings() {
    local setting key value
    "$PMSET" -g custom > "$evidence/pmset-before.txt" || return
    power_modes "$evidence/pmset-before.txt" > "$spool/power.saved" || return
    [[ -s $spool/power.saved ]] || return
    for setting in "${BENCH_TUNABLES[@]}"; do
        key=${setting%%=*}
        value=$("$SYSCTL" -n "$key") || return
        [[ $value =~ ^[0-9]+$ ]] || return
        printf '%s %s\n' "$key" "$value"
    done > "$spool/sysctl.saved"
}

quiesce() {
    local volume value pid start state
    local indexing=()
    local process='/Visual Studio Code[^/]*[.]app/Contents/|(^|/)(Code Helper[^/]*|WallpaperAerialsExtension)([[:space:]]|$)'
    for volume in / /System/Volumes/Data; do
        value=$(/usr/bin/mdutil -s "$volume") || return
        printf '%s\n' "$value" >> "$evidence/spotlight-before.txt"
        if [[ $value == *'Indexing enabled.'* ]]; then indexing+=("$volume"); fi
    done
    for volume in ${indexing[@]+"${indexing[@]}"}; do
        printf '%s\n' "$volume" >> "$spool/spotlight.saved"
        /usr/bin/mdutil -i off "$volume" || return
    done
    while read -r pid; do
        [[ $pid =~ ^[1-9][0-9]*$ ]] || continue
        start=$(/bin/ps -p "$pid" -o lstart=) || continue
        state=$(/bin/ps -p "$pid" -o state=) || continue
        [[ $state != T* ]] || continue
        # Record the identity before stopping it so interrupted runs can resume it.
        printf '%s %s\n' "$pid" "$start" >> "$spool/processes.saved"
        /bin/kill -STOP "$pid" 2>/dev/null || :
    done < <(/usr/bin/pgrep -f "$process" || :)
}

set_bench_conditions() {
    local source setting power
    save_settings || fail 'Could not record power and CPU/GPU settings.'
    while read -r source _; do
        "$PMSET" "$source" powermode 2 || return
    done < "$spool/power.saved"
    power=$("$PMSET" -g) || return
    awk '$1 == "powermode" && $2 == 2 { found=1 } END { exit !found }' <<< "$power" || return
    for setting in "${BENCH_TUNABLES[@]}"; do
        "$SYSCTL" -w "$setting" || return
        [[ $("$SYSCTL" -n "${setting%%=*}") == "${setting#*=}" ]] || return
    done
    quiesce
}

restore_settings() {
    local rc=0 volume pid start current key value source
    if [[ -f $spool/processes.saved ]]; then
        while IFS=' ' read -r pid start; do
            current=$(/bin/ps -p "$pid" -o lstart=) || continue
            if [[ ${current#"${current%%[![:space:]]*}"} == "$start" ]]; then
                /bin/kill -CONT "$pid" 2>/dev/null || rc=1
            fi
        done < "$spool/processes.saved"
    fi
    if [[ -f $spool/spotlight.saved ]]; then
        while read -r volume; do
            /usr/bin/mdutil -i on "$volume" || rc=1
            value=$(/usr/bin/mdutil -s "$volume") || rc=1
            [[ $value == *'Indexing enabled.'* ]] || rc=1
        done < "$spool/spotlight.saved"
    fi
    if [[ -f $spool/sysctl.saved ]]; then
        while read -r key value; do
            "$SYSCTL" -w "$key=$value" || rc=1
            [[ $("$SYSCTL" -n "$key") == "$value" ]] || rc=1
        done < "$spool/sysctl.saved"
    fi
    if [[ -f $spool/power.saved ]]; then
        while read -r source value; do "$PMSET" "$source" powermode "$value" || rc=1; done < "$spool/power.saved"
        "$PMSET" -g custom > "$evidence/pmset-restored.txt" || rc=1
        cmp -s <(power_modes "$evidence/pmset-restored.txt") "$spool/power.saved" || rc=1
    fi
    if (( rc == 0 )); then
        rm -f "$spool/"{processes,spotlight,sysctl,power}.saved || rc=1
    fi
    return "$rc"
}

driver_evidence() {
    local label=$1 name
    {
        for name in state limits busy recovery refusals paged pt power_state fault_test fault_hold; do
            "$SYSCTL" "machdep.piano_gpu_$name" 2>&1 || :
        done
        "$SYSCTL" machdep.piano_cpufreq_state machdep.piano_cdsp_state machdep.piano_fastrpc_state 2>&1 || :
    } > "$evidence/$label-drivers.txt"
}

kernel_evidence() {
    local label=$1
    /sbin/dmesg > "$evidence/$label-dmesg.txt" 2>&1 || :
    /usr/bin/log show --last boot --style compact \
        --predicate 'process == "kernel" AND (eventMessage CONTAINS "piano-arm-isa:" OR eventMessage CONTAINS "PianoA830")' \
        > "$evidence/$label-kernel-log.txt" 2>&1 || :
    grep -h 'piano-arm-isa: cpu=' "$evidence/"{*-dmesg.txt,*-kernel-log.txt} |
        sort -u > "$evidence/piano-arm-isa.txt" || :
}

stop_child() {
    [[ -n $1 ]] || return 0
    kill -TERM -- "$1" 2>/dev/null || :
}

bench_cleanup() {
    local rc=$?
    trap - EXIT
    stop_child "${cli_pid:+-$cli_pid}"
    stop_child "${sampler:-}"
    stop_child "${awake:-}"
    if ! restore_settings >> "$evidence/restore-settings.log" 2>&1; then rc=1; fi
    driver_evidence after
    kernel_evidence after
    if ! grep -q 'midr=.*isar0=.*isar1=.*isar2=' "$evidence/piano-arm-isa.txt" ||
       ! grep -q 'pfr0=.*pfr1=' "$evidence/piano-arm-isa.txt"; then
        echo 'No guest ISA register lines were captured.' >&2
        rc=1
    fi
    exit "$rc"
}

run_cli() {
    local logfile=$1 deadline=$((SECONDS + $2)) status=0
    shift 2
    set -m
    /bin/launchctl asuser "$AQUA_UID" /usr/bin/sudo -H -u "#$AQUA_UID" /usr/bin/env \
        http_proxy="$PROXY" https_proxy="$PROXY" all_proxy="$PROXY" \
        HTTP_PROXY="$PROXY" HTTPS_PROXY="$PROXY" ALL_PROXY="$PROXY" no_proxy= NO_PROXY= \
        "$cli" "$@" > "$logfile" 2>&1 </dev/null &
    cli_pid=$!
    set +m
    while kill -0 "$cli_pid" 2>/dev/null; do
        if (( SECONDS >= deadline )); then
            stop_child "-$cli_pid"
            sleep 2
            kill -KILL -- "-$cli_pid" 2>/dev/null || :
            wait "$cli_pid" 2>/dev/null || :
            cli_pid=
            return 124
        fi
        sleep 1
    done
    wait "$cli_pid" || status=$?
    cli_pid=
    return "$status"
}

bench_phase() {
    local phase=$1 pro=$2 rc=0 url=''
    shift 2
    driver_evidence "$phase-before"
    sample_loop "$phase" &
    sampler=$!
    if (( pro == 1 )); then
        run_cli "$evidence/$phase.console.txt" 1200 "$@" --no-upload --save "$evidence/$phase.gb7" || rc=$?
    else
        run_cli "$evidence/$phase.console.txt" 1200 "$@" || rc=$?
    fi
    stop_child "$sampler"
    wait "$sampler" 2>/dev/null || :
    sampler=
    driver_evidence "$phase-after"
    url=$(grep -Eo 'https://browser[.]geekbench[.]com/v7/(cpu|gpu|compute)/[0-9]+' "$evidence/$phase.console.txt" | tail -1) || url=
    if [[ -n $url ]]; then
        printf '%s\n' "$url" > "$evidence/$phase.url"
        printf '%s url=%s\n' "$phase" "$url"
    fi
    printf '%s exit=%s\n' "$phase" "$rc"
    if (( pro == 1 )); then
        (( rc == 0 )) && [[ -s $evidence/$phase.gb7 ]]
    else
        (( rc == 0 ))
    fi
}

upload_results() {
    local phase route url
    for phase in cpu metal; do
        [[ -s $evidence/$phase.gb7 ]] || continue
        route=cpu
        if [[ $phase == metal ]]; then route=gpu; fi
        if ! run_cli "$evidence/$phase.upload.txt" 120 --load "$evidence/$phase.gb7" --upload; then
            return 1
        fi
        url=$(grep -Eo "https://browser[.]geekbench[.]com/v7/$route/[0-9]+" "$evidence/$phase.upload.txt" | tail -1) || url=
        [[ -n $url && ${url##*/} =~ ^[1-9][0-9]*$ ]] || return 1
        printf '%s\n' "$url" > "$evidence/$phase.url"
        printf '%s url=%s\n' "$phase" "$url"
    done
}

bench() {
    local upload=$1 rc=0 pro=0
    sampler='' cli_pid='' awake=''
    trap bench_cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM HUP
    [[ $(sha "$spool/$GB_ZIP") == "$GB_SHA" ]]
    /usr/bin/ditto -x -k "$spool/$GB_ZIP" "$spool"
    verify_gb_bundle "$spool/Geekbench 7.app"
    cli="$spool/Geekbench 7.app/Contents/Resources/geekbench7"
    run_cli "$evidence/help.txt" 30 --help || :
    if grep -q -- '--no-upload' "$evidence/help.txt"; then
        pro=1
    fi
    printf 'geekbench7 pro_mode=%s\n' "$pro"
    if [[ $upload == upload ]]; then
        printf 'Geekbench CLI HTTP(S) proxy %s\n' "$PROXY" > "$evidence/proxy.txt"
        /usr/bin/nc -z -w 4 127.0.0.1 7890 >> "$evidence/proxy.txt" 2>&1 ||
            fail 'The Singapore proxy at 127.0.0.1:7890 is unavailable on pad2.'
    elif (( pro == 0 )); then
        fail 'Geekbench Pro is required for --no-upload.'
    fi
    set_bench_conditions > "$evidence/bench-conditions.txt" 2>&1 ||
        fail 'Could not configure or verify High Power, CPU/GPU settings, and workload quiescence.'
    driver_evidence before
    /usr/bin/caffeinate -di -w $$ &
    awake=$!
    cd "$evidence"
    printf 'utc\tphase\tuptime_ms\tc0_mhz\tc1_mhz\tc0_4320_ms\tc1_4320_ms\tc0_4320_delta_ms\tc1_4320_delta_ms\tprime_picks\tspill_picks\tprime_delta\tspill_delta\tskin_mC\tc0_hot_dC\tc1_hot_dC\tgpu_raw_dC\tgpu_filt_dC\n' > telemetry.tsv
    run_cli "$evidence/sysinfo.txt" 90 --sysinfo || rc=1
    run_cli "$evidence/gpu-list.txt" 90 --gpu-list || :
    bench_phase cpu "$pro" --cpu || rc=1
    bench_phase metal "$pro" --gpu Metal || rc=1
    if (( pro == 1 )) && [[ $upload == upload ]]; then
        if ! upload_results; then
            echo 'Upload through the Singapore proxy was incomplete. Local results and upload logs are retained.'
            rc=1
        fi
    fi
    return "$rc"
}

tablet_main() {
    local action=$1 ram_uuid=$4 extra=${5:-}
    spool=$2 stage_sums=$3 evidence="$2/evidence"
    [[ $(id -u) == 0 && $("$SYSCTL" -n kern.uuid) == "$ram_uuid" ]] || fail 'Expected root on the packaged Step 3.6.5 RAM boot.'
    valid_spool "$spool" && [[ -d $spool && ! -L $spool ]] || fail 'Invalid tablet spool.'
    case "$action" in
        apply)
            ram_gate > "$evidence/ram-gate.txt"
            kernel_evidence boot
            [[ $(sha "$STAGE/SHA256SUMS") == "$S3_SUMS" ]] || fail 'Expected the s3 userland on the resumed store.'
            touch "$spool/apply-attempted"
            apply_stage "$spool/s36p5" "$stage_sums"
            ;;
        desktop) desktop_gate ;;
        bench) bench "$extra" ;;
        restore)
            local settings_rc=0
            restore_settings >> "$evidence/restore-settings.log" 2>&1 || settings_rc=1
            if [[ -e $spool/apply-attempted ]]; then
                apply_stage "$spool/s3" "$S3_SUMS" || fail 's3 reinstall or live verification failed.'
            fi
            [[ $(sha "$STAGE/SHA256SUMS") == "$S3_SUMS" ]] || fail 's3 stage digest differs.'
            return "$settings_rc"
            ;;
        *) fail 'Unknown tablet action.' ;;
    esac
}

remote() { timeout "$1" /tmp/pssh.sh pad2 "${@:2}"; }

rs() {
    local limit=$1 quoted
    printf -v quoted '%q' "$2"
    remote "$limit" "exec sudo -S -p '' /bin/bash -c $quoted" < "$secret"
}

worker() {
    local limit=$1 action=$2 extra=${3:-}
    rs "$limit" "exec /usr/bin/lockf -t 90 '$spool/worker.lock' /bin/bash '$spool/qualify.sh' --tablet '$action' '$spool' '$stage_sums' '$ram_uuid' '$extra'"
}

wait_for() {
    local window=$1 command=$2 deadline=$((SECONDS + $1))
    until remote 20 "$command" >/dev/null 2>&1 </dev/null; do
        (( SECONDS < deadline )) || { echo "Timed out after ${window}s waiting for pad2." >&2; return 1; }
        sleep 3
    done
}

desk_login() {
    # Give macOS auto-login up to 35s to finish passively before injecting HID keys.
    wait_for 35 "test \"\$(stat -f %u /dev/console)\" = '$AQUA_UID' && pgrep -u '$AQUA_UID' -x Finder" || :
    /bin/bash "$repo/tooling/native/desk-login.sh" --uid "$AQUA_UID" --secret "$secret" \
        --device /dev/cu.usbmodemPIANOprivate:pad25 --ssh '/tmp/pssh.sh pad2' --timeout 300 ||
        /bin/bash "$repo/tooling/native/desk-login.sh" --uid "$AQUA_UID" --secret "$secret" \
            --device /dev/cu.usbmodemPIANOprivate:pad25 --ssh '/tmp/pssh.sh pad2' --timeout 300
}

in_abl() { fastboot -s "$SERIAL" devices 2>/dev/null | awk -v s="$SERIAL" 'tolower($1)==s && $2=="fastboot" {found=1} END {exit !found}'; }

park_pad2() {
    if in_abl; then return 0; fi
    python3 "$repo/tooling/native/usb-console.py" --serial private:pad2 --capture 10 \
        --send 'reset fastboot' --log-dir "$run/park" || :
    local deadline=$((SECONDS + 90))
    until in_abl; do
        (( SECONDS < deadline )) || return 1
        sleep 2
    done
}

finish() {
    local status=$?
    trap - EXIT
    trap '' INT TERM HUP
    if [[ -n $spool && $worker_ready == 1 ]]; then
        local restored=1
        if ! worker 480 restore > "$run/restore.log" 2>&1; then
            restored=0
        fi
        rs 30 "chmod -R a+rX '$spool/evidence' 2>/dev/null || :" >/dev/null 2>&1 || :
        if remote 90 "tar -cf - -C '$spool' evidence" > "$run/evidence.tar"; then
            tar -xf "$run/evidence.tar" -C "$run" || status=1
        else
            status=1
        fi
        if [[ $restored == 1 ]]; then
            rs 60 "rm -rf -- '$spool' && /bin/sync" || status=1
        else
            echo "Recovery needs attention. Pad2 is in RAM with the spool at $spool. See $run/restore.log." >&2
            exit 1
        fi
    elif [[ -n $spool ]]; then
        rs 30 "rm -rf -- '$spool'" || status=1
    fi
    if [[ $boot_started == 1 ]]; then
        if in_abl; then
            fastboot -s "$SERIAL" reboot >> "$run/reboot.log" 2>&1 || status=1
        else
            rs 25 "[[ \$(/usr/bin/shasum -a 256 '$STAGE/SHA256SUMS' | cut -d ' ' -f 1) == '$S3_SUMS' ]] && /sbin/shutdown -r now" >> "$run/reboot.log" 2>&1 || :
        fi
        if ! wait_for 300 "test \"\$(sysctl -n kern.uuid)\" = '$S32_UUID' &&
            test \"\$(sysctl -n kern.bootsessionuuid)\" != '$pre_boot' &&
            test \"\$(shasum -a 256 '$STAGE/SHA256SUMS' | cut -d ' ' -f 1)\" = '$S3_SUMS'"; then
            echo "Installed Step 3.2 and s3 were not confirmed. Pad2 reservation retained." >&2
            exit 1
        elif ! desk_login >> "$run/desk-login-return.log" 2>&1; then
            status=1
        else
            remote 25 '/usr/sbin/sysctl kern.uuid kern.bootsessionuuid; stat -f %u /dev/console' >> "$run/reboot.log" || status=1
        fi
    fi
    rm -f "$lock/owner" && rmdir "$lock" || status=1
    printf 'Qualification status %s. Evidence %s\n' "$status" "$run"
    exit "$status"
}

host_main() {
    local action=${1:-} upload=${2:-upload}
    local out kit image pins old_pid
    # EXIT handlers can run after host_main returns.
    spool='' pre_boot='' boot_started=0 worker_ready=0
    case "$action:$upload:$#" in
        --check:upload:1|--run:upload:1) ;;
        --run:--no-upload:2) upload=offline ;;
        *) printf 'Usage: %s --check | --run [--no-upload]\n' "$0" >&2; return 64 ;;
    esac
    out=$(cd "$(dirname "$0")/.." && pwd -P)
    repo=$(cd "$out/../.." && pwd -P)
    kit="$out/inst-s36p5"
    image="$out/ram-s36p5-gb71-pad2-auto/boot-piano-macos-ram-A-bundled.img"
    pins="$kit/pins.json"
    stage_sums=$(/usr/bin/plutil -extract stage_sums_sha256 raw -o - "$pins")
    [[ $stage_sums =~ ^[0-9a-f]{64}$ ]] || fail 'Invalid staged userland digest.'
    (cd "$out" && /usr/bin/shasum -a 256 -c qualification.SHA256SUMS)
    [[ $(sha "$out/benchmarks/$GB_ZIP") == "$GB_SHA" ]]
    /bin/bash -n "$0"
    ram_uuid=$(/usr/bin/dwarfdump --uuid "$out/K-s36p5.macho" | awk 'NR == 1 { print $2 }')
    [[ $ram_uuid =~ ^[[:xdigit:]-]+$ ]] || fail 'Missing RAM kernel UUID.'
    local arg requirements=(--require-auto-boot)
    for arg in "${BOOT_ARGS[@]}"; do requirements+=(--require-boot-arg "$arg"); done
    python3 -I "$repo/tooling/bootimg/verify-ram-images.py" "${requirements[@]}" \
        --fd "$kit/fd/fd-s36p5.fd" --dtb "$HOME/piano-build/inputs/piano-boot.dtb" \
        --reference "$HOME/piano-build/inputs/ubuntu-boot-ram-maintenance.img" \
        --desktop-archive "$out/ul-s36p5/live/userland-update.tar" \
        "$(dirname "$image")/build-A-bundled.json" "$image"
    python3 -I "$repo/tooling/persist/check-fastrpc-boot-pair.py" --fd "$kit/fd/fd-s36p5.fd" \
        --adt "$out/ram-inputs/pad2.adt" --boot-image "$image"
    if [[ $action == --check ]]; then
        echo 'Host-only Geekbench qualification preflight passed.'
        return 0
    fi

    [[ ${PIANO_TEST_NO_REAL_DEVICE:-0} != 1 ]] || fail 'Host-only mode is active.'
    local common_git
    common_git=$(git -C "$repo" rev-parse --path-format=absolute --git-common-dir)
    secret=${PIANO_LOGIN_SECRET_FILE:-$(dirname "$common_git")/private/login.secret} # privacy-scan: ok (local credential path only)
    [[ -s $secret ]] || fail 'The desk-login credential is unavailable.'
    run=$(mktemp -d "$out/logs/pad2-s36p5-gb71.XXXXXXXX")
    lock=/tmp/pad2.lock
    mkdir "$lock" 2>/dev/null || fail 'Pad2 is reserved by another run.'
    trap finish EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM HUP
    printf 'Step 3.6.5 Geekbench 7.1, PID %s, %s\n' "$$" "$run" > "$lock/owner"
    pre_boot=$(remote 40 "test \"\$(sysctl -n kern.uuid)\" = '$S32_UUID' &&
        test \"\$(shasum -a 256 '$STAGE/SHA256SUMS' | cut -d ' ' -f 1)\" = '$S3_SUMS' &&
        sysctl -n kern.bootsessionuuid") || fail 'Expected the installed step3.2 and s3 pair before RAM boot.'
    [[ $pre_boot =~ ^[[:xdigit:]-]+$ ]] || fail 'Unexpected boot session UUID.'
    boot_started=1
    park_pad2
    timeout 180 fastboot -s "$SERIAL" boot "$image" > "$run/fastboot.log" 2>&1
    wait_for 240 "test \"\$(sysctl -n kern.uuid)\" = '$ram_uuid' &&
        test \"\$(sysctl -n kern.bootsessionuuid)\" != '$pre_boot'"
    desk_login > "$run/desk-login.log" 2>&1
    local allocated
    allocated=$(remote 40 'umask 077; mktemp -d /private/tmp/piano-s36p5.XXXXXXXX') || fail 'Could not allocate the pad2 spool.'
    valid_spool "$allocated" || fail 'Invalid pad2 spool.'
    spool=$allocated
    local transfer
    transfer=$(mktemp -d "$run/transfer.XXXXXXXX")
    mkdir -p "$transfer"/{evidence,s3,s36p5}
    cp -c "$0" "$transfer/qualify.sh"
    cp -c "$out/benchmarks/$GB_ZIP" "$transfer/"
    cp -c "$kit/rollback-userland/pad2/"{apply-update.sh,userland-update.tar} "$transfer/s3/"
    cp -c "$out/ul-s36p5/live/"{apply-update.sh,userland-update.tar} "$transfer/s36p5/"
    (cd "$transfer" && shasum -a 256 qualify.sh "$GB_ZIP" {s3,s36p5}/{apply-update.sh,userland-update.tar} > SHA256SUMS)
    tar -cf - -C "$transfer" . | remote 600 "tar -xpf - -C '$spool'"
    remote 120 "cd '$spool' && shasum -a 256 -c SHA256SUMS"
    rm -rf -- "$transfer"
    worker_ready=1
    worker 600 apply > "$run/apply.log" 2>&1 || fail 'Live userland apply failed.'
    # WindowServer may still have the predecessor NAM mapped after the live apply.
    old_pid=$(remote 20 '/usr/bin/pgrep -xo WindowServer') || fail 'WindowServer PID unavailable.'
    [[ $old_pid =~ ^[1-9][0-9]*$ ]] || fail 'Unexpected WindowServer PID.'
    rs 30 "/bin/launchctl kickstart -k system/com.apple.WindowServer || /bin/kill -TERM $old_pid" || :
    wait_for 180 "pid=\$(pgrep -xo WindowServer) && test \"\$pid\" != '$old_pid'"
    desk_login > "$run/desk-login-restart.log" 2>&1
    worker 180 desktop > "$run/desktop.log" 2>&1
    worker 3300 bench "$upload" 2>&1 | tee "$run/bench.log"
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    if [[ ${1:-} == --tablet ]]; then
        shift
        tablet_main "$@"
    else
        host_main "$@"
    fi
fi
