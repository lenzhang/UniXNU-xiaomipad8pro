#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# The panel's rate agent on displays and preferences of the test's own (nothing of this Mac is read or changed), and the installed build.
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d "${TMPDIR:-/tmp}/panel-rate.XXXXXX")
trap 'rm -rf "$out"' EXIT
cc=(xcrun clang -std=c11 -Wall -Wextra -Werror -framework CoreFoundation -framework CoreGraphics -framework ColorSync -framework IOKit)
"${cc[@]}" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all panel_rate_host.c -o "$out/host"
"$out/host"
"${cc[@]}" -O2 -arch arm64 -mmacosx-version-min=14.0 ../piano-panel-rate.c -o "$out/piano-panel-rate"
echo 'panel rate: ok'
