#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of k27 0143 (the kept inherited-DMA pairs and /chosen/piano-inherited-dma on the console).

The function ml_outside_kept_report is taken verbatim out of the patch's added lines, compiled with the host C compiler
against stub device-tree calls (SecureDTLookupEntry / SecureDTGetProperty over a fixture /chosen) and run over the
outcomes a boot can have: the Final count with the three DMA pages (USB event buffer, UTRL, UTMRL), unknown
(0xffffffff), the placeholder untouched, no property (an old ADT), a malformed property, no /chosen. Each output is
compared byte for byte with the pinned lines, so the boot checklist's line is the kernel's line. The patch must call
it first in ml_adopt_outside_memory, before the per-run lines.

With --kernel <path> (a built kernel, e.g. mach.development.bcm2837.unstripped.noctf) it also checks that both format
strings are in that binary.
"""
import argparse
import pathlib
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
PATCH = next((ROOT / 'patches/k27').glob('0143-*.patch'))

LINE_KEPT = 'outside kept [0x%llx,0x%llx): inherited DMA\\n'
LINE_SUM = 'piano-inherited-dma: %s %u (0x%08x); outside kept: %u pair(s), 0x%llx bytes\\n'

HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define kSuccess 0
#define kError (-1)
typedef int DTEntry;
static int have_chosen;
static const void *kept_value, *dma_value;
static unsigned int kept_len, dma_len;
static int have_kept, have_dma;
static int SecureDTLookupEntry(void *parent, const char *path, DTEntry *e)
{ (void)parent; if (strcmp(path, "/chosen") || !have_chosen) return kError; *e = 1; return kSuccess; }
static int SecureDTGetProperty(DTEntry e, const char *name, void const **v, unsigned int *n)
{
	(void)e;
	if (!strcmp(name, "darwinboot-memory-outside-kept") && have_kept) { *v = kept_value; *n = kept_len; return kSuccess; }
	if (!strcmp(name, "piano-inherited-dma") && have_dma) { *v = dma_value; *n = dma_len; return kSuccess; }
	return kError;
}
@FUNCTION@
static unsigned char buf[4096];
int main(void)
{
	/* stdin: chosen(1) have_kept kept_len have_dma dma_len, then kept_len + dma_len bytes */
	unsigned int c, hk, kl, hd, dl;
	if (fread(buf, 1, 20, stdin) != 20) return 2;
	memcpy(&c, buf, 4); memcpy(&hk, buf + 4, 4); memcpy(&kl, buf + 8, 4); memcpy(&hd, buf + 12, 4); memcpy(&dl, buf + 16, 4);
	if (kl + dl > sizeof(buf) - 20 || fread(buf + 20, 1, kl + dl, stdin) != kl + dl) return 2;
	have_chosen = c; have_kept = hk; kept_len = kl; have_dma = hd; dma_len = dl;
	kept_value = buf + 20; dma_value = buf + 20 + kl;
	ml_outside_kept_report();
	return 0;
}
'''


def patch_added():
    lines = PATCH.read_text().splitlines()
    return [l[1:] for l in lines if l.startswith('+') and not l.startswith('+++')]


def function_source():
    added = patch_added()
    start = added.index('ml_outside_kept_report(void)') - 1
    assert added[start] == 'static void', added[start]
    end = added.index('}', start)
    return '\n'.join(added[start:end + 1])


def run(binary, chosen=True, kept=None, dma=None):
    kb = b''.join(struct.pack('<QQ', b, s) for b, s in (kept or [])) if kept is not None else b''
    db = dma if dma is not None else b''
    head = struct.pack('<5I', 1 if chosen else 0, kept is not None, len(kb), dma is not None, len(db))
    r = subprocess.run([binary], input=head + kb + db, capture_output=True, check=True)
    return r.stdout.decode()


def slots(pairs):
    return list(pairs) + [(0, 0)] * (16 - len(pairs))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--kernel', help='a built kernel: both format strings must be in it')
    a = ap.parse_args()
    fails = 0

    def check(name, got, want):
        nonlocal fails
        if got == want:
            print('PASS: %s' % name)
        else:
            fails += 1
            print('FAIL: %s\n  got  %r\n  want %r' % (name, got, want))

    text = PATCH.read_text()
    added = patch_added()
    check('format of the kept line pinned', ('\t\tprintf("%s",' % LINE_KEPT) in '\n'.join(added), True)
    check('format of the summary line pinned', ('\tprintf("%s",' % LINE_SUM) in '\n'.join(added), True)
    # The call is the first statement of ml_adopt_outside_memory's body, before the per-run loop.
    check('called first in ml_adopt_outside_memory',
          ' \tuint32_t adopted = 0, refused = 0;\n \n+\tml_outside_kept_report();\n \tfor (unsigned int i = 0; arm_vm_outside_range(i, &base, &end); i++) {' in text, True)
    check('one file, only additions', text.count('diff --git') == 1 and not any(
        l.startswith('-') and not l.startswith('---') and l != '-- ' for l in text.split('\ndiff --git', 1)[1].splitlines()), True)

    with tempfile.TemporaryDirectory() as d:
        src = pathlib.Path(d) / 'h.c'
        src.write_text(HARNESS.replace('@FUNCTION@', function_source()))
        exe = pathlib.Path(d) / 'h'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wformat=2', '-Wno-format-nonliteral',
                        '-o', str(exe), str(src)], check=True)
        u32 = lambda v: struct.pack('<I', v)
        three = slots([(0xbda00000, 0x1000), (0xc1234000, 0x1000), (0xc1235000, 0x1000)])
        check('count 3: three kept pages (event buffer, UTRL, UTMRL)', run(exe, kept=three, dma=u32(3)),
              'outside kept [0xbda00000,0xbda01000): inherited DMA\n'
              'outside kept [0xc1234000,0xc1235000): inherited DMA\n'
              'outside kept [0xc1235000,0xc1236000): inherited DMA\n'
              'piano-inherited-dma: count 3 (0x00000003); outside kept: 3 pair(s), 0x3000 bytes\n')
        check('unknown: the Final read stayed unknown (heap out as a whole)', run(exe, kept=slots([]), dma=u32(0xffffffff)),
              'piano-inherited-dma: unknown 4294967295 (0xffffffff); outside kept: 0 pair(s), 0x0 bytes\n')
        check('placeholder untouched (0)', run(exe, kept=slots([]), dma=u32(0)),
              'piano-inherited-dma: count 0 (0x00000000); outside kept: 0 pair(s), 0x0 bytes\n')
        check('old ADT: no property', run(exe),
              'piano-inherited-dma: absent 4294967295 (0xffffffff); outside kept: 0 pair(s), 0x0 bytes\n')
        check('malformed property (8 bytes)', run(exe, kept=slots([(0xa0000000, 0x2000)]), dma=bytes(8)),
              'outside kept [0xa0000000,0xa0002000): inherited DMA\n'
              'piano-inherited-dma: malformed 4294967295 (0xffffffff); outside kept: 1 pair(s), 0x2000 bytes\n')
        check('no /chosen', run(exe, chosen=False), 'piano-inherited-dma: no /chosen\n')
        check('wrapping pair skipped', run(exe, kept=slots([(0xfffffffffffff000, 0x2000)]), dma=u32(1)),
              'piano-inherited-dma: count 1 (0x00000001); outside kept: 0 pair(s), 0x0 bytes\n')
        check('one pair without the zero slots', run(exe, kept=[(0x81000000, 0x1000)], dma=u32(1)).splitlines()[0],
              'outside kept [0x81000000,0x81001000): inherited DMA')

    if a.kernel:
        blob = pathlib.Path(a.kernel).read_bytes()
        for fmt in (LINE_KEPT, LINE_SUM):
            check('kernel has %r' % fmt[:40], fmt.replace('\\n', '\n').encode() in blob, True)
    print('RESULT %s (%d failures)' % ('PASS' if not fails else 'FAIL', fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
