#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# PianoAne host suite: ane_host.cpp under ASan+UBSan and under TSan, the version-2 trace decoder against the C++
# layout, and the probe tools compiled for arm64e and arm64 (no run: they need the kext).
set -euo pipefail
T=$(cd "$(dirname "$0")" && pwd)
if [ "$#" -gt 0 ]; then
    O=$1
    mkdir -p "$O"
else
    O=$(mktemp -d "${TMPDIR:-/tmp}/piano-ane-host.XXXXXXXX")
    trap 'rm -rf "$O"' EXIT
fi
CXX=${CXX:-clang++}
# A host whose compiler has no runtime for a sanitizer (a minimal build container) runs that pass unsanitized and says
# so; the suite itself never skips.
printf 'int main() { return 0; }\n' > "$O/empty.cpp"
for sanitizer in address,undefined thread; do
    flags=(-fsanitize="$sanitizer" -fno-sanitize-recover=all) label=$sanitizer
    if ! { "$CXX" "${flags[@]}" "$O/empty.cpp" -o "$O/empty" && "$O/empty"; } > /dev/null 2>&1; then
        echo "PianoAne host: no $sanitizer runtime with $CXX on this host; this pass runs unsanitized"
        flags=() label=plain
    fi
    echo "PianoAne host: $label"
    "$CXX" -std=c++17 -Wall -Wextra -Werror -g -O1 -pthread -fno-omit-frame-pointer ${flags[@]+"${flags[@]}"} \
        -I "$T/.." "$T/ane_host.cpp" -o "$O/ane_host"
    TSAN_OPTIONS=halt_on_error=1 "$O/ane_host" "$O/trace.bin"
done

# What a helper reads before it opens the control service (docs/drivers/ane.md section 2).
python3 -c "import json, sys
have = {name: p.get('ForwardsWhenReady') for name, p in json.load(open(sys.argv[1]))['personalities'].items()}
assert have == {'ANEDriver': None, 'H11ANEIn': None, 'PianoAneControl': True}, have" "$T/../../../tooling/k27/kext/PianoAne.json"
echo "PianoAne host: ForwardsWhenReady on PianoAneControl only"

echo "PianoAne host: read_trace.py"
python3 "$T/read_trace.py" "$O/trace.bin" > "$O/trace.txt"
grep -q "seq=1 pid=321 process='probe' usage=1 path=direct sel=2 scalars=1/0 struct=0xc50/0x40 flags=0x39 captured=4 rc=0xe00002c7 reason=deadline request=17 client=4 wait_us=10000123" "$O/trace.txt"
grep -q "seq=2 pid=322 process='status' usage=0 path=regular sel=7 .* reason=none$" "$O/trace.txt"
[ "$(python3 "$T/read_trace.py" --cursor "$O/trace.bin")" = 2 ]
echo "read_trace.py: 3 checks passed"

if [ "$(uname -s)" = Darwin ]; then
    for probe in ane-control-probe.c; do
        [ -f "$T/$probe" ] || continue
        for arch in arm64e arm64; do
            "${CC:-clang}" -std=c11 -Wall -Wextra -Werror -arch "$arch" -I "$T/.." "$T/$probe" \
                -framework IOKit -framework CoreFoundation -o "$O/${probe%.c}-$arch"
            "$O/${probe%.c}-$arch" self-test
        done
    done
    # The admission probe (MobileGestalt's neural-engine answer, a Core ML prediction): compiled only.
    for arch in arm64e arm64; do
        "${CC:-clang}" -fobjc-arc -Wall -Wextra -Werror -arch "$arch" "$T/ane-proof-probe.m" -framework CoreML \
            -framework Foundation -o "$O/ane-proof-probe-$arch"
    done
    echo "probes: built"
fi
