#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# The daily kernel in one command: the 27.3 line with the GPU-tier write-combining (k27 0077) and the ArmDTPlatform
# options variants, built from the pinned sources and the tracked patch series (docs/ci.md "Phase 3 standalone kernel
# build"). Inputs as for build-kernel.py: K27_BUILD_ROOT, K273_KC, K27_REFERENCE_KERNEL and K27_REFERENCE_KERNEL_SHA256,
# LD_CLASSIC and LD_CLASSIC_SHA256, K27_KDK_HEADERS and K27_KDK_HEADERS_SHA256; optional K27_BASELINE_DIR,
# K27_SOURCE_REPO, K27_PLATFORM_SOURCE_ROOT, K27_FAKEROOT (+ SHA-256), K27_BUILD_WERROR=1,
# K27_BUILD_WARNING_FLAGS (additional compiler warning flags), JOBS, DEVELOPER_DIR.
#
#   daily-kernel.sh                 build; prints the kernel path (kernel.build-record.json beside it has the SHA-256)
#   daily-kernel.sh --dry-run       print the ordered patch plan and the build root
#   daily-kernel.sh xnu             stage and verify the patched XNU checkout only
#   daily-kernel.sh --kernel-path   print where the kernel will be
#
# The same recipe builds the release kernel of a day: the plan is whatever patches/k27, patches/k273 and
# patches/armcpu hold. compare-kernel.py REFERENCE KERNEL proves a build against the kernel it replaces.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
export PIANO_K27_GPU_TIER_WC=1 PIANO_K27_ARMDT_OPTIONS=1
export K27_BUILD_ROOT=${K27_BUILD_ROOT:-$D/out/kernel-build}
# The version string of a kernel names who built it (XNU's newvers.pl asks whoami): a public kernel names no person.
mkdir -p "$D/out/who"; printf '#!/bin/sh\necho unixnu\n' > "$D/out/who/whoami"; chmod 755 "$D/out/who/whoami"
export PATH="$D/out/who:$PATH"
if [ "$#" = 1 ] && [ "$1" = xnu ]; then
  exec python3 -B "$D/tooling/kernel/build-kernel.py" --line k273 --source-only
fi
exec python3 -B "$D/tooling/kernel/build-kernel.py" --line k273 "$@"
