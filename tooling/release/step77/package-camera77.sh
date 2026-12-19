#!/bin/bash
# Build the signed Step 3.6.77 B-TC camera package at TIP. Default: dry run.
set -euo pipefail
MODE=${1:---dry-run}
TIP_ARG=${2:?usage: package-camera77.sh [--dry-run|--build] TIP}
case "$MODE" in --dry-run|--build) ;; *) echo "usage: package-camera77.sh [--dry-run|--build] TIP" >&2; exit 64;; esac
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
NW=${CAMERA77_SOURCE_WT:-$SCRATCH/wt-nam-s37}
R=${RELEASE77_WT:-$SCRATCH/wt-s36p55}
TIP=$(git -C "$REPO" rev-parse --verify "${TIP_ARG}^{commit}")
for fix in 74b397a38 cdd6f93b2 56fbdb15c; do
  git -C "$REPO" merge-base --is-ancestor "$fix" "$TIP" || { echo "STOP: camera fix $fix is not in $TIP" >&2; exit 1; }
done
SRC=$NW/out/camera-s36p77-package
DST=$R/out/camera-s36p77-package
if [ "$MODE" = --dry-run ]; then
  echo "DRY CAMERA77 TIP=$TIP: package-camera.py $SRC --build 77; verify; copy to $DST; SHA256SUMS"
  exit 0
fi
[ "$(git -C "$NW" rev-parse HEAD)" = "$TIP" ] || { echo "STOP: $NW is not at $TIP" >&2; exit 1; }
[ -z "$(git -C "$NW" status --porcelain)" ] || { echo "STOP: $NW is dirty" >&2; exit 1; }
[ ! -e "$SRC" ] && [ ! -e "$DST" ] || { echo "STOP: camera package destination exists" >&2; exit 1; }
cd "$NW"
DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer python3 -I tooling/camera/extension/package-camera.py "$SRC" --build 77
python3 -I tooling/camera/extension/package-camera.py "$SRC" --verify
mkdir -p "$R/out"
cp -Rp "$SRC" "$DST"
python3 -I - "$DST" "$TIP" "$NW/tooling/camera/extension/package-camera.py" <<'PY'
import hashlib
import json
from pathlib import Path
import subprocess
import sys
package, tip, builder = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
record = json.loads((package / 'cdhashes.json').read_text())
assert record['source_commit'] == tip
subprocess.run(['python3', '-I', builder, str(package), '--verify'], check=True)
files = sorted(path for path in package.rglob('*') if path.is_file() and path.name != 'SHA256SUMS')
def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()
(package / 'SHA256SUMS').write_text(''.join(f'{sha(path)}  {path.relative_to(package).as_posix()}\n' for path in files))
for exe in record['executables']:
    print('CAMERA77', exe['identifier'], exe['cdhash'], exe['sha256'])
print('CAMERA77 PACKAGE', package, 'files', len(files))
PY
(cd "$DST" && shasum -a 256 -c SHA256SUMS >/dev/null)
echo "CAMERA77 READY $DST"
