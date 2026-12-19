#!/bin/bash
# Build the signed Step 3.6.77 pad1 RAM image (fastboot boot only; never flashed). Default: dry run.
# Recipe = the pad1 RAM precedent (display/ram-pad1-s55.sh + its tools/build-variant.sh, booted 2026-12-17): the content of a
# sealed pad1 ESP (ADT, seed placeholder, sensor pack, unixnu.toml, live args dir) with the Step 77 KC, data-persist=2 pool-only
# (the boot resumes pad1's own Data store exactly as its installed boot does), piano-reset-after 3600 back to the bootloader.
#   RAM77_MODE=installed-store   required for --build: the lead's Data-mode decision (the precedent's mode)
#   RAM77_BASE_KIT / RAM77_BASE_STEP   the sealed pad1 kit whose ESP content the image carries and its step number
#                                      (default $RELEASE77_WT/out/step36p77-pad1 / 77; the RAM proof before Step 76 is final:
#                                      .../out/step36p75-pad1 / 75 = pad1's installed ESP)
#   KC77_KIT        audited KC kit of build-kc77.sh (KC-s36p77-beta1.bin, K-s36p77.macho, firmware/)
#   RAM77_TRUST     optional trust cache in place of the ESP's (camera layer); must keep every hash of the ESP's
#   RAM77_OUT       output directory; must be <a worktree>/out/<name>: the copied tools resolve the tree as parents[3]
#   RAM77_FD_STAMP  the FD's .ram-window stamp when the kit's fd/ has none (Steps 3.6.56+ ship memory-plan stamps only);
#                   default: the Step 3.6.55 kit's stamp, accepted only when it names this FD's SHA-256
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd -P)
MODE=${1:---dry-run}
TIP_ARG=${2:?usage: build-ram77.sh [--dry-run|--build] TIP}
case "$MODE" in --dry-run|--build) ;; *) echo "usage: build-ram77.sh [--dry-run|--build] TIP" >&2; exit 64;; esac
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
WT=$(cd "$HERE/../../.." && pwd -P)
R=${RELEASE77_WT:-$SCRATCH/wt-s36p55}
STEP=${RAM77_BASE_STEP:-77}
KIT=${RAM77_BASE_KIT:-$R/out/step36p$STEP-pad1}
KCD=${KC77_KIT:-/Volumes/extssd2tb/scratch/s36p77-staging/audited-kcs-s36p77}
OUT=${RAM77_OUT:-$WT/out/ram77-pad1}
PAD=$(sed -n 's/^\(export \)\{0,1\}PIANO_PAD1_SERIAL=//p' "$HOME/.config/piano/env" | tail -1 | tr -d '"')
[ -n "$PAD" ] || { echo "PIANO_PAD1_SERIAL is not in ~/.config/piano/env" >&2; exit 1; }
TIP=$(python3 -I "$HERE/tipcheck77.py" --repo "$REPO" --video "$TIP_ARG")
if [ "$MODE" = --dry-run ]; then
  echo "DRY RAM77 TIP=$TIP base-kit=$KIT (step $STEP) kc-kit=$KCD trust=${RAM77_TRUST:-base-ESP-trust} out=$OUT: sign and verify; no fastboot"
  exit 0
fi
[ "${RAM77_MODE:-}" = installed-store ] || { echo "STOP: set RAM77_MODE=installed-store (the boot resumes pad1's Data store)" >&2; exit 1; }
ESPD=$KIT/esp-s36p$STEP-pad1
LIVE=$KIT/ul-s36p$STEP/live
FD=$KIT/inst-s36p$STEP/fd/fd-s36p$STEP.fd
for f in "$KIT/manifest.json" "$ESPD/esp.img" "$ESPD/esp.json" "$LIVE/live.json" "$FD" "$KCD/kc-provenance.json" \
         "$KCD/KC-s36p77-beta1.bin" "$KCD/K-s36p77.macho" "$REPO/out/inputs/piano-boot.dtb" \
         "$REPO/out/inputs/ubuntu-boot-ram-maintenance.img" "$REPO/out/persistent/$PAD/installed.json"; do
  [ -f "$f" ] || { echo "RAM77 input missing: $f" >&2; exit 1; }
done
[ -d "$KCD/firmware" ] || { echo "RAM77 input missing: $KCD/firmware" >&2; exit 1; }
case "$OUT" in "$WT"/out/*) ;; *) echo "STOP: RAM77_OUT must be under $WT/out/" >&2; exit 1;; esac
[ ! -e "$OUT" ] || { echo "STOP: $OUT exists; choose a new RAM77_OUT" >&2; exit 1; }
sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
[ "$(python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))["source_commit"])' "$KCD/kc-provenance.json")" = "$TIP" ] ||
  { echo "STOP: the KC kit was not built from $TIP" >&2; exit 1; }
(cd "$KCD" && shasum -a 256 -c SHA256SUMS >/dev/null) || { echo "STOP: KC kit SHA256SUMS" >&2; exit 1; }
# The store the boot resumes is pad1's installed one: the base ESP must carry the installed seed identity.
python3 -I - "$ESPD/esp.json" "$REPO/out/persistent/$PAD/installed.json" "$(sha "$ESPD/esp.img")" <<'PY'
import json
import sys
esp, installed, image_sha = json.load(open(sys.argv[1])), json.load(open(sys.argv[2])), sys.argv[3]
assert esp['sha256'] == image_sha, 'esp.img differs from esp.json'
assert esp['seed']['bytes'] == 32, 'the base ESP does not carry the installed-store placeholder'
assert esp['seed']['identity_sha256'] == installed['seed']['identity_sha256'], 'base ESP seed identity is not pad1 installed'
print('RAM77 base ESP', image_sha[:16], 'installed' if image_sha == installed['sha256'] else 'NOT the installed ESP (same store identity)')
PY
mkdir -p "$OUT"/{esp,fd,inputs,adt,args,logs,tools,esp-x}
cp -p "$HERE"/ramtools/*.py "$OUT/tools/"
export MTOOLS_SKIP_CHECK=1 PATH=/opt/homebrew/bin:$HOME/.local/bin:$PATH
mcopy -s -n -i "$ESPD/esp.img" ::/EFI "$OUT/esp-x/"
U=$OUT/esp-x/EFI/UniXNU
cp -p "$U"/Payloads/k273/* "$U/piano-sensors.pack" "$U/unixnu.toml" "$OUT/esp/"
python3 -I - "$ESPD/esp.json" "$OUT/esp" <<'PY'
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
print('RAM77 ESP payloads match esp.json; 32-byte installed-store placeholder')
PY
TRUST=$OUT/esp/kernel.macho.trustcache
if [ -n "${RAM77_TRUST:-}" ]; then
  python3 -I - "$WT" "$TRUST" "$RAM77_TRUST" <<'PY'
import importlib.util
from pathlib import Path
import sys
wt, old, new = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
sys.path.insert(0, str(wt / 'tooling/persist'))
import common
have, want = common.trust_hashes(old.read_bytes()), common.trust_hashes(new.read_bytes())
assert have <= want, 'RAM77_TRUST drops hashes of the base ESP trust cache'
print('RAM77 trust override: +%d CDHashes over the base ESP' % len(want - have))
PY
  mkdir -p "$OUT/trust"; cp -p "$RAM77_TRUST" "$OUT/trust/kernel.macho.trustcache"; TRUST=$OUT/trust/kernel.macho.trustcache
fi
cp -p "$FD" "$OUT/fd/pad1.fd"
STAMP=$FD.ram-window
[ -f "$STAMP" ] || STAMP=${RAM77_FD_STAMP:-$R/out/step36p55-pad1/inst-s36p55/fd/fd-s36p55.fd.ram-window}
[ -f "$STAMP" ] && [ "$(cut -d' ' -f1 "$STAMP")" = "$(sha "$FD")" ] || { echo "STOP: no .ram-window stamp naming this FD ($STAMP)" >&2; exit 1; }
cp -p "$STAMP" "$OUT/fd/pad1.fd.ram-window"
cp -p "$REPO/out/inputs/piano-boot.dtb" "$OUT/inputs/"
python3 -I "$OUT/tools/make-adt-input.py" "$OUT/esp/kernel.macho.adt" "$OUT/adt/pathb-addon.adt" "$(sha "$OUT/esp/kernel.macho.adt")" > "$OUT/logs/adt.log"
python3 -I "$OUT/tools/derive-exact.py" "$OUT/esp/unixnu.toml" "$OUT/esp/kernel.macho.adt" 3600 > "$OUT/args/exact-args.txt"
: > "$OUT/args/extra-args.txt"
if grep -qw -- 'piano-dpu-yuv=1' "$OUT/args/exact-args.txt"; then echo "STOP: the boot arguments still force piano-dpu-yuv=1" >&2; exit 1; fi
set -a
. "$HOME/.config/piano/env"
set +a
cd "$WT"
export LC_ALL=en_SG.UTF-8 LANG=en_SG.UTF-8 PIANO_TEST_NO_REAL_DEVICE=1
export K27_KERNEL=$KCD/K-s36p77.macho PIANO_DTB=$OUT/inputs/piano-boot.dtb
export PIANO_SERIAL=$PAD PIANO_INSTALLED_SEED=$REPO/out/persistent/$PAD/installed.json
export PIANO_SENSOR_PACK=$OUT/esp/piano-sensors.pack PIANO_FW_DIR=$KCD/firmware PIANO_FW_ADDON=1
export PIANO_BOOTARGS_LIVE_DIR=$LIVE
export PIANO_EXACT_ARGS="$(cat "$OUT/args/exact-args.txt")" PIANO_EXTRA_ARGS=""
unset PIANO_STORE_BOUNDS PIANO_ESP_FIRST PIANO_SCRATCH_PLAN
RAM=$OUT/ram-s36p77
python3 tooling/bootimg/build-ram-images.py --fd "$OUT/fd/pad1.fd" --fd-name A-bundled --dtb "$PIANO_DTB" \
  --kc "$KCD/KC-s36p77-beta1.bin" --trust "$TRUST" --seed "$OUT/esp/scratch-data.img" \
  --adt "$OUT/adt/pathb-addon.adt" --out "$RAM" > "$OUT/logs/build.log" 2>&1 || { tail -5 "$OUT/logs/build.log" >&2; exit 1; }
IMG=$RAM/boot-piano-macos-ram-A-bundled.img
[ -f "$IMG" ]
BEFORE=$(sha "$IMG")
SIGN_HOST=local SIGN_KEY="$PIANO_SIGN_KEY" bash tooling/bootimg/sign-on-remote.sh "$IMG" > "$OUT/logs/sign.log" 2>&1 || { echo "STOP: signing failed (logs/sign.log)" >&2; exit 1; }
[ "$(sha "$IMG")" = "$BEFORE" ]
SIGNED=$RAM/boot-piano-macos-ram-A-bundled-signed.img
[ -f "$SIGNED" ]
python3 tooling/bootimg/verify-ram-images.py --reference "$REPO/out/inputs/ubuntu-boot-ram-maintenance.img" \
  --fd "$OUT/fd/pad1.fd" --dtb "$PIANO_DTB" --require-boot-arg data-persist=2 \
  --require-boot-arg native-ufs-pool-only=1 --require-boot-arg piano-reset-after=3600 \
  "$RAM/build-A-bundled.json" "$SIGNED" > "$OUT/logs/verify.log" 2>&1 || { tail -5 "$OUT/logs/verify.log" >&2; exit 1; }
python3 tooling/persist/check-fastrpc-boot-pair.py --adt "$OUT/adt/pathb-addon.adt" --fd "$OUT/fd/pad1.fd" --boot-image "$SIGNED" > "$OUT/logs/pair.log" 2>&1 ||
  echo "NOTE: check-fastrpc-boot-pair.py rc=$? (logs/pair.log; not part of the 12-17 precedent)"
python3 -I - "$OUT" "$SIGNED" "$TIP" "$KCD" "$TRUST" "$ESPD/esp.json" "$STEP" <<'PY'
import hashlib
import json
from pathlib import Path
import sys
out, image, tip, kcd, trust, esp, step = Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3], Path(sys.argv[4]), Path(sys.argv[5]), sys.argv[6], sys.argv[7]
def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()
prov = json.loads((kcd / 'kc-provenance.json').read_text())
record = {'format': 1, 'source_commit': tip, 'mode': 'installed-store (data-persist=2, native-ufs-pool-only=1)',
          'base_step': int(step), 'base_esp_sha256': json.load(open(esp))['sha256'],
          'image': str(image), 'image_sha256': sha(image), 'image_bytes': image.stat().st_size,
          'kc_sha256': sha(kcd / 'KC-s36p77-beta1.bin'), 'kc_uuid': prov['lanes']['beta1']['kc']['uuid'],
          'kernel_sha256': sha(kcd / 'K-s36p77.macho'),
          'trust_sha256': sha(trust), 'trust_is_base_esp': trust.parent.name == 'esp',
          'adt_sha256': sha(out / 'adt/pathb-addon.adt'), 'seed_sha256': sha(out / 'esp/scratch-data.img'),
          'fd_sha256': sha(out / 'fd/pad1.fd'), 'exact_args_sha256': sha(out / 'args/exact-args.txt'),
          'reset_after_s': 3600, 'tablet_writes_by_this_script': 0}
(out / 'ram-record.json').write_text(json.dumps(record, indent=2, sort_keys=True) + '\n')
print('RAM77 PASS', image, record['image_sha256'])
PY
