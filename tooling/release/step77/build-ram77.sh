#!/bin/bash
# Build a signed Step 77 pad1 RAM image from the sealed kit. Default: dry run.
# Real builds require RAM77_MODE=installed-store; fastboot is never invoked here.
set -euo pipefail
MODE=${1:---dry-run}
TIP_ARG=${2:?usage: build-ram77.sh [--dry-run|--build] TIP}
case "$MODE" in --dry-run|--build) ;; *) echo "usage: build-ram77.sh [--dry-run|--build] TIP" >&2; exit 64;; esac
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
R=${RELEASE77_WT:-$SCRATCH/wt-s36p55}
KIT=$R/out/step36p77-pad1
KCD=/Volumes/extssd2tb/scratch/s36p77-staging/audited-kcs-s36p77
TOOLS=${RAM55_TOOLS:-$SCRATCH/gb-blurface-1215/llcc36/repo.0743-failed/out/ram-pad2-s36p36-ctl/tools}
OUT=${RAM77_OUT:-/Volumes/extssd2tb/scratch/s36p77-staging/ram-pad1}
TIP=$(git -C "$REPO" rev-parse --verify "${TIP_ARG}^{commit}")
if [ "$MODE" = --dry-run ]; then
  echo "DRY RAM77 TIP=$TIP kit=$KIT out=$OUT: new KC/trust/ADT/menu + installed-store placeholder; sign and verify; no fastboot"
  exit 0
fi
[ "${RAM77_MODE:-}" = installed-store ] || { echo "STOP: set RAM77_MODE=installed-store after the lead selects Data-mutating Mode A" >&2; exit 1; }
[ -f "$KIT/manifest.json" ] && [ -f "$KCD/kc-provenance.json" ] && [ -d "$TOOLS" ] || { echo "RAM77 inputs missing" >&2; exit 1; }
[ ! -e "$OUT" ] || { echo "STOP: $OUT exists; choose a new RAM77_OUT" >&2; exit 1; }
mkdir -p "$OUT"/{esp,fd,inputs,adt,args,logs,tools}
ESP=$KIT/esp-s36p77-pad1/esp.img
cp -p "$TOOLS"/*.py "$OUT/tools/"
export MTOOLS_SKIP_CHECK=1
mkdir -p "$OUT/esp-x"
mcopy -s -n -i "$ESP" ::/EFI "$OUT/esp-x/"
U=$OUT/esp-x/EFI/UniXNU
cp -p "$U"/Payloads/k273/* "$U/piano-sensors.pack" "$U/unixnu.toml" "$OUT/esp/"
python3 -I - "$KIT/esp-s36p77-pad1/esp.json" "$OUT/esp" <<'PY'
import hashlib
import json
from pathlib import Path
import sys
record = json.loads(Path(sys.argv[1]).read_text())
root = Path(sys.argv[2])
for name in ('kernel.macho', 'kernel.macho.adt', 'kernel.macho.trustcache', 'scratch-data.img'):
    assert hashlib.sha256((root / name).read_bytes()).hexdigest() == record['files']['EFI/UniXNU/Payloads/k273/' + name], name
for name in ('piano-sensors.pack', 'unixnu.toml'):
    assert hashlib.sha256((root / name).read_bytes()).hexdigest() == record['files']['EFI/UniXNU/' + name], name
assert record['seed']['bytes'] == 32
print('RAM77 ESP payloads and 32-byte installed-store placeholder PASS')
PY
FD=$KIT/inst-s36p77/fd/fd-s36p77.fd
cp -p "$FD" "$OUT/fd/pad1.fd"
cp -p "$FD.ram-window" "$OUT/fd/pad1.fd.ram-window"
cp -p "$REPO/out/inputs/piano-boot.dtb" "$OUT/inputs/"
python3 -I "$OUT/tools/make-adt-input.py" "$OUT/esp/kernel.macho.adt" "$OUT/adt/pathb-addon.adt" "$(shasum -a 256 "$OUT/esp/kernel.macho.adt" | cut -d' ' -f1)"
python3 -I "$OUT/tools/derive-exact.py" "$OUT/esp/unixnu.toml" "$OUT/esp/kernel.macho.adt" 3600 > "$OUT/args/exact-args.txt"
: > "$OUT/args/extra-args.txt"
set -a
. "$HOME/.config/piano/env"
set +a
SERIAL=${PIANO_PAD1_SERIAL:?PIANO_PAD1_SERIAL is required by the unit profile}
cd "$R"
export LC_ALL=en_SG.UTF-8 LANG=en_SG.UTF-8 PIANO_TEST_NO_REAL_DEVICE=1
export PATH=/opt/homebrew/bin:$HOME/.local/bin:$PATH
export K27_KERNEL=$KCD/K-s36p77.macho PIANO_DTB=$OUT/inputs/piano-boot.dtb
export PIANO_SERIAL=$SERIAL PIANO_INSTALLED_SEED=$REPO/out/persistent/$SERIAL/installed.json
export PIANO_SENSOR_PACK=$OUT/esp/piano-sensors.pack PIANO_FW_DIR=$KCD/firmware PIANO_FW_ADDON=1
export PIANO_BOOTARGS_LIVE_DIR=$KIT/ul-s36p77/live
export PIANO_EXACT_ARGS="$(cat "$OUT/args/exact-args.txt")" PIANO_EXTRA_ARGS=""
export PIANO_DATA_PERSIST=2 PIANO_RESET_AFTER=3600 PIANO_MENU_TIMEOUT=0 PIANO_MENU_DEFAULT=macos-8cpu
unset PIANO_STORE_BOUNDS PIANO_ESP_FIRST PIANO_SCRATCH_PLAN
RAM=$OUT/ram-s36p77
python3 -I tooling/bootimg/build-ram-images.py --fd "$OUT/fd/pad1.fd" --fd-name A-bundled --dtb "$PIANO_DTB" \
  --kc "$KCD/KC-s36p77-beta1.bin" --trust "$OUT/esp/kernel.macho.trustcache" --seed "$OUT/esp/scratch-data.img" \
  --adt "$OUT/adt/pathb-addon.adt" --out "$RAM" > "$OUT/logs/build.log" 2>&1
IMG=$RAM/boot-piano-macos-ram-A-bundled.img
[ -f "$IMG" ]
BEFORE=$(shasum -a 256 "$IMG" | cut -d' ' -f1)
SIGN_HOST=local SIGN_KEY="$PIANO_SIGN_KEY" bash tooling/bootimg/sign-on-remote.sh "$IMG" > "$OUT/logs/sign.log" 2>&1
[ "$(shasum -a 256 "$IMG" | cut -d' ' -f1)" = "$BEFORE" ]
SIGNED=$RAM/boot-piano-macos-ram-A-bundled-signed.img
python3 -I tooling/bootimg/verify-ram-images.py --reference "$REPO/out/inputs/ubuntu-boot-ram-maintenance.img" \
  --fd "$OUT/fd/pad1.fd" --dtb "$PIANO_DTB" --require-boot-arg data-persist=2 \
  --require-boot-arg native-ufs-pool-only=1 --require-boot-arg piano-reset-after=3600 \
  --desktop-archive "$KIT/ul-s36p77/live/userland-update.tar" "$RAM/build-A-bundled.json" "$SIGNED" > "$OUT/logs/verify.log" 2>&1
python3 -I tooling/persist/check-fastrpc-boot-pair.py --adt "$OUT/adt/pathb-addon.adt" --fd "$OUT/fd/pad1.fd" --boot-image "$SIGNED" > "$OUT/logs/pair.log" 2>&1
python3 -I - "$OUT" "$SIGNED" "$TIP" <<'PY'
import hashlib
import json
from pathlib import Path
import sys
out, image, tip = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3]
def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()
record = {'format': 1, 'source_commit': tip, 'mode': 'installed-store', 'image': str(image),
          'image_sha256': sha(image), 'kc_sha256': sha(out.parent / 'audited-kcs-s36p77/KC-s36p77-beta1.bin'),
          'kernel_sha256': sha(out.parent / 'audited-kcs-s36p77/K-s36p77.macho'),
          'trust_sha256': sha(out / 'esp/kernel.macho.trustcache'), 'seed_sha256': sha(out / 'esp/scratch-data.img'),
          'fd_sha256': sha(out / 'fd/pad1.fd'), 'tablet_writes_by_this_script': 0}
(out / 'ram-record.json').write_text(json.dumps(record, indent=2, sort_keys=True) + '\n')
print('RAM77 PASS', image, record['image_sha256'])
PY
