#!/bin/bash
# SPDX-License-Identifier: MIT
# Build/run on the lead's Mac outside the sandbox. No device/image/KC build.
# Usage: test-ca-glass-text-host.sh [OUT [BUNDLE DIRECT-A830-BUILD]]
#        test-ca-glass-text-host.sh --check-source
#        test-ca-glass-text-host.sh --compare OUR-OUT REFERENCE-OUT
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../../.." && pwd)
if [ "$#" = 0 ]; then
    temp=$(mktemp -d "${TMPDIR:-/tmp}/ca-glass-text-host.XXXXXX")
    trap 'rm -rf "$temp"' EXIT
    set -- "$temp"
fi
if [ "${1:-}" = --check-source ]; then
    xcrun clang++ -std=c++17 -fobjc-arc -fsyntax-only "$here/CADesktopHost.mm"
    xcrun clang++ -std=c++17 -fobjc-arc -fsyntax-only "$here/../../turnip-a830/render_trace_host.mm"
    exit
fi
if [ "${1:-}" = --compare ]; then
    [ "$#" = 3 ] || exit 2
    python3 - "$2" "$3" <<'PY'
from pathlib import Path
import sys
ours, ref = map(Path, sys.argv[1:])
failed = False
for variant in ('fill', 'displacement', 'highlight', 'shadow', 'inner-shadow', 'all'):
    a, b = (p / variant / 'result.bgra' for p in (ours, ref))
    x, y = a.read_bytes(), b.read_bytes()
    if len(x) != 960 * 540 * 4 or len(y) != len(x):
        raise SystemExit(f'{variant}: expected tightly packed 960x540 BGRA')
    # No assumption that a bytewise match proves the actual loginwindow uses this scene.
    diff = [max(abs(x[i+c] - y[i+c]) for c in range(4)) for i in range(0, len(x), 4)]
    bad = sum(d > 2 for d in diff)
    print(f'{variant}: max_channel_delta={max(diff)} pixels_delta_gt_2={bad}/{len(diff)}')
    failed |= bad != 0
raise SystemExit(int(failed))
PY
    exit
fi
if [ "$#" != 1 ] && [ "$#" != 3 ]; then
    echo "usage: $0 OUT [BUNDLE DIRECT-A830-BUILD]" >&2
    exit 2
fi
mkdir -p "$1"
out=$(cd "$1" && pwd -P)
# Never put Apple-generated field bytes, libraries or listings into the repository.
case "$out/" in "$root/"*) echo 'output must be outside the worktree' >&2; exit 2;; esac
xcrun clang++ -O1 -std=c++17 -fobjc-arc "$here/../../turnip-a830/render_trace_host.mm" \
    -framework Foundation -framework Metal -framework IOSurface -framework CoreGraphics \
    -framework ImageIO -framework QuartzCore -framework CoreVideo -framework CoreText -o "$out/render-trace-host"
for effect in fill displacement highlight shadow inner-shadow all clock; do
    mkdir -p "$out/reference/$effect"
    env CA_MODE=1 CA_GLASS_TEXT="$effect" CA_GLASS_TEXT_OUT="$out/reference/$effect" \
        "$out/render-trace-host" system 960 540 "$out/reference/$effect/result.png" \
        >"$out/reference/$effect/state.log" 2>&1
    state="$out/reference/$effect/state.log"
    if ! rg -Fq "glass_text variant=$effect " "$state" ||
       ! rg -q 'pipeline .*(sdf_gen_field_lph|sdf_gen_gradients_lph)' "$state" ||
       ! rg -q 'pipeline .*(fixed_frag_lph_cp[fh]|_Idfr|glass_background_|Tdff|Tdfs|Tdfh|Tkfh|Tdfd)' "$state"; then
        echo "FAIL: $effect did not generate and composite a glyph SDF" >&2
        tail -20 "$state" >&2
        exit 1
    fi
    if rg -q 'PIPELINE FAILED|FAIL:|MISSING ' "$state"; then
        echo "FAIL: $effect has a shader/device error; inspect state.log" >&2
        exit 1
    fi
    if [ "$#" = 3 ]; then
        env CA_DESKTOP_SIZE='960 540' CA_DESKTOP_FRAMES=2 CA_GLASS_TEXT_EFFECT="$effect" \
            bash "$here/test-ca-desktop-host.sh" "$2" "$3" "$out/mock/$effect" glass-text
    fi
done
python3 - "$out/reference" <<'PY'
from pathlib import Path
import sys
out = Path(sys.argv[1])
fill = (out / 'fill/result.bgra').read_bytes()
highlight = (out / 'highlight/result.bgra').read_bytes()
if len(fill) != 960 * 540 * 4 or len(highlight) != len(fill) or fill == highlight:
    raise SystemExit('FAIL: fill/highlight pixels are absent or identical; no effect isolation')
PY
echo "REFERENCE READY: $out/reference; inspect the PNGs and state.log pass chains."
echo 'Mock results validate calls/state/compilation only; they do not execute A830 shaders.'
