#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build piano-ux-goals (README.md) into one folder for the tablet: thin arm64, macOS 14+, signed ad hoc.
#   uxtrace      root's half: no entitlement, runs from anywhere
#   uxact        the session's half with uxact.entitlements (it sends events): AMFI runs it only when its CDHash, here in uxact.cdhash,
#                is in the trust cache
#   uxact-plain  the same code without entitlements: what needs no events still runs, all of it with an Accessibility grant
#   usage: build.sh OUTDIR
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR}
mkdir -p "$O"
cc() { xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror "$@"; }
sign() { codesign --force --sign - --identifier "com.unixnu.piano.$1" --pagesize 4096 "${@:3}" "$2" 2>/dev/null; codesign --verify --strict "$2"; }
cc "$H/uxtrace.c" -o "$O/uxtrace" -framework CoreFoundation -framework IOKit
sign uxtrace "$O/uxtrace"
cc -fobjc-arc "$H/uxact.m" -o "$O/uxact-plain" -framework AppKit -framework ApplicationServices
cp "$O/uxact-plain" "$O/uxact"
sign uxact "$O/uxact-plain"
sign uxact "$O/uxact" --entitlements "$H/uxact.entitlements"
codesign -dvvv "$O/uxact" 2>&1 | sed -n 's/^CDHash=//p' > "$O/uxact.cdhash"
install -m 0755 "$H/piano-ux-goals.sh" "$O/piano-ux-goals.sh"
echo "$O: uxact CDHash $(cat "$O/uxact.cdhash")"
