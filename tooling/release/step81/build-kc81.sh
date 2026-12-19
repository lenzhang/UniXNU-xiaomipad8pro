#!/bin/bash
# Step 3.6.81: build and audit a new beta1 KC from an isolated TIP snapshot (Step 78 recipe, Step 80 scope:
# PianoA830/PianoThermal/PianoVideo/PianoDpu/PianoFastrpc, see clone-kc81.py; the kit keeps the recipe label Step 3.6.78).
# Default/check mode writes nothing. --build is host-only and never boots or installs.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd -P)
SCRATCH=${PIANO_SCRATCH:-$HOME/scratch}
REPO=${PIANO_REPO:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/UniXNU-piano}
MODE=${1:---check-only}
TIP_ARG=${2:?usage: build-kc81.sh [--check-only|--build] TIP}
case "$MODE" in --check-only|--dry-run|--build) ;; *) echo "usage: build-kc81.sh [--check-only|--build] TIP" >&2; exit 64;; esac
# Content gate (video + camera fixes present in the tree at TIP), not SHA ancestry: tipcheck78.py.
TIP=$(python3 -I "$HERE/../step78/tipcheck78.py" --repo "$REPO" "$TIP_ARG")
KIT=${KC81_KIT:-/Volumes/extssd2tb/scratch/s36p81-staging/audited-kcs-s36p81}
WORK=${KC81_WORK:-$SCRATCH/kc-s81-1220-${TIP:0:9}}
TEMPLATE=${KC65_TEMPLATE:-$SCRATCH/kc-cursor-1217}
if [ "$MODE" != --build ]; then
  KC78_KIT="$KIT" python3 -I "$HERE/clone-kc81.py" "$TIP" --repo "$REPO" --work "$WORK" --template "$TEMPLATE" --kit "$KIT"
  echo "DRY: would run bash $WORK/final.sh $TIP (beta1-only, host-only)"
  exit 0
fi
KC78_KIT="$KIT" python3 -I "$HERE/clone-kc81.py" "$TIP" --repo "$REPO" --work "$WORK" --template "$TEMPLATE" --kit "$KIT" --prepare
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
print('KC81 PASS', prov['lanes']['beta1']['kc']['sha256'], prov['lanes']['beta1']['kc']['uuid'])
PY
(cd "$KIT" && shasum -a 256 -c SHA256SUMS >/dev/null)
echo "KC81 KIT $KIT"
