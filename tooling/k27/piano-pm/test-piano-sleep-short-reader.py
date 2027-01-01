#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""k27 0228: machdep.piano_sleep is longer than PianoPolicy's buffer, and PianoPolicy still learns that system sleep exists.

Compiles the sysctl's handler as the patch leaves it (and, which must fail, as it was) with PianoPolicy's own decision (Policy.h
resolveSleep) and its buffer's size, and reads a line of 1000 characters as the kernel, as sysctl(8) and with no room at all."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parents[3]
PATCH = next((REPO / 'patches/k27').glob('0228-*.patch'))
POLICY = REPO / 'package/PianoPolicy'
ROOM = int(re.search(r'char sleep\[(\d+)\] = \{\};', (POLICY / 'PianoPolicy.cpp').read_text())[1]) - 1
MODEL = r'''
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Policy.h"
#define kalloc_data(len, flags) static_cast<char *>(calloc(1, len))
#define kfree_data(p, len) free(p)
#define SYSCTL_OUT(req, p, l) out(req, p, l)
#undef USER_ADDR_NULL
#define USER_ADDR_NULL 0
struct sysctl_req { uintptr_t oldptr; size_t oldlen, oldidx; };
static int out(sysctl_req *req, const void *p, size_t l)   // bsd/kern/kern_newsysctl.c, sysctl_old_kernel
{
	size_t i = 0;
	if (req->oldptr) {
		i = l;
		if (i > req->oldlen - req->oldidx) { i = req->oldlen - req->oldidx; }
		if (i > 0) { memcpy(reinterpret_cast<char *>(req->oldptr) + req->oldidx, p, i); }
	}
	req->oldidx += l;
	return req->oldptr && i != l ? ENOMEM : 0;
}
static size_t piano_sleep_format(char *buf, size_t len)
{
	size_t n = size_t(snprintf(buf, len, "on; state 3, poll 100 ms, wake mask 0x17, max 0 s; "));
	memset(buf + n, 'x', 1000 - n);
	buf[1000] = 0;
	return 1000;
}
static int handler(struct sysctl_req *req)
{
'''
END = r'''
int main()
{
	static char text[4096];
	unsigned bad = 0;
	sysctl_req policy = {reinterpret_cast<uintptr_t>(text), ROOM, 0};
	bool on = false;
	uint32_t mask = 0;
	const int err = handler(&policy);
	const auto from = pianopolicy::resolveSleep(err, text, 0, 0, &on, &mask);
	if (from != pianopolicy::SleepSource::kernel || !on || mask != 0x17 || strlen(text) >= ROOM) { bad++; }
	printf("PianoPolicy: error %d, sleep %s, wake mask %#x", err, on ? "on" : "off", mask);
	sysctl_req size = {0, 0, 0};
	if (handler(&size) != 0 || size.oldidx != 1001) { bad++; }
	memset(text, 1, sizeof text);
	sysctl_req whole = {reinterpret_cast<uintptr_t>(text), sizeof text, 0};
	if (handler(&whole) != 0 || whole.oldidx != 1001 || strlen(text) != 1000) { bad++; }
	sysctl_req none = {reinterpret_cast<uintptr_t>(text), 0, 0};
	if (handler(&none) != ENOMEM) { bad++; }
	printf(", %u wrong\n", bad);
	return bad != 0;
}
'''


def read(side):
    text = PATCH.read_text()
    hunk = re.search(r'^@@ .*?$\n(.*?)^diff ', text[text.index('+++ b/bsd/dev/arm64/sysctl.c'):], re.M | re.S)[1]
    body = '\n'.join(line[1:] for line in hunk.splitlines() if line[:1] in (' ', side))
    body = body[body.index('#pragma unused(arg1, arg2, oidp)\n') + 33:]
    body = body[:re.search(r'^}$', body, re.M).end()]
    with tempfile.TemporaryDirectory(prefix='short-reader-') as tmp:
        source, exe = Path(tmp) / 'read.cpp', Path(tmp) / 'read'
        source.write_text(MODEL + body + END)
        subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-DROOM=%d' % ROOM, '-I', POLICY, source, '-o', exe],
                       check=True)
        r = subprocess.run([exe], capture_output=True, text=True)
    return r.returncode, r.stdout.strip()


was, now = read('-'), read('+')
if was[0] == 0 or now[0] != 0:
    sys.exit('FAIL 0228: before it "%s", with it "%s"' % (was[1], now[1]))
print('0228: before it %s; with it %s' % (was[1], now[1]))
