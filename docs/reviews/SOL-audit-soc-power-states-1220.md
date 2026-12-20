# SM8750 low-power state audit record

Branch: `sol/sol-audit-soc-power-states-1220`; inspected base: `eed008dc9`.

Authoritative report: private host-checks, `20261217-display/SOL-audit-soc-power-states-1220.md` (owner-authorized location).

Host-only source audit completed. No kernel builds or tablet access. The private report compares CPU idle/frequency, GPU collapse and HWCG, fabric/peripheral votes, and TSENS mapping, with six item tables, full register comparisons, five fix-image gates and read-only confirmation commands. Source facts, inferred power ranking and outstanding device evidence are distinguished. No power policy change or new admission refusal is part of this audit.

Initial source findings: the daily CPU idle profile selects WFI; IFPC is off; the default GPU bring-up profile inherits GX HWCG; CPU bandwidth demand is reduced to zero/two coarse nonzero tiers. These are source findings, with power impact inferred and hardware readback pending.

The runtime change is the read-only `machdep.piano_gpu_ifpc` counter. It reads CX XOCLK counter 4 under the existing non-waking access hold, reports IFPC entries, the GMU boot number, IFPC mode, and a cached HWCG startup snapshot, and skips sleeping/transitioning hardware. No policy changes or new admission refusals. The Gen8 counter4 offsets are numeric register facts checked against [Qualcomm KGSL gen8_reg.h, pinned commit](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/gen8_reg.h#L1488); the local Linux A830 initialization selects countable 4 in selector register1, which controls counters4–7.

Host-tested: GMU and CP register models and orchestrator, each with and without `ADRENO830_MACOS`: 6 final test configurations passed (ASan/UBSan, no kernel build). The new cases cover 64-bit carry, each read failure, zero/reset, sleeping without MMIO, balanced CX access after failure, no wake/OOB writes, inherited HWCG and nonfatal startup snapshot failures. The kext sysctl rule and whitespace checks pass.

Host source comparison: all194 array-row offsets match the Linux A8XX XML. Static restore lists49/77 and dynamic28 match membership/order/masks; the40-entry non-context init has2 value differences,1 missing reference entry and1 O-only entry. These checks establish source facts, not effective register programming or power savings. Archived stock cooling maps bind prime CPU frequency mitigation at95 C, while our AC/high-power ceiling can reach105 C; individual hotspot identity and actual low-power residency still require device reads.

Cross-check correction: SELECT_XOCLK_1 packs four counters; IFPC countable4 belongs to XOCLK4 (not counter1), and KGSL consumes it as entries (not elapsed XO ticks). The final counter uses dwords 0x1fca8/0x1fca9. The early counter commit is superseded by the correction; no tablet ran it.
