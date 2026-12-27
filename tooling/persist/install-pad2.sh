#!/bin/bash
# install-pad2.sh: the scripted installer orchestrator for pad2's triple-OS layout (LAYOUT.md "Scripted installer flow",
# M9). One flow, stock -> installed, in stages; every stage refuses on unexpected state, and every tablet-side write runs in
# the maintenance RAM image through maint-session.py's steps (three-way backup, dd conv=fsync, cache dropped, read-back),
# never through fastboot flash/erase/set_active/oem. The serial is on every adb/fastboot call (-s SERIAL).
#
#   install-pad2.sh [-s SERIAL] [--profile PATH] [--attach] STAGE
#
# stages, in order:
#   detect   fastboot getvar checks (product piano, unlocked, slot a, battery, 4 KiB LUN 0) and the unit profile loads
#   backup   backup-partitions.sh: every partition but userdata + all six LUN GPT bins -> PIANO_BACKUP_DIR; the sda bins
#            must hash to the profile's stock_gpt pins (stage 3's builder input)
#   build    offline: build-gpt-pad2.py (gpt-head.bin/gpt-tail.bin/gpt.json in OUT), the fresh-store header
#            (write-plan-pad2.py --emit-header when the ESP record is there), then write-plan-pad2.py over every input
#            there is (ESP/boot/pool-pages/shared/rootfs) -> pad2-write-plan.{json,txt}; a stage's writes must be READY
#   gpt      maintenance session: map backup gpt check maint-exit (backup region first, then primary, each read back;
#            validated against the stock bins rebuilt from the verified backups)
#   android  fastboot getvar partition-size:userdata ~= the profile's userdata (ABL may report ~8 GiB less), then Android's
#            first boot reformats it - the owner does that part, attended (the stage only checks)
#   system   maintenance session: map backup [linux-data-root] store-fresh shared-format boot-a esp check maint-exit
#            (boot-a BEFORE esp: the pair rule), then slot-success-crc (writes only when slot A is not marked successful)
#   verify   read-only maintenance session: map check; then the first-boot expectations (attended)
#   update   an installed tablet takes a new boot_a and ESP and nothing else: the boot_a image is started from RAM first (attended),
#            then written; only these two files are read and hashed. The partitions, Data, Ubuntu and Android stay
#   reinstall-macos   a fresh Data store, boot_a and ESP over an installed layout; Android, Ubuntu and Shared are kept
#   restore-android [SET]   Android alone again, from this unit's stage 2 backup: its boot images and partition table, userdata and
#            metadata erased. Goes on where a stopped run was; SET names another backup set than the first
#   rollback-boot-a | rollback-esp | rollback-store | rollback-shared | rollback-gpt   the ladder, least invasive first
#            (RAM images always win over the ESP; full-undo order boot_a, esp, store/shared, gpt); rollback lists it
#
# inputs of the later stages (in OUT = PIANO_PERSIST_OUT, default out/persistent/<serial>):
#   <esp>.img + .json   the pool ESP built with build-esp.py and write-plan-pad2.py's computed --esp args (M8)
#   boot.json           the signed selector (build-boot.py + sign), its fd_bound >= the ESP's ram_window (checked in the plan)
#   selector.bin        firmware/selector: with it the boot_a image is made on the spot out of this tablet's own boot_a and the UEFI
#                       of the record's unsigned image (maint-session.py boot-compose), and no signed image is needed
#   store-header.bin    write-plan-pad2.py --emit-header
#   store-runs.txt + store-pages.img   the packed pool pages, the pad1 kit-macos-128g way (optional: Data starts empty)
#   store-head.img      the packer's own header + presence bitmap (packed-256g/store-head.img): the exact pool bitmap —
#                       the gaps it joined into the runs stay absent (without it every run page is marked present)
#   shared-data.img     newfs_hfs -s -v Shared over a full-size sparse file (pad1's recipe; owners disabled on first mount)
#   root.ext4           the prepared Ubuntu root, grown to the profile's linux_rootfs (optional: it stays empty otherwise)
#
# rehearsal/second-machine seams (never set on a real run): PIANO_MAINT_SHELL, PIANO_MAINT_HOST, PIANO_INSTALL_FASTBOOT,
# PIANO_INSTALL_ADB, PIANO_INSTALL_SHIM_PATH (prepended to PATH for backup-partitions.sh's adb), PIANO_LOCALNET_PREFLIGHT,
# PIANO_JOB_POLL, PIANO_INSTALL_ASSUME_YES (skip the attended confirmations), PIANO_V110 (the maintenance image), and
# PIANO_TEST_NO_REAL_DEVICE=1 (the rehearsals' guard: every fastboot/adb binary must be a fake shim — one beside a
# piano-fake-shims marker file — or the stage stops BEFORE the binary runs; 2026-12-01 a rehearsal ran the real fastboot
# while two tablets were attached).
set -uo pipefail

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
PERSIST="$REPO/tooling/persist"
. "$REPO/tooling/k27/probe.sh" || exit 1
SERIAL=${PIANO_SERIAL:-}                 # never a default unit: -s SERIAL or PIANO_SERIAL
PROFILE_ARG=
ATTACH=0
while [ $# -gt 0 ]; do
    case $1 in
        -s) SERIAL=$2; shift 2 ;;
        --profile) PROFILE_ARG=$2; shift 2 ;;
        --attach) ATTACH=1; shift ;;
        -h|--help) sed -n 2,48p "$0"; exit 0 ;;
        *) break ;;
    esac
done
STAGE=${1:-}
[ -n "$STAGE" ] || { sed -n 2,48p "$0"; exit 2; }
[ -n "$SERIAL" ] || { echo 'install-pad2.sh: no serial: pass -s SERIAL or set PIANO_SERIAL (there is no default unit)' >&2; exit 2; }
PROFILE=${PROFILE_ARG:-${PIANO_INSTALL_PROFILE:-$HOME/.config/piano/$SERIAL/profile.json}}   # no fallback file name: the unit's own profile
OUT=${PIANO_PERSIST_OUT:-$REPO/out/persistent/$SERIAL}
RUN="$OUT/runs/$(date +%Y%m%d-%H%M%S)-$STAGE"
mkdir -p "$RUN"
L="$RUN/run.log"
log() { echo "$(date +%T) $*" | tee -a "$L"; }
die() { log "STOP: $*"; exit 1; }
sha() { shasum -a 256 "$1" 2>/dev/null | cut -d' ' -f1; }
confirm() {   # an attended step: the owner's hands are never scripted (LAYOUT.md "What stays manual forever")
    if [ -n "${PIANO_INSTALL_ASSUME_YES:-}" ]; then log "  (assumed yes: $*)"; return 0; fi
    printf '%s - proceed? [type YES] ' "$*" | tee -a "$L"
    read -r answer
    [ "$answer" = YES ] || die "not confirmed: $*"
}
ESP=${PIANO_INSTALL_ESP:-esp-pad2.img}
BOOT_IMAGE=${PIANO_INSTALL_BOOT:-}
# The boot_a image is the one boot.json records as signed. Only the stages that plan or write boot_a ask (build with a boot.json,
# system): a guessed name could be an older image left in OUT, and the other stages need no boot image.
need_boot_image() {
    [ -z "$BOOT_IMAGE" ] || return 0
    probe_output BOOT_IMAGE "signed boot image of boot.json" python3 -c '
import json, sys
signed = json.load(open(sys.argv[1])).get("signed")
if not signed:
    sys.exit(f"{sys.argv[1]}: no signed image recorded (build-boot.py + sign)")
print(next(iter(signed)))' "$OUT/boot.json"
    SESSION_ARGS+=(--boot-image "$BOOT_IMAGE")
}
# With OUT/selector.bin the image is made from the boot_a the tablet has (boot-compose), which leaves its name in the session's state.
COMPOSE=
compose_args() {
    [ -f "$OUT/selector.bin" ] || { need_boot_image; return 0; }
    probe_output UEFI_IMAGE "UEFI image of the newest boot record" python3 -c '
import json, sys
from pathlib import Path
records = [p for p in Path(sys.argv[1]).glob("boot*.json") if json.loads(p.read_text()).get("images")]
if not records:
    sys.exit("no boot*.json with an image (build-boot.py)")
def series(path):
    return int("".join(c for c in path.stem if c.isdigit()) or 4)
print(next(iter(json.loads(max(records, key=series).read_text())["images"])))' "$OUT"
    COMPOSE=boot-compose
    SESSION_ARGS+=(--selector-bin selector.bin --uefi-image "$UEFI_IMAGE")
    set_dir=$(first_backup_set)
    [ -z "$set_dir" ] || SESSION_ARGS+=(--android-set "$set_dir")
}
state_of() { python3 -c '
import json, sys
value = json.load(open(sys.argv[1])).get(sys.argv[2])
print(value if isinstance(value, str) else json.dumps(value) if value else "")' "$OUT/session/state.json" "$1"; }
first_backup_set() {   # the oldest complete set: the tablet before its first installation
    local base=${PIANO_BACKUP_DIR:?'PIANO_BACKUP_DIR is not set'} set
    for set in "$base/$SERIAL"/backup-*; do
        [ -f "$set/manifest.json" ] && { printf '%s\n' "$set"; return 0; }
    done
    return 0
}
SESSION_ARGS=(--serial "$SERIAL")
SESSION_ARGS+=(--esp "$ESP")
[ -n "$BOOT_IMAGE" ] && SESSION_ARGS+=(--boot-image "$BOOT_IMAGE")
[ -n "${PIANO_INSTALL_HTTP_PORT:-}" ] && SESSION_ARGS+=(--http-port "$PIANO_INSTALL_HTTP_PORT")
[ -n "${PIANO_INSTALL_NC_PORT:-}" ] && SESSION_ARGS+=(--nc-port "$PIANO_INSTALL_NC_PORT")
if [ "$ATTACH" = 1 ] || [ -n "${PIANO_INSTALL_MAINT_ATTACH:-}" ]; then PREFIX=(maint-attach); else PREFIX=(maint-boot); fi
SESSION_ARGS+=(--profile "$PROFILE")
# all options go BEFORE the step names (argparse cannot resume positional steps after an option)
ms() { log "maint-session.py ${SESSION_ARGS[*]} ${PREFIX[*]} $*"; python3 "$PERSIST/maint-session.py" \
        "${SESSION_ARGS[@]}" "${PREFIX[@]}" "$@" >> "$L" 2>&1 \
        || { tail -30 "$L" | sed 's/^/  | /' | tee -a "$L" >&2; die "maint-session failed (see $L)"; }; }
# a rollback session is two invocations: into maintenance (maint-boot), then `rollback STEP` (steps[0] must be the word rollback)
ms_boot() { log 'maint-session.py maint-boot'; python3 "$PERSIST/maint-session.py" \
        "${SESSION_ARGS[@]}" maint-boot >> "$L" 2>&1 \
        || { tail -30 "$L" | sed 's/^/  | /' | tee -a "$L" >&2; die 'maint-boot failed (see $L)'; }; }
ms_rb() { log "maint-session.py rollback $1"; python3 "$PERSIST/maint-session.py" \
        "${SESSION_ARGS[@]}" rollback "$1" >> "$L" 2>&1 \
        || { tail -30 "$L" | sed 's/^/  | /' | tee -a "$L" >&2; die "rollback $1 failed (see $L)"; }; }
# the guard behind PIANO_TEST_NO_REAL_DEVICE=1: a binary is a fake shim only when the piano-fake-shims marker file sits
# beside it (the tests write it into their shim directory); anything else dies before it runs
shim_or_die() {   # BIN
    [ "${PIANO_TEST_NO_REAL_DEVICE:-}" = 1 ] || return 0
    local bin=$1 p
    p=$(command -v -- "$bin" 2>/dev/null || true)
    if [ -z "$p" ] || [ ! -f "${p%/*}/piano-fake-shims" ]; then
        die "PIANO_TEST_NO_REAL_DEVICE=1: $bin at ${p:-no binary on PATH} is not a fake shim (no piano-fake-shims beside it): a rehearsal never runs a real fastboot/adb"
    fi
}
fb() { local bin=${PIANO_INSTALL_FASTBOOT:-fastboot}; shim_or_die "$bin"; "$bin" -s "$SERIAL" "$@" >> "$L" 2>&1 || die "fastboot $* failed"; }
fb_out() { local bin=${PIANO_INSTALL_FASTBOOT:-fastboot}; shim_or_die "$bin"; "$bin" -s "$SERIAL" "$@" 2>&1; }
backupdir_of() {   # the newest verified backup set of this serial (stage backup writes it; gpt/build consume it)
    local base=${PIANO_BACKUP_DIR:?'PIANO_BACKUP_DIR is not set'}
    ls -d "$base/$SERIAL"/backup-* 2>/dev/null | sort | tail -1
}

case $STAGE in
detect)
    log "detect: serial $SERIAL, profile $PROFILE"
    [ -f "$PROFILE" ] || die "no unit profile at $PROFILE (copy the template, fill the serial, complete it with layout_pad2.py --triple-os)"
    python3 - "$PROFILE" "$PERSIST" <<'PY' | tee -a "$L" || die 'the profile does not load (unit_profile.profile_of)'
import sys
sys.path.insert(0, sys.argv[2])
import unit_profile
layout, source = unit_profile.resolve(sys.argv[1], None)
if layout.legacy:
    sys.exit('the fixed pad1 layout never comes from a profile')
print(f'profile: {layout.kind} serial={layout.serial} lun0={layout.lun0_blocks} esp=LBA {layout.esp_first}+{layout.esp_blocks} '
      f'data-store-lba={layout.data_store_lba}')
PY
    [ -n "${PIANO_INSTALL_ADB:-}${PIANO_INSTALL_FASTBOOT:-}" ] || { command -v fastboot >/dev/null || die 'fastboot not in PATH'; }
    var() { fb_out getvar "$1" | sed -n "s/^.*$1:[[:space:]]*//p" | head -1; }
    got=$(var serialno); [ "$got" = "$SERIAL" ] || die "serialno=$got, expected $SERIAL (plug the tablet, no hub)"
    [ "$(var product)" = piano ] || die "product=$(var product)"
    [ "$(var unlocked)" = yes ] || die "unlocked=$(var unlocked) (the official unlock wipes the unit; never relock)"
    [ "$(var current-slot)" = a ] || die "current-slot=$(var current-slot)"
    [ "$(var slot-unbootable:a)" = no ] || die "slot-unbootable:a=$(var slot-unbootable:a)"
    [ "$(var battery-soc-ok)" = yes ] || die "battery-soc-ok=$(var battery-soc-ok)"
    [ "$(var logical-block-size)" = 0x1000 ] || die "logical-block-size=$(var logical-block-size) (LUN 0 is 4 KiB-native)"
    log "detect: PASS (slot a bootable, unlocked, battery ok, 4 KiB LUN 0)"
    ;;
backup)
    base=${PIANO_BACKUP_DIR:?'PIANO_BACKUP_DIR is not set (the NAS backup root)'}
    set_dir="$base/$SERIAL/backup-$(date +%Y%m%d-%H%M%S)"
    log "backup: full partition backup -> $set_dir (userdata skipped: fresh, its wipe is accepted)"
    stage_path="${PIANO_INSTALL_SHIM_PATH:+$PIANO_INSTALL_SHIM_PATH:}$PATH"
    PATH="$stage_path" shim_or_die adb   # the adb backup-partitions.sh will find: a fake shim, never a real binary
    PATH="$stage_path" bash "$PERSIST/backup-partitions.sh" -s "$SERIAL" -o "$set_dir" >> "$L" 2>&1 \
        || { tail -20 "$L" | sed 's/^/  | /' >&2; die 'backup-partitions.sh failed (see the log)'; }
    [ -f "$set_dir/manifest.json" ] || die 'no manifest.json: the set is incomplete'
    python3 - "$PROFILE" "$set_dir" <<'PY' | tee -a "$L" || die 'the stock sda bins differ from the profile stock_gpt pins'
import hashlib, json, sys
from pathlib import Path
profile = json.loads(Path(sys.argv[1]).read_text())
pins = profile.get('stock_gpt') or {}
bins = Path(sys.argv[2])
head = (bins / 'sda-gpt-head.bin').read_bytes()
tail = (bins / 'sda-gpt-tail.bin').read_bytes()
if not pins:
    print('warning: the profile has no stock_gpt pins; record them from this set')
    sys.exit(0)
ok = True
# the tail pin is the backed-up update region: the tail bin's LAST 5 LBAs (userdata's last block is not backed up)
for name, data, want in (('head', head, pins.get('head_sha256')), ('tail (last 5 LBAs)', tail[4096:], pins.get('tail_sha256'))):
    got = hashlib.sha256(data).hexdigest()
    print(f'sda-gpt-{name}.bin {got[:16]} (pin {str(want)[:16]})')
    ok = ok and got == want
sys.exit(0 if ok else 1)
PY
    log "backup: PASS ($set_dir; manifest + SHA256SUMS verified by the script)"
    ;;
build)
    set_dir=$(backupdir_of) || true
    [ -n "${set_dir:-}" ] && [ -d "$set_dir" ] || die 'no backup set: run stage backup first (the stock bins feed the builder)'
    log "build: GPT + write plan from $set_dir"
    python3 "$PERSIST/build-gpt-pad2.py" --backup-dir "$set_dir" --profile "$PROFILE" --out "$OUT" >> "$L" 2>&1 \
        || { tail -20 "$L" | sed 's/^/  | /' >&2; die 'build-gpt-pad2.py failed'; }
    python3 - "$OUT" <<'PY' | tee -a "$L" || die 'the gpt record conversion failed'
import hashlib, json, sys
from pathlib import Path
out = Path(sys.argv[1])
record = json.loads((out / 'pad2-gpt.json').read_text())
gpt = {'gpt-head.bin': {'sha256': record['new-primary.bin']['sha256']},
       'gpt-tail.bin': {'sha256': record['new-backup.bin']['sha256']},
       'esp_guid': next((p['guid'] for p in record['new_partitions'] if p['name'] == 'esp'), None),
       'guid_overrides': {}}
(out / 'gpt.json').write_text(json.dumps(gpt, indent=2) + '\n')
for src, dst in (('new-primary.bin', 'gpt-head.bin'), ('new-backup.bin', 'gpt-tail.bin')):
    data = (out / src).read_bytes()
    if hashlib.sha256(data).hexdigest() != gpt[dst]['sha256']:
        sys.exit(f'{src} does not hash to its record')
    (out / dst).write_bytes(data)
print(f"gpt.json: head {gpt['gpt-head.bin']['sha256'][:16]} tail {gpt['gpt-tail.bin']['sha256'][:16]}")
PY
    esp_json="$OUT/${ESP%.img}.json"
    if [ -f "$esp_json" ] && [ ! -f "$OUT/store-header.bin" ]; then
        log 'build: emitting the fresh-store header from the ESP record'
        python3 "$PERSIST/write-plan-pad2.py" --profile "$PROFILE" --esp-record "$esp_json" \
            --emit-header "$OUT/store-header.bin" >> "$L" 2>&1 || die 'write-plan --emit-header failed'
    fi
    plan_args=(--profile "$PROFILE" --out "$OUT" --backup-dir "$set_dir" --gpt-record "$OUT/gpt.json")
    [ -f "$esp_json" ] && plan_args+=(--esp-record "$esp_json")
    [ ! -f "$OUT/boot.json" ] || need_boot_image
    [ -f "$OUT/boot.json" ] && plan_args+=(--boot-record "$OUT/boot.json" --boot-image "$BOOT_IMAGE")
    [ -f "$OUT/store-header.bin" ] && plan_args+=(--store-header "$OUT/store-header.bin")
    [ -f "$OUT/store-runs.txt" ] && plan_args+=(--store-runs "$OUT/store-runs.txt" --store-pages "$OUT/store-pages.img")
    [ -f "$OUT/shared-data.img" ] && plan_args+=(--shared-image "$OUT/shared-data.img")
    [ -f "$OUT/root.ext4" ] && plan_args+=(--rootfs-image "$OUT/root.ext4")
    python3 "$PERSIST/write-plan-pad2.py" "${plan_args[@]}" 2>&1 | tee -a "$L" || die 'write-plan-pad2.py refused (fix the inputs)'
    log 'build: PASS (out/persistent/gpt.json + pad2-write-plan.json; missing inputs keep their stages refused)'
    ;;
gpt)
    set_dir=$(backupdir_of) || true
    [ -f "$OUT/gpt.json" ] || die 'no out/persistent/gpt.json: run stage build first'
    [ -n "${set_dir:-}" ] && [ -d "$set_dir" ] || die 'no backup set: run stage backup first'
    confirm 'stage gpt writes the new LUN 0 tables (backup region first, then primary); the tablet is in fastboot'
    ms map backup gpt check maint-exit
    log 'gpt: PASS (the new tables are on the tablet; sgdisk verified them in-session). Next: stage android'
    ;;
android)
    confirm 'stage android: boot Android once now - its first boot reformats the shrunk userdata (metadata is NOT erased)'
    size=$(fb_out getvar partition-size:userdata | sed -n 's/^.*partition-size:userdata:[[:space:]]*//p' | head -1)
    case $size in 0x*|[0-9a-fA-F]*) : ;; *) die "partition-size:userdata=$size (expected hex)" ;; esac
    python3 - "$size" "$PROFILE" "$PERSIST" <<'PY' | tee -a "$L" || die 'userdata is not the profile size (ABL may report ~8 GiB less; anything else is unexpected)'
import json, sys
from pathlib import Path
sys.path.insert(0, sys.argv[3])
import unit_profile
layout, _ = unit_profile.resolve(sys.argv[2], None)
gib = int(sys.argv[1], 16) / 2 ** 40
want = next(e['blocks'] for e in layout.table['entries'] if e['name'] == 'userdata') * 4096 / 2 ** 40
ok = want - 8.5 <= gib <= want + 0.5
print(f'userdata {gib:.1f} GiB (profile {want:.0f} GiB, ABL may report ~8 GiB less)')
sys.exit(0 if ok else 1)
PY
    log 'android: PASS (userdata is the shrunk size). Android booted once and its data is fresh: next stage system'
    ;;
system)
    [ -f "$OUT/gpt.json" ] || die 'no gpt.json: stage gpt first'
    esp_json="$OUT/${ESP%.img}.json"
    [ -f "$esp_json" ] || die "no $esp_json: build the pool ESP (write-plan-pad2.py --profile ... prints the exact build-esp args)"
    [ -f "$OUT/store-header.bin" ] || die 'no store-header.bin: stage build emits it (write-plan-pad2.py --emit-header)'
    compose_args
    confirm 'stage system writes store-fresh + shared-format + boot_a (selector) + the ESP, in that order (the pair rule)'
    [ -f "$OUT/store-header.bin" ] && SESSION_ARGS+=(--store-header "$OUT/store-header.bin")
    [ -f "$OUT/store-runs.txt" ] && SESSION_ARGS+=(--store-runs "$OUT/store-runs.txt" --store-pages "$OUT/store-pages.img")
    if [ -f "$OUT/store-head.img" ]; then
        SESSION_ARGS+=(--store-head "$OUT/store-head.img")   # the packer's exact pool bitmap (joined gaps stay absent)
    elif [ -f "$OUT/store-runs.txt" ]; then
        log 'system: NOTE no store-head.img in OUT: the pool bitmap is derived from the runs (every run page present);'
        log '  copy the packer'"'"'s store-head.img beside store-runs.txt for the exact bitmap (pack receipt present_pages)'
    fi
    [ -f "$OUT/shared-data.img" ] && SESSION_ARGS+=(--shared-image "$OUT/shared-data.img")
    if [ -f "$OUT/root.ext4" ]; then
        SESSION_ARGS+=(--root-image "$OUT/root.ext4" --root-sha256 "$(sha "$OUT/root.ext4")" --root-part linux_rootfs)
    fi
    steps=(map backup)
    [ -f "$OUT/root.ext4" ] && steps+=(linux-data-root)
    steps+=(store-fresh)
    [ -f "$OUT/shared-data.img" ] && steps+=(shared-format)
    steps+=($COMPOSE boot-a esp check slot-success-crc maint-exit)
    ms "${steps[@]}"
    log 'system: PASS (store fresh + bound, shared HFSX in place, selector + ESP written and read back). Next: fastboot reboot, then stage verify'
    ;;
verify)
    confirm 'stage verify: after the first macOS boot (attended), read the boot lines and the daily verifier'
    ms map check
    log "verify: the session checks are green. First boot lines to look for (usb-console.py):"
    log "  NativeUfs: ... root-part=linux_rootfs | Data store state 3 then 2 ... first LBA $(python3 - "$PROFILE" <<'PY'
import sys
sys.path.insert(0, sys.argv[2])
import unit_profile
layout, _ = unit_profile.resolve(sys.argv[1], None)
print(layout.data_store_lba)
PY
) | piano-boot-guard: healthy after 180 s"
    log '  sw_vers 27.3 26C5035r, hw.model Mac17,11; /Volumes/Shared mounts; the attended touch corner test; charging on PD'
    log '  Check captured hw.memsize: python3 tooling/persist/installed_boot_identity.py --verify-memsize 24g --memsize BYTES (16g for the 16 GB unit)'
    ;;
update)
    [ -f "$OUT/${ESP%.img}.json" ] || die "no $OUT/${ESP%.img}.json: build the new ESP first (build-esp.py)"
    [ -f "$OUT/installed.json" ] || die 'no installed.json: this tablet has no installation of ours to update (stages build, gpt, system)'
    compose_args
    # the changed MiB when the installed image is at hand, the whole partition otherwise
    write_esp=esp
    [ -f "$OUT/$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["image"])' "$OUT/installed.json")" ] && write_esp=esp-delta
    confirm 'stage update writes boot_a and the ESP; the new boot_a is started from RAM first; the tablet is in fastboot'
    if [ -n "$COMPOSE" ]; then
        ms identity-kept map boot-compose trial-arm maint-exit --new-backup     # of the boot_a the tablet has now
        BOOT_IMAGE=$(state_of boot_image)
        SESSION_ARGS+=(--boot-image "$BOOT_IMAGE")
    else
        ms identity-kept map trial-arm maint-exit
    fi
    [ "$ATTACH" = 1 ] && PREFIX=(maint-boot)          # maint-exit left the maintenance image --attach was for
    if [ -n "$(state_of boot_trial)" ]; then
        log "maint-session.py boot-trial ($BOOT_IMAGE from RAM; boot_a is not written)"
        python3 "$PERSIST/maint-session.py" "${SESSION_ARGS[@]}" boot-trial >> "$L" 2>&1 \
            || { tail -30 "$L" | sed 's/^/  | /' >&2; die 'the new boot_a image did not start from RAM: boot_a still holds the old one'; }
        confirm 'the tablet starts macOS with the new image: leave it at the desktop for two minutes, then restart it into fastboot'
    fi
    ms map backup trial-check nvram-part boot-a "$write_esp" check slot-success-crc maint-exit --new-backup
    log 'update: PASS (boot_a and the ESP read back; partitions, Data, Ubuntu and Android untouched). Next: fastboot reboot'
    ;;
reinstall-macos)
    [ -f "$OUT/store-header.bin" ] || die 'no store-header.bin: stage build emits it'
    [ -f "$OUT/${ESP%.img}.json" ] || die "no $OUT/${ESP%.img}.json: build the pool ESP first"
    compose_args
    confirm 'stage reinstall-macos erases macOS and its Data; Android, Ubuntu and Shared stay as they are'
    SESSION_ARGS+=(--store-header "$OUT/store-header.bin")
    [ -f "$OUT/store-runs.txt" ] && SESSION_ARGS+=(--store-runs "$OUT/store-runs.txt" --store-pages "$OUT/store-pages.img")
    [ -f "$OUT/store-head.img" ] && SESSION_ARGS+=(--store-head "$OUT/store-head.img")
    ms identity-kept map backup nvram-part $COMPOSE --new-backup
    [ -z "$COMPOSE" ] || SESSION_ARGS+=(--boot-image "$(state_of boot_image)")
    ms_rb store-fresh                 # the store in use goes: store-fresh writes only over a blank window
    PREFIX=(maint-attach)             # still in the maintenance image
    ms map store-fresh boot-a esp check slot-success-crc maint-exit
    log 'reinstall-macos: PASS (Android, Ubuntu and Shared untouched). Next: fastboot reboot, then stage verify'
    ;;
restore-android)
    set_dir=${2:-$(first_backup_set)}
    [ -n "$set_dir" ] && [ -d "$set_dir" ] || die "no backup set of $SERIAL in PIANO_BACKUP_DIR: without the backup of stage 2 there is no Android to go back to"
    confirm "stage restore-android erases macOS, Ubuntu and all data and puts back the Android of $set_dir; keep the bootloader unlocked"
    SESSION_ARGS+=(--android-set "$set_dir")
    ms restore-android maint-exit
    log 'restore-android: PASS (boot images and table read back, userdata and metadata blank). Next: fastboot reboot; Android sets itself up'
    ;;
rollback-boot-a)
    confirm 'rollback boot-a: the verified backup back onto boot_a (the pair rule refuses it while the ESP needs the newer FD - rollback the ESP first then)'
    ms_boot
    ms_rb boot-a
    log 'rollback-boot-a: PASS'
    ;;
rollback-esp)
    bk=${2:-}
    if [ -z "$bk" ]; then
        confirm "rollback esp: this session's verified ESP backup (the first install's, from the NAS backup set) back, read back"
        ms_boot
        ms_rb esp
        log 'rollback-esp: PASS (maint-session rollback esp)'
    else
        [ -f "${bk%.img}.sha256" ] || die "no ${bk%.img}.sha256 beside $bk (usage: install-pad2.sh rollback-esp BACKUP.img)"
    bsha=$(cut -d' ' -f1 "${bk%.img}.sha256")
    [ "$(sha "$bk")" = "$bsha" ] || die "$bk does not hash to its .sha256"
    log "rollback-esp: $bk ($bsha) via esp-write-pad2.py (delta, else the whole partition)"
    python3 "$PERSIST/esp-write-pad2.py" --profile "$PROFILE" --out "$OUT" --gpt-record "$OUT/gpt.json" \
        --log "$RUN/esp-rollback.log" rollback --to "$bk" --to-sha "$bsha" --from-image "$OUT/$ESP" >> "$L" 2>&1 \
        || { tail -20 "$RUN/esp-rollback.log" 2>/dev/null | sed 's/^/  | /' >&2; die 'esp rollback failed: stay in maintenance and read the log'; }
        log 'rollback-esp: PASS'
    fi
    ;;
rollback-store)
    confirm 'rollback store-fresh: the window header + bitmap zeroed again (the pages stay; absent pages are never read)'
    ms_boot
    ms_rb store-fresh
    log 'rollback-store: PASS'
    ;;
rollback-shared)
    confirm 'rollback shared-format: the volume metadata ranges zeroed again'
    ms_boot
    ms_rb shared-format
    log 'rollback-shared: PASS'
    ;;
rollback-gpt)
    confirm "rollback gpt: this unit's stock tables back (backup region first, then primary, each read back)"
    ms_boot
    ms_rb gpt
    log 'rollback-gpt: PASS (the stock table is back; then the authorized full-stock fastboot sequence if wanted - never flash_all_lock)'
    ;;
rollback)
    log 'the ladder, least invasive first, stop when the symptom is gone:'
    log '  rollback-esp [BACKUP.img] FIRST when an ESP is installed whose RAM window the boot_a backup cannot take (the pair rule gates rollback-boot-a),'
    log '  then rollback-boot-a, rollback-store, rollback-shared, rollback-gpt; RAM images always win over the ESP (fastboot boot);'
    log '  restore-android [SET]: Android alone again, from the backup of stage 2; the full-stock fastboot sequence stays manual, never flash_all_lock'
    ;;
*)
    die "unknown stage $STAGE (detect backup build gpt android system verify update reinstall-macos restore-android rollback* )"
    ;;
esac
log "DONE $STAGE"
