#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run in the composed source tree. Heap pixel buffers and synthetic ABI replies only.
set -euo pipefail
cd "$(dirname "$0")"
work=$(mktemp -d .full-pipeline-1227.XXXXXX)
trap 'rm -r -- "$work"' EXIT
export TMPDIR="$PWD/$work" CLANG_MODULE_CACHE_PATH="$PWD/$work/modules"
ulimit -c 0
flags=(-Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)
nice -n 19 clang -std=c11 -O2 "${flags[@]}" full_pipeline_transfer_host.c -o "$work/transfer"
nice -n 19 "$work/transfer"
nice -n 19 clang -mmacosx-version-min=14.0 -O1 "${flags[@]}" -Wno-unused-parameter -fobjc-arc \
  full_pipeline_preview_host.m -o "$work/preview" \
  -Wl,-U,_CMIOExtensionPropertyDeviceManufacturer -Wl,-U,_CMIOExtensionPropertyStreamPosition \
  -framework Foundation -framework CoreMediaIO -framework CoreMedia -framework CoreVideo \
  -framework CoreGraphics -framework Accelerate -framework AppKit -framework AVFoundation \
  -framework CoreImage -framework QuartzCore -framework IOKit
nice -n 19 "$work/preview"
nice -n 19 "$work/preview" standby
