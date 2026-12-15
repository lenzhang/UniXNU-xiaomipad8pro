#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of k27 0170's dev trust cache table (tooling/k27/piano-dev-trustcache/piano_dev_trustcache_policy.h: the hex parse
# with lengths, bad characters and upper/lower case, the duplicate refused without consuming a slot, the full table at 64,
# the lookup hit and miss, the read-only rendering and the console lines pinned, and the add racing the lookup under the lock
# across real threads), under -Werror and with ASan and UBSan, plus the check that patches/k27/0170 adds that header byte for
# byte as bsd/kern/piano_dev_trustcache_policy.h.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-dev-trustcache.XXXXXX")
trap 'rm -rf -- "$T"' EXIT
S=$D/tooling/k27/piano-dev-trustcache
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O2 -I "$S" "$S/test_piano_dev_trustcache_policy.c" -o "$T/test_pdt" -lpthread
"$T/test_pdt"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$S" \
  "$S/test_piano_dev_trustcache_policy.c" -o "$T/test_pdt_san" -lpthread
"$T/test_pdt_san"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=thread -I "$S" \
  "$S/test_piano_dev_trustcache_policy.c" -o "$T/test_pdt_tsan" -lpthread
"$T/test_pdt_tsan"
python3 "$D/tooling/k27/check-policy-header.py" bsd/kern/piano_dev_trustcache_policy.h "$S/piano_dev_trustcache_policy.h" "$D"/patches/k27/0170-*.patch
echo "test-piano-dev-trustcache: PASS"
