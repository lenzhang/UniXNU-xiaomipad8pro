#!/bin/bash
# Build the signed Step 3.6.77 B-TC camera package at TIP. Default: dry run.
# The package is built and verified in a clean worktree that sits exactly at TIP (package-camera.py records and
# re-checks `git rev-parse HEAD` as source_commit, so --verify only passes in a tree at that commit):
#   CAMERA77_SOURCE_WT  that worktree (default $PIANO_SCRATCH/wt-step77-src-<tip9>; created detached when missing)
#   CAMERA77_BUILD      CFBundleVersion (default 77; must exceed the installed 12 for a forward replacement)
# Output: $CAMERA77_SOURCE_WT/out/camera-s36p77-package (+ SHA256SUMS). Signing: the one valid Apple Development identity
# of the configured team, selected by SHA-1 inside package-camera.py; no identity text is printed or stored here.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd -P)
MODE=${1:---dry-run}
TIP_ARG=${2:?usage: package-camera77.sh [--dry-run|--build] TIP}
case "$MODE" in --dry-run|--build) ;; *) echo "usage: package-camera77.sh [--dry-run|--build] TIP" >&2; exit 64;; esac
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
TIP=$(python3 -I "$HERE/tipcheck77.py" --repo "$REPO" --camera "$TIP_ARG")
NW=${CAMERA77_SOURCE_WT:-$SCRATCH/wt-step77-src-${TIP:0:9}}
BUILD=${CAMERA77_BUILD:-77}
SRC=$NW/out/camera-s36p77-package
if [ "$MODE" = --dry-run ]; then
  echo "DRY CAMERA77 TIP=$TIP: worktree $NW; package-camera.py $SRC --build $BUILD; verify; SHA256SUMS"
  exit 0
fi
[ -d "$NW" ] || git -C "$REPO" worktree add --detach "$NW" "$TIP" >/dev/null
[ "$(git -C "$NW" rev-parse HEAD)" = "$TIP" ] || { echo "STOP: $NW is not at $TIP" >&2; exit 1; }
[ -z "$(git -C "$NW" status --porcelain --untracked-files=no)" ] || { echo "STOP: $NW is dirty" >&2; exit 1; }
[ ! -e "$SRC" ] || { echo "STOP: camera package destination exists: $SRC" >&2; exit 1; }
cd "$NW"
DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer python3 -I tooling/camera/extension/package-camera.py "$SRC" --build "$BUILD"
DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer python3 -I tooling/camera/extension/package-camera.py "$SRC" --verify
python3 -I - "$SRC" "$TIP" <<'PY'
import hashlib
import json
from pathlib import Path
import sys
package, tip = Path(sys.argv[1]), sys.argv[2]
record = json.loads((package / 'cdhashes.json').read_text())
assert record['source_commit'] == tip
files = sorted(path for path in package.rglob('*') if path.is_file() and path.name != 'SHA256SUMS')
def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()
(package / 'SHA256SUMS').write_text(''.join(f'{sha(path)}  {path.relative_to(package).as_posix()}\n' for path in files))
for exe in record['executables']:
    print('CAMERA77', exe['identifier'], exe['cdhash'], exe['sha256'])
print('CAMERA77 PACKAGE', package, 'files', len(files))
PY
(cd "$SRC" && shasum -a 256 -c SHA256SUMS >/dev/null)
echo "CAMERA77 READY $SRC"
