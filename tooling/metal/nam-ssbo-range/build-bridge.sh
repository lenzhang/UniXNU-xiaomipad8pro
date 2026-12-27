#!/bin/bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
. "$(dirname "$0")/build-env.sh"
export TMPDIR="$here/temp"
mkdir -p "$TMPDIR" "$here/build"
cd "$here/source"
python3 -B tooling/metal/build-metal-bridge.py bridge-inputs/bridge-manifest.json "$here/build/libnative_metal_bridge-final2.a"
