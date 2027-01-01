#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""k27 0227: processor_boot() powers a secondary CPU on only when the one before it runs.

Compiles the function's end as the patch leaves it (and, which must fail, as Apple has it) against a firmware that loses the wake
of a CPU powered on while another still comes up, and boots eight CPUs."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

PATCH = next((Path(__file__).resolve().parents[3] / 'patches/k27').glob('0227-*.patch'))
MODEL = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
typedef struct processor { int cpu_id; bool processor_booted; int last_startup_reason; } *processor_t;
enum { REASON_SYSTEM, PROCESSOR_FIRST_BOOT };
static struct processor cpus[8];
static processor_t const master_processor = &cpus[0];
static int processor_updown_lock, cluster_powerdown_lock, held = 2;
static unsigned coming_up, lost;
static void lck_mtx_unlock(int *l) { (void)l; held--; }
static void processor_dostartup(processor_t p, bool first) { (void)first; if (coming_up) lost |= 1u << p->cpu_id; coming_up |= 1u << p->cpu_id; }
static void processor_wait_for_start(processor_t p, int kind)
{
	(void)kind;
	if (held != 0 || !p->processor_booted) { puts("waits with a lock held, or before it is booted"); exit(1); }
	coming_up &= ~(1u << p->cpu_id);
}
static void processor_boot(processor_t processor)
{
	held = 2;
	if (processor == master_processor) {
	} else {
'''
END = r'''
int main(void)
{
	(void)processor_wait_for_start;
	for (int i = 0; i < 8; i++) { cpus[i].cpu_id = i; }
	for (int i = 0; i < 8; i++) { processor_boot(&cpus[i]); }
	for (int i = 1; i < 8; i++) { processor_wait_for_start(&cpus[i], PROCESSOR_FIRST_BOOT); }   /* Apple's own wait for all */
	printf("lost %#x, still coming up %#x\n", lost, coming_up);
	return lost != 0 || coming_up != 0;
}
'''


def boot(side):
    text = PATCH.read_text()
    hunk = re.search(r'^@@ .*?$\n(.*)', text[text.index('+++ b/osfmk/kern/processor.c'):], re.M | re.S)[1]
    body = '\n'.join(line[1:] for line in hunk.splitlines() if line[:1] in (' ', side))
    body = body[body.index('\t\tprocessor->last_startup_reason'):]
    body = body[:re.search(r'^}$', body, re.M).end()]
    with tempfile.TemporaryDirectory(prefix='one-at-a-time-') as tmp:
        source, exe = Path(tmp) / 'boot.c', Path(tmp) / 'boot'
        source.write_text(MODEL + body + END)
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', source, '-o', exe], check=True)
        r = subprocess.run([exe], capture_output=True, text=True)
    return r.returncode, r.stdout.strip()


was, now = boot('-'), boot('+')
if was[0] == 0 or now[0] != 0:
    sys.exit('FAIL 0227: before it "%s", with it "%s"' % (was[1], now[1]))
print('0227: in parallel %s; one at a time %s' % (was[1], now[1]))
