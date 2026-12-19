#!/bin/bash
# Step 3.6.78: build and audit a new beta1 KC from an isolated TIP snapshot.
# Default/check mode writes nothing. --build is host-only and never boots or installs.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd -P)
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
MODE=${1:---check-only}
TIP_ARG=${2:?usage: build-kc78.sh [--check-only|--build] TIP}
case "$MODE" in --check-only|--dry-run|--build) ;; *) echo "usage: build-kc78.sh [--check-only|--build] TIP" >&2; exit 64;; esac
# Content gate (video + camera fixes present in the tree at TIP), not SHA ancestry: tipcheck78.py.
TIP=$(python3 -I "$HERE/tipcheck78.py" --repo "$REPO" "$TIP_ARG")
KIT=${KC78_KIT:-/Volumes/extssd2tb/scratch/s36p78-staging/audited-kcs-s36p78}
WORK=${KC78_WORK:-$SCRATCH/kc-video-camera-1219-${TIP:0:9}}
TEMPLATE=${KC65_TEMPLATE:-$SCRATCH/kc-cursor-1217}
if [ "$MODE" != --build ]; then
  python3 -I "$HERE/clone-kc78.py" "$TIP" --repo "$REPO" --work "$WORK" --template "$TEMPLATE" --kit "$KIT"
  echo "DRY: would run bash $WORK/final.sh $TIP (beta1-only, host-only)"
  exit 0
fi
python3 -I "$HERE/clone-kc78.py" "$TIP" --repo "$REPO" --work "$WORK" --template "$TEMPLATE" --kit "$KIT" --prepare
bash "$WORK/final.sh" "$TIP"
python3 -I - "$KIT" "$TIP" <<'PY'
import json
from pathlib import Path
import sys
kit = Path(sys.argv[1])
prov = json.loads((kit / 'kc-provenance.json').read_text())
assert prov['release'] == 'Step 3.6.78'
assert prov['source_commit'] == sys.argv[2]
assert prov['lane_mode'] == 'one-lane' and prov['lanes_built'] == ['beta1']
assert prov['lanes']['beta1']['audit']['result'] == 'PASS'
assert (kit / 'KC-s36p78-beta1.bin').is_file()
print('KC78 PASS', prov['lanes']['beta1']['kc']['sha256'], prov['lanes']['beta1']['kc']['uuid'])
PY
(cd "$KIT" && shasum -a 256 -c SHA256SUMS >/dev/null)
echo "KC78 KIT $KIT"
