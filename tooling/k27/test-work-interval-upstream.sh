#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# The donor's own test of the numbers and offsets 0201 and 0202 add for libsystem (work-interval-upstream/UPSTREAM).
set -eu
cd "$(dirname "$0")/../.."
OUT=$(mktemp -d "${TMPDIR:-/tmp}/work-interval-upstream.XXXXXX")
trap 'rm -rf "$OUT"' EXIT

sed -n -E -e '/^\+#define WORK_INTERVAL_OPERATION_(START|UPDATE|FINISH) /s/^\+//p' \
  -e '/^\+struct work_interval_instance_params \{/,/^\+};/s/^\+//p' patches/k27/0201-*.patch > "$OUT/abi.h"
sed -n '/^+#define PERSONA_OP_PIDINFO_AUDIT_TOKEN /s/^+//p' patches/k27/0202-*.patch >> "$OUT/abi.h"
cc -std=c11 -O1 -Wall -Wextra -Werror -I"$OUT" tooling/k27/work-interval-upstream/test_userspace_abi.c -o "$OUT/abi"
"$OUT/abi"
echo "work-interval and persona ABI: passed"
