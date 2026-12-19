#!/bin/bash
# Step 3.6.77: build and audit a new beta1 KC from an isolated TIP snapshot.
# Default/check mode writes nothing. --build is host-only and never boots or installs.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd -P)
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
MODE=${1:---check-only}
TIP_ARG=${2:?usage: build-kc77.sh [--check-only|--build] TIP}
case "$MODE" in --check-only|--dry-run|--build) ;; *) echo "usage: build-kc77.sh [--check-only|--build] TIP" >&2; exit 64;; esac
TIP=$(git -C "$REPO" rev-parse --verify "${TIP_ARG}^{commit}")
for fix in 95fc7208a 74b397a38 cdd6f93b2 56fbdb15c; do
  git -C "$REPO" merge-base --is-ancestor "$fix" "$TIP" || { echo "STOP: $fix is not in $TIP" >&2; exit 1; }
done
WORK=${KC77_WORK:-$SCRATCH/kc-video-camera-1219-${TIP:0:9}}
TEMPLATE=${KC65_TEMPLATE:-$SCRATCH/kc-cursor-1217}
if [ "$MODE" != --build ]; then
  python3 -I "$HERE/clone-kc77.py" "$TIP" --repo "$REPO" --work "$WORK" --template "$TEMPLATE"
  echo "DRY: would run bash $WORK/final.sh $TIP (beta1-only, host-only)"
  exit 0
fi
python3 -I "$HERE/clone-kc77.py" "$TIP" --repo "$REPO" --work "$WORK" --template "$TEMPLATE" --prepare
bash "$WORK/final.sh" "$TIP"
KIT=/Volumes/extssd2tb/scratch/s36p77-staging/audited-kcs-s36p77
python3 -I - "$KIT" "$TIP" <<'PY'
import json
from pathlib import Path
import sys
kit = Path(sys.argv[1])
prov = json.loads((kit / 'kc-provenance.json').read_text())
assert prov['release'] == 'Step 3.6.77'
assert prov['source_commit'] == sys.argv[2]
assert prov['lane_mode'] == 'one-lane' and prov['lanes_built'] == ['beta1']
assert prov['lanes']['beta1']['audit']['result'] == 'PASS'
assert (kit / 'KC-s36p77-beta1.bin').is_file()
print('KC77 PASS', prov['lanes']['beta1']['kc']['sha256'], prov['lanes']['beta1']['kc']['uuid'])
PY
(cd "$KIT" && shasum -a 256 -c SHA256SUMS >/dev/null)
echo "KC77 KIT $KIT"
