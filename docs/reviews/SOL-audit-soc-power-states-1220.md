# SM8750 low-power state audit record

Branch: `sol/sol-audit-soc-power-states-1220`; inspected base: `eed008dc9`.

Authoritative report: private host-checks, `20261217-display/SOL-audit-soc-power-states-1220.md` (owner-authorized location).

Host-only read-only source audit in progress. No builds or tablet access. Compare CPU idle/frequency, GPU collapse and HWCG, fabric/peripheral votes, and TSENS mapping. Separate source facts, inferred power ranking, and device reads still needed. No runtime change or new refusal branch is authorized by this audit record.

Initial source findings: the daily CPU idle profile selects WFI; IFPC is off; the default GPU bring-up profile inherits GX HWCG; CPU bandwidth demand is reduced to zero/two coarse nonzero tiers. These are source findings, with power impact inferred and hardware readback pending.

The only runtime change is the read-only `machdep.piano_gpu_ifpc` counter. It reads CX XOCLK counter 1 under the existing non-waking access hold, reports the GMU boot number and IFPC mode, and skips sleeping/transitioning hardware. No policy changes or new admission refusals. The Gen8 counter offsets are numeric register facts checked against [Qualcomm KGSL gen8_reg.h, pinned commit](https://github.com/qualcomm-linux/kgsl/blob/059b0b0b90f4fa3e2c24346cae1bd387f102d065/gen8_reg.h#L1480); the local Linux A830 initialization selects countable 4 on XOCLK1.

Host-tested: GMU register model and orchestrator, each with and without `ADRENO830_MACOS`: 4 test executions passed (ASan/UBSan, no kernel build). The new cases cover 64-bit carry, each read failure, zero/reset, sleeping without MMIO, balanced CX access after failure, and no wake/OOB writes.
