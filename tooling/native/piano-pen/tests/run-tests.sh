#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# piano-pen and its agent over a made-up registry (pen_session_host.m). macOS only.
set -euo pipefail
[ "$(uname)" = Darwin ] || { echo "SKIP: needs AppKit and IOKit"; exit 0; }
P=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
flags=(-fobjc-arc -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -framework AppKit -framework IOKit)
xcrun clang "${flags[@]}" "$P/pen_session_host.m" -o "$T/cli" & cli=$!
xcrun clang "${flags[@]}" -DPIANO_PEN_AGENT "$P/pen_session_host.m" -o "$T/agent"
wait $cli
"$T/cli" > "$T/out" || { cat "$T/out"; exit 1; }
tail -1 "$T/out"
grep -q "^driver     connected=1 model=3 penframes=12$" "$T/out"
[ "$(grep "^numbers " "$T/out" | cut -c1-18 | tr '\n' '|')" = "numbers    MISSING|numbers    of this|" ]
grep -q "^bluetooth  connected: Focus Pen Pro (P81c), product 0x5081$" "$T/out"
grep -q "^The pen is attached; this applies once it is lifted.$" "$T/out"
"$T/agent"
"$T/agent" without-charger
