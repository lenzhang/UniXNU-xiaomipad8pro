#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Lead-run only. Dry run is a command plan with no device or credential access.
set +x
set -uo pipefail
umask 077
export LC_ALL=C
export PATH="/opt/homebrew/bin:$HOME/bin:$PATH"

items=(boot thermal charging auto-brightness touch wifi brightness speakers microphone sleep-wake bluetooth cameras video-decode 120hz gpu)
usage() {
    printf 'Usage: %s TAG [--pad pad1|pad2] [--only item,item,...] [--dry-run]\n' "${0##*/}" >&2
    printf 'Items: %s\n' "${items[*]}" >&2
    exit 64
}
tag=${1:-}
[[ "$tag" =~ ^[[:alnum:]][[:alnum:]_.-]{0,63}$ ]] || usage
shift
pad=pad1
dry=0
only=
while [ "$#" -gt 0 ]; do
    case "$1" in
        --pad) [ "$#" -ge 2 ] || usage; pad=$2; shift 2 ;;
        --only)
            [ "$#" -ge 2 ] && [[ "$2" =~ ^[a-z0-9-]+(,[a-z0-9-]+)*$ ]] || usage
            only=$2; shift 2 ;;
        --dry-run) dry=1; shift ;;
        *) usage ;;
    esac
done
case "$pad" in pad1|pad2) ;; *) usage ;; esac
for item in ${only//,/ }; do
    case " ${items[*]} " in *" $item "*) ;; *) usage ;; esac
done
selected() { [[ -z "$only" || ",$only," == *",$1,"* ]]; }
needs_stage() {
    selected brightness || selected speakers || selected microphone ||
        selected video-decode || selected gpu || selected 120hz
}

here=$(cd "$(dirname "$0")" && pwd -P) || exit 2
main="$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano"
kit_tree="$HOME/scratch/wt-s36p55"
kit_checks="$kit_tree/out/step36p79-pad1/inst-s36p79/checks.tsv"
wrapper="$HOME/scratch/run-pad1-s36p79-install.sh"
regress="$kit_tree/tooling/regress/run-regress.py"
secret="$main/private/login.secret"
snap="$main/private/harness/snap/snap.sh"
repo=$(git -C "$here" rev-parse --show-toplevel 2>/dev/null) || repo=$kit_tree
native="$repo/tooling/native"
results="$HOME/scratch/display/hwregress/results"
output="$results/$pad-$tag-$(date +%Y%m%d-%H%M%S)-$$"
build="$output/tools"
lock="/tmp/$pad.lock"
stage=
locked=0
passes=0 failures=0 infos=0 unattended=0
boot_start=

plan() { printf 'DRY'; printf ' %q' "$@"; printf '\n'; }
host() {
    if ((dry)); then plan "$@"; else "$@" >/dev/null 2>&1; fi
}
q() { printf '%q' "$1"; }
PS() {
    local command="export LC_ALL=C; $1"
    if ((dry)); then plan timeout -k 5 "${T:-60}" /tmp/pssh.sh "$pad" "$command"; return; fi
    timeout -k 5 "${T:-60}" /tmp/pssh.sh "$pad" "$command" 2>/dev/null
}
RS() {
    local command
    command="sudo -S -p '' /bin/bash -c $(q "$1")"
    if ((dry)); then
        PS "$command"
        printf 'DRY sudo credential via stdin\n'
    else
        PS "$command" < "$secret"
    fi
}
as_gui='gui() {
    local uid
    uid=$(/usr/bin/stat -f %u /dev/console) || return 1
    [ "$uid" -gt 0 ] || return 1
    /bin/launchctl asuser "$uid" /usr/bin/sudo -n -u "#$uid" -- "$@"
}'
U() { RS "$as_gui
gui /bin/bash -c $(q "$1")"; }

row() {
    local status=$1 item=$2 value=$3
    case "$status" in
        PASS) passes=$((passes + 1)) ;;
        FAIL) failures=$((failures + 1)) ;;
        INFO) infos=$((infos + 1)) ;;
        NOT-TESTABLE-UNATTENDED) unattended=$((unattended + 1)) ;;
    esac
    if ((!dry)); then printf '%s\t%s\t%s\n' "$status" "$item" "$value" >> "$output/results.tsv"; fi
    printf '%s\t%s\t%s\n' "$status" "$item" "$value"
}

cleanup() {
    local status=$?
    trap - EXIT
    trap '' HUP INT TERM
    if [ -n "$stage" ]; then
        remove_stage >/dev/null || row FAIL cleanup 'temporary tablet files retained; check brightness restore and the tablet workspace'
    fi
    if [ "$locked" = 1 ]; then
        rm -f "$lock/owner"
        rmdir "$lock"
    fi
    ((status != 0 || failures == 0)) || status=1
    local end
    end="HWREGRESS-END $(date '+%F %T') rc=$status PASS $passes FAIL $failures INFO $infos NOT-TESTABLE-UNATTENDED $unattended"
    if ((!dry)); then printf '%s\n' "$end" > "$output/END"; fi
    printf '%s\n' "$end"
    exit "$status"
}

# Import the kit's command and grader, bypassing CLI facts/logging that print
# hardware identifiers. Each reused row receives its own readback.
kit_row() {
    local name=$1 command data rc=0 result
    command=$(PYTHONDONTWRITEBYTECODE=1 python3 - "$regress" "$kit_checks" "$name" <<'PY'
import runpy, sys
from pathlib import Path
engine = runpy.run_path(sys.argv[1])
row = next(c for c in engine["load_checks"](Path(sys.argv[2])) if c.id == sys.argv[3])
print(row.command)
PY
    ) || { row FAIL "$name" 'sealed kit check could not be loaded'; return; }
    local read=(PS "$command")
    if [[ "$command" = "sudo "* ]]; then read=(RS "${command#sudo }"); fi
    if ((dry)); then "${read[@]}"; row INFO "$name" 'dry run'; return; fi
    data=$("${read[@]}") || rc=$?
    result=$(printf '%s\n' "$data" | PYTHONDONTWRITEBYTECODE=1 python3 -c '
import re, runpy, sys, time
from pathlib import Path
engine = runpy.run_path(sys.argv[1])
check = next(c for c in engine["load_checks"](Path(sys.argv[2])) if c.id == sys.argv[3])
data = sys.stdin.read()
status, _ = engine["grade"](check, data, time.time())
if int(sys.argv[4]) not in (0, 1) or (int(sys.argv[4]) == 1 and not data.strip()):
    status = "FAIL"
patterns = {
    "cpus-8-online": r"^\d+$",
    "backlight-auto": r"\"piano-backlight-(?:ambient-valid|auto-active|auto-fault)\" = (?:Yes|No)",
    "wifi-ps-sae-defaults": r"^\d+$",
    "video-core-not-quarantined": r"\b(?:mode|wide) \d+",
    "gpu-smmu-faults-recover-events-this-boot": r"\b(?:smmu_faults|recover_events|faults_terminated|recoveries|lost_events|ws_runs)=\d+",
}
values = re.findall(patterns[check.id], data, re.M)
print(("INFO" if status == "SKIP" else status) + "\t" + (" ".join(values) or "no matching evidence"))
' "$regress" "$kit_checks" "$name" "$rc") || result=$'FAIL\tkit grader could not run'
    row "${result%%$'\t'*}" "$name" "${result#*$'\t'}"
}

# Turn probe output into measurements. Only fixed labels and parsed values leave
# this function. Missing evidence must not be mistaken for zero.
measure() {
    local code
    IFS= read -r -d '' code <<'PY' || true
import json, re, sys
name, rc = sys.argv[1], int(sys.argv[2])
data = sys.stdin.read()
def match(pattern):
    return re.search(pattern, data, re.M)
def num(key):
    m = match(r"\b" + key + r"=(\d+)\b")
    return int(m[1]) if m else None
def emit(ok, detail):
    print(("PASS" if ok and rc == 0 else "FAIL") + "\t" + detail + (f" (exit {rc})" if rc else ""))
if name == "boot":
    m = match(r"^stage=(match|mismatch|unreadable) product=(\d+(?:\.\d+)+) build=([0-9A-Z]+[a-z]?) boot=(\d+)$")
    emit(m and m[1] == "match", f"Step 3.6.79 receipt={m[1]} macOS={m[2]} build={m[3]} boot_epoch={m[4]}" if m else "boot metadata unavailable")
elif name == "touch":
    m = match(r"^device=(\d+) before=(\d+) after=(\d+) errors_before=(\d+) errors_after=(\d+) idle_before=(\d+) idle_after=(\d+)$")
    if m:
        device, before, after, bad_before, bad_after, idle_before, idle_after = map(int, m.groups())
        emit(device > 0 and after - before >= 2 and bad_after == bad_before and idle_before >= 1_000_000_000 and idle_after < idle_before,
             f"touch_devices={device} HID_reports={after-before} HID_errors={bad_after-bad_before} idle_s={idle_before/1e9:.2f}->{idle_after/1e9:.2f}")
    else:
        emit(False, f"touch_devices={num('device')} HID evidence unavailable")
elif name == "wifi":
    if rc == 0 and match(r"^original=off$"):
        print("NOT-TESTABLE-UNATTENDED\toriginal radio off; owner enables Wi-Fi on pad1 before retry")
    else:
        keys = ("up", "associated", "ping", "off", "restored", "reassociated", "rejoin_s")
        vals = {k: num(k) for k in keys}
        country = match(r"^country=([A-Z]{2})$")
        valid = all(vals[k] == 1 for k in keys[:-1]) and vals["rejoin_s"] is not None and country
        emit(valid, " ".join(f"{k}={v}" for k, v in vals.items()) + f" country={country[1] if country else 'unavailable'}")
elif name == "brightness":
    vals = {}
    for key in ("original", "level40", "level70", "restored"):
        m = match(r"^" + key + r"=(0|1|0\.\d+)$")
        vals[key] = float(m[1]) if m else None
    def near(key, goal):
        return vals[key] is not None and goal is not None and abs(vals[key] - goal) <= .035
    trim = num("trim_restored")
    emit(near("level40", .4) and near("level70", .7) and near("restored", vals["original"]) and trim == 1,
         " ".join(f"{k}={v}" for k, v in vals.items()) + f" trim_restored={trim}")
elif name == "speakers":
    out, volume, muted, played = (num(k) for k in ("builtin_output", "volume", "muted", "played"))
    emit(out == 1 and volume is not None and 0 < volume <= 100 and muted == 0 and played == 1,
         f"built_in_speaker={out} volume_pct={volume} muted={muted} tone_played={played}; listen for acoustic output")
elif name == "microphone":
    m = match(r"^hal-rec: callbacks (\d+) frames (\d+) expected (\d+).* peak (-?\d+\.\d+) dBFS rms (-?\d+\.\d+) dBFS zeros (\d+\.\d+)%$")
    if m:
        callbacks, frames, expected = map(int, m.groups()[:3])
        peak, rms, zeros = map(float, m.groups()[3:])
        emit(num("builtin_input") == 1 and callbacks > 0 and expected == 144000 and frames >= expected * .9 and peak > -999 and rms > -999,
             f"built_in_mic={num('builtin_input')} frames={frames}/{expected} callbacks={callbacks} peak_dbfs={peak} rms_dbfs={rms} zeros_pct={zeros}")
    else:
        emit(False, f"built_in_mic={num('builtin_input')} recording statistics unavailable")
elif name == "charging":
    def field(key):
        m = match(r"\"" + key + r"\"\s*=\s*(\d+|Yes|No)\b")
        return (int(m[1]) if m[1].isdigit() else m[1]) if m else None
    ac, pct, mw = (field(k) for k in ("ExternalConnected", "CurrentCapacity", "InputMW"))
    valid, ctrl, pump, faults, lost = (field(k) for k in ("SafetyValid", "CPControl", "ChargePathPump", "CPFaults", "CPLost"))
    policy, stop, hold = (field(k) for k in ("PianoShipLimitEnabled", "PianoShipLimitStop", "PianoShipLimitHold"))
    # Fast charge alive (docs/drivers/charging-policy.md, the charge pump): an adapter MiPPS authenticated must have carried a
    # session, or name a gate that holds it off (a full, cold or hot battery, the connector). Without authentication the pump runs
    # within 5 A when the source offers a PPS object, else the buck is the right rung: both pass here. Outside a session the SC8541's switch bit (0x10) must be clear; no fault, no lost chip.
    m = match(r"\"Pump\"\s*=\s*\"pump state=(\S+) gate=(\S+) .*?auth=(yes|no) .*?sessions=(\d+) carried=(\d+) errors=(\d+) last=(\S+)")
    fast = "unreadable"
    if m:
        state, gate, auth, sessions, carried, errors, last = m.groups()
        held = gate in ("soc", "cell-volts", "battery-temp", "connector", "die-temp", "target", "health", "loan")
        fast = "alive" if int(carried) else "not-authenticated" if auth == "no" else f"held:{gate}" if held else f"DEAD:{gate}"
        fast += f" sessions={sessions} carried={carried} errors={errors} last={last}"
    safe = (valid is not None and valid & 1 and ctrl is not None and pump in (0, 1) and (pump or not ctrl & 0x10)
            and faults == 0 and lost == 0 and m is not None and not fast.startswith("DEAD"))
    evidence = f"adapter={ac} charging={field('IsCharging')} input_mW={mw} battery_pct={pct} CPControl={ctrl} safety_valid={valid} pump_path={pump} pump_faults={faults} fast_charge={fast} charge_limit={policy}/{stop} hold={hold}"
    if not rc and safe and ac == "No" and pct is not None and 0 <= pct <= 100 and mw == 0:
        print("NOT-TESTABLE-UNATTENDED\t" + evidence + "; attach the wall adapter for a charging check")
    else:
        emit(safe and ac == "Yes" and pct is not None and 0 <= pct <= 100 and mw is not None and mw > 0, evidence)
elif name == "thermal":
    groups = re.findall(r"\"TemperaturesDeciC\" = \{([^}]+)\}", data)
    samples = [[int(n) for n in re.findall(r"=(-?\d+)", group)] for group in groups]
    raw = [int(n) for n in re.findall(r"\braw_dC=(-?\d+)", data)]
    peak = max((max(s) for s in samples if s), default=None)
    gpu = max(raw, default=None)
    emit(len(samples) == 3 and all(s and all(0 < n < 850 for n in s) for s in samples)
         and len(raw) == 3 and all(0 < n < 700 for n in raw),
         f"idle_samples={len(samples)} sensors_per_sample={','.join(str(len(s)) for s in samples)} die_peak_dC={peak} GPU_peak_dC={gpu} ceilings_dC=850/700")
elif name == "bluetooth":
    controller = num("controller")
    state = match(r"^powered=(On|Off)$")
    emit(controller and state and state[1] == "On", f"controller={controller} power={state[1] if state else 'unavailable'}; pairing is attended")
elif name == "cameras":
    front, rear, complete = (num(k) for k in ("front", "rear", "complete"))
    emit(front == rear == complete == 1, f"Front Camera={front} Rear Camera={rear} inventory_complete={complete}")
elif name in ("video-h264", "video-hevc"):
    m = match(r"^VDEC .* codec (avc1|hvc1|hev1) \d+x\d+ alt-key \d hw (-?\d+) submitted (\d+) frames (\d+) errors (\d+) dropped (\d+) submit-errors (\d+)")
    failed = match(r"^VDEC FAIL create .* status (-?\d+)$")
    if m:
        codec, hw, sent, frames, errors, dropped, rejected = m.groups()
        right_codec = (codec == "avc1") == (name == "video-h264")
        emit(right_codec and hw == "1" and int(frames) > 0 and errors == rejected == "0",
             f"codec={codec} hardware={hw} submitted={sent} frames={frames} errors={errors} dropped={dropped} submit_errors={rejected}")
    else:
        emit(False, f"session creation status={failed[1] if failed else 'unavailable'}")
elif name == "gpu":
    pairs = [(int(l), int(f)) for l,f in re.findall(r"^load .*?\blvl=(\d+) mhz=(\d+)", data, re.M)]
    receipt = match(r"^GPUBENCH_SUMMARY (\{.*\})$")
    summary = json.loads(receipt[1]) if receipt else {}
    elapsed, completed = summary.get("elapsed_s"), summary.get("completed")
    mhz = sorted({f for _,f in pairs})
    counters = [int(x) for x in re.findall(r"\bsmmu_faults=(\d+)", data)]
    resets = [int(x) for x in re.findall(r"\brecover_events=(\d+)", data)]
    lines, bench = num("fault_lines"), num("bench_rc")
    delta = counters[-1] - counters[0] if len(counters) >= 2 else None
    recover = resets[-1] - resets[0] if len(resets) >= 2 else None
    emit(bench == summary.get("rc") == 0 and elapsed is not None and elapsed >= 19.5
         and completed and summary.get("errors") == 0 and len(pairs) >= 16
         and len(mhz) >= 2 and max(mhz) >= 607 and delta == recover == lines == 0,
         f"load_s={elapsed} completed={completed} samples={len(pairs)} levels={sorted({l for l,_ in pairs})} MHz={mhz} fault_delta={delta} recover_delta={recover} fault_lines={lines} bench_rc={bench}")
elif name == "120hz":
    cg = match(r"^macos_hz=(\d+(?:\.\d+)?)$")
    fresh = re.findall(r"^snapshot (\d+) at (\d+) us: .*?; gate open\b", data, re.M)
    rates = []
    if len(fresh) == 2:
        (s0, t0), (s1, t1) = [[int(x) for x in sample] for sample in fresh]
        if s1 > s0 and 1_000_000 <= t1 - t0 <= 10_000_000:
            for link in (1, 2):
                readings = re.findall(r"^intf" + str(link) + r":[^\n]*; counters en ([0-9a-f]+) frame (\d+) ", data, re.M)
                counts = [int(n) for flags, n in readings if int(flags, 16) & 3 == 3 and int(n) <= 0xffffffff]
                if len(counts) == 2:
                    a, b = counts
                    rates.append(((b - a) & 0xffffffff) * 1e6 / (t1 - t0))
    reported = float(cg[1]) if cg else None
    boot_mhz = num("boot_millihz")
    boot_hz = boot_mhz / 1000 if boot_mhz is not None else None
    detail = f"macOS_CG_Hz={reported} live_INTF1_INTF2_Hz={[round(r,3) for r in rates] or 'unavailable'} boot_INTF1_Hz={boot_hz}"
    cg_ok = reported is not None and abs(reported-120) <= 1.2
    if not rc and cg_ok and not match(r"^snapshot ") and boot_hz is not None and abs(boot_hz-120) <= 1.2:
        print("INFO\t" + detail + "; live frame counters unavailable on this boot")
    else:
        emit(cg_ok and len(rates) == 2 and all(abs(v-120) <= 1.2 for v in rates), detail)
PY
    python3 -I -c "$code" "$1" "$2"
}

record() {
    local item=$1 data result rc=0
    shift
    if ((dry)); then
        if "$@"; then row INFO "$item" 'dry run'; else row FAIL "$item" 'could not build command plan'; fi
        return
    fi
    data=$("$@") || rc=$?
    result=$(printf '%s\n' "$data" | measure "$item" "$rc") || result=$'FAIL\tmeasurement could not be parsed'
    row "${result%%$'\t'*}" "$item" "${result#*$'\t'}"
}

stage_tools() {
    local command
    command="/usr/bin/tar -xf - -C $(q "$stage")"
    if ((dry)); then
        plan /usr/bin/tar -cf - -C "$build" "$@"
        PS "$command"
        printf 'DRY tar archive via stdin\n'
    else
        COPYFILE_DISABLE=1 /usr/bin/tar -cf - -C "$build" "$@" 2>/dev/null | T=100 PS "$command" >/dev/null
    fi
}
remove_stage() {
    PS "[ ! -d $(q "$stage/brightness-active") ] && /bin/rm -rf -- $(q "$stage")"
}
ensure_gpu_tool() {
    host /bin/bash "$native/piano-gpubench/build.sh" "$build/gpu" &&
        stage_tools gpu/PianoGpuBench.app
}

read_boot() {
    local expected
    # Use the same userland receipt as the install wrapper.
    expected=$(sed -nE 's/^LIVE_SUMS=([0-9a-f]{64})$/\1/p' "$wrapper")
    [[ "$expected" =~ ^[0-9a-f]{64}$ ]] || return 1
    PS "expected=$expected; "'receipt=$(/usr/bin/shasum -a 256 /private/var/piano/userland/SHA256SUMS 2>/dev/null)
state=unreadable
if [ -n "$receipt" ]; then
    state=mismatch
    [ "${receipt%% *}" != "$expected" ] || state=match
fi
boot=$(/usr/sbin/sysctl -n kern.boottime | /usr/bin/sed -nE "s/^\{ sec = ([0-9]+),.*/\1/p")
printf "stage=%s product=%s build=%s boot=%s\n" "$state" "$(/usr/bin/sw_vers -productVersion)" "$(/usr/bin/sw_vers -buildVersion)" "$boot"'
}

read_touch() {
    local before after idle_before idle_after devices
    local hid=(timeout 12 python3 "$native/piano-input.py")
    local idle='/usr/sbin/ioreg -c IOHIDSystem | /usr/bin/sed -nE '\''s/.*"HIDIdleTime" = ([0-9]+).*/\1/p'\'' | /usr/bin/head -1'
    local present='/usr/sbin/ioreg -r -c PianoTouchScreen -d 1 | /usr/bin/grep -c "class PianoTouchScreen,"'
    if ((dry)); then
        PS "$present"; host timeout 45 /bin/bash "$snap" "$pad" touch-before --out "$output" --no-wake
        plan "${hid[@]}" status; PS "$idle"; plan "${hid[@]}" click left; plan "${hid[@]}" status; PS "$idle"
        return
    fi
    devices=$(PS "$present") || devices=0
    printf 'device=%s\n' "$devices"
    [[ "$devices" =~ ^[1-9][0-9]*$ ]] || return 1
    # The existing helper refuses ambiguous discovery. Lead connects the selected gadget only.
    host timeout 45 /bin/bash "$snap" "$pad" touch-before --out "$output" --no-wake || true
    before=$("${hid[@]}" status </dev/null 2>/dev/null) || return 1
    sleep 2
    idle_before=$(PS "$idle") || return 1
    "${hid[@]}" click left </dev/null >/dev/null 2>&1 || return 1
    idle_after=$(PS "$idle") || return 1
    after=$("${hid[@]}" status </dev/null 2>/dev/null) || return 1
    local status_pattern='^status keyboard [01] pointer 1 commands ([0-9]+) errors ([0-9]+)$'
    [[ "$before" =~ $status_pattern ]] || return 1
    local count_before=${BASH_REMATCH[1]} errors_before=${BASH_REMATCH[2]}
    [[ "$after" =~ $status_pattern ]] || return 1
    printf 'device=%s before=%s after=%s errors_before=%s errors_after=%s idle_before=%s idle_after=%s\n' \
        "$devices" "$count_before" "${BASH_REMATCH[1]}" "$errors_before" "${BASH_REMATCH[2]}" "$idle_before" "$idle_after"
}

read_wifi() {
    # /tmp/pssh.sh uses USB link-local, including during the radio outage.
    # This transaction restores the original ON state on errors or signals.
    T=150 RS 'set -o pipefail
dev=en0
power() {
    /usr/sbin/networksetup -getairportpower "$dev" | /usr/bin/awk '\''$NF=="On" || $NF=="Off" {print tolower($NF)}'\''
}
link() { /sbin/ifconfig "$dev" | /usr/bin/grep -Eq "^en0: flags=[[:xdigit:]]+<([^>]*,)?UP(,|>)"; }
associated() {
    local current
    /sbin/ifconfig "$dev" | /usr/bin/grep -Eq "^[[:space:]]*status: active$" || return 1
    current=$(/usr/sbin/sysctl -n machdep.piano_wifi_join_current 2>/dev/null)
    if [[ "$current" =~ ^[0-9]+$ ]]; then [ "$current" -gt 0 ]; return; fi
    /usr/sbin/networksetup -getairportnetwork "$dev" |
        /usr/bin/grep -Eq "^(Current Wi-Fi Network|Current AirPort Network):[[:space:]]+[^[:space:]]"
}
ping_wifi() {
    local route gateway
    route=$(/sbin/route -n get -ifscope "$dev" default) || return 1
    gateway=$(printf "%s\n" "$route" | /usr/bin/awk '\''$1=="gateway:" {print $2}'\'')
    [ -n "$gateway" ] && /sbin/ping -n -b "$dev" -c 1 -W 1000 "$gateway" >/dev/null 2>&1
}
restore() {
    local rc=$?
    trap - EXIT
    trap "" HUP INT TERM
    for retry in 1 2 3; do
        if [ "$(power)" = on ]; then printf "restored=1\n"; exit "$rc"; fi
        /usr/sbin/networksetup -setairportpower "$dev" on >/dev/null 2>&1
        /bin/sleep 2
    done
    if [ "$(power)" = on ]; then printf "restored=1\n"; exit "$rc"; fi
    printf "restored=0\n"; exit 1
}
original=$(power)
printf "original=%s\n" "$original"
[ "$original" != off ] || exit 0
[ "$original" = on ] || exit 1
if link; then printf "up=1\n"; else printf "up=0\n"; exit 1; fi
if associated; then printf "associated=1\n"; else printf "associated=0\n"; exit 1; fi
country=$(/usr/bin/wdutil info 2>/dev/null | /usr/bin/awk -F": *" '\''/^[[:space:]]*Country Code[[:space:]]*:/ && $2 ~ /^[A-Z][A-Z]$/ {print $2; exit}'\'')
if [ -z "$country" ]; then
    country=$(/usr/sbin/ioreg -r -c PianoWifi -d 1 -l | /usr/bin/sed -nE '\''s/.*"piano-wifi-regulatory-country" = "([A-Z]{2})".*/\1/p'\'')
fi
printf "country=%s\n" "$country"
if ping_wifi; then printf "ping=1\n"; else printf "ping=0\n"; exit 1; fi
trap restore EXIT
trap "exit 1" HUP INT TERM
/usr/sbin/networksetup -setairportpower "$dev" off >/dev/null 2>&1 || exit 1
for i in 1 2 3 4 5; do
    [ "$(power)" != off ] || break
    /bin/sleep 1
done
[ "$(power)" = off ] || { printf "off=0\n"; exit 1; }
printf "off=1\n"
/bin/sleep 5
/usr/sbin/networksetup -setairportpower "$dev" on >/dev/null 2>&1 || exit 1
SECONDS=0
while [ "$SECONDS" -lt 90 ]; do
    if [ "$(power)" = on ] && link && associated && ping_wifi; then
        printf "reassociated=1\nrejoin_s=%s\n" "$SECONDS"
        exit 0
    fi
    /bin/sleep 2
done
printf "reassociated=0\nrejoin_s=%s\n" "$SECONDS"
exit 1'
}


read_brightness() {
    host make -C "$native/piano-brightness-control" "OUT=$build" &&
        stage_tools piano-brightness-control || return 1
    T=110 U "tool=$(q "$stage/piano-brightness-control"); marker=$(q "$stage/brightness-active")"'
level() {
    "$tool" --probe 2>/dev/null | /usr/bin/sed -nE '\''s/^DisplayServicesGetBrightness display=[0-9]+ level=([0-9]+(\.[0-9]+)?) status=0$/\1/p'\''
}
trim() {
    /usr/sbin/ioreg -r -c AppleARMBacklight -d 1 -l | /usr/bin/sed -nE '\''s/^[[:space:]|]*"piano-backlight-trim" = ([0-9]+)$/\1/p'\''
}
original=$(level)
original_trim=$(trim)
[[ "$original" =~ ^(0|1|0\.[0-9]+)$ && "$original_trim" =~ ^[0-9]+$ ]] || exit 1
printf "original=%s\n" "$original"
restore() {
    local rc=$? restored same
    trap - EXIT
    trap "" HUP INT TERM
    for retry in 1 2 3; do
        "$tool" --level "$original" >/dev/null 2>&1
        /bin/sleep 2
        restored=$(level)
        same=0
        [ "$(trim)" != "$original_trim" ] || same=1
        if [ "$same" = 1 ] && /usr/bin/awk -v a="$restored" -v b="$original" '\''BEGIN { exit !(a!="" && a-b<=.035 && b-a<=.035) }'\''; then
            /bin/rmdir "$marker" || exit 1
            printf "restored=%s\ntrim_restored=1\n" "$restored"
            exit "$rc"
        fi
    done
    printf "restored=%s\ntrim_restored=%s\n" "$restored" "$same"
    exit 1
}
trap restore EXIT
trap "exit 1" HUP INT TERM
/bin/mkdir "$marker" || { trap - EXIT; exit 1; }
for pct in 40 70; do
    "$tool" --level "0.$pct" >/dev/null 2>&1 || exit 1
    /bin/sleep 2
    printf "level%s=%s\n" "$pct" "$(level)"
done'
}

audio_tool() {
    host xcrun clang -arch arm64 -O2 "$native/piano-audio-route/piano-audio-route.c" \
        -framework CoreAudio -framework CoreFoundation -o "$build/audio-route"
}
audio_functions='builtin_audio() {
    local direction=$1 channels=$2
    "$route_tool" --list | /usr/bin/awk -v flag="default_$direction=1" -v ch="$channels" '\''
        index($0,flag) && /transport=bltn / && /alive=1$/ {
            for(i=1;i<=NF;i++) if ($i ~ ("^" ch "=[1-9][0-9]*$")) ok=1
        }
        END {print ok+0}'\''
}'
read_speakers() {
    audio_tool &&
        host ffmpeg -nostdin -hide_banner -loglevel error -f lavfi -i 'sine=frequency=1000:sample_rate=48000:duration=1' \
            -af volume=0.25 -c:a pcm_s16le "$build/tone.wav" &&
        stage_tools audio-route tone.wav || return 1
    U "route_tool=$(q "$stage/audio-route"); tone=$(q "$stage/tone.wav")
$audio_functions
"'builtin=$(builtin_audio out out_ch)
printf "builtin_output=%s\n" "$builtin"
# Read only the system volume tuple, without System Events or application control.
values=$(/usr/bin/osascript -e "get volume settings") || exit 1
printf "%s\n" "$values" | /usr/bin/sed -nE '\''s/^output volume:([0-9]+),.*output muted:(true|false).*$/volume=\1\nmuted=\2/p'\'' |
    /usr/bin/sed "s/muted=true/muted=1/; s/muted=false/muted=0/"
[ "$builtin" = 1 ] || exit 1
/usr/bin/afplay "$tone" >/dev/null 2>&1 || exit 1
printf "played=1\n"'
}

read_microphone() {
    audio_tool &&
        host xcrun clang -arch arm64 -O2 "$native/piano-hal-rec.c" \
            -framework AudioToolbox -framework CoreFoundation -o "$build/hal-rec" &&
        stage_tools audio-route hal-rec || return 1
    T=45 U "route_tool=$(q "$stage/audio-route"); rec=$(q "$stage/hal-rec"); wav=$(q "$stage/mic.wav")
$audio_functions
"'umask 077
builtin=$(builtin_audio in in_ch)
printf "builtin_input=%s\n" "$builtin"
[ "$builtin" = 1 ] || exit 1
trap '\''/bin/rm -f -- "$wav"'\'' EXIT
trap "exit 1" HUP INT TERM
"$rec" 3 "$wav"'
}

read_charging() {
    PS 'set -o pipefail
/usr/sbin/ioreg -r -c IOPMPowerSource -d 1 -l |
    /usr/bin/grep -E '\''"(ExternalConnected|IsCharging|CurrentCapacity)" = (Yes|No|[0-9]+)$'\'' || exit 1
/usr/sbin/ioreg -r -c PianoPower -d 1 -l |
    /usr/bin/grep -E '\''"PianoCharge" =|"PianoShipLimit(Enabled|Stop|Hold)" ='\'''
}

read_thermal() {
    RS 'set -o pipefail
for sample in 1 2 3; do
    /usr/sbin/ioreg -r -c PianoThermal -d 1 -l | /usr/bin/grep '\''"TemperaturesDeciC" ='\'' || exit 1
    /usr/sbin/sysctl -n machdep.piano_gpu_state | /usr/bin/grep -oE "raw_dC=-?[0-9]+" || exit 1
    [ "$sample" = 3 ] || /bin/sleep 5
done'
}

read_bluetooth() {
    PS 'controller=$(/usr/sbin/ioreg -r -c IOBluetoothHCIController -d 1 | /usr/bin/grep -c "class IOBluetoothHCIController")
printf "controller=%s\n" "$controller"
/usr/sbin/system_profiler SPBluetoothDataType -detailLevel mini |
    /usr/bin/awk -F": *" '\''/^[[:space:]]*Bluetooth Power[[:space:]]*:/ && $2 ~ /^(On|Off)$/ {print "powered=" $2}'\'''
}

read_cameras() {
    T=90 U 'inventory=$(/Applications/PianoCameraCapture.app/Contents/MacOS/PianoCameraCapture --inventory 2>/dev/null) || exit 1
printf "%s\n" "$inventory" | /usr/bin/awk '\''
    /device name=Front Camera([[:space:]]|$)/ {front=1}
    /device name=Rear Camera([[:space:]]|$)/ {rear=1}
    /^CAMERA_INVENTORY_COMPLETE([[:space:]]|$)/ {complete=1}
    END {printf "front=%d rear=%d complete=%d\n", front, rear, complete}'\'''
}

video_fixtures() {
    local fixtures="$repo/package/PianoVideo/tests/fixtures"
    host cp "$fixtures/v6/ibp.mp4" "$build/avc.mp4" &&
        host cp "$fixtures/v9/main8-1080.mp4" "$build/hevc.mp4" &&
        stage_tools avc.mp4 hevc.mp4
}

read_video() {
    T=45 PS "/usr/local/bin/vdec-probe $(q "$stage/$1.mp4") --require-hw --seconds 2"
}

read_gpu() {
    local bench="$stage/gpu/PianoGpuBench.app/Contents/MacOS/PianoGpuBench"
    T=100 RS "$as_gui
bench=$(q "$bench"); out=$(q "$stage/bench.txt")
"'state() { /usr/sbin/sysctl -n machdep.piano_gpu_state; }
state || exit 1
start=$(/bin/date "+%F %T")
gui "$bench" --bench3d 20 --warmup 2 --period 5 --instances 4096 --fps 120 --out "$out" >/dev/null 2>&1 &
bench_pid=$!
for sample in {1..23}; do
    /bin/sleep 1
    if ((sample > 2 && sample <= 22)); then
        reading=$(state) || break
        printf "load %s\n" "$reading"
    fi
done
wait "$bench_pid"
bench_rc=$?
printf "bench_rc=%s\n" "$bench_rc"
/usr/bin/grep "^GPUBENCH_SUMMARY " "$out" || exit 1
state || exit 1
predicate='\''process BEGINSWITH "kernel" AND (eventMessage CONTAINS[c] "gpu fault cb" OR eventMessage CONTAINS[c] "GPU RECOVER" OR eventMessage CONTAINS[c] "page fault at" OR eventMessage CONTAINS[c] "GPU LOST" OR eventMessage CONTAINS[c] "device lost")'\''
events=$(/usr/bin/log show --style compact --start "$start" --predicate "$predicate" 2>/dev/null) || exit 1
printf "%s\n" "$events" | /usr/bin/awk '\''BEGIN{IGNORECASE=1} tolower($0) ~ /^[0-9-]+ .* (gpu fault cb|gpu recover|page fault at|gpu lost|device lost)/ {n++} END{print "fault_lines=" n+0}'\'''
}

read_refresh() {
    local bench="$stage/gpu/PianoGpuBench.app/Contents/MacOS/PianoGpuBench"
    T=95 RS "$as_gui
bench=$(q "$bench"); out=$(q "$stage/modes.txt")
"'modes=$(gui "$bench" --modes --out "$out" 2>/dev/null) || exit 1
printf "%s\n" "$modes" | /usr/bin/awk '\''
    /^DISPLAY .* builtin=1 / {split($2,id,"="); builtin=id[2]}
    /^MODE .* current=1 / {
        split($9,id,"="); split($6,hz,"=")
        if (id[2]==builtin && builtin!="") print "macos_hz=" hz[2]
    }'\''
snapshot() {
    /usr/sbin/sysctl -n machdep.piano_dpu_snapshot 2>/dev/null |
        /usr/bin/grep -E "^(snapshot [0-9]+ at [0-9]+ us:|intf[12]:)"
}
/usr/sbin/ioreg -r -c PianoDpu -d 1 -l |
    /usr/bin/sed -nE '\''s/.*"piano-dpu-refresh-mhz" = ([0-9]+)$/boot_millihz=\1/p'\''
if /usr/sbin/sysctl -n machdep.piano_dpu_snapshot >/dev/null 2>&1; then
    gui "$bench" --cadence 7 --warmup 0 --fps 120 --out "$out" >/dev/null 2>&1 &
    cadence_pid=$!
    /bin/sleep 2
    snapshot
    /bin/sleep 3
    snapshot
    wait "$cadence_pid"
fi'
}

if ((dry)); then
    plan 'mkdir-and-wait' "$lock"
    if needs_stage; then
        stage='/private/var/tmp/hwregress.PLAN'
        PS 'umask 077; /usr/bin/mktemp -d /private/var/tmp/hwregress.XXXXXXXX'
    fi
else
    mkdir -p "$results" && mkdir "$output" && mkdir "$build" || exit 2
    : > "$output/results.tsv" || exit 2
    trap cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM HUP
    printf 'Results: %s\n' "$output"
    for tool in timeout python3; do
        command -v "$tool" >/dev/null || { row FAIL preflight "missing $tool"; exit 2; }
    done
    if [ ! -x /tmp/pssh.sh ] || [ ! -r "$secret" ]; then
        row FAIL preflight 'wired SSH helper or sudo credential unavailable'
        exit 2
    fi
    until mkdir "$lock" 2>/dev/null; do
        [ -d "$lock" ] || { row FAIL lock 'mkdir failed'; exit 2; }
        sleep 15
    done
    locked=1
    printf 'hwregress PID %s %s\n' "$$" "$output" > "$lock/owner" || exit 2
    if needs_stage; then
        candidate=$(PS 'umask 077; /usr/bin/mktemp -d /private/var/tmp/hwregress.XXXXXXXX') || candidate=
        if [[ "$candidate" =~ ^/private/var/tmp/hwregress\.[[:alnum:]]{8}$ ]]; then
            stage=$candidate
        else
            row FAIL staging 'tablet temporary workspace unavailable'
        fi
    fi
fi

# Capture a non-identifying boot timestamp to detect a reboot during the suite.
boot_time='/usr/sbin/sysctl -n kern.boottime | /usr/bin/sed -nE "s/^\{ sec = ([0-9]+),.*/\1/p"'
if ((dry)); then PS "$boot_time"; else boot_start=$(PS "$boot_time") || boot_start=; fi

gpu_ready=0
for item in "${items[@]}"; do
    selected "$item" || continue
    case "$item" in
        boot) record boot read_boot; kit_row cpus-8-online ;;
        thermal) record thermal read_thermal ;;
        charging) record charging read_charging ;;
        auto-brightness) kit_row backlight-auto ;;
        touch)
            record touch read_touch
            row NOT-TESTABLE-UNATTENDED touch-glass 'USB HID carries a pointer click; owner taps and drags on the actual glass' ;;
        wifi)
            if [ "$pad" = pad2 ]; then
                row NOT-TESTABLE-UNATTENDED wifi 'pad2 excluded from Wi-Fi because the pads share one MAC'
            else
                kit_row wifi-ps-sae-defaults
                record wifi read_wifi
            fi ;;
        sleep-wake)
            row NOT-TESTABLE-UNATTENDED sleep-wake 'owner presses tablet power button to sleep then wake; verify same boot, lit desktop and working input' ;;
        bluetooth) record bluetooth read_bluetooth ;;
        cameras) record cameras read_cameras ;;
        brightness|speakers|microphone|video-decode|120hz|gpu)
            if [ -z "$stage" ]; then row FAIL "$item" 'temporary tools unavailable'; continue; fi
            case "$item" in
                brightness) record brightness read_brightness ;;
                speakers) record speakers read_speakers ;;
                microphone) record microphone read_microphone ;;
                video-decode)
                    kit_row video-core-not-quarantined
                    if video_fixtures; then
                        record video-h264 read_video avc
                        record video-hevc read_video hevc
                    else
                        row FAIL video-h264 'fixture staging failed'
                        row FAIL video-hevc 'fixture staging failed'
                    fi ;;
                120hz|gpu)
                    if [ "$gpu_ready" = 0 ]; then
                        if ensure_gpu_tool; then gpu_ready=1; else gpu_ready=-1; fi
                    fi
                    if [ "$gpu_ready" != 1 ]; then row FAIL "$item" 'GPU bench staging failed'; continue; fi
                    if [ "$item" = gpu ]; then
                        kit_row gpu-smmu-faults-recover-events-this-boot
                        record gpu read_gpu
                    else
                        record 120hz read_refresh
                    fi ;;
            esac ;;
    esac
done
if ((dry)); then
    PS "$boot_time"
    if [ -n "$stage" ]; then remove_stage; fi
    stage=
    cleanup
fi
boot_end=$(PS "$boot_time") || boot_end=
if [[ "$boot_start" =~ ^[0-9]+$ && "$boot_end" = "$boot_start" ]]; then
    row INFO same-boot "boot_epoch=$boot_end"
else
    row FAIL same-boot 'boot timestamps changed or are unavailable'
fi
