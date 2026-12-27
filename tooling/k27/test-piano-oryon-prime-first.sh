#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
unset "${!GIT_@}"
repo=$(cd "$(dirname "$0")/../.." && pwd)
scratch=$(mktemp -d "${TMPDIR:-/tmp}/piano-oryon-prime-first.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
idle=$repo/patches/k27/0101-k27-edge-prime-cpu.patch
topology=$repo/patches/k27/0100-k27-piano-oryon-topology.patch
policy=$repo/patches/k27/0147-k27-piano-oryon-prime-first.patch
git -C "$scratch" --git-dir=/dev/null apply --include='*/piano_prime_idle.h' "$idle"

# Compile the production policy and idle selectors directly from the patch train.
{
  printf 'static inline int\n'
  sed -n '/^+sched_pick_idle_cpu(/,/^+}/s/^+//p' "$idle"
  printf 'static processor_t\n'
  sed -n '/^+sched_pick_idle_prime_processor(/,/^+}/s/^+//p' "$policy"
  printf 'static processor_t\n'
  sed -n '/^+sched_pick_idle_processor(/,/^+}/s/^+//p' "$policy"
  sed -n '/^+TUNABLE(int, piano_oryon_prime_first/,/^+#endif \/\* ARM64_BOARD_CONFIG_BCM2837 \*\//{ /^+#endif \/\* ARM64_BOARD_CONFIG_BCM2837 \*\//d; s/^+//p; }' "$policy"
  printf 'static void register_pset(processor_set_t pset)\n{\n'
  sed -n '/^+.*if (piano_oryon_topology \&\& pset->pset_type/,/^+#endif/{ /^+#endif/d; s/^+//p; }' "$policy"
  printf '}\n'
  printf 'static bool avoid_for_prime_policy(processor_t processor, thread_t thread)\n{\n'
  sed -n '/^+.*Reconsider a previous spill/,/^+#endif/{ /^+#endif/d; s/^+//p; }' "$policy"
  printf '\treturn false;\n}\n'
  printf 'static processor_t choose_idle_for_thread(processor_set_t nset, thread_t thread)\n{\n'
  sed -n '/^@@ .* sched_amp_choose_processor(/,/^diff --git /{ /^+#/d; s/^+//p; }' "$policy"
  printf '\tpset_assert_locked(nset);\n\treturn PROCESSOR_NULL;\n}\n'
  printf 'static uint32_t all_p_parallelism(uint64_t options)\n{\n'
  sed -n '/^ sched_amp_qos_max_parallelism(/,/^ .*uint32_t ecount/s/^+//p' "$topology"
  printf '\treturn 0;\n}\n'
} > "$scratch/prime-policy.h"

# k27 0168 edits the same function: apply its sched_amp.c hunks to the extracted policy (context matched by text,
# trimmed at the outer ends where 0147's extract lacks lines of later patches).
python3 - "$repo/patches/k27/0168-k27-piano-oryon-kernel-task-base.patch" "$scratch/prime-policy.h" <<'PY'
import sys
patch, header = sys.argv[1:]
text = open(header).read()
hunks, cur, infile = [], None, False
for line in open(patch).read().split('\n'):
    if line.startswith('diff --git '):
        infile = line.endswith('osfmk/kern/sched_amp.c')
        cur = None
    elif infile and line.startswith('@@'):
        cur = []; hunks.append(cur)
    elif infile and cur is not None and line[:1] in (' ', '+', '-'):
        cur.append(line)
assert len(hunks) == 2, hunks
for h in hunks:
    lo, hi = 0, len(h)
    while True:
        old = ''.join(l[1:] + '\n' for l in h[lo:hi] if l[0] != '+')
        new = ''.join(l[1:] + '\n' for l in h[lo:hi] if l[0] != '-')
        if text.count(old) == 1:
            text = text.replace(old, new)
            break
        assert h[lo][0] == ' ' or h[hi - 1][0] == ' ', 'hunk does not apply'
        if h[lo][0] == ' ':
            lo += 1
        if text.count(''.join(l[1:] + '\n' for l in h[lo:hi] if l[0] != '+')) != 1 and h[hi - 1][0] == ' ':
            hi -= 1
open(header, 'w').write(text)
PY
grep -q 'piano_oryon_kernel_base' "$scratch/prime-policy.h"

for clutch in 0 1; do
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -DCONFIG_SCHED_CLUTCH="$clutch" -I "$scratch" -I "$scratch/osfmk/kern" \
    "$repo/tooling/k27/prime-first-test.c" -o "$scratch/test"
  "$scratch/test"
done
