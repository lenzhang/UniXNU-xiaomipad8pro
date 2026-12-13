#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run --check on the build host. An attended --run reserves pad2 for the whole session.
set -euo pipefail
export LC_ALL=C COPYFILE_DISABLE=1
umask 077

INSTALLED_UUID=F5DCE1E9-2685-3463-9A4D-3818191AD384
INSTALLED_SUMS=ed5d1ddbbc5bf1ed4d280c54d3225fd116db168b64427f75d076589d2ea594af
GB_SHA=9361240d2cf448d5f0833d8b86aa323b9ff5d2a8f73f3cd81b321271fe4a18a8
GB_CD=89979c67d229e4c91c3d20b6b628a4e13439d7e8
GB_ZIP=Geekbench-7.1.0-Mac.zip
NAM=/private/var/ngpu/app-library/Frameworks/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal
STAGE=/private/var/piano/userland
STATE=/private/var/db/piano-userland
SYSCTL=/usr/sbin/sysctl
PMSET=/usr/bin/pmset
NET=/usr/sbin/networksetup
BOOT_ARGS=(data-persist=2 piano-arm-isa-report=1 piano-dpu-dyn-refresh=1 piano-oryon-prime-first=1
           piano-cpufreq-hispeed1=4320 piano-cdsp=0 piano-fastrpc=0)
lane=${PIANO_S36P15_LANE:-gb71}
case "$lane" in
    gb71) ;;
    cdsp)
        BOOT_ARGS=(data-persist=2 piano-cdsp=1 piano-fastrpc=1
                   piano-fastrpc-libdir=/private/var/piano/npu-dsp piano-fastrpc-trace=1)
        ;;
    *) printf 'Unknown qualification lane: %s\n' "$lane" >&2; exit 64 ;;
esac
CPU_TUNABLES=(machdep.piano_cpufreq_fullopp=1 machdep.piano_cpufreq_perf=1
             machdep.piano_cpufreq_perf_tick_ms=5 machdep.piano_cpufreq_launch_clamp=0)
METAL_TUNABLES=(machdep.piano_gpu_input_floor=1100 machdep.piano_gpu_ac_floor=1100
               machdep.piano_gpu_idle_votes=0 machdep.piano_gpu_sweep_ceiling=1100
               machdep.piano_gpu_ext_inflight=2 machdep.piano_gpu_fence_event=1)
PERF_MAX=machdep.piano_cpufreq_perf_max
GPU_IDLE_HOLD=machdep.piano_gpu_ac_idle_hold_ms
PS=/bin/ps
PGREP=/usr/bin/pgrep
MDUTIL=/usr/bin/mdutil
BENCH_KILL=/bin/kill
AQUA_UID=501
SERIAL=private:pad2

fail() { echo "$*" >&2; exit 1; }
sha() { /usr/bin/shasum -a 256 "$1" | /usr/bin/cut -d ' ' -f 1; }
utc() { /bin/date -u '+%Y-%m-%dT%H:%M:%SZ'; }
valid_spool() { [[ $1 =~ ^/private/tmp/piano-s36p15\.[[:alnum:]]{8}$ ]]; }

read_metal_pins() {
    local extra
    read -r NAM_SHA NAM_CD ICD_SHA ICD_CD extra < "$1"
    [[ $NAM_SHA =~ ^[0-9a-f]{64}$ && $NAM_CD =~ ^[0-9a-f]{40}$ &&
       $ICD_SHA =~ ^[0-9a-f]{64}$ && $ICD_CD =~ ^[0-9a-f]{40}$ && -z $extra ]]
}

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
    awk '{ for (i = 1; i <= NF; i++) if ($i == "piano-gpu-fullopp=1") exit 1 }' <<< "$args" ||
        fail 'Unexpected piano-gpu-fullopp=1 in the merged boot arguments.'
    "$SYSCTL" machdep.piano_gpu_input_floor
    (( $("$SYSCTL" -n machdep.piano_gpu_input_floor) > 0 )) || fail 'PianoA830 S10 DCVS did not start (input_floor=0).'
    if [[ $lane == cdsp ]]; then return 0; fi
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
    grep -F 'NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal' "$evidence/windowserver.vmmap"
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

set_bench_power() {
    local source power
    "$PMSET" -g custom > "$evidence/pmset-before.txt" || return
    power_modes "$evidence/pmset-before.txt" > "$spool/power.saved" || return
    [[ -s $spool/power.saved ]] || return
    while read -r source _; do
        "$PMSET" "$source" powermode 2 || return
    done < "$spool/power.saved"
    power=$("$PMSET" -g) || return
    awk '$1 == "powermode" && $2 == 2 { found=1 } END { exit !found }' <<< "$power"
}

write_tunable() {
    "$SYSCTL" -w "$1=$2" || return
    [[ $("$SYSCTL" -n "$1") == "$2" ]]
}

apply_tunables() {
    local journal=$1 setting key value
    shift
    for setting in "$@"; do
        key=${setting%%=*}
        value=$("$SYSCTL" -n "$key") || return
        [[ $value =~ ^[0-9]+$ ]] || return
        printf '%s %s\n' "$key" "$value" >> "$journal" || return
        write_tunable "$key" "${setting#*=}" || return
    done
}

restore_tunables() {
    local journal=$1 key value rc=0
    [[ -f $journal ]] || return 0
    while read -r key value; do
        write_tunable "$key" "$value" || rc=1
    done < "$journal"
    if (( rc == 0 )); then rm -f "$journal" || rc=1; fi
    return "$rc"
}

process_start() {
    local start
    start=$("$PS" -p "$1" -o lstart=) || return
    start=${start#"${start%%[![:space:]]*}"}
    [[ -n $start ]] || return 1
    printf '%s\n' "$start"
}

quiesce() {
    local volume value pid start state command
    local indexing=()
    # Media services must answer display-wake requests even during a benchmark.
    local process='/Visual Studio Code[^/]*[.]app/Contents/|/Notes[.]app/Contents/|(^|/)(Code Helper[^/]*|ShipIt|copilot-runtime|Siri AI|Siri|SiriAIAgent|siriactionsd|assistantd|assistant_service|Weather|WeatherWidget|weatherd|NotificationCenter|replayd|mds_stores)([[:space:]]|$)'
    for volume in / /System/Volumes/Data; do
        value=$("$MDUTIL" -s "$volume") || return
        printf '%s\n' "$value" >> "$evidence/spotlight-before.txt"
        if [[ $value == *'Indexing enabled.'* ]]; then indexing+=("$volume"); fi
    done
    for volume in ${indexing[@]+"${indexing[@]}"}; do
        printf '%s\n' "$volume" >> "$spool/spotlight.saved" || return
        "$MDUTIL" -i off "$volume" || return
    done
    while read -r pid; do
        [[ $pid =~ ^[1-9][0-9]*$ ]] || continue
        start=$(process_start "$pid") || continue
        command=$("$PS" -p "$pid" -o comm=) || continue
        command=${command#"${command%%[![:space:]]*}"}
        [[ ${command##*/} != WindowServer && $command =~ $process ]] || continue
        state=$("$PS" -p "$pid" -o state=) || continue
        [[ ${state#"${state%%[![:space:]]*}"} != T* ]] || continue
        # Journal before SIGSTOP so EXIT cleanup covers interruption at any point.
        printf '%s %s\n' "$pid" "$start" >> "$spool/processes.saved" || return
        printf 'Pausing PID %s (%s) %s\n' "$pid" "$start" "$command"
        if [[ $(process_start "$pid") == "$start" ]] && "$BENCH_KILL" -STOP "$pid" 2>/dev/null; then
            printf 'Paused PID %s (%s) %s\n' "$pid" "$start" "$command"
        else
            printf 'Could not pause PID %s (%s) %s\n' "$pid" "$start" "$command"
        fi
    done < <("$PGREP" -f "$process" || :)
}

prepare_cpu_leg() {
    local perf_max
    apply_tunables "$spool/cpu.saved" "${CPU_TUNABLES[@]}" || return
    quiesce || return
    if perf_max=$("$SYSCTL" -n "$PERF_MAX" 2>/dev/null); then
        case "$perf_max" in
            0)
                printf '%s 0\n' "$PERF_MAX" > "$spool/perf-max.saved" || return
                write_tunable "$PERF_MAX" 1 || return
                ;;
            1) printf '%s already has an active lease.\n' "$PERF_MAX" ;;
            *) return 1 ;;
        esac
    else
        printf '%s unavailable. Running with the adaptive governor.\n' "$PERF_MAX"
    fi
}

restore_cpu_leg() {
    local rc=0 pid start current volume value
    if [[ -f $spool/processes.saved ]]; then
        while IFS=' ' read -r pid start; do
            current=$(process_start "$pid") || current=
            if [[ $current != "$start" ]]; then
                printf 'Skipped SIGCONT for PID %s (%s). Process identity changed or exited.\n' "$pid" "$start"
            elif "$BENCH_KILL" -CONT "$pid" 2>/dev/null; then
                printf 'Resumed PID %s (%s)\n' "$pid" "$start"
            elif [[ $(process_start "$pid") == "$start" ]]; then
                printf 'Could not resume PID %s (%s)\n' "$pid" "$start"
                rc=1
            fi
        done < "$spool/processes.saved"
        if (( rc == 0 )); then rm -f "$spool/processes.saved" || rc=1; fi
    fi
    restore_tunables "$spool/perf-max.saved" || rc=1
    restore_tunables "$spool/cpu.saved" || rc=1
    if [[ -f $spool/spotlight.saved ]]; then
        while read -r volume; do
            "$MDUTIL" -i on "$volume" || rc=1
            value=$("$MDUTIL" -s "$volume") || rc=1
            [[ $value == *'Indexing enabled.'* ]] || rc=1
        done < "$spool/spotlight.saved"
        if (( rc == 0 )); then rm -f "$spool/spotlight.saved" || rc=1; fi
    fi
    return "$rc"
}

prepare_metal_leg() {
    prepare_cpu_leg || return
    apply_tunables "$spool/metal.saved" "${METAL_TUNABLES[@]}" || return
    if "$SYSCTL" -n "$GPU_IDLE_HOLD" >/dev/null 2>&1; then
        apply_tunables "$spool/metal.saved" "$GPU_IDLE_HOLD=1500" || return
    else
        printf '%s unavailable. Using the kernel default idle timing.\n' "$GPU_IDLE_HOLD"
    fi
}

run_bench_legs() {
    local phases=$1 pro=$2 rc=0
    if [[ $phases != metal ]]; then
        prepare_cpu_leg >> "$evidence/bench-conditions.txt" 2>&1 ||
            fail 'Could not configure or verify CPU settings and workload quiescence.'
        bench_phase cpu "$pro" --cpu || rc=1
        restore_cpu_leg >> "$evidence/restore-settings.log" 2>&1 ||
            fail 'Could not restore CPU-leg settings.'
    fi
    if [[ $phases != cpu ]]; then
        prepare_metal_leg >> "$evidence/bench-conditions.txt" 2>&1 ||
            fail 'Could not configure or verify Metal settings and workload quiescence.'
        bench_phase metal "$pro" --gpu Metal || rc=1
        restore_tunables "$spool/metal.saved" >> "$evidence/restore-settings.log" 2>&1 ||
            fail 'Could not restore Metal GPU settings.'
        restore_cpu_leg >> "$evidence/restore-settings.log" 2>&1 ||
            fail 'Could not restore Metal CPU settings and background processes.'
    fi
    return "$rc"
}

proxy_state() {
    local output
    output=$("$NET" "$1" Wi-Fi) || return 1
    awk '/^Enabled: Yes$/ {print "on"; found=1} /^Enabled: No$/ {print "off"; found=1} END {exit !found}' <<< "$output"
}

prepare_direct_wifi() {
    local web secure interface
    web=$(proxy_state -getwebproxy) || return 1
    secure=$(proxy_state -getsecurewebproxy) || return 1
    printf '%s %s\n' "$web" "$secure" > "$spool/proxy.saved"
    "$NET" -getwebproxy Wi-Fi > "$evidence/proxy-before.txt" || return 1
    "$NET" -getsecurewebproxy Wi-Fi >> "$evidence/proxy-before.txt" || return 1
    "$NET" -setwebproxystate Wi-Fi off || return 1
    "$NET" -setsecurewebproxystate Wi-Fi off || return 1
    [[ $(proxy_state -getwebproxy) == off && $(proxy_state -getsecurewebproxy) == off ]] || return 1
    interface=$("$NET" -listallhardwareports | awk '
        /^Hardware Port: / {wifi = ($0 == "Hardware Port: Wi-Fi")}
        wifi && /^Device: / {print $2; exit}
    ') || return 1
    [[ -n $interface ]] || return 1
    local attempt
    for attempt in {1..15}; do
        if /sbin/route -n get default > "$evidence/route.txt" 2>&1 &&
           [[ $(awk '$1 == "interface:" {print $2}' "$evidence/route.txt") == "$interface" ]]; then
            return 0
        fi
        sleep 3
    done
    return 1
}

restore_proxy() {
    [[ -f $spool/proxy.saved ]] || return 0
    local web secure
    read -r web secure < "$spool/proxy.saved" || return 1
    [[ $web =~ ^(on|off)$ && $secure =~ ^(on|off)$ ]] || return 1
    local rc=0
    "$NET" -setwebproxystate Wi-Fi "$web" || rc=1
    "$NET" -setsecurewebproxystate Wi-Fi "$secure" || rc=1
    [[ $(proxy_state -getwebproxy) == "$web" && $(proxy_state -getsecurewebproxy) == "$secure" ]] || rc=1
    if (( rc == 0 )); then
        rm -f "$spool/proxy.saved"
        printf '%s HTTP=%s HTTPS=%s restored\n' "$(utc)" "$web" "$secure"
    fi
    return "$rc"
}

restore_settings() {
    local rc=0 value source
    restore_tunables "$spool/metal.saved" || rc=1
    restore_cpu_leg || rc=1
    restore_proxy || rc=1
    if [[ -f $spool/power.saved ]]; then
        while read -r source value; do "$PMSET" "$source" powermode "$value" || rc=1; done < "$spool/power.saved"
        "$PMSET" -g custom > "$evidence/pmset-restored.txt" || rc=1
        cmp -s <(power_modes "$evidence/pmset-restored.txt") "$spool/power.saved" || rc=1
        if (( rc == 0 )); then rm -f "$spool/power.saved" || rc=1; fi
    fi
    return "$rc"
}

driver_evidence() {
    local label=$1 name
    {
        for name in state limits busy recovery refusals paged pt power_state ac_idle_hold_ms ext_inflight fence_event fault_test fault_hold; do
            "$SYSCTL" "machdep.piano_gpu_$name" 2>&1 || :
        done
        "$SYSCTL" machdep.piano_cpufreq_state machdep.piano_cdsp_state machdep.piano_fastrpc_state 2>&1 || :
    } > "$evidence/$label-drivers.txt"
}

kernel_evidence() {
    local label=$1 status=0 filter='eventMessage CONTAINS "piano-arm-isa:" OR eventMessage CONTAINS "PianoA830"'
    if [[ $lane == cdsp ]]; then
        filter='eventMessage CONTAINS "PianoCdsp" OR eventMessage CONTAINS "PianoFastrpc"'
    fi
    /sbin/dmesg > "$evidence/$label-dmesg.txt" 2>&1 || status=1
    /usr/bin/log show --last boot --style compact \
        --predicate "process == \"kernel\" AND ($filter)" \
        > "$evidence/$label-kernel-log.txt" 2>&1 || status=1
    if [[ $lane == cdsp ]]; then
        grep -hE 'PianoFastrpc.*reverse call .*handle 0x1 method (34|35|36) ' \
            "$evidence/$label-dmesg.txt" "$evidence/$label-kernel-log.txt" |
            sort -u > "$evidence/$label-fd-map-trace.txt" || :
    fi
    grep -h 'piano-arm-isa: cpu=' "$evidence/"{*-dmesg.txt,*-kernel-log.txt,boot-console-isa.txt} 2>/dev/null |
        tr -d '\r' | sort -u > "$evidence/piano-arm-isa.txt" || :
    if [[ $lane == cdsp && $status != 0 ]]; then
        echo "CDSP $label evidence capture failed. See the dmesg and kernel logs." >&2
        return "$status"
    fi
}

stop_child() {
    [[ -n $1 ]] || return 0
    kill -TERM -- "$1" 2>/dev/null || :
}

bench_cleanup() {
    local rc=$?
    trap - EXIT
    trap '' INT TERM HUP
    stop_child "${cli_pid:+-$cli_pid}"
    stop_child "${sampler:-}"
    stop_child "${awake:-}"
    if ! restore_settings >> "$evidence/restore-settings.log" 2>&1; then
        restore_settings >&2 || rc=1
    fi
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
    local -a environment=()
    if [[ -n ${gb71_direct_compute:-} ]]; then
        environment=("PIANO_METAL_DIRECT_COMPUTE=$gb71_direct_compute" PIANO_METAL_DIRECT_RT=0)
    fi
    shift 2
    set -m
    /bin/launchctl asuser "$AQUA_UID" /usr/bin/sudo -H -u "#$AQUA_UID" \
        /usr/bin/env ${environment[@]+"${environment[@]}"} "$cli" "$@" > "$logfile" 2>&1 </dev/null &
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

verify_metal_workloads() {
    local log=$1 workload
    local expected=('Background Blur' 'Face Tracking' 'Super Resolution' 'Horizon Detection'
                    'Photo Filter' 'Video Filter' 'RAW' 'Feature Matching' 'Path Tracer'
                    'Particle Physics' 'Fluid Simulation')
    if grep -Ei 'workload [0-9]+ failed validation' "$log"; then return 1; fi
    for workload in "${expected[@]}"; do
        if ! grep -Eq "^[[:space:]]*Running $workload[[:space:]]*$" "$log"; then
            printf 'Missing Metal workload: %s\n' "$workload" >&2
            return 1
        fi
    done
}

bench_phase() {
    local phase=$1 pro=$2 rc=0 url=''
    local results=${gb71_results_dir:-$evidence}
    shift 2
    driver_evidence "$phase-before"
    sample_loop "$phase" &
    sampler=$!
    if (( pro == 1 )); then
        run_cli "$evidence/$phase.console.txt" 1200 "$@" --no-upload --save "$results/$phase.gb7" || rc=$?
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
    if [[ $phase == metal ]]; then
        verify_metal_workloads "$evidence/$phase.console.txt" || return 1
    fi
    if (( pro == 1 )); then
        (( rc == 0 )) && [[ -s $results/$phase.gb7 ]]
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
    local upload=$1 phases=$2 rc=0 pro=0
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
    if [[ $upload == offline ]] && (( pro == 0 )); then
        fail 'This Geekbench session does not support offline runs.'
    fi
    if [[ $upload == upload ]]; then
        prepare_direct_wifi || fail 'Could not verify direct Wi-Fi with both local proxies disabled.'
        if /usr/bin/curl -fsS --max-time 8 https://www.cloudflare.com/cdn-cgi/trace > "$evidence/sg-trace.txt" 2>/dev/null; then
            grep -E '^(ip|colo|loc)=' "$evidence/sg-trace.txt" || :
        fi
    fi
    set_bench_power > "$evidence/bench-conditions.txt" 2>&1 ||
        fail 'Could not configure or verify High Power.'
    driver_evidence before
    /usr/bin/caffeinate -di -w $$ &
    awake=$!
    cd "$evidence"
    printf 'utc\tphase\tuptime_ms\tc0_mhz\tc1_mhz\tc0_4320_ms\tc1_4320_ms\tc0_4320_delta_ms\tc1_4320_delta_ms\tprime_picks\tspill_picks\tprime_delta\tspill_delta\tskin_mC\tc0_hot_dC\tc1_hot_dC\tgpu_raw_dC\tgpu_filt_dC\n' > telemetry.tsv
    run_cli "$evidence/sysinfo.txt" 90 --sysinfo || rc=1
    run_cli "$evidence/gpu-list.txt" 90 --gpu-list || :
    run_bench_legs "$phases" "$pro" || rc=1
    if (( pro == 1 )) && [[ $upload == upload ]]; then
        if ! upload_results; then
            echo 'Upload through the Singapore Wi-Fi route was incomplete. Local results and upload logs are retained.'
            rc=1
        fi
    fi
    return "$rc"
}

record_cdsp() {
    "$SYSCTL" -n machdep.piano_cdsp_state machdep.piano_fastrpc_state
}

require_cdsp_up() {
    local snapshot=$1
    record_cdsp > "$snapshot" || return
    awk '
        $1 == "piano-cdsp" || $1 == "piano-fastrpc" {
            up = stage = 0
            for (i = 2; i <= NF; i++) {
                if ($i == "up=1") up = 1
                if ($i == "stage=8") stage = 1
            }
            if ($1 == "piano-cdsp") cdsp_up = up
            if ($1 == "piano-fastrpc") fastrpc_up = up && stage
        }
        END { exit !(cdsp_up && fastrpc_up) }
    ' "$snapshot" || fail "CDSP and FastRPC are not ready. See $snapshot."
}

verify_calculator_elf() {
    python3 -I - "$1" <<'PYTHON'
from pathlib import Path
import struct
import sys

elf = Path(sys.argv[1]).read_bytes()
if len(elf) < 52 or elf[:7] != b'\x7fELF\x01\x01\x01':
    raise SystemExit("Expected a little-endian ELF32 calculator skeleton.")
phoff, = struct.unpack_from("<I", elf, 28)
size, count = struct.unpack_from("<HH", elf, 42)
if not count or size < 32 or phoff < 52 or phoff + size > len(elf):
    raise SystemExit("Invalid ELF32 first program header.")
if struct.unpack_from("<II", elf, phoff) != (1, 0):
    raise SystemExit("Expected PT_LOAD at file offset zero in the first program header.")
print("Calculator ELF32 first program header is PT_LOAD at file offset 0.")
PYTHON
}

probe_cdsp() {
    local dsp_dir=/private/var/piano/npu-dsp
    local file tool attempt
    for file in fastrpc_shell_unsigned_3 libc++.so.1 libc++abi.so.1; do
        [[ -s $dsp_dir/$file ]] || fail "Missing staged DSP runtime: $file"
    done
    [[ ! -e $dsp_dir/libcalculator_skel.so ]] || fail 'DSP calculator fixture already exists.'
    /usr/bin/touch "$spool/calculator-install-attempted"
    /usr/bin/install -m 0644 "$spool/tools/libcalculator_skel.so" "$dsp_dir/libcalculator_skel.so"
    tool="$spool/tools/fastrpc-probe"
    /usr/bin/codesign --verify --strict "$tool" "$spool/tools/libcdsprpc.dylib"
    record_cdsp > "$evidence/before-probe.log"
    # Opening the module also wakes a FastRPC worker parked on a missing shell.
    for attempt in {1..6}; do
        if /usr/bin/sudo -H -u "#$AQUA_UID" "$tool" calculator > "$evidence/probe-$attempt.log" 2>&1 &&
           grep -Fxq 'calculator_add(2, 3) = 5' "$evidence/probe-$attempt.log" &&
           grep -Fxq 'IOServiceClose succeeded' "$evidence/probe-$attempt.log"; then
            cp "$evidence/probe-$attempt.log" "$evidence/probe.log"
            require_cdsp_up "$evidence/after-first-probe.log" || return
            # A second process opens and invokes after the first process has closed its client.
            if ! /usr/bin/sudo -H -u "#$AQUA_UID" "$tool" calculator > "$evidence/probe-reopen.log" 2>&1 ||
               ! grep -Fxq 'calculator_add(2, 3) = 5' "$evidence/probe-reopen.log" ||
               ! grep -Fxq 'IOServiceClose succeeded' "$evidence/probe-reopen.log"; then
                cat "$evidence/probe.log" "$evidence/probe-reopen.log"
                fail 'CDSP calculator did not return 5 after reopening FastRPC.'
            fi
            require_cdsp_up "$evidence/after-probe.log" || return
            awk '
                $1 == "reverse" {
                    for (i = 2; i <= NF; i++) {
                        if ($i ~ /^file_maps=[1-9][0-9]*$/) mapped = 1
                    }
                }
                END { exit !mapped }
            ' "$evidence/after-first-probe.log" "$evidence/after-probe.log" ||
                fail "FastRPC reported no successful FD maps. See $evidence/after-probe.log."
            /usr/sbin/ioreg -p IODeviceTree -n chosen -d1 -w0 | grep '"piano-fastrpc-dma"' > "$evidence/loader-dma.log"
            cat "$evidence/probe.log" "$evidence/probe-reopen.log"
            return
        fi
        sleep 5
    done
    record_cdsp > "$evidence/after-probe.log"
    cat "$evidence"/probe-[1-6].log
    fail 'CDSP calculator did not return 5.'
}

tablet_main() {
    local action=$1 ram_uuid=$4 upload=${5:-} phases=${6:-}
    spool=$2 stage_sums=$3 evidence="$2/evidence"
    [[ $(id -u) == 0 && $("$SYSCTL" -n kern.uuid) == "$ram_uuid" ]] || fail 'Expected root on the packaged Step 3.6.15 RAM boot.'
    valid_spool "$spool" && [[ -d $spool && ! -L $spool ]] || fail 'Invalid tablet spool.'
    case "$action" in
        apply)
            ram_gate > "$evidence/ram-gate.txt"
            kernel_evidence boot
            [[ $(sha "$STAGE/SHA256SUMS") == "$INSTALLED_SUMS" ]] || fail 'Expected the Step 3.6.12 userland on the resumed store.'
            touch "$spool/apply-attempted"
            apply_stage "$spool/s36p15" "$stage_sums"
            ;;
        desktop)
            read_metal_pins "$spool/metal-pins.txt"
            desktop_gate
            ;;
        bench) bench "$upload" "$phases" ;;
        cdsp) (
            trap 'status=$?; kernel_evidence after || status=1; exit "$status"' EXIT
            probe_cdsp
        ) ;;
        restore)
            local settings_rc=0
            if [[ -e $spool/calculator-install-attempted ]]; then
                /bin/rm -f /private/var/piano/npu-dsp/libcalculator_skel.so
            fi
            restore_settings >> "$evidence/restore-settings.log" 2>&1 || settings_rc=1
            if [[ -e $spool/apply-attempted ]]; then
                apply_stage "$spool/s36p12" "$INSTALLED_SUMS" || fail 'Step 3.6.12 reinstall or live verification failed.'
            fi
            [[ $(sha "$STAGE/SHA256SUMS") == "$INSTALLED_SUMS" ]] || fail 'Step 3.6.12 stage digest differs.'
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
    local limit=$1 action=$2 upload=${3:-} phases=${4:-}
    rs "$limit" "export PIANO_S36P15_LANE='$lane'; exec /usr/bin/lockf -t 90 '$spool/worker.lock' /bin/bash '$spool/qualify.sh' --tablet '$action' '$spool' '$stage_sums' '$ram_uuid' '$upload' '$phases'"
}

wait_for() {
    local window=$1 command=$2 deadline=$((SECONDS + $1))
    until remote 20 "$command" >/dev/null 2>&1 </dev/null; do
        (( SECONDS < deadline )) || { echo "Timed out after ${window}s waiting for pad2." >&2; return 1; }
        sleep 3
    done
}

desk_login() {
    remote 15 '/usr/bin/caffeinate -u -t 30 >/dev/null 2>&1 &' || :
    # Give macOS auto-login up to 45s to finish passively before injecting HID keys.
    wait_for 45 "test \"\$(stat -f %u /dev/console)\" = '$AQUA_UID' && pgrep -u '$AQUA_UID' -x Finder >/dev/null && pgrep -xo WindowServer >/dev/null" || :
    local st_rc=0
    (cd "$repo" && /bin/bash "$repo/tooling/native/desk-login.sh" --uid "$AQUA_UID" --ssh '/tmp/pssh.sh pad2' --state) || st_rc=$?
    if [[ $st_rc == 0 ]]; then return 0; fi
    if [[ $st_rc == 3 ]] && ! imagesnap -l 2>&1 | grep -qF 'HD Pro Webcam C920'; then
        echo "desk-login: console uid $AQUA_UID Aqua session active (locked; C920 absent)"
        return 0
    fi
    (cd "$repo" && DESK_LOGIN_BRIGHTEN=18 /bin/bash "$repo/tooling/native/desk-login.sh" --uid "$AQUA_UID" --secret "$secret" \
        --device /dev/cu.usbmodemPIANOprivate:pad25 --ssh '/tmp/pssh.sh pad2' --timeout 300) ||
        (cd "$repo" && DESK_LOGIN_BRIGHTEN=20 /bin/bash "$repo/tooling/native/desk-login.sh" --uid "$AQUA_UID" --secret "$secret" \
            --device /dev/cu.usbmodemPIANOprivate:pad25 --ssh '/tmp/pssh.sh pad2' --timeout 300)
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
            rs 25 "[[ \$(/usr/bin/shasum -a 256 '$STAGE/SHA256SUMS' | cut -d ' ' -f 1) == '$INSTALLED_SUMS' ]] && /sbin/shutdown -r now" >> "$run/reboot.log" 2>&1 || :
        fi
        if ! wait_for 300 "test \"\$(sysctl -n kern.uuid)\" = '$INSTALLED_UUID' &&
            test \"\$(sysctl -n kern.bootsessionuuid)\" != '$pre_boot' &&
            test \"\$(sysctl -n kern.bootsessionuuid)\" != '$ram_boot' &&
            test \"\$(sysctl -n kern.piano_bootargs | shasum -a 256 | cut -d ' ' -f 1)\" = '$installed_args_sha' &&
            test \"\$(shasum -a 256 '$STAGE/SHA256SUMS' | cut -d ' ' -f 1)\" = '$INSTALLED_SUMS'"; then
            echo "Installed Step 3.6.12 and its userland were not confirmed. Pad2 reservation retained." >&2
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
    local action=${1:-} upload=upload phases=both arg
    local out kit image pins
    spool='' pre_boot='' ram_boot='' installed_args_sha='' boot_started=0 worker_ready=0
    case "$action" in
        --check) [[ $# == 1 ]] || return 64 ;;
        --run) ;;
        *) printf 'Usage: %s --check | --run [--no-upload] [--metal | --cpu]\n' "$0" >&2; return 64 ;;
    esac
    shift
    for arg in "$@"; do
        [[ $lane == gb71 ]] || fail 'Benchmark options apply to the Geekbench qualifier.'
        case "$arg" in
            --no-upload) upload=offline ;;
            --metal|--metal-only|--cpu)
                [[ $phases == both ]] || fail 'Select one benchmark phase.'
                if [[ $arg == --cpu ]]; then phases=cpu; else phases=metal; fi
                ;;
            *) fail "Unknown qualification option: $arg" ;;
        esac
    done
    local parent
    parent=$(cd "$(dirname "$0")/.." && pwd -P)
    if [[ ${parent##*/} == tooling ]]; then
        repo=$(cd "$parent/.." && pwd -P)
        out="$repo/out/step36p15"
    else
        out=$parent
        repo=$(cd "$out/../.." && pwd -P)
    fi
    kit="$out/inst-s36p15"
    image="$out/ram-s36p15-$lane-pad2-auto/boot-piano-macos-ram-A-bundled.img"
    pins="$kit/pins.json"
    stage_sums=$(/usr/bin/plutil -extract stage_sums_sha256 raw -o - "$pins")
    [[ $stage_sums =~ ^[0-9a-f]{64}$ ]] || fail 'Invalid staged userland digest.'
    (cd "$out" && /usr/bin/shasum -a 256 -c qualification.SHA256SUMS)
    if [[ $lane == gb71 ]]; then
        [[ $(sha "$out/benchmarks/$GB_ZIP") == "$GB_SHA" ]]
        read_metal_pins "$out/metal-pins.txt"
    else
        /usr/bin/codesign --verify --strict "$out/tools/fastrpc-probe" "$out/tools/libcdsprpc.dylib"
        /usr/bin/file "$out/tools/libcalculator_skel.so" | grep -Eq 'ELF 32-bit .* shared object, QUALCOMM DSP6'
        verify_calculator_elf "$out/tools/libcalculator_skel.so"
        python3 -I "$repo/tooling/userland/stage.py" --verify-desktop-archive \
            "$out/ul-s36p15/live/userland-update.tar" --trust "$out/ul-s36p15/live/kernel.macho.trustcache"
    fi
    /bin/bash -n "$0"
    ram_uuid=$(/usr/bin/dwarfdump --uuid "$out/K-s36p15.macho" | awk 'NR == 1 { print $2 }')
    [[ $ram_uuid =~ ^[[:xdigit:]-]+$ ]] || fail 'Missing RAM kernel UUID.'
    local arg requirements=(--require-auto-boot)
    for arg in "${BOOT_ARGS[@]}"; do requirements+=(--require-boot-arg "$arg"); done
    python3 -I "$repo/tooling/bootimg/verify-ram-images.py" "${requirements[@]}" \
        --fd "$kit/fd/fd-s36p15.fd" --dtb "$out/ram-inputs/piano-boot.dtb" \
        --reference "$HOME/piano-build/inputs/ubuntu-boot-ram-maintenance.img" \
        --desktop-archive "$out/ul-s36p15/live/userland-update.tar" \
        "$(dirname "$image")/build-A-bundled.json" "$image" |
        awk '
            { print }
            /^    boot-args [(][^)]+[)]: / {
                entries++
                for (i = 1; i <= NF; i++) if ($i == "piano-gpu-fullopp=1") forbidden = 1
            }
            END {
                if (forbidden) print "Unexpected piano-gpu-fullopp=1 in the RAM image." > "/dev/stderr"
                exit (forbidden || !entries)
            }
        '
    python3 -I "$repo/tooling/persist/check-fastrpc-boot-pair.py" --fd "$kit/fd/fd-s36p15.fd" \
        --adt "$out/ram-inputs/pad2.adt" --boot-image "$image"
    if [[ $action == --check ]]; then
        echo "Host-only $lane qualification preflight passed."
        return 0
    fi

    [[ ${PIANO_TEST_NO_REAL_DEVICE:-0} != 1 ]] || fail 'Host-only mode is active.'
    local common_git
    common_git=$(git -C "$repo" rev-parse --path-format=absolute --git-common-dir)
    secret=${PIANO_LOGIN_SECRET_FILE:-$(dirname "$common_git")/private/login.secret} # privacy-scan: ok (local credential path only)
    [[ -s $secret ]] || fail 'The desk-login credential is unavailable.'
    run=$(mktemp -d "$out/logs/pad2-s36p15-$lane.XXXXXXXX")
    lock=/tmp/pad2.lock
    mkdir "$lock" 2>/dev/null || fail 'Pad2 is reserved by another run.'
    trap finish EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM HUP
    printf 'Step 3.6.15 %s qualification, PID %s, %s\n' "$lane" "$$" "$run" > "$lock/owner"
    pre_boot=$(remote 40 "test \"\$(sysctl -n kern.uuid)\" = '$INSTALLED_UUID' &&
        test \"\$(shasum -a 256 '$STAGE/SHA256SUMS' | cut -d ' ' -f 1)\" = '$INSTALLED_SUMS' &&
        sysctl -n kern.bootsessionuuid") || fail 'Expected the installed Step 3.6.12 and its userland pair before RAM boot.'
    [[ $pre_boot =~ ^[[:xdigit:]-]+$ ]] || fail 'Unexpected boot session UUID.'
    installed_args_sha=$(remote 30 'sysctl -n kern.piano_bootargs | shasum -a 256 | cut -d " " -f 1')
    [[ $installed_args_sha =~ ^[0-9a-f]{64}$ ]] || fail 'Could not record installed boot arguments.'
    boot_started=1
    park_pad2
    timeout 180 fastboot -s "$SERIAL" boot "$image" > "$run/fastboot.log" 2>&1
    mkdir -p "$run/boot-console"
    python3 "$repo/tooling/native/usb-console.py" --serial private:pad2 --wait-seconds 120 --capture 55 \
        --log-dir "$run/boot-console" > "$run/boot-console/capture.log" 2>&1 &
    local boot_cap_pid=$!
    wait_for 240 "test \"\$(sysctl -n kern.uuid)\" = '$ram_uuid' &&
        test \"\$(sysctl -n kern.bootsessionuuid)\" != '$pre_boot'"
    wait "$boot_cap_pid" 2>/dev/null || :
    ram_boot=$(remote 30 'sysctl -n kern.bootsessionuuid')
    [[ $ram_boot =~ ^[[:xdigit:]-]+$ && $ram_boot != "$pre_boot" ]] || fail 'Could not identify the RAM boot session.'
    desk_login > "$run/desk-login.log" 2>&1
    local allocated
    allocated=$(remote 40 'umask 077; mktemp -d /private/tmp/piano-s36p15.XXXXXXXX') || fail 'Could not allocate the pad2 spool.'
    valid_spool "$allocated" || fail 'Invalid pad2 spool.'
    spool=$allocated
    local transfer
    transfer=$(mktemp -d "$run/transfer.XXXXXXXX")
    mkdir -p "$transfer"/{evidence,s36p12,s36p15}
    grep -h 'piano-arm-isa: cpu=' "$run/boot-console/"*port0.txt 2>/dev/null |
        tr -d '\r' | sort -u > "$transfer/evidence/boot-console-isa.txt" || :
    cp -c "$0" "$transfer/qualify.sh"
    local inputs=(qualify.sh)
    if [[ $lane == gb71 ]]; then
        cp -c "$out/benchmarks/$GB_ZIP" "$out/metal-pins.txt" "$transfer/"
        inputs+=("$GB_ZIP" metal-pins.txt)
    else
        mkdir "$transfer/tools"
        cp -c "$out/tools/"{fastrpc-probe,libcdsprpc.dylib,libcalculator_skel.so} "$transfer/tools/"
        inputs+=(tools/fastrpc-probe tools/libcdsprpc.dylib tools/libcalculator_skel.so)
    fi
    cp -c "$kit/rollback-userland/pad2/"{apply-update.sh,userland-update.tar,install-rollback.sh} "$transfer/s36p12/"
    cp -c "$out/ul-s36p15/live/"{apply-update.sh,userland-update.tar} "$transfer/s36p15/"
    (cd "$transfer" && shasum -a 256 "${inputs[@]}" {s36p12,s36p15}/{apply-update.sh,userland-update.tar} s36p12/install-rollback.sh > SHA256SUMS)
    tar -cf - -C "$transfer" . | remote 600 "tar -xpf - -C '$spool'"
    remote 120 "cd '$spool' && shasum -a 256 -c SHA256SUMS"
    rm -rf -- "$transfer"
    worker_ready=1
    worker 600 apply > "$run/apply.log" 2>&1 || fail 'Live userland apply failed.'
    # geekbench7 is spawned fresh after apply and loads the staged s36p15 NAM/Turnip directly from disk;
    # keep the auto-logged-in Aqua session intact instead of killing WindowServer to loginwindow.
    if [[ $lane == cdsp ]]; then
        worker 480 cdsp 2>&1 | tee "$run/cdsp.log"
    else
        worker 180 desktop > "$run/desktop.log" 2>&1
        worker 3300 bench "$upload" "$phases" 2>&1 | tee "$run/bench.log"
    fi
}

if [[ ${BASH_SOURCE[0]} == "$0" ]]; then
    if [[ ${1:-} == --tablet ]]; then
        shift
        tablet_main "$@"
    else
        host_main "$@"
    fi
fi
