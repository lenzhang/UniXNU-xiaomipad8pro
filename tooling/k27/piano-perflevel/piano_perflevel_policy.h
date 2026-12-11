/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * piano (k27 0149): what userspace is told about the SM8750's two Oryon clusters and about the CPU family on them,
 * as plain inline C so that it is host-tested (tooling/k27/piano-perflevel: this file byte for byte,
 * perflevel-host-test.c, tooling/k27/test-piano-perflevel.py). No kernel headers.
 *
 * The readers: bsd/kern/kern_mib.c (hw.nperflevels, hw.perflevelN.*, hw.cachelinesize), osfmk/arm64/machine_routines.c
 * (the CPU count of each die), osfmk/arm/cpuid.c (hw.cpufamily and the commpage's family word) and
 * osfmk/arm/commpage/commpage.c (the SME capability bits).
 */
#ifndef PIANO_PERFLEVEL_POLICY_H
#define PIANO_PERFLEVEL_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/*
 * k27 0100 gives all eight Oryon CPUs the scheduler's one type P (every thread keeps its eight-core eligibility,
 * both clusters are PSET_AMP_P and k27 0147 chooses a Prime CPU first), so the kernel counts one performance
 * level. The two clusters differ all the same: die cluster 1 holds the two Prime CPUs and die cluster 0 the six
 * Perf CPUs (Linux sm8750.dtsi, MPIDR Aff2). Reported as levels: level 0 is die cluster 1, level 1 die cluster 0.
 */
#define PIANO_PERFLEVELS                2
#define PIANO_PERFLEVEL_PRIME_DIE       1u
#define PIANO_PERFLEVEL_PERF_DIE        0u
#define PIANO_PERFLEVEL_PRIME_CPUS      2u
#define PIANO_PERFLEVEL_PERF_CPUS       6u

/* hw.cpufamily on Oryon: the MIDR implementor (Qualcomm), and the family reported without an argument:
 * CPUFAMILY_ARM_BLIZZARD_AVALANCHE (the M2: P and E cores; 27.3's Accelerate tunes for it). 0 is CPUFAMILY_UNKNOWN. */
#define PIANO_CPU_VID_QUALCOMM          0x51u
#define PIANO_CPUFAMILY_DEFAULT         0xda33d83du

/* The commpage's SME capability bits (osfmk/arm/cpu_capabilities.h) and the kernel's SME versions
 * (osfmk/arm/misc_protos.h, arm_sme_version_t). */
#define PIANO_KHASFEAT_SME              0x0800000000000000ull
#define PIANO_KHASFEAT_SME2             0x1000000000000000ull
#define PIANO_KHASFEAT_SME2P1           0x2000000000000000ull
#define PIANO_ARM_FEAT_SME              1u
#define PIANO_ARM_FEAT_SME2             2u
#define PIANO_ARM_FEAT_SME2P1           3u

/* The die cluster a reported level counts, or -1 for a level that is not reported. */
static inline int
piano_perflevel_die(int level)
{
	if (level == 0) {
		return (int)PIANO_PERFLEVEL_PRIME_DIE;
	}
	if (level == 1) {
		return (int)PIANO_PERFLEVEL_PERF_DIE;
	}
	return -1;
}

/* The counter a CPU of die cluster `die` is counted in, or -1. */
static inline int
piano_perflevel_counter(unsigned int die)
{
	return die < PIANO_PERFLEVELS ? (int)die : -1;
}

/*
 * Whether the two clusters are reported as two performance levels: the argument is on (0 turns it off), k27 0100's
 * topology is active, and the dies hold the six and the two CPUs of the eight. Anything else leaves the kernel's own
 * answer, which is right whatever the shape.
 */
static inline bool
piano_perflevel_split(bool enabled, bool oryon_topology, unsigned int num_cpus,
    unsigned int perf_die_cpus, unsigned int prime_die_cpus)
{
	return enabled && oryon_topology &&
	       num_cpus == PIANO_PERFLEVEL_PERF_CPUS + PIANO_PERFLEVEL_PRIME_CPUS &&
	       perf_die_cpus == PIANO_PERFLEVEL_PERF_CPUS && prime_die_cpus == PIANO_PERFLEVEL_PRIME_CPUS;
}

/* Whether the CPU family is reported for this MIDR implementor: Oryon (Qualcomm). */
static inline bool
piano_cpufamily_reported(uint32_t implementor)
{
	return implementor == PIANO_CPU_VID_QUALCOMM;
}

/*
 * The family to report: with the argument its value, any 32-bit one (0 is CPUFAMILY_UNKNOWN, the stock answer for
 * a Qualcomm MIDR); without the argument, the default.
 */
static inline uint32_t
piano_cpufamily_value(bool argument_found, int32_t argument)
{
	return argument_found ? (uint32_t)argument : PIANO_CPUFAMILY_DEFAULT;
}

/*
 * The commpage's capability word with each SME bit kept clear unless the kernel enabled that SME version
 * (osfmk/arm64/sme.c: CPACR_EL1.SMEN, arm_sme_version()). 27.3's userspace selects its SME and SME2 kernels on
 * these bits and on the hw.optional.arm.FEAT_SME* sysctls, never on hw.cpufamily, and an SME instruction traps
 * (SIGILL) while the kernel keeps SME off: no reported family brings them in.
 */
static inline uint64_t
piano_sme_capabilities(uint64_t bits, uint32_t sme_version)
{
	if (sme_version < PIANO_ARM_FEAT_SME) {
		bits &= ~PIANO_KHASFEAT_SME;
	}
	if (sme_version < PIANO_ARM_FEAT_SME2) {
		bits &= ~PIANO_KHASFEAT_SME2;
	}
	if (sme_version < PIANO_ARM_FEAT_SME2P1) {
		bits &= ~PIANO_KHASFEAT_SME2P1;
	}
	return bits;
}

/* The hw.optional.arm.FEAT_SME* flags follow the bits: a cleared bit leaves its flag at 0. */
static inline void
piano_sme_flags(uint64_t bits, int *sme, int *sme2, int *sme2p1)
{
	if (!(bits & PIANO_KHASFEAT_SME)) {
		*sme = 0;
	}
	if (!(bits & PIANO_KHASFEAT_SME2)) {
		*sme2 = 0;
	}
	if (!(bits & PIANO_KHASFEAT_SME2P1)) {
		*sme2p1 = 0;
	}
}

#endif /* PIANO_PERFLEVEL_POLICY_H */
