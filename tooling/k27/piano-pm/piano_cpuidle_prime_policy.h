/*
 * piano (k27 0182): which idle level a CPU may use, as plain inline C so that it is host-tested (UniXNU-piano tooling/k27/piano-pm:
 * this file byte for byte, and test_piano_cpuidle_prime_policy.c). No kernel headers.
 *
 * The installed line keeps CPU0-5 in WFI. Identify CPU6-7 by the existing
 * Piano affinity rule. They may use retention once bring-up has completed.
 */
#ifndef PIANO_CPUIDLE_PRIME_POLICY_H
#define PIANO_CPUIDLE_PRIME_POLICY_H

#include <stdbool.h>

/* The deepest level of the prime cores: the boot argument's (after its own refusals), at least ret. No prime cores (another
 * topology): the argument's alone, so that 0 stays off. */
static inline int
piano_idle_prime_level(int argument, unsigned primes)
{
	return primes != 0 && argument < 1 ? 1 : argument;
}

/* The level in force for one CPU: CUR is the one of the whole system (0 until the bring-up gate, then the deepest of any CPU, or
 * what machdep.piano_cpuidle_level set), which a CPU that is not a prime core takes only up to the boot argument's level. */
static inline int
piano_idle_cpu_level(int cur, int argument, bool prime)
{
	return prime || cur < argument ? cur : argument;
}

/* k27 0183: ask PSCI for OS-initiated mode. Any CPU_SUSPEND state is reason enough, not only the domain states of level 2: Linux and
 * Android run ret in that mode on this Gunyah, and every wake ret lost here was lost in the other one. PC_ARGUMENT:
 * piano-cpuidle-pc=1 keeps the platform-coordinated mode. */
static inline bool
piano_idle_osi_wanted(int deepest, bool pc_argument)
{
	return deepest >= 1 && !pc_argument;
}

#endif /* PIANO_CPUIDLE_PRIME_POLICY_H */
