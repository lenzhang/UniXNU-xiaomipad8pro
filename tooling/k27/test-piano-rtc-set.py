#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""k27 0208: a time that is set outlives the boot. The kernel's own RTC block (0060's lines of machine_routines.c, with 0187
and 0208 applied) and its PESetUTCTimeOfDay run on a model of the SPMI arbiter; before 0208 the same steps lose the time."""
import glob
import os
import re
import subprocess
import tempfile

TOP = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
MR, RTC = 'osfmk/arm64/machine_routines.c', 'osfmk/arm64/piano_rtc.h'

HOST = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef unsigned long clock_sec_t; typedef unsigned clock_usec_t; typedef int boolean_t; typedef const void *DTEntry;
#define SPMI_CORE 0x0C400000ULL
#define SPMI_CNFG 0x0C42D000ULL
#define SPMI_OBSV 0x0C440000ULL
#define SPMI_CHNL 0x0C500000ULL
#define kSuccess 1
#define NSEC_PER_USEC 1000u
#define STARTUP(a, b, f) extern int startup_##f
#define assert(x) ((void)0)
#define USEC_PER_SEC 1000000u
#define __builtin_arm_dsb(x) ((void)0)
#define XNU_VM_GUEST 1

/* ---- the arbiter: APID 3 the RTC, 5 the SDAM; a command runs when its status is polled */
enum { RTC = 3, SDAM = 5 };
static uint32_t core[0x3000 / 4], cnfg[0x400], obsv[1024 * 8], chnl[0x400], chnl_apid;
static uint8_t sdam[256];
static uint32_t count_now = 1000000, floor_s, fixed_offset;
static bool has_fixed, held, busy, write_lost;
static unsigned failures, commands;
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); failures++; } } while (0)
static uintptr_t ml_io_map(uint64_t pa, uint64_t size)
{
	(void)size;
	if (pa == SPMI_CORE) return (uintptr_t)core;
	if (pa == SPMI_CNFG) return (uintptr_t)cnfg;
	if (pa == SPMI_OBSV) return (uintptr_t)obsv;
	chnl_apid = (uint32_t)((pa - SPMI_CHNL) / 0x1000);
	return (uintptr_t)chnl;
}
static uint8_t reg(uint32_t apid, uint32_t r)
{
	if (apid == SDAM) return sdam[r];
	return r == 0x46 ? 0x80 : r >= 0x48 && r < 0x4c ? (uint8_t)(count_now >> (8 * (r - 0x48))) : 0;
}
static bool piano_spmi_wait(volatile uint32_t *status)
{
	volatile uint32_t *ch = status - 2;
	const uint32_t cmd = ch[0], r = (cmd >> 4) & 0xff, n = (cmd & 7) + 1;
	commands++;
#ifdef NEW
	CHECK(held);            /* the bus word the drivers share */
#endif
	if (ch == chnl) {
		CHECK(chnl_apid == SDAM && (cmd >> 27) == 0 && r == 0x72 && n == 4);
		for (uint32_t i = 0; i < n && !write_lost; i++) sdam[r + i] = (uint8_t)(ch[4] >> (8 * i));
		return true;
	}
	const uint32_t apid = (uint32_t)(ch - obsv) / 8;
	CHECK((cmd >> 27) == 1);
	uint32_t w[2] = {0, 0};
	for (uint32_t i = 0; i < n; i++) w[i / 4] |= (uint32_t)reg(apid, r + i) << (8 * (i & 3));
	ch[6] = w[0]; ch[7] = w[1];
	return true;
}
__attribute__((unused)) static bool halt_bus_take(boolean_t *irq) { CHECK(!held); if (busy) return false; *irq = 1; held = true; return true; }
__attribute__((unused)) static void halt_bus_give(boolean_t irq) { CHECK(held && irq == 1); held = false; }
static int PE_parse_boot_argn(const char *name, void *value, int size)
{
	(void)size;
	if (!strcmp(name, "piano-rtc")) { *(uint32_t *)value = 1; return 1; }
	if (has_fixed && !strcmp(name, "piano-rtc-offset")) { *(uint32_t *)value = fixed_offset; return 1; }
	return 0;
}
static int SecureDTLookupEntry(void *a, const char *path, DTEntry *e) { (void)a; (void)path; *e = NULL; return kSuccess; }
static int SecureDTGetProperty(DTEntry e, const char *name, void const **v, unsigned *size)
{
	(void)e; (void)name;
	*v = &floor_s; *size = 4;
	return kSuccess;
}
#include "block.inc"
static int (*clock_read)(uint64_t *);
void armdt_platform_clock_register(int (*read)(uint64_t *), void (*set)(uint64_t)) { (void)set; clock_read = read; }
struct platform { void (*setUTCTimeOfDay)(clock_sec_t, unsigned); };
static void nothing(clock_sec_t s, unsigned n) { (void)s; (void)n; }
static struct platform the_platform = { nothing }, *gIOPlatform = &the_platform;
#include "pe.inc"

/* A boot: the block's own words start over; the counter and the SDAM do not. */
static uint32_t boot(void)
{
	piano_rtc_state = 0; piano_rtc_obsv = NULL; piano_rtc_apid = -1; piano_rtc_offset = 0;
	piano_rtc_offset_ok = piano_rtc_logged = piano_rtc_floor_logged = false;
#ifdef NEW
	piano_rtc_sdam_apid = -1; piano_rtc_sdam_chnl = NULL;
#endif
	uint64_t s = 0;
	piano_rtc_clock_init();
	return clock_read(&s) == 0 ? (uint32_t)s : 0;
}
static uint32_t now(void) { uint64_t s = 0; return clock_read(&s) == 0 ? (uint32_t)s : 0; }

int main(void)
{
	enum { BUILT = 1790000000, T = 1798347600 };        /* the image's date; 2026-12-27 05:00 UTC */
	core[0] = 7u << 28; core[1] = 8;
	core[(0x2000 >> 2) + RTC] = 0x061u << 8; core[(0x2000 >> 2) + SDAM] = 0x071u << 8;
	cnfg[RTC] = 2;                                      /* the RTC is another environment's: read, never written */
	floor_s = BUILT;

	CHECK(boot() == BUILT);                             /* nobody wrote the cell */
	PESetUTCTimeOfDay(T, 0);
	count_now += 60;
	CHECK(now() == T + 60);                             /* who asks the platform again gets the time set */
	count_now += 3600;
	if (boot() != T + 3660) { printf("FAIL the time set is lost at the next boot\n"); failures++; }
	const unsigned before = commands;
	PESetUTCTimeOfDay(T + 3660, 0);                     /* the same offset: read, not written again */
	CHECK(commands - before <= 2);

	uint8_t kept[sizeof(sdam)];
	memcpy(kept, sdam, sizeof(kept));
	PESetUTCTimeOfDay(0, 0);                            /* 1970 and 2100 are not kept */
	PESetUTCTimeOfDay(4102444800ul, 0);
	busy = true; PESetUTCTimeOfDay(T + 9000, 0); busy = false;   /* the bus never came free: no command, no change */
	CHECK(!memcmp(kept, sdam, sizeof(kept)) && now() == T + 3660);
	write_lost = true; PESetUTCTimeOfDay(T + 9000, 0); write_lost = false;
	CHECK(now() == T + 3660);                           /* a write that did not take is not believed */
	for (unsigned i = 0; i < sizeof(sdam); i++) if (i < 0x72 || i > 0x75) CHECK(sdam[i] == 0);

	cnfg[SDAM] = 1; boot(); PESetUTCTimeOfDay(T + 9000, 0);      /* not ours to write */
	CHECK(!memcmp(kept, sdam, sizeof(kept)));
	cnfg[SDAM] = 0; has_fixed = true; fixed_offset = T - count_now; boot(); PESetUTCTimeOfDay(T + 9000, 0);
	CHECK(!memcmp(kept, sdam, sizeof(kept)));
	printf("test-piano-rtc-set: %s\n", failures ? "failed" : "a time set is there at the next boot; the cell is written once, whole and read back");
	return failures != 0;
}
'''


def set_time(patch):
    """PESetUTCTimeOfDay's body after the patch and before it: the hunk that git marks with it reaches its closing brace."""
    hunk = re.search(r'^@@[^\n]*PESetUTCTimeOfDay[^\n]*\n(.*?^ }\n)', patch, re.M | re.S)[1].splitlines()
    return ['void PESetUTCTimeOfDay(clock_sec_t secs, clock_usec_t usecs)\n{\n' + '\n'.join(x[1:] for x in hunk if x[:1] in keep) + '\n'
            for keep in ('+ ', '- ')]


def main():
    def text(number):
        return open(glob.glob(os.path.join(TOP, 'patches/k27/%s-*.patch' % number))[0]).read()
    base, fix = text('0060'), text('0208')
    with tempfile.TemporaryDirectory(prefix='piano-rtc-set.') as t:
        for path in (MR, RTC):
            os.makedirs(os.path.dirname(os.path.join(t, path)), exist_ok=True)
        part = base.split('+++ b/%s\n' % MR, 1)[1].split('\ndiff --git ', 1)[0]
        added = '\n'.join(x[1:] for x in part.splitlines() if x[:1] == '+')
        block = added[added.index('#include "piano_rtc.h"'):]
        head = added[:added.index('#include "piano_rtc.h"')]
        with open(os.path.join(t, MR), 'w') as f:
            f.write(head + block + '\n#endif /* defined(XNU_VM_GUEST) */\n\n/*\n')
        header = base.split('+++ b/%s\n' % RTC, 1)[1].split('\n-- \n', 1)[0]
        with open(os.path.join(t, 'piano_rtc.h'), 'w') as f:
            f.write('\n'.join(x[1:] for x in header.splitlines() if x[:1] == '+') + '\n')
        with open(os.path.join(t, 'host.c'), 'w') as f:
            f.write(HOST)
        caller = dict(zip(('new', 'old'), set_time(fix)))
        for name in ('old', 'new'):
            if name == 'new':
                for change in (text('0187'), fix):       # 0187: the read takes the drivers' bus word
                    only = 'diff --git a/%s ' % MR + re.split(r'\n-- \n|\ndiff --git ', change.split('diff --git a/%s ' % MR, 1)[1])[0] + '\n'
                    subprocess.run(['patch', '-s', '-p1', '-d', t], input=only, text=True, check=True)
            body = open(os.path.join(t, MR)).read()
            with open(os.path.join(t, 'block.inc'), 'w') as f:
                f.write(body[body.index('#include "piano_rtc.h"'):body.rindex('#endif')])
            with open(os.path.join(t, 'pe.inc'), 'w') as f:
                f.write(caller[name])
            exe = os.path.join(t, name)
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-fsanitize=address,undefined',
                            '-fno-sanitize-recover=all', *(['-DNEW'] if name == 'new' else []), os.path.join(t, 'host.c'), '-o', exe],
                           check=True)
            r = subprocess.run([exe], capture_output=True, text=True)
            if name == 'old':
                if r.returncode == 0 or 'the time set is lost at the next boot' not in r.stdout:
                    raise SystemExit('FAIL before 0208 the time was to be lost:\n' + r.stdout + r.stderr)
                print('before 0208: the time set is lost at the next boot')
            else:
                print(r.stdout.splitlines()[-1] if r.returncode == 0 else r.stdout + r.stderr)
                raise SystemExit(r.returncode)


if __name__ == '__main__':
    main()
