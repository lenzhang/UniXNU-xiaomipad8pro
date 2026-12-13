#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# qualify-pad2-3d-and-creator-bench.sh: the prod-bench kit for the native macOS on piano (2026-12-11). It runs ON the
# tablet's macOS (or any arm64 Mac for --check/--self-test) and measures what Geekbench does not:
#   1. oryon_isa_stream_bench --json   ISA advertised vs tested at EL0, SIMD/crypto Gop/s, LSE core-pair latency, STREAM.
#   2. Blender headless Cycles          CPU (N threads) and Metal GPU render of a procedural scene made by an embedded
#                                       Python script (no .blend download); the output PNG is checked for integrity.
#   3. GravityMark 1.89                 flags found by static inspection of the binary; sustained FPS, 1 % low, GPU DVFS
#                                       residency and GPU recovery events taken from the telemetry.
# Around them it quiesces the known background load (VS Code, Spotlight) with SIGSTOP,
# samples machdep.piano_cpufreq_state and machdep.piano_gpu_state every 2 s, and on EXIT continues every process it
# stopped, stops the sampler and the keep-awake helper, and checks that pmset -g custom did not drift. It changes no
# power, thermal or policy setting (the daily defaults gate stays untouched) and never touches pad1, pad2 or the pad
# lock: the host-side driver owns those.
#
#   --check            static preflight: tools, the C source, the app bundles (plutil/lipo/strings only, nothing is
#                      launched), the piano sysctls when present. Exit 0, or 2 when something required is missing.
#   --self-test        host-only: builds and runs oryon_isa_stream_bench --self-test, then the whole --run pipeline
#                      against stub Blender/GravityMark programs, and unit-checks the parsers. No app is launched.
#   --run              the real measurement; refuses on a Mac without the piano sysctls unless --allow-nonpiano.
#   --restore FILE     SIGCONT the processes listed in a quiesce.pids file left by a killed run.
#   --build DIR        compile oryon_isa_stream_bench into DIR (for a tablet without clang) and exit.
#   --emit-blender-script FILE   write the embedded Cycles benchmark script to FILE and exit.
# Options: --out DIR  --quick  --threads N (default 8)  --samples N  --res WxH  --gravity-seconds N (default 60)
#          --no-quiesce  --probe-el0  --skip oryon|blender-cpu|blender-gpu|gravity  --allow-nonpiano
# Environment: ORYON_BENCH BLENDER_BIN GRAVITYMARK_APP GRAVITYMARK_BIN SYSCTL_BIN (stubs for the self-test).
# Exit codes: 0 pass, 1 a measurement failed or a gate tripped, 2 usage or environment.
set -euo pipefail
export LC_ALL=C
umask 077

here=$(cd "$(dirname "$0")" && pwd -P)
bench_src="$here/oryon_isa_stream_bench.c"
blender_bin=${BLENDER_BIN:-$HOME/Applications/Blender.app/Contents/MacOS/Blender}
gravity_app=${GRAVITYMARK_APP:-/Applications/GravityMark_1.89.app}
gravity_bin=${GRAVITYMARK_BIN:-}
sysctl_bin=${SYSCTL_BIN:-/usr/sbin/sysctl}
oryon_bin=${ORYON_BENCH:-}

mode="" out="" restore_file="" build_dir="" emit_to=""
probe_el0=0 quick=0 quiesce=1 allow_nonpiano=0 threads=8 samples=128 res=1280x720 gm_seconds=60 skip=" "

usage() { sed -n '2,/^set -euo/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'; }
die() { printf '%s\n' "$*" >&2; exit 2; }
note() { printf '%s %s\n' "$(date +%H:%M:%S)" "$*" >&2; }
need_arg() { [[ $# -ge 2 ]] || die "$1 needs a value"; }

while [[ $# -gt 0 ]]; do
    case "$1" in
        --check|--self-test|--run) mode=${1#--} ;;
        --restore) need_arg "$@"; mode=restore; restore_file=$2; shift ;;
        --build) need_arg "$@"; mode=build; build_dir=$2; shift ;;
        --emit-blender-script) need_arg "$@"; mode=emit; emit_to=$2; shift ;;
        --out) need_arg "$@"; out=$2; shift ;;
        --quick) quick=1 ;;
        --threads) need_arg "$@"; threads=$2; shift ;;
        --samples) need_arg "$@"; samples=$2; shift ;;
        --res) need_arg "$@"; res=$2; shift ;;
        --gravity-seconds) need_arg "$@"; gm_seconds=$2; shift ;;
        --no-quiesce) quiesce=0 ;;
        --probe-el0) probe_el0=1 ;;
        --allow-nonpiano) allow_nonpiano=1 ;;
        --skip) need_arg "$@"; skip="$skip$2 "; shift ;;
        -h|--help) usage; exit 0 ;;
        *) die "unknown argument: $1 (see --help)" ;;
    esac
    shift
done
[[ -n $mode ]] || { usage >&2; exit 2; }
[[ $threads =~ ^[1-9][0-9]*$ && $samples =~ ^[1-9][0-9]*$ && $gm_seconds =~ ^[1-9][0-9]*$ ]] ||
    die "--threads, --samples and --gravity-seconds take positive integers"
[[ $res =~ ^[1-9][0-9]*x[1-9][0-9]*$ ]] || die "--res takes WxH"
if [[ $quick == 1 ]]; then
    [[ $samples -le 16 ]] || samples=16
    [[ $res != 1280x720 ]] || res=640x360
    [[ $gm_seconds -le 15 ]] || gm_seconds=15
fi

want() { [[ $skip != *" $1 "* ]]; }
have() { command -v "$1" >/dev/null 2>&1; }
piano_present() { "$sysctl_bin" -n machdep.piano_cpufreq_state >/dev/null 2>&1; }
read_sysctl() { "$sysctl_bin" -n "$1" 2>/dev/null | tr '\t\n' '  ' || true; }

# The status table every section writes and the summarizer reads: section, PASS|FAIL|SKIP|INFO, detail.
status_file=""
record() {
    local section=$1 st=$2 detail=${3:-}
    detail=${detail//$'\t'/ }
    detail=${detail//$'\n'/ }
    [[ -z $status_file ]] || printf '%s\t%s\t%s\n' "$section" "$st" "$detail" >> "$status_file"
    note "$st $section${detail:+: $detail}"
}

# ---- the C tool ------------------------------------------------------------------------------------------------------
# A prebuilt ORYON_BENCH wins; otherwise the source is compiled with the plain clang a tablet or a host has.
build_oryon() {   # build_oryon DIR -> prints the binary path
    local dir=$1
    mkdir -p "$dir"
    have clang || return 1
    clang -arch arm64 -O3 -std=gnu11 -Wall -Wextra -o "$dir/oryon_isa_stream_bench" "$bench_src" || return 1
    printf '%s\n' "$dir/oryon_isa_stream_bench"
}

# ---- static inspection of the app bundles (nothing is launched) -------------------------------------------------------
bundle_exe() {   # bundle_exe APP [PREFERRED] -> path to the preferred executable or CFBundleExecutable
    local app=$1 name=${2:-}
    if [[ -z $name || ! -f $app/Contents/MacOS/$name || ! -x $app/Contents/MacOS/$name ]]; then
        name=$(plutil -extract CFBundleExecutable raw -o - "$app/Contents/Info.plist" 2>/dev/null) || return 1
    fi
    printf '%s/Contents/MacOS/%s\n' "$app" "$name"
}
bundle_version() { plutil -extract CFBundleShortVersionString raw -o - "$1/Contents/Info.plist" 2>/dev/null || echo unknown; }
macho_arm64() { have lipo && lipo -archs "$1" 2>/dev/null | tr ' ' '\n' | grep -qx arm64; }

# Command-line words of GravityMark found in its binary, one per line, without the leading dashes. A flag is only
# passed when its word is really in the binary, so an unknown build degrades to the plain run instead of a usage error.
gravity_words() {
    local bin=$1 w
    have strings || return 0
    for w in metal api benchmark fps seconds close count width height fullscreen vsync temporal info times image; do
        if strings -a -n 3 "$bin" 2>/dev/null | grep -Ex -- "-{0,2}$w" >/dev/null; then printf '%s\n' "$w"; fi
    done
}

cmd_check() {
    local bad=0 tool exe
    /bin/bash -n "$0" && echo "ok   bash syntax"
    for tool in python3 plutil strings lipo pgrep clang; do
        if have "$tool"; then echo "ok   tool $tool"; else echo "MISS tool $tool"; [[ $tool == clang ]] || bad=1; fi
    done
    [[ -f $bench_src ]] && echo "ok   source $bench_src" || { echo "MISS $bench_src"; bad=1; }
    if have clang; then
        local tmp; tmp=$(mktemp -d "${TMPDIR:-/tmp}/qbench-check.XXXXXX")
        if clang -arch arm64 -O3 -std=gnu11 -Wall -Wextra -fsyntax-only "$bench_src" 2>"$tmp/err"; then echo "ok   oryon_isa_stream_bench compiles"
        else echo "FAIL oryon_isa_stream_bench does not compile"; head -5 "$tmp/err"; bad=1; fi
        rm -f "$tmp/err"; rmdir "$tmp"
    fi
    if [[ -x $blender_bin ]]; then
        macho_arm64 "$blender_bin" && echo "ok   Blender $(bundle_version "${blender_bin%/Contents/MacOS/*}") arm64" || { echo "FAIL Blender is not arm64"; bad=1; }
    else echo "info Blender not found at $blender_bin (needed only for --run)"; fi
    if [[ -d $gravity_app ]]; then
        exe=${gravity_bin:-$(bundle_exe "$gravity_app" GravityMark || true)}
        if [[ -n $exe && -x $exe ]]; then
            echo "ok   GravityMark $(bundle_version "$gravity_app") executable: ${exe##*/}; words: $(gravity_words "$exe" | tr '\n' ' ')"
        else echo "FAIL GravityMark has no executable"; bad=1; fi
    else echo "info GravityMark not found at $gravity_app (needed only for --run)"; fi
    if piano_present; then echo "ok   piano sysctls readable"; else echo "info piano sysctls absent (a host, not the tablet)"; fi
    [[ $bad == 0 ]] && echo "check passed" || { echo "check FAILED"; return 2; }
}

# ---- quiesce: SIGSTOP the known background load, SIGCONT it on EXIT -----------------------------------------------------
# Nothing is killed or reconfigured: a stopped process keeps its state and a SIGCONT resumes it, so a run that dies
# anywhere leaves at most stopped processes, listed in quiesce.pids for --restore. Spotlight's daemons are root's and
# need sudo -n; without it they stay running and the run says so.
quiesce_file=""
quiesce_signal() {   # quiesce_signal STOP|CONT PID USE_SUDO
    if [[ $3 == 1 ]]; then sudo -n kill "-$1" "$2" 2>/dev/null; else kill "-$1" "$2" 2>/dev/null; fi
}
quiesce_apply() {
    local spec kind pat pid comm sudo_used stopped=0 denied=0 pids
    : > "$quiesce_file"
    # Suspending media services through wake can leave orphaned video players on display sleep.
    for spec in 'f:/Visual Studio Code.app/' 'x:mds' 'x:mds_stores' 'x:mdworker_shared'; do
        kind=${spec%%:*}
        pat=${spec#*:}
        if [[ $kind == f ]]; then pids=$(pgrep -f -- "$pat" 2>/dev/null || true); else pids=$(pgrep -x -- "$pat" 2>/dev/null || true); fi
        for pid in $pids; do
            [[ $pid != "$$" && $pid != "$PPID" ]] || continue
            comm=$(ps -o comm= -p "$pid" 2>/dev/null || true)
            [[ -n $comm ]] || continue
            sudo_used=0
            if quiesce_signal STOP "$pid" 0; then :
            elif quiesce_signal STOP "$pid" 1; then sudo_used=1
            else denied=$((denied + 1)); continue; fi
            printf '%s\t%s\t%s\n' "$pid" "$comm" "$sudo_used" >> "$quiesce_file"
            stopped=$((stopped + 1))
        done
    done
    record quiesce INFO "stopped=$stopped denied=$denied (VS Code, Spotlight)"
}
restore_from() {   # restore_from FILE: continue every listed process whose name still matches
    local pid comm sudo_used now n=0
    [[ -s $1 ]] || return 0
    while IFS=$'\t' read -r pid comm sudo_used; do
        now=$(ps -o comm= -p "$pid" 2>/dev/null || true)
        [[ $now == "$comm" ]] || continue
        quiesce_signal CONT "$pid" "$sudo_used" && n=$((n + 1)) || note "could not continue pid $pid ($comm)"
    done < "$1"
    note "continued $n process(es)"
}

# ---- telemetry: one row per source every 2 s, phase markers on the side ---------------------------------------------------
telem_pid="" caffeine_pid=""
telemetry_loop() {
    local t line
    while :; do
        t=$(date +%s)
        line=$(read_sysctl machdep.piano_cpufreq_state); printf '%s\tcpu\t%s\n' "$t" "$line"
        line=$(read_sysctl machdep.piano_gpu_state); printf '%s\tgpu\t%s\n' "$t" "$line"
        sleep 2
    done
}
mark() { printf '%s\t%s\t%s\n' "$(date +%s)" "$1" "$2" >> "$out/phases.tsv"; }

pmset_snapshot() { if have pmset; then pmset -g custom 2>/dev/null || true; fi; }

run_started=0
finish() {
    local rc=$?
    trap - EXIT INT TERM HUP
    if [[ -n $telem_pid ]]; then kill "$telem_pid" 2>/dev/null || true; wait "$telem_pid" 2>/dev/null || true; fi
    if [[ -n $caffeine_pid ]]; then kill "$caffeine_pid" 2>/dev/null || true; fi
    [[ -z $quiesce_file ]] || restore_from "$quiesce_file" || true
    if [[ $run_started == 1 ]]; then
        pmset_snapshot > "$out/pmset-after.txt"
        if cmp -s "$out/pmset-before.txt" "$out/pmset-after.txt"; then record power-defaults PASS "pmset -g custom unchanged"
        else record power-defaults FAIL "pmset -g custom drifted during the run (diff pmset-before.txt pmset-after.txt)"; fi
        mark run end
        summarize || rc=1
        [[ $rc != 0 || $(summary_failures) == 0 ]] || rc=1
        note "results in $out"
    fi
    exit "$rc"
}

# ---- embedded helpers (written to the run directory, run with python3 -I or by Blender) -----------------------------------
emit_blender_script() {
    cat > "$1" <<'PY'
# Cycles benchmark scene, built from nothing so no .blend has to be downloaded: a seeded field of spheres, rings and
# Suzanne heads with metal, glass, diffuse and emissive materials on a noisy ground, lit by an area light and a sun.
# Run: Blender -b -P this.py -- MODE PNG JSON SAMPLES RESX RESY THREADS   (MODE = cpu or gpu)
import json, math, random, sys, time
import bpy
from mathutils import Vector

mode, png, jpath = sys.argv[-7], sys.argv[-6], sys.argv[-5]
samples, rx, ry, threads = (int(v) for v in sys.argv[-4:])
res = {"mode": mode, "ok": False, "blender": bpy.app.version_string, "samples": samples, "res": [rx, ry]}


def done(code, **kw):
    res.update(kw)
    with open(jpath, "w") as f:
        json.dump(res, f, indent=1)
    sys.exit(code)


def socket(node, *names, value=None):
    for n in names:
        if n in node.inputs:
            if value is not None:
                node.inputs[n].default_value = value
            return node.inputs[n]
    return None


def material(name, color, metallic=0.0, rough=0.5, trans=0.0, emit=0.0):
    m = bpy.data.materials.new(name)
    m.use_nodes = True
    b = m.node_tree.nodes["Principled BSDF"]
    socket(b, "Base Color", value=(*color, 1.0))
    socket(b, "Metallic", value=metallic)
    socket(b, "Roughness", value=rough)
    if trans:
        socket(b, "Transmission Weight", "Transmission", value=trans)
        socket(b, "IOR", value=1.45)
    if emit:
        socket(b, "Emission Color", "Emission", value=(*color, 1.0))
        socket(b, "Emission Strength", value=emit)
    return m


try:
    bpy.ops.wm.read_factory_settings(use_empty=True)
    sc = bpy.context.scene
    sc.render.engine = "CYCLES"
    cy = sc.cycles
    cy.samples, cy.seed, cy.use_denoising, cy.use_adaptive_sampling = samples, 7, False, False
    cy.max_bounces, cy.transmission_bounces, cy.glossy_bounces = 8, 8, 6
    sc.render.resolution_x, sc.render.resolution_y, sc.render.resolution_percentage = rx, ry, 100
    sc.render.image_settings.file_format, sc.render.image_settings.color_mode = "PNG", "RGB"
    sc.render.filepath = png
    prefs = bpy.context.preferences.addons["cycles"].preferences
    if mode == "gpu":
        prefs.compute_device_type = "METAL"
        (getattr(prefs, "refresh_devices", None) or prefs.get_devices)()
        gpus = [d for d in prefs.devices if d.type == "METAL"]
        for d in prefs.devices:
            d.use = d.type == "METAL"
        res["devices"] = [d.name for d in gpus]
        if not gpus:
            done(3, error="no METAL device", all_devices=[(d.name, d.type) for d in prefs.devices])
        cy.device = "GPU"
    else:
        prefs.compute_device_type = "NONE"
        cy.device = "CPU"
        sc.render.threads_mode, sc.render.threads = "FIXED", threads
        res["devices"] = ["CPU x%d" % threads]

    rnd = random.Random(20261211)
    bpy.ops.mesh.primitive_plane_add(size=60, location=(0, 0, 0))
    ground = bpy.context.active_object
    gm = material("ground", (0.35, 0.36, 0.4), rough=0.35)
    tex = gm.node_tree.nodes.new("ShaderNodeTexNoise")
    tex.inputs["Scale"].default_value = 3.0
    gm.node_tree.links.new(tex.outputs["Fac"], gm.node_tree.nodes["Principled BSDF"].inputs["Roughness"])
    ground.data.materials.append(gm)
    mats = [material("metal", (0.9, 0.7, 0.3), 1.0, 0.12), material("glass", (0.8, 0.95, 1.0), 0.0, 0.02, 1.0),
            material("red", (0.8, 0.1, 0.08), 0.0, 0.4), material("teal", (0.05, 0.6, 0.55), 0.0, 0.25),
            material("lamp", (1.0, 0.75, 0.4), emit=25.0), material("chrome", (0.95, 0.95, 0.97), 1.0, 0.03)]
    for i in range(48):
        x, y = rnd.uniform(-9, 9), rnd.uniform(-9, 9)
        kind = i % 3
        if kind == 0:
            r = rnd.uniform(0.4, 1.1)
            bpy.ops.mesh.primitive_uv_sphere_add(segments=64, ring_count=32, radius=r, location=(x, y, r))
        elif kind == 1:
            bpy.ops.mesh.primitive_torus_add(major_radius=0.8, minor_radius=0.25, location=(x, y, 0.5),
                                             rotation=(rnd.uniform(0, 3), rnd.uniform(0, 3), 0))
        else:
            bpy.ops.mesh.primitive_monkey_add(size=1.6, location=(x, y, 0.9), rotation=(0, 0, rnd.uniform(0, 6.28)))
            bpy.context.active_object.modifiers.new("sub", "SUBSURF").levels = 2
        bpy.context.active_object.data.materials.append(mats[rnd.randrange(len(mats))])
    bpy.ops.object.light_add(type="AREA", location=(-6, -6, 9))
    bpy.context.active_object.data.energy, bpy.context.active_object.data.size = 1500.0, 6.0
    bpy.ops.object.light_add(type="SUN", location=(0, 0, 10), rotation=(0.7, 0.2, 0.5))
    bpy.context.active_object.data.energy = 2.5
    world = bpy.data.worlds.new("w")
    world.use_nodes = True
    world.node_tree.nodes["Background"].inputs["Color"].default_value = (0.05, 0.08, 0.14, 1.0)
    sc.world = world
    bpy.ops.object.camera_add(location=(11, -13, 7))
    cam = bpy.context.active_object
    cam.rotation_euler = (Vector((0, 0, 1)) - cam.location).to_track_quat("-Z", "Y").to_euler()
    cam.data.lens = 35
    sc.camera = cam

    t0 = time.perf_counter()
    bpy.ops.render.render(write_still=True)
    dt = time.perf_counter() - t0
    done(0, ok=True, seconds=round(dt, 3), msamples_per_s=round(samples * rx * ry / dt / 1e6, 3), png=png)
except SystemExit:
    raise
except BaseException as e:  # a Blender or Metal failure must still leave a JSON record
    done(4, error="%s: %s" % (type(e).__name__, e))
PY
}

emit_png_check() {
    cat > "$1" <<'PY'
# python3 -I png_check.py FILE WIDTH HEIGHT -> one JSON line; exit 0 when the PNG is whole and not a flat fill.
import json, struct, sys, zlib
path, w, h = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
r = {"ok": False}
try:
    d = open(path, "rb").read()
    assert d[:8] == b"\x89PNG\r\n\x1a\n", "bad signature"
    pos, idat, seen, ihdr = 8, b"", [], None
    while pos < len(d):
        n, typ = struct.unpack(">I4s", d[pos:pos + 8])
        body, crc = d[pos + 8:pos + 8 + n], d[pos + 8 + n:pos + 12 + n]
        assert len(crc) == 4 and struct.unpack(">I", crc)[0] == zlib.crc32(typ + body), "bad CRC in " + typ.decode()
        seen.append(typ.decode())
        if typ == b"IHDR":
            ihdr = struct.unpack(">IIBBBBB", body)
        elif typ == b"IDAT":
            idat += body
        pos += 12 + n
    assert ihdr and seen[0] == "IHDR" and seen[-1] == "IEND", "chunk order"
    assert ihdr[0] == w and ihdr[1] == h, "size %dx%d, wanted %dx%d" % (ihdr[0], ihdr[1], w, h)
    ch = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ihdr[3]]
    raw = zlib.decompress(idat)
    assert len(raw) == h * (1 + (w * ch * ihdr[2] + 7) // 8), "decoded size mismatch"
    distinct = len(set(raw[:: max(1, len(raw) // 65536)]))
    assert distinct >= 8 and len(idat) >= w * h // 40, "flat image (%d distinct values, %d bytes of IDAT)" % (distinct, len(idat))
    r.update(ok=True, width=w, height=h, idat_bytes=len(idat), distinct=distinct)
except Exception as e:
    r["error"] = "%s: %s" % (type(e).__name__, e)
print(json.dumps(r))
sys.exit(0 if r["ok"] else 1)
PY
}

jget() { python3 -I -c 'import json,sys
try:
    v = json.load(open(sys.argv[1]))
    for k in sys.argv[2].split("."):
        v = v[int(k)] if isinstance(v, list) else v[k]
    print(v if not isinstance(v, (list, dict)) else json.dumps(v))
except Exception:
    pass' "$1" "$2"; }

# run_limited SECONDS LOG CMD...: the command's status, 124 on timeout (macOS has no timeout(1)).
run_limited() {
    local limit=$1 log=$2 pid waited=0 rc=0
    shift 2
    "$@" > "$log" 2>&1 &
    pid=$!
    while kill -0 "$pid" 2>/dev/null; do
        if (( waited >= limit )); then
            kill "$pid" 2>/dev/null || true; sleep 2; kill -9 "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
            return 124
        fi
        sleep 1
        waited=$((waited + 1))
    done
    wait "$pid" || rc=$?
    return "$rc"
}

run_blender() {   # run_blender cpu|gpu
    local m=$1 png="$out/blender-$1.png" json="$out/blender-$1.json" rc=0 devs secs w=${res%x*} h=${res#*x} limit=900
    want "blender-$m" || { record "blender-$m" SKIP "--skip"; return 0; }
    [[ $quick == 1 ]] && limit=300
    [[ -x $blender_bin ]] || { record "blender-$m" FAIL "no Blender at $blender_bin"; return 0; }
    mark "blender-$m" begin
    run_limited "$limit" "$out/blender-$m.log" "$blender_bin" -b --factory-startup -noaudio -P "$out/cycles_bench.py" -- \
        "$m" "$png" "$json" "$samples" "$w" "$h" "$threads" || rc=$?
    mark "blender-$m" end
    if [[ $rc != 0 ]]; then
        record "blender-$m" FAIL "Blender exited $rc ($(jget "$json" error)); see blender-$m.log"
        return 0
    fi
    if ! python3 -I "$out/png_check.py" "$png" "$w" "$h" > "$out/blender-$m.png.json"; then
        record "blender-$m" FAIL "output PNG rejected: $(jget "$out/blender-$m.png.json" error)"
        return 0
    fi
    devs=$(jget "$json" devices); secs=$(jget "$json" seconds)
    if [[ $m == gpu ]] && piano_present && [[ $devs != *Adreno* ]]; then
        record "blender-$m" FAIL "rendered on $devs, not the Adreno 830 (Metal fell back)"
        return 0
    fi
    record "blender-$m" PASS "seconds=$secs msamples_per_s=$(jget "$json" msamples_per_s) devices=$devs"
}

run_oryon() {
    want oryon || { record oryon SKIP "--skip"; return 0; }
    local bin=$oryon_bin rc=0 line
    local args=(--json "$out/oryon.json" --out "$out/oryon.txt" --threads "$threads")
    if [[ -z $bin ]]; then
        bin=$(build_oryon "$out/bin" 2> "$out/oryon-build.log") || { record oryon FAIL "no ORYON_BENCH and the source did not build (see oryon-build.log; try --build DIR on the host)"; return 0; }
    fi
    [[ $quick != 1 ]] || args+=(--quick)
    [[ $probe_el0 != 1 ]] || args+=(--probe-el0)
    mark oryon begin
    run_limited 900 "$out/oryon.stdout" "$bin" "${args[@]}" || rc=$?
    mark oryon end
    if [[ ! -s $out/oryon.json ]]; then record oryon FAIL "exit $rc and no JSON (see oryon.stdout)"; return 0; fi
    line=$(python3 -I - "$out/oryon.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
c = {}
for f in d.get("isa", []):
    if f.get("advertised") == "yes":
        c[f["tested_el0"]] = c.get(f["tested_el0"], 0) + 1
st = {(x["kernel"], x["threads"]): x["gbps_best"] for x in (d.get("stream") or {}).get("cases", [])}
n = d["host"]["threads"]
print("advertised: " + " ".join("%s=%d" % kv for kv in sorted(c.items())) +
      " | triad GB/s 1t=%s %dt=%s" % (st.get(("Triad", 1), "n/a"), n, st.get(("Triad", n), "n/a")))
PY
    ) || line="unparsable JSON"
    if [[ $rc == 0 ]]; then record oryon PASS "$line"; else record oryon FAIL "exit $rc: $line"; fi
}

gpu_recovery_guard() {   # gpu_recovery_guard NAME BEFORE: FAIL when the driver's recovery text changed since BEFORE
    local now
    now=$(read_sysctl machdep.piano_gpu_recovery)
    if [[ -z $2 && -z $now ]]; then record "$1-gpu-faults" INFO "machdep.piano_gpu_recovery not readable here"
    elif [[ $now == "$2" ]]; then record "$1-gpu-faults" PASS "0 GPU recovery events"
    else record "$1-gpu-faults" FAIL "machdep.piano_gpu_recovery changed: [$2] -> [$now]"; fi
}

emit_gravity_parse() {
    cat > "$1" <<'PY'
# python3 -I gravity_parse.py LOG [TIMES] -> JSON of the benchmark's FPS and frame times.
import json, math, re, sys

def read_frame_times(path):
    # GravityMark's -times rows are "frame: elapsed_seconds frame_seconds ...".
    samples = []
    try:
        with open(path, errors="replace") as stream:
            for line in stream:
                frame, sep, rest = line.partition(":")
                fields = rest.split()
                if not sep or not frame.strip().isdigit() or len(fields) < 2:
                    continue
                try:
                    ms = float(fields[1]) * 1000
                except ValueError:
                    continue
                if math.isfinite(ms) and ms > 0:
                    samples.append(ms)
    except OSError:
        return []
    return samples

text = open(sys.argv[1], errors="replace").read()
fps = [float(m.group(1) or m.group(2)) for m in re.finditer(r"(?i)\bfps\b\D{0,12}(\d+(?:\.\d+)?)|(\d+(?:\.\d+)?)\s*fps", text)]
fps = [v for v in fps if 0 < v < 100000]
ms = [float(m.group(1)) for m in re.finditer(r"(?i)(?:frame ?time|ms/frame)\D{0,12}(\d+(?:\.\d+)?)", text)]
times = read_frame_times(sys.argv[2]) if len(sys.argv) > 2 else []
if times:
    ms = times
    fps = [1000.0 / v for v in times]
score = re.search(r"(?i)\bscore\b\D{0,12}(\d+)", text)
r = {"fps_samples": len(fps), "frame_time_samples": len(ms), "score": int(score.group(1)) if score else None}
if fps:
    s = sorted(fps)
    avg_fps = 1000.0 * len(times) / sum(times) if times else sum(fps) / len(fps)
    r.update(avg_fps=round(avg_fps, 2), min_fps=s[0], max_fps=s[-1],
             p1_low_fps=s[int(len(s) * 0.01)])   # the 1 % low: the value 1 % of the samples fall below
    r["p1_low_frame_ms"] = round(1000.0 / r["p1_low_fps"], 3)
if ms:
    s = sorted(ms)
    r["p99_frame_ms"] = s[min(len(s) - 1, int(len(s) * 0.99))]
print(json.dumps(r))
PY
}

run_gravity() {
    want gravity || { record gravity SKIP "--skip"; return 0; }
    local exe limit pre rc=0 args=() words finishes=0
    local times="$out/gravitymark-times.txt" screenshot="$out/gravitymark.png"
    exe=${gravity_bin:-$(bundle_exe "$gravity_app" GravityMark || true)}
    if [[ -z $exe || ! -x $exe ]]; then record gravity FAIL "no GravityMark at $gravity_app"; return 0; fi
    if piano_present && ! pgrep -x WindowServer >/dev/null 2>&1; then record gravity SKIP "no WindowServer session (GravityMark is a windowed app)"; return 0; fi
    words=" $(gravity_words "$exe" | tr '\n' ' ')"
    printf '%s\n' "$words" > "$out/gravitymark.words"
    if [[ $words == *" metal "* ]]; then args+=(-metal); elif [[ $words == *" api "* ]]; then args+=(-api metal); fi
    [[ $words != *" temporal "* ]] || args+=(-temporal 1)
    [[ $words != *" fps "* ]] || args+=(-fps 1)
    [[ $words != *" info "* ]] || args+=(-info 1)
    [[ $words != *" benchmark "* ]] || args+=(-benchmark 1)
    [[ $words != *" seconds "* ]] || args+=(-seconds "$gm_seconds")
    [[ $words != *" close "* ]] || args+=(-close 1)
    [[ $words != *" times "* ]] || args+=(-times "$times")
    [[ $words != *" image "* ]] || args+=(-image "$screenshot")
    rm -f -- "$times" "$screenshot"
    limit=$((gm_seconds + 120))
    if [[ $words == *" seconds "* ]]; then
        finishes=1
    elif [[ $words == *" benchmark "* && $words == *" close "* ]]; then
        # The engine saves -times and -image as its fixed-length benchmark finishes.
        finishes=1
        limit=$((gm_seconds + 300))
    fi
    pre=$(read_sysctl machdep.piano_gpu_recovery)
    note "GravityMark: ${args[*]+"${args[*]}"} (words found:$words)"
    mark gravity begin
    (
        if [[ $exe == */Contents/MacOS/* ]]; then
            cd -- "$(dirname -- "$exe")" || exit 1
            exe="./${exe##*/}"
        fi
        run_limited "$limit" "$out/gravitymark.log" "$exe" ${args[@]+"${args[@]}"}
    ) || rc=$?
    mark gravity end
    # Fallback executables without a way to end the run are stopped by the watchdog.
    if [[ $rc == 124 && $finishes == 0 ]]; then rc=0; fi
    emit_gravity_parse "$out/gravity_parse.py"
    python3 -I "$out/gravity_parse.py" "$out/gravitymark.log" "$times" > "$out/gravity.json" || echo '{}' > "$out/gravity.json"
    if [[ $rc != 0 ]]; then record gravity FAIL "GravityMark exited $rc (see gravitymark.log)"
    else record gravity PASS "fps_samples=$(jget "$out/gravity.json" fps_samples) avg_fps=$(jget "$out/gravity.json" avg_fps) p1_low_fps=$(jget "$out/gravity.json" p1_low_fps) score=$(jget "$out/gravity.json" score) args=${args[*]+"${args[*]}"}"; fi
    gpu_recovery_guard gravity "$pre"
}

# ---- summary: results.json and SUMMARY.txt from the status table, the phases and the telemetry ----------------------------
emit_summarize() {
    cat > "$1" <<'PY'
# python3 -I summarize.py RUNDIR -> results.json + SUMMARY.txt. Residency: each 2 s telemetry row counts as 2 s at its MHz.
import json, os, re, sys
d = sys.argv[1]
def rd(n):
    p = os.path.join(d, n)
    return open(p, errors="replace").read().splitlines() if os.path.exists(p) else []
def js(n):
    try:
        return json.load(open(os.path.join(d, n)))
    except Exception:
        return None
status = [l.split("\t", 2) + [""] * 2 for l in rd("status.tsv")]
phases, begin = {}, {}
for l in rd("phases.tsv"):
    t, name, what = l.split("\t")
    if what == "begin":
        begin[name] = int(t)
    elif name in begin:
        phases[name] = (begin[name], int(t))
rows = []
for l in rd("telemetry.tsv"):
    p = l.split("\t", 2)
    if len(p) == 3 and p[2].strip():
        rows.append((int(p[0]), p[1], p[2]))
def kv(s, k):
    m = re.search(r"\b%s=(-?\d+)" % k, s)
    return int(m.group(1)) if m else None
def stats(v):
    v = sorted(v)
    return {"min": v[0], "median": v[len(v) // 2], "max": v[-1], "n": len(v)} if v else None
def res_delta(a, b):
    ra = dict(x.split(":") for x in a.split(",") if ":" in x)
    rb = dict(x.split(":") for x in b.split(",") if ":" in x)
    dd = {int(k): int(rb[k]) - int(ra.get(k, 0)) for k in rb}
    tot = sum(v for v in dd.values() if v > 0)
    return {k: round(100.0 * v / tot, 1) for k, v in sorted(dd.items()) if v > 0} if tot else {}
tele = {}
for name, (t0, t1) in phases.items():
    g = [r[2] for r in rows if r[1] == "gpu" and t0 <= r[0] <= t1]
    c = [r[2] for r in rows if r[1] == "cpu" and t0 <= r[0] <= t1]
    e = {"seconds": t1 - t0, "gpu_samples": len(g), "cpu_samples": len(c)}
    mh = [kv(s, "mhz") for s in g if kv(s, "mhz") is not None]
    if mh:
        e["gpu_mhz"] = stats(mh)
        e["gpu_residency_pct"] = {str(k): round(100.0 * mh.count(k) / len(mh), 1) for k in sorted(set(mh))}
        e["gpu_bind"] = sorted({m.group(1) for s in g for m in [re.search(r"\bbind=(\S+)", s)] if m})
    for s0, s1, tag in ((c[0], c[-1], "") ,) if len(c) >= 1 else ():
        skin = [kv(s, "skin_mC") for s in c if kv(s, "skin_mC") is not None]
        if skin:
            e["skin_mC_max"] = max(skin)
        for cl in ("c0", "c1"):
            seg = lambda s: next((x for x in s.split(" | ") if x.strip().startswith(cl + " ")), "")
            now = [kv(seg(s), "now_mhz") for s in c if kv(seg(s), "now_mhz") is not None]
            if now:
                e[cl + "_mhz"] = stats(now)
            ra = re.search(r"res_ms=(\S+)", seg(s0)); rb = re.search(r"res_ms=(\S+)", seg(s1))
            if ra and rb and len(c) >= 2:
                e[cl + "_residency_pct"] = res_delta(ra.group(1), rb.group(1))
    tele[name] = e
out = {"status": [{"section": s[0], "status": s[1], "detail": s[2]} for s in status], "telemetry": tele,
       "oryon": js("oryon.json"), "blender_cpu": js("blender-cpu.json"), "blender_gpu": js("blender-gpu.json"),
       "gravity": js("gravity.json")}
json.dump(out, open(os.path.join(d, "results.json"), "w"), indent=1)
lines = ["prod-bench kit summary", ""]
for s in status:
    lines.append("%-5s %-22s %s" % (s[1], s[0], s[2]))
lines.append("")
for name, e in tele.items():
    bits = ["%ss" % e["seconds"]]
    if "gpu_mhz" in e:
        bits.append("gpu mhz %(min)s/%(median)s/%(max)s" % e["gpu_mhz"])
    for cl in ("c0", "c1"):
        if cl + "_mhz" in e:
            bits.append("%s mhz %s/%s/%s" % ((cl,) + tuple(e[cl + "_mhz"][k] for k in ("min", "median", "max"))))
    if "skin_mC_max" in e:
        bits.append("skin max %.1f C" % (e["skin_mC_max"] / 1000.0))
    lines.append("%-12s %s" % (name, "  ".join(bits)))
open(os.path.join(d, "SUMMARY.txt"), "w").write("\n".join(lines) + "\n")
print("\n".join(lines))
PY
}
summarize() { emit_summarize "$out/summarize.py"; python3 -I "$out/summarize.py" "$out" > /dev/null; }
summary_failures() { grep -c $'\tFAIL\t' "$status_file" 2>/dev/null || true; }

cmd_run() {
    [[ $(uname -m) == arm64 ]] || die "--run needs an arm64 Mac"
    if ! piano_present && [[ $allow_nonpiano == 0 ]]; then
        die "no machdep.piano_cpufreq_state here: --run is for the tablet (--allow-nonpiano is for stub runs)"
    fi
    out=${out:-${TMPDIR:-/tmp}/prod-bench-$(date +%Y%m%d-%H%M%S)}
    mkdir -p "$out"
    out=$(cd "$out" && pwd -P)
    status_file="$out/status.tsv"; quiesce_file="$out/quiesce.pids"
    : > "$status_file"; : > "$out/phases.tsv"; : > "$quiesce_file"
    emit_blender_script "$out/cycles_bench.py"; emit_png_check "$out/png_check.py"
    pmset_snapshot > "$out/pmset-before.txt"
    local gpu_before pre_gpu
    gpu_before=$(read_sysctl machdep.piano_gpu_recovery)
    run_started=1
    trap finish EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM HUP
    mark run begin
    record run INFO "host=$(uname -n | cut -d. -f1) kernel=$(uname -r) threads=$threads samples=$samples res=$res quick=$quick"
    if piano_present && have caffeinate; then caffeinate -dimsu -w $$ & caffeine_pid=$!; fi
    if [[ $quiesce == 1 ]]; then quiesce_apply; else record quiesce INFO "--no-quiesce"; fi
    telemetry_loop > "$out/telemetry.tsv" &
    telem_pid=$!
    mark idle begin; sleep 4; mark idle end
    run_oryon
    run_blender cpu
    pre_gpu=$(read_sysctl machdep.piano_gpu_recovery)
    run_blender gpu
    gpu_recovery_guard blender-gpu "$pre_gpu"
    run_gravity
    sleep 2
    gpu_recovery_guard run "$gpu_before"
    return 0
}

# ---- self-test: host only, no app bundle is ever launched --------------------------------------------------------------------
st_fail=0
st_check() {   # st_check NAME CONDITION-RESULT(0 = ok)
    if [[ $2 == 0 ]]; then echo "ok   $1"; else echo "FAIL $1"; st_fail=1; fi
}
st_write_png() {   # st_write_png FILE W H noise|flat|badcrc
    python3 -I - "$@" <<'PY'
import os, struct, sys, zlib
path, w, h, kind = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
raw = b"".join(b"\0" + (os.urandom(w * 3) if kind != "flat" else b"\x20" * (w * 3)) for _ in range(h))
def chunk(t, b, bad=False):
    crc = zlib.crc32(t + b) ^ (1 if bad else 0)
    return struct.pack(">I", len(b)) + t + b + struct.pack(">I", crc)
png = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + \
      chunk(b"IDAT", zlib.compress(raw), kind == "badcrc") + chunk(b"IEND", b"")
open(path, "wb").write(png)
PY
}
st_make_stubs() {   # st_make_stubs DIR: stand-ins for Blender, GravityMark and sysctl
    local d=$1 app="$1/GravityMark fixture.app" macos="$1/GravityMark fixture.app/Contents/MacOS"
    mkdir -p "$macos"
    cat > "$app/Contents/Info.plist" <<'STUB'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
<key>CFBundleExecutable</key><string>Browser</string>
<key>CFBundleShortVersionString</key><string>1.89</string>
</dict></plist>
STUB
    printf '#!/bin/bash\nexit 99\n' > "$macos/Browser"
    touch "$macos/engine-resource"
    cat > "$d/blender" <<'STUB'
#!/bin/bash
# stub Blender: honours "-- MODE PNG JSON SAMPLES W H THREADS"
args=("$@"); n=${#args[@]}
mode=${args[n-7]} png=${args[n-6]} json=${args[n-5]} w=${args[n-3]} h=${args[n-2]}
python3 -I - "$png" "$w" "$h" <<'PY'
import os, struct, sys, zlib
p, w, h = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
raw = b"".join(b"\0" + os.urandom(w * 3) for _ in range(h))
c = lambda t, b: struct.pack(">I", len(b)) + t + b + struct.pack(">I", zlib.crc32(t + b))
open(p, "wb").write(b"\x89PNG\r\n\x1a\n" + c(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + c(b"IDAT", zlib.compress(raw)) + c(b"IEND", b""))
PY
dev="CPU x8"; [ "$mode" = gpu ] && dev=${STUB_GPU_NAME:-"Adreno 830 (stub)"}
printf '{"ok": true, "seconds": 1.5, "msamples_per_s": 2.5, "devices": ["%s"]}\n' "$dev" > "$json"
STUB
    cat > "$macos/GravityMark" <<'STUB'
#!/bin/bash
cat > /dev/null <<'WORDS'
-api
-metal
-temporal
-info
-benchmark
-fps
-seconds
-close
-times
-image
WORDS
[[ $0 == ./GravityMark && -f engine-resource ]] || exit 98
printf '%s\n' "$@" > gravity.args
while [[ $# -ge 2 ]]; do
    case "$1" in
        -times) printf '      0:     0.016000  0.016000  0\n      1:     0.034000  0.018000  0 extra\n' > "$2" ;;
        -image) printf 'stub screenshot\n' > "$2" ;;
    esac
    shift
done
echo "FPS: 90"
echo "Score: 12345"
STUB
    cat > "$d/sysctl" <<'STUB'
#!/bin/bash
case "$2" in
    machdep.piano_cpufreq_state) echo "perf=1 profile=3 skin_mC=42890 skin_valid=1 | c0 now_mhz=1996 res_ms=384:100,1996:$((RANDOM % 50 + 900)) | c1 now_mhz=3072 res_ms=1017:100,3072:$((RANDOM % 50 + 800))" ;;
    machdep.piano_gpu_state) echo "at_us=1396100606 lvl=2 mhz=${STUB_GPU_MHZ:-615} cap=13 bind=skinband" ;;
    machdep.piano_gpu_recovery) echo "events=${STUB_RECOVERY:-0}" ;;
    *) exit 1 ;;
esac
STUB
    chmod +x "$d/blender" "$macos/GravityMark" "$macos/Browser" "$d/sysctl"
}

cmd_self_test() {
    local tmp bin rc=0 line c times
    set +e   # every check goes through st_check; a failing command must not end the run early
    [[ $(uname -m) == arm64 ]] || die "--self-test needs an arm64 Mac"
    tmp=$(mktemp -d "${TMPDIR:-/tmp}/qbench-selftest.XXXXXX")
    tmp=$(cd "$tmp" && pwd -P)
    echo "self-test directory: $tmp"
    /bin/bash -n "$0"; st_check "bash -n" $?
    if have shellcheck; then shellcheck -S warning "$0" > "$tmp/shellcheck.txt" 2>&1 && rc=0 || rc=$?; st_check "shellcheck" $rc; [[ $rc == 0 ]] || cat "$tmp/shellcheck.txt"
    else echo "skip shellcheck (not installed)"; fi
    # 1. the C tool: build, then its own --self-test (references against published answers, then a quick full run)
    if bin=$(build_oryon "$tmp/bin" 2> "$tmp/build.log"); then st_check "oryon_isa_stream_bench builds" 0
    else st_check "oryon_isa_stream_bench builds" 1; cat "$tmp/build.log"; return 1; fi
    rc=0; run_limited 600 "$tmp/oryon-selftest.txt" "$bin" --self-test --json "$tmp/oryon-selftest.json" || rc=$?
    st_check "oryon_isa_stream_bench --self-test exits 0" "$rc"
    line=$(python3 -I - "$tmp/oryon-selftest.json" <<'PY'
import json, sys
d = json.load(open(sys.argv[1]))
bad = [f["feature"] for f in d["isa"] if f["advertised"] == "yes" and f["tested_el0"] not in ("PASS", "EXEC")]
ok = d["selftest"]["ran"] == 1 and d["selftest"]["failed"] == 0 and not bad and d["stream"]["verify"] == "ok" and d["rc"] == 0
print("ok" if ok else "bad:%s selftest=%s verify=%s" % (bad, d["selftest"], d["stream"]["verify"]))
PY
    ) || line=unparsable
    [[ $line == ok ]] && c=0 || c=1; st_check "oryon JSON: every advertised family known-answer clean, STREAM verified ($line)" $c
    # 2. parsers
    emit_png_check "$tmp/png_check.py"
    st_write_png "$tmp/good.png" 64 48 noise; st_write_png "$tmp/flat.png" 64 48 flat; st_write_png "$tmp/bad.png" 64 48 badcrc
    python3 -I "$tmp/png_check.py" "$tmp/good.png" 64 48 > /dev/null; st_check "png_check accepts a good PNG" $?
    ! python3 -I "$tmp/png_check.py" "$tmp/good.png" 65 48 > /dev/null; st_check "png_check rejects a wrong size" $?
    ! python3 -I "$tmp/png_check.py" "$tmp/flat.png" 64 48 > /dev/null; st_check "png_check rejects a flat image" $?
    ! python3 -I "$tmp/png_check.py" "$tmp/bad.png" 64 48 > /dev/null; st_check "png_check rejects a bad CRC" $?
    emit_blender_script "$tmp/cycles_bench.py"
    python3 -I -c 'import ast,sys; ast.parse(open(sys.argv[1]).read())' "$tmp/cycles_bench.py"; st_check "Blender script parses" $?
    emit_gravity_parse "$tmp/gp.py"
    printf 'FPS: 60\nfps 30.5\n45 fps\nScore: 999\nframe time 16.6 ms\n' > "$tmp/g.log"
    printf 'header\n0: 0.000000 0.000000\n1: 0.016000 unknown\n' > "$tmp/g-empty-times.txt"
    for times in "$tmp/g-missing-times.txt" "$tmp/g-empty-times.txt"; do
        python3 -I "$tmp/gp.py" "$tmp/g.log" "$times" | python3 -I -c 'import json, sys; d = json.load(sys.stdin); assert (d["fps_samples"], d["score"], d["p99_frame_ms"]) == (3, 999, 16.6)'
        st_check "gravity_parse uses stdout with no valid times (${times##*/})" $?
    done
    # 3. quiesce: stop and continue a real process
    sleep 120 & local victim=$!
    printf '%s\t%s\t0\n' "$victim" "$(ps -o comm= -p "$victim")" > "$tmp/q.pids"
    quiesce_signal STOP "$victim" 0; sleep 0.3
    [[ $(ps -o stat= -p "$victim") == T* ]] && c=0 || c=1; st_check "quiesce stops a process" $c
    restore_from "$tmp/q.pids" 2>/dev/null; sleep 0.3
    [[ $(ps -o stat= -p "$victim") != T* ]] && c=0 || c=1; st_check "restore continues it" $c
    kill "$victim" 2>/dev/null || true; wait "$victim" 2>/dev/null || true
    # 4. the whole --run pipeline against stubs (real oryon binary, stub Blender/GravityMark/sysctl)
    st_make_stubs "$tmp"
    local app="$tmp/GravityMark fixture.app"
    local env_common=(ORYON_BENCH="$bin" BLENDER_BIN="$tmp/blender" GRAVITYMARK_APP="$app" GRAVITYMARK_BIN= SYSCTL_BIN="$tmp/sysctl")
    env "${env_common[@]}" BLENDER_BIN="$tmp/absent" /bin/bash "$0" --check > "$tmp/check.log" 2>&1 && \
        grep -Fq 'GravityMark 1.89 executable: GravityMark' "$tmp/check.log"
    st_check "--check selects the engine over CFBundleExecutable" $?
    [[ $(bundle_exe "$app" Missing) == "$app/Contents/MacOS/Browser" ]]
    st_check "bundle lookup falls back to CFBundleExecutable" $?
    rc=0; env "${env_common[@]}" /bin/bash "$0" --run --quick --no-quiesce --threads 2 --samples 2 --res 64x48 --gravity-seconds 3 \
        --out "$tmp/run-ok" > "$tmp/run-ok.log" 2>&1 || rc=$?
    st_check "stub --run exits 0" "$rc"; [[ $rc == 0 ]] || tail -20 "$tmp/run-ok.log"
    for f in results.json SUMMARY.txt telemetry.tsv oryon.json blender-cpu.png blender-gpu.png gravitymark.log gravitymark-times.txt gravitymark.png; do
        [[ -s $tmp/run-ok/$f ]] && c=0 || c=1; st_check "stub run wrote $f" $c
    done
    python3 -I - "$tmp/run-ok" <<'PY'
import json, sys
d = json.load(open(sys.argv[1] + "/results.json"))
st = {s["section"]: s["status"] for s in d["status"]}
want = {"oryon": "PASS", "blender-cpu": "PASS", "blender-gpu": "PASS", "gravity": "PASS", "power-defaults": "PASS", "run-gpu-faults": "PASS"}
bad = {k: (st.get(k), v) for k, v in want.items() if st.get(k) != v}
g = d["telemetry"].get("gravity", {})
assert not bad, bad
assert g.get("gpu_samples", 0) >= 1 and g["gpu_mhz"]["max"] == 615, g
gravity = d["gravity"]
assert "c0_mhz" in g and gravity["fps_samples"] == gravity["frame_time_samples"] == 2, gravity
assert (gravity["avg_fps"], gravity["p99_frame_ms"], gravity["score"]) == (58.82, 18.0, 12345), gravity
PY
    st_check "stub run: statuses, GPU telemetry, GravityMark times and score" $?
    printf '%s\n' -metal -temporal 1 -fps 1 -info 1 -benchmark 1 -seconds 3 -close 1 \
        -times "$tmp/run-ok/gravitymark-times.txt" -image "$tmp/run-ok/gravitymark.png" > "$tmp/expected.args"
    cmp -s "$tmp/expected.args" "$app/Contents/MacOS/gravity.args"
    st_check "GravityMark launched from Contents/MacOS with Metal, benchmark and artifact flags" $?
    rc=0; env "${env_common[@]}" STUB_GPU_NAME="Apple M5 GPU" /bin/bash "$0" --run --quick --no-quiesce --skip oryon --skip gravity --threads 2 \
        --samples 2 --res 64x48 --out "$tmp/run-fallback" > "$tmp/run-fb.log" 2>&1 || rc=$?
    [[ $rc == 1 ]] && c=0 || c=1; st_check "a Metal fallback away from the Adreno fails the run (exit $rc)" $c
    # --run must refuse on a Mac without the piano sysctls
    rc=0; /bin/bash "$0" --run --out "$tmp/refuse" > /dev/null 2>&1 || rc=$?
    [[ $rc == 2 && ! -e $tmp/refuse ]] && c=0 || c=1; st_check "--run refuses on a non-piano Mac (exit $rc)" $c
    rm -rf -- "$tmp"
    [[ $st_fail == 0 ]] && { echo "self-test passed"; return 0; }
    echo "self-test FAILED"; return 1
}

case "$mode" in
    check) cmd_check ;;
    self-test) cmd_self_test ;;
    run) cmd_run ;;
    restore) [[ -f $restore_file ]] || die "no such file: $restore_file"; restore_from "$restore_file" ;;
    build) build_oryon "$build_dir" > /dev/null || die "build failed (needs clang)"; echo "built $build_dir/oryon_isa_stream_bench" ;;
    emit) emit_blender_script "$emit_to" ;;
esac
