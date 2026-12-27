// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of k27 0182 and 0183's piano_cpuidle_prime_policy.h, together with 0140's gate and 0150's burst rule as
// piano_cpuidle_init and piano_cpuidle_enter chain them: the prime cores idle in ret (level 1) whatever piano-cpuidle asks for, the
// other CPUs never go past that argument, nobody leaves WFI before the bring-up gate or with a CPU not up, machdep.piano_cpuidle_level=0 is WFI on every
// CPU. tooling/k27/test-piano-pm.sh builds and runs it and checks that the patches carry this header byte for byte.
#include <stdio.h>
#include "piano_cpuidle_gate_policy.h"
#include "piano_cpuidle_wake_policy.h"
#include "piano_cpuidle_prime_policy.h"

static int failures, checks;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

int
main(void)
{
	/* the installed line: piano-cpuidle=0, two prime cores */
	CHECK(piano_idle_prime_level(0, 2) == 1, "piano-cpuidle=0 must give the prime cores ret");
	CHECK(piano_idle_prime_level(0, 1) == 1, "one prime core is enough");
	/* no prime cores: 0 stays off, as before 0182 */
	CHECK(piano_idle_prime_level(0, 0) == 0, "without prime cores level 0 stays off");
	for (int arg = 1; arg <= 3; arg++) {
		CHECK(piano_idle_prime_level(arg, 2) == arg && piano_idle_prime_level(arg, 0) == arg, "argument %d must stay", arg);
	}
	for (int arg = 0; arg <= 3; arg++) {
		const int max = piano_idle_prime_level(arg, 2);
		const int boot = piano_idle_gate_initial_level(max);
		for (int prime = 0; prime <= 1; prime++) {
			CHECK(piano_idle_cpu_level(boot, arg, prime) == 0, "arg %d prime %d: WFI until the gate", arg, prime);
			const int up = piano_idle_gate_level(boot, max, PIANO_GATE_RAISE_UP, false);
			CHECK(piano_idle_cpu_level(up, arg, prime) == (prime ? max : arg), "arg %d prime %d: level %d after the gate", arg, prime,
			    piano_idle_cpu_level(up, arg, prime));
			/* a CPU that is not up at the 30 s limit: WFI everywhere until consecutive healthy checks */
			struct piano_idle_gate g;
			piano_idle_gate_arm(&g, 0);
			const int limit = piano_idle_gate_level(boot, max, piano_idle_gate_check(&g, PIANO_IDLE_GATE_LIMIT_MS, false), false);
			CHECK(piano_idle_cpu_level(limit, arg, prime) == 0, "arg %d prime %d: level %d with a CPU not up", arg, prime,
			    piano_idle_cpu_level(limit, arg, prime));
			for (int cur = 0; cur <= max; cur++) {       /* machdep.piano_cpuidle_level */
				const int l = piano_idle_cpu_level(cur, arg, prime);
				CHECK(l <= cur && (prime ? l == cur : l == (cur < arg ? cur : arg)), "arg %d prime %d sysctl %d: level %d", arg,
				    prime, cur, l);
				/* the burst rule still ends in WFI, for both kinds */
				CHECK(piano_iw_max_level(l, PIANO_IDLEWAKE_DEFAULT, true) == 0, "bursty must be WFI");
				CHECK(piano_iw_max_level(l, PIANO_IDLEWAKE_DEFAULT, false) == l, "not bursty keeps the level");
			}
		}
	}
	/* 0183 */
	for (int deepest = 0; deepest <= 3; deepest++) {
		CHECK(piano_idle_osi_wanted(deepest, false) == (deepest >= 1), "deepest %d: OS-initiated", deepest);
		CHECK(!piano_idle_osi_wanted(deepest, true), "piano-cpuidle-pc=1 keeps the platform-coordinated mode");
	}
	printf("test_piano_cpuidle_prime_policy: %d checks, %d failures\n", checks, failures);
	return failures != 0;
}
