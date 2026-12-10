#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of k27 0063's decisions (tooling/k27/piano-guard/piano_guard_policy.h: the watchdog's holders, the boot guard's health
# decision and tick schedule, piano-boot-guard-test, the milestone's name, machdep.piano_boot_guard) and of k27 0145's retry policy
# (piano-boot-guard-retry, the SDAM count cell, the reset line, the sysctl segment; the cases live here, generated into the scratch
# dir, so the tree carries them with this script), with and without the sanitizers, and the check that patches/k27/0063 plus
# patches/k27/0145 give that header byte for byte as osfmk/arm64/piano_guard_policy.h.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-guard.XXXXXX")
trap 'rm -rf -- "$T"' EXIT
S=$D/tooling/k27/piano-guard
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O2 -I "$S" "$S/test_piano_guard_policy.c" -o "$T/test_piano_guard_policy"
"$T/test_piano_guard_policy"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$S" \
  "$S/test_piano_guard_policy.c" -o "$T/test_piano_guard_policy_san"
"$T/test_piano_guard_policy_san"
cat > "$T/test_piano_guard_retry.c" <<'EOF'
// k27 0145 host test: the boot guard's retry policy (tooling/k27/piano-guard/piano_guard_policy.h), written by
// tooling/k27/test-piano-guard.sh. The cases: the count cell's encoding and the foreign values, the bounded transitions
// (0 -> retry, 1 -> retry, 2 -> park at N = 2), the refusals (a RAM image, piano-reset-to, N = 0), the reset line formats
// and machdep.piano_boot_guard's retry segment.
#include <stdio.h>
#include <string.h>
#include "piano_guard_policy.h"

static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
	printf("\n"); } } while (0)

static void
test_count_encode(void)
{
	CHECK(piano_guard_retry_count(0x00) == 0, "0x00 is clean");
	CHECK(piano_guard_retry_count(0x50) == 0, "0x50 is ours, count 0");
	CHECK(piano_guard_retry_count(0x51) == 1 && piano_guard_retry_count(0x52) == 2 && piano_guard_retry_count(0x53) == 3,
	    "0x51..0x53 carry their counts");
	CHECK(piano_guard_retry_count(0x54) < 0 && piano_guard_retry_count(0x58) < 0 && piano_guard_retry_count(0x5c) < 0,
	    "the 0x4A guard's flag values are foreign in this cell");
	CHECK(piano_guard_retry_count(0x01) < 0 && piano_guard_retry_count(0x49) < 0 && piano_guard_retry_count(0xff) < 0,
	    "anything else is foreign");
	CHECK(piano_guard_retry_encode(0) == 0x00 && piano_guard_retry_encode(1) == 0x51 && piano_guard_retry_encode(2) == 0x52 &&
	    piano_guard_retry_encode(3) == 0x53, "the encoding");
	for (unsigned c = 0; c <= 3; c++) {
		CHECK(piano_guard_retry_count(piano_guard_retry_encode(c)) == (int)c, "the encode-decode round trip at %u", c);
	}
	CHECK(piano_guard_retry_budget(0) == 0 && piano_guard_retry_budget(1) == 1 && piano_guard_retry_budget(2) == 2 &&
	    piano_guard_retry_budget(7) == 2, "above 2 the budget is clamped to the pre-XNU guard's MAX_FAILS");
}

static void
test_next(void)
{
	CHECK(piano_guard_retry_next(0x00, true, false, 2) == PIANO_GUARD_RETRY_RETRY, "count 0 of N 2: retry (the default boot)");
	CHECK(piano_guard_retry_next(0x51, true, false, 2) == PIANO_GUARD_RETRY_RETRY, "count 1 of N 2: the second retry");
	CHECK(piano_guard_retry_next(0x52, true, false, 2) == PIANO_GUARD_RETRY_PARK, "count 2 of N 2: the budget is spent, park");
	CHECK(piano_guard_retry_next(0x53, true, false, 2) == PIANO_GUARD_RETRY_PARK, "beyond N: park");
	CHECK(piano_guard_retry_next(0x58, true, false, 2) == PIANO_GUARD_RETRY_FOREIGN, "a foreign cell: never written, park");
	CHECK(piano_guard_retry_next(0x00, false, false, 2) == PIANO_GUARD_RETRY_PARK, "a RAM image (data-persist != 2) never retries");
	CHECK(piano_guard_retry_next(0x00, true, true, 2) == PIANO_GUARD_RETRY_PARK, "piano-reset-to=bootloader keeps the reason: park");
	CHECK(piano_guard_retry_next(0x00, true, false, 0) == PIANO_GUARD_RETRY_PARK, "piano-boot-guard-retry=0: today's course");
	CHECK(piano_guard_retry_next(0x00, true, false, 1) == PIANO_GUARD_RETRY_RETRY &&
	    piano_guard_retry_next(0x51, true, false, 1) == PIANO_GUARD_RETRY_PARK, "N 1: one retry");
	CHECK(piano_guard_retry_next(0x52, true, false, 3) == PIANO_GUARD_RETRY_RETRY, "an N of 3 would retry a third time");
	CHECK(piano_guard_retry_next(0x53, true, false, 3) == PIANO_GUARD_RETRY_PARK, "the cell cannot count past 3: park");
}

static void
test_lines(void)
{
	char line[96];
	(void)piano_guard_retry_format(line, sizeof(line), 1, 2, true);
	CHECK(strcmp(line, "reset 1 of 2, reason normal, next boot: macOS") == 0, "the first retry line: %s", line);
	(void)piano_guard_retry_format(line, sizeof(line), 2, 2, true);
	CHECK(strcmp(line, "reset 2 of 2, reason normal, next boot: macOS") == 0, "the second: %s", line);
	(void)piano_guard_retry_format(line, sizeof(line), 3, 2, false);
	CHECK(strcmp(line, "reset 3 of 2, reason bootloader, next boot: fastboot") == 0, "the park line: %s", line);
	(void)piano_guard_retry_format(line, sizeof(line), 4294967295u, 4294967295u, false);
	CHECK(strlen(line) < 200 - sizeof("piano-boot-guard: "), "the longest line fits the 200-character rule: %zu", strlen(line));
}

static void
test_view(void)
{
	char buf[512];
	struct piano_guard_view v;
	memset(&v, 0, sizeof(v));
	v.state = PIANO_GUARD_ARMED;
	v.secs = 180;
	v.exec = "launchd";
	v.reason = 2;
	v.wdt_on = true;
	v.holders = PIANO_WDT_GUARD;
	v.pinging = true;
	v.now_ms = 95400;
	v.milestone_ms = 31200;
	v.pings = 10;
	v.max_gap_ms = 10012;
	v.cpu_check = true;
	v.stuck_cpu = -1;
	v.retry_installed = true;
	v.retry_n = 2;
	v.retry_prev = 1;
	(void)piano_guard_format(buf, sizeof(buf), &v);
	CHECK(strstr(buf, "; retry 2/1, resets 1\n") != NULL, "the sysctl names the retry state: %s", buf);
	v.retry_installed = false;
	(void)piano_guard_format(buf, sizeof(buf), &v);
	CHECK(strstr(buf, "retry") == NULL, "a RAM image names no retry: %s", buf);
	v.retry_installed = true;
	v.retry_n = 0;
	(void)piano_guard_format(buf, sizeof(buf), &v);
	CHECK(strstr(buf, "retry") == NULL, "the budget of 0 names no retry: %s", buf);
}

int
main(void)
{
	test_count_encode();
	test_next();
	test_lines();
	test_view();
	if (failures) {
		printf("test_piano_guard_retry: %d failure(s)\n", failures);
		return 1;
	}
	printf("test_piano_guard_retry: all passed\n");
	return 0;
}
EOF
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O2 -I "$S" "$T/test_piano_guard_retry.c" -o "$T/test_piano_guard_retry"
"$T/test_piano_guard_retry"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$S" \
  "$T/test_piano_guard_retry.c" -o "$T/test_piano_guard_retry_san"
"$T/test_piano_guard_retry_san"
python3 "$D/tooling/k27/check-policy-header.py" osfmk/arm64/piano_guard_policy.h "$S/piano_guard_policy.h" \
  "$D"/patches/k27/0063-*.patch "$D"/patches/k27/0145-*.patch
