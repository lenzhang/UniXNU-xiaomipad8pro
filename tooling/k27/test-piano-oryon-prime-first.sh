#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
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

for clutch in 0 1; do
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -DCONFIG_SCHED_CLUTCH="$clutch" -I "$scratch" -I "$scratch/osfmk/kern" \
    "$repo/tooling/k27/prime-first-test.c" -o "$scratch/test"
  "$scratch/test"
done
