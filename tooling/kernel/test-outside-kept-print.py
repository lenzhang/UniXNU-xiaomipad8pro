#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of k27 0143 (the kept inherited-DMA pairs and /chosen/piano-inherited-dma on the console) and k27 0144 (the
decoded /chosen/piano-inherited-dma-why record).

The function ml_outside_kept_report is taken verbatim out of the patch's added lines, compiled with the host C compiler
against stub device-tree calls (SecureDTLookupEntry / SecureDTGetProperty over a fixture /chosen) and run over the
outcomes a boot can have: the Final count with the three DMA pages (USB event buffer, UTRL, UTMRL), unknown
(0xffffffff), the placeholder untouched, no property (an old ADT), a malformed property, no /chosen. Each output is
compared byte for byte with the pinned lines, so the boot checklist's line is the kernel's line. The patch must call
it first in ml_adopt_outside_memory, before the per-run lines.

0144: ml_inherited_dma_why_report and its name tables are taken out of 0144's added lines the same way and run over the
three records the firmware's own test encodes (Test/inherited-dma-why.c in DarwinBoot 0006: the RAM boot whose USB halt
never shows, the disk boot, a sticky unknown; the words are read out of the patch, not copied) plus every decode branch
and every refusal (absent, malformed, not written, no /chosen). The kernel's names are checked against the firmware's
(InheritedDma.h ExtraRamWhyName / ExtraRamCtrlName / ExtraRamQvName, AdspState.h ADSP_WHY_*, MemoryPlan.h
MEMORY_PLAN_ADSP_*), number by number, and the magic against EXTRA_WHY_MAGIC.

The held list (0143 again, STATUS-20261210 E4): ml_outside_held_report is taken out of the patch's added lines and run
over /chosen/darwinboot-memory-held as DarwinBoot 0006 writes it (32 records of 17 bytes: base, size, the EFI type byte;
MemoryPlan.h MemoryPlanHeld / MemoryPlanEncodeHeld): the measured 24 GB unit's list - the complement of its step-3 RAM
console's 22 adopted runs (tooling/adt/fixtures/24g-pad2-measured.json) in the 2 GiB low bank, each run with a type of
its own - the one record that says the list did not fit, the zeroed placeholder, a malformed property, no property, and
no /chosen. The call sits right before ml_outside_kept_report(), after the declarations (no statement before them), so the kept pairs and 0144's line keep their place.

With --kernel <path> (a built kernel, e.g. mach.development.bcm2837.unstripped.noctf) it also checks that the format
strings of all three are in that binary.
"""
import re
import argparse
import pathlib
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
PATCH = next((ROOT / 'patches/k27').glob('0143-*.patch'))
PATCH44 = next((ROOT / 'patches/k27').glob('0144-*.patch'))
FIRMWARE = next((ROOT / 'firmware/patches/darwinboot').glob('0006-*.patch'))
sys.path.insert(0, str(ROOT / 'tooling/adt'))
import ram_profiles  # noqa: E402
from memory_plan import MemoryPlan  # noqa: E402

LINE_KEPT = 'outside kept [0x%llx,0x%llx): inherited DMA\\n'
LINE_SUM = 'piano-inherited-dma: %s %u (0x%08x); outside kept: %u pair(s), 0x%llx bytes\\n'
LINE_HELD = ('outside held [0x%llx,0x%llx): EFI type %u%s, %llu KiB\\n',
             'outside held [0x%llx,0x%llx): EFI type none, %llu KiB\\n',
             'outside held [0x%llx,0x%llx): EFI type mixed, %llu KiB\\n')
LINE_HELD_SUM = ('darwinboot-memory-held: written %u run(s), 0x%llx bytes\\n',
                 'darwinboot-memory-held: overflow %llu run(s), not listed\\n',
                 'darwinboot-memory-held: absent\\n',
                 'darwinboot-memory-held: malformed %u bytes\\n',
                 'darwinboot-memory-held: not written\\n',
                 'darwinboot-memory-held: no /chosen\\n')
HELD_RECORD, HELD_SLOTS = 17, 32
HELD_BYTES = HELD_RECORD * HELD_SLOTS
LOW_BANK = (0x80000000, 0x100000000)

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

# 0144: the format strings (C source form), pinned.
WHY_FORMATS = (
    'piano-inherited-dma-why: no /chosen\\n',
    'piano-inherited-dma-why: absent\\n',
    'piano-inherited-dma-why: malformed %u bytes\\n',
    'piano-inherited-dma-why: not written (0x%08x)\\n',
    'piano-inherited-dma-why: before %s %d %s %s; final %s %d %s %s a 0x%08x b 0x%08x\\n',
    'piano-inherited-dma-why: final dwc3 DCTL 0x%08x RUN_STOP %u CSFTRST %u, DSTS 0x%08x DEVCTRLHLT %u\\n',
    'piano-inherited-dma-why: final xhci USBCMD 0x%08x RS %u, USBSTS 0x%08x HCHalted %u\\n',
    'piano-inherited-dma-why: final ufs UTRLDBR 0x%08x UTMRLDBR 0x%08x\\n',
    'piano-inherited-dma-why: stop %s, ufs %s (%u pauses), usb %s (%u pauses)\\n',
    'piano-inherited-dma-why: pil gate 0x%x (mpss %s, adsp %s, dma %s, adopted %s), finalize %u; mpss route %s verdict %s; '
    'adsp before %s (why %s), hand-off %s (why %s)\\n',
    'piano-inherited-dma-why: words %08x %08x %08x %08x %08x %08x %08x %08x\\n',
)

HARNESS_WHY = r'''
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define kSuccess 0
#define kError (-1)
typedef int DTEntry;
static int have_chosen, have_why;
static const void *why_value;
static unsigned int why_len;
static int SecureDTLookupEntry(void *parent, const char *path, DTEntry *e)
{ (void)parent; if (strcmp(path, "/chosen") || !have_chosen) return kError; *e = 1; return kSuccess; }
static int SecureDTGetProperty(DTEntry e, const char *name, void const **v, unsigned int *n)
{
	(void)e;
	if (!strcmp(name, "piano-inherited-dma-why") && have_why) { *v = why_value; *n = why_len; return kSuccess; }
	return kError;
}
@FUNCTION@
static unsigned char buf[256];
int main(void)
{
	/* stdin: chosen have_why why_len, then why_len bytes */
	unsigned int c, hw, wl;
	if (fread(buf, 1, 12, stdin) != 12) return 2;
	memcpy(&c, buf, 4); memcpy(&hw, buf + 4, 4); memcpy(&wl, buf + 8, 4);
	if (wl > sizeof(buf) - 12 || fread(buf + 12, 1, wl, stdin) != wl) return 2;
	have_chosen = c; have_why = hw; why_len = wl; why_value = buf + 12;
	ml_inherited_dma_why_report();
	return 0;
}
'''


HARNESS_HELD = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define kSuccess 0
#define kError (-1)
typedef int DTEntry;
static int have_chosen, have_held;
static const void *held_value;
static unsigned int held_len;
static int SecureDTLookupEntry(void *parent, const char *path, DTEntry *e)
{ (void)parent; if (strcmp(path, "/chosen") || !have_chosen) return kError; *e = 1; return kSuccess; }
static int SecureDTGetProperty(DTEntry e, const char *name, void const **v, unsigned int *n)
{
	(void)e;
	if (!strcmp(name, "darwinboot-memory-held") && have_held) { *v = held_value; *n = held_len; return kSuccess; }
	return kError;
}
@FUNCTION@
static unsigned char buf[1024];
int main(void)
{
	/* stdin: chosen have_held held_len, then held_len bytes */
	unsigned int c, hh, hl;
	if (fread(buf, 1, 12, stdin) != 12) return 2;
	memcpy(&c, buf, 4); memcpy(&hh, buf + 4, 4); memcpy(&hl, buf + 8, 4);
	if (hl > sizeof(buf) - 12 || fread(buf + 12, 1, hl, stdin) != hl) return 2;
	have_chosen = c; have_held = hh; held_len = hl; held_value = buf + 12;
	ml_outside_held_report();
	return 0;
}
'''


def held_property(rows):
    """/chosen/darwinboot-memory-held as DarwinBoot encodes `rows` [(base, size, type)]: 32 records of 17 bytes, zero padded."""
    raw = bytearray(HELD_BYTES)
    for index, (base, size, kind) in enumerate(rows):
        struct.pack_into('<QQB', raw, HELD_RECORD * index, base, size, kind)
    return bytes(raw)


def unit_held():
    """The measured 24 GB unit's held list: the complement of its console's 22 adopted runs in the low bank (each with the
    type the test gives it: none by default, the node zone reserved, the 4 KiB runtime page, one mixed run)."""
    held, cursor = [], LOW_BANK[0]
    for base, size in sorted(ram_profiles.fixture('24g')['adopted']):
        if base > cursor:
            held.append([cursor, base - cursor])
        cursor = max(cursor, base + size)
    held.append([cursor, LOW_BANK[1] - cursor])
    for row in held:
        row.append({0x9b000000: 0, 0xa7601000: 0x87, 0xd4e00000: 0xfe}.get(row[0], 0xff))
    return held


def held_source():
    """0143's added lines of the held report: its three constants and the function."""
    added = patch_added()
    start = added.index('#define ML_HELD_RECORD      17u')
    end = added.index('}', added.index('ml_outside_held_report(void)'))
    return '\n'.join(added[start:end + 1])


def held_run(binary, chosen=True, data=None):
    head = struct.pack('<3I', 1 if chosen else 0, data is not None, len(data or b''))
    r = subprocess.run([binary], input=head + (data or b''), capture_output=True, check=True)
    return r.stdout.decode()


def why_source():
    """0144's added lines: the comment, the name tables, the macros and the function (everything but the call)."""
    lines = PATCH44.read_text().splitlines()
    added = [l[1:] for l in lines if l.startswith('+') and not l.startswith('+++')]
    assert added[-1] == '\tml_inherited_dma_why_report();', added[-1]
    return '\n'.join(added[:-1])


def firmware_file(name):
    """The added lines of one file of DarwinBoot 0006 (a new file there: its whole text)."""
    text = FIRMWARE.read_text()
    m = re.search(r'diff --git a/%s b/%s\n(.*?)(?=\ndiff --git |\Z)' % (re.escape(name), re.escape(name)), text, re.S)
    assert m, name
    return '\n'.join(l[1:] for l in m.group(1).splitlines() if l.startswith('+') and not l.startswith('+++'))


def firmware_names(header, function):
    """{number: name} of one of InheritedDma.h's name switches, the case labels resolved through its #defines."""
    defines = {k: int(v, 0) for k, v in re.findall(r'#define (\w+)\s+(0x[0-9a-fA-F]+|\d+)u?\b', header)}
    body = re.search(r'%s\(unsigned int \w+\) \{\n  switch \(\w+\) \{\n(.*?)\n  default:' % function, header, re.S)
    assert body, function
    return {defines[c]: n for c, n in re.findall(r'case (\w+): return "([^"]+)";', body.group(1))}


def kernel_table(source, name):
    m = re.search(r'static const char \*const %s\[\] = \{(.*?)\};' % name, source, re.S)
    assert m, name
    return re.findall(r'"([^"]+)"', m.group(1))


def why_run(binary, chosen=True, data=None):
    head = struct.pack('<3I', 1 if chosen else 0, data is not None, len(data or b''))
    r = subprocess.run([binary], input=head + (data or b''), capture_output=True, check=True)
    return r.stdout.decode()


def firmware_vectors():
    """The three records Test/inherited-dma-why.c encodes and pins (want, disk, sticky), read out of the 0006 patch."""
    test = firmware_file('Test/inherited-dma-why.c')
    out = {}
    for name in ('want', 'disk', 'sticky'):
        m = re.search(r'const unsigned int %s\[EXTRA_WHY_WORDS\] = \{([^}]*)\};' % name, test)
        assert m, name
        out[name] = [int(v.strip().rstrip('u'), 0) for v in m.group(1).split(',')]
        assert len(out[name]) == 8, name
    return out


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
          ' \tuint32_t adopted = 0, refused = 0;\n \n+\tml_outside_held_report();     /* the held list, then the kept pairs: both before the per-run lines */\n+\tml_outside_kept_report();\n \tfor (unsigned int i = 0; arm_vm_outside_range(i, &base, &end); i++) {' in text, True)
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

        # ---- the held list (0143): the low bank's pages the VM does not manage, from /chosen/darwinboot-memory-held.
        flat = '\n'.join(patch_added())
        for fmt in LINE_HELD + LINE_HELD_SUM:
            check('held format pinned: %s' % fmt[:58], ('"%s"' % fmt) in flat, True)
        check('held: the property is 32 records of 17 bytes, as MemoryPlan.h defines it',
              '#define ML_HELD_RECORD      17u' in flat and '#define ML_HELD_BYTES       (32u * ML_HELD_RECORD)' in flat
              and '#define MEMORY_PLAN_HELD_BYTES          (MEMORY_PLAN_MAX_HELD * 17u)' in '\n'.join(
                  l[1:] for l in FIRMWARE.read_text().splitlines(True) if l.startswith('+')), True)
        check('held: called right before the kept pairs (after the declarations), 0144\'s line keeps its place',
              ' ml_adopt_outside_memory(void)\n {\n \tpmap_paddr_t base, end;' in text
              and '\n+\tml_outside_held_report();' in text
              and text.index('+\tml_outside_held_report();') < text.index('+\tml_outside_kept_report();')
              and text.index('+\tml_outside_held_report();') > text.index('uint32_t adopted = 0, refused = 0;'), True)
        check('held: the report is called once, and only additions (checked above for the file)',
              flat.count('ml_outside_held_report();') == 1 and not any(
                  l.startswith('-') and not l.startswith('---') and l != '-- '
                  for l in text.split('\ndiff --git', 1)[1].splitlines()), True)
        src = pathlib.Path(d) / 'held.c'
        src.write_text(HARNESS_HELD.replace('@FUNCTION@', held_source()))
        exe2 = pathlib.Path(d) / 'held'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wformat=2', '-Wno-format-nonliteral',
                        '-o', str(exe2), str(src)], check=True)
        unit = unit_held()
        check('held: the measured unit\'s list is 22 runs of 0x2f6d3000 bytes (758.8 MiB)',
              (len(unit), sum(size for _, size, _ in unit)) == (22, 0x2f6d3000), True)
        wanted = []
        for base, size, kind in unit:
            if kind == 0xff:
                wanted.append('outside held [0x%x,0x%x): EFI type none, %d KiB' % (base, base + size, size >> 10))
            elif kind == 0xfe:
                wanted.append('outside held [0x%x,0x%x): EFI type mixed, %d KiB' % (base, base + size, size >> 10))
            else:
                wanted.append('outside held [0x%x,0x%x): EFI type %d%s, %d KiB' % (
                    base, base + size, kind & 0x7f, ' runtime' if kind & 0x80 else '', size >> 10))
        wanted.append('darwinboot-memory-held: written 22 run(s), 0x2f6d3000 bytes')
        check('held: the 24 GB unit\'s list, 22 runs each with its own type', held_run(exe2, data=held_property(unit)),
              '\n'.join(wanted) + '\n')
        check('held: the property this test builds is byte for byte what DarwinBoot encodes (MemoryPlanEncodeHeld)',
              MemoryPlan().encode_held([(base, size, kind) for base, size, kind in unit]) == held_property(unit), True)
        check('held: the list that did not fit is one record that says so',
              held_run(exe2, data=held_property([(0, 33, 0xff)])),
              'darwinboot-memory-held: overflow 33 run(s), not listed\n')
        check('held: the zeroed placeholder (an L1 boot, or a DarwinBoot before the list)', held_run(exe2, data=bytes(HELD_BYTES)),
              'darwinboot-memory-held: not written\n')
        check('held: absent (an ESP without the optional placeholder)', held_run(exe2), 'darwinboot-memory-held: absent\n')
        check('held: malformed (16 bytes)', held_run(exe2, data=bytes(16)), 'darwinboot-memory-held: malformed 16 bytes\n')
        check('held: malformed (one byte short of the property)', held_run(exe2, data=held_property(unit)[:-1]),
              'darwinboot-memory-held: malformed %d bytes\n' % (HELD_BYTES - 1))
        check('held: no /chosen', held_run(exe2, chosen=False), 'darwinboot-memory-held: no /chosen\n')
        odd = held_property([(0x80000000, 0x1000, 0x87), (0x81000000, 0, 0), (0xfffffffffffff000, 0x2000, 7), (0, 0, 0), (0x82000000, 0x1000, 7)])
        check('held: a zeroed record ends the list; a record of no size and a wrapping one are skipped',
              held_run(exe2, data=odd),
              'outside held [0x80000000,0x80001000): EFI type 7 runtime, 4 KiB\n'
              'darwinboot-memory-held: written 1 run(s), 0x1000 bytes\n')

    # 0144: the record decoded.
    text44 = PATCH44.read_text()
    source = why_source()
    flat = re.sub(r'"\n\s*"', '', source)              # adjacent C string literals joined, as the compiler does
    for fmt in WHY_FORMATS:
        check('0144 format pinned: %s' % fmt[:58], ('"%s"' % fmt) in flat, True)
    check('0144: called right after ml_outside_kept_report, before the per-run lines',
          ' \tml_outside_kept_report();\n+\tml_inherited_dma_why_report();\n \tfor (unsigned int i = 0; arm_vm_outside_range(i, &base, &end); i++) {'
          in text44, True)
    check('0144: one file, only additions', text44.count('diff --git') == 1 and not any(
        l.startswith('-') and not l.startswith('---') and l != '-- ' for l in text44.split('\ndiff --git', 1)[1].splitlines()), True)
    header = firmware_file('DarwinBootPkg/Driver/InheritedDma.h')
    adsp = firmware_file('DarwinBootPkg/Driver/AdspState.h')
    plan = firmware_file('DarwinBootPkg/Driver/MemoryPlan.h')
    magic = re.search(r'#define EXTRA_WHY_MAGIC\s+(0x[0-9a-f]+)u', header)
    check('0144 magic = firmware EXTRA_WHY_MAGIC ("WHY1")', bool(magic) and int(magic.group(1), 16) == 0x31594857 and
          'w[0] != 0x31594857u' in source and struct.pack('<I', 0x31594857) == b'WHY1', True)
    check('0144: record size = firmware EXTRA_WHY_WORDS u32', re.search(r'#define EXTRA_WHY_WORDS\s+8u', header) is not None and
          'uint32_t w[8];' in source, True)
    for table, function in (('ml_why_reason', 'ExtraRamWhyName'), ('ml_why_ctrl', 'ExtraRamCtrlName'), ('ml_why_stop', 'ExtraRamQvName')):
        fw = firmware_names(header, function)
        check('0144 %s = firmware %s, by number' % (table, function), dict(enumerate(kernel_table(source, table))), fw)
    adsp_why = {int(v, 0): k[len('ADSP_WHY_'):].lower().replace('_', '-')
                for k, v in re.findall(r'#define (ADSP_WHY_\w+)\s+(\d+)u', adsp)}
    check('0144 ml_why_adsp_why = firmware ADSP_WHY_*, by number', dict(enumerate(kernel_table(source, 'ml_why_adsp_why'))), adsp_why)
    adsp_state = {int(v, 0): k[len('MEMORY_PLAN_ADSP_'):].lower()
                  for k, v in re.findall(r'#define (MEMORY_PLAN_ADSP_\w+)\s+(\d+)u', plan)}
    check('0144 ml_why_adsp = firmware MEMORY_PLAN_ADSP_*, by number', dict(enumerate(kernel_table(source, 'ml_why_adsp'))), adsp_state)
    pil = {k: int(v, 0) for k, v in re.findall(r'#define (MEMORY_PLAN_PIL_\w+)\s+(\d+)u', plan)}
    check('0144 pil gate bits = firmware MEMORY_PLAN_PIL_* (mpss 1, adsp 2, dma 4, adopted 8)',
          (pil.get('MEMORY_PLAN_PIL_MPSS'), pil.get('MEMORY_PLAN_PIL_ADSP'), pil.get('MEMORY_PLAN_PIL_DMA'), pil.get('MEMORY_PLAN_PIL_ADOPTED')),
          (1, 2, 4, 8))
    vectors = firmware_vectors()
    with tempfile.TemporaryDirectory() as d:
        src = pathlib.Path(d) / 'w.c'
        src.write_text(HARNESS_WHY.replace('@FUNCTION@', source))
        exe = pathlib.Path(d) / 'w'
        subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wformat=2', '-Wno-format-nonliteral',
                        '-o', str(exe), str(src)], check=True)
        words = lambda w: struct.pack('<8I', *w)
        P = 'piano-inherited-dma-why: '
        check('0144 RAM boot, the USB halt never shows (firmware vector "want")', why_run(exe, data=words(vectors['want'])),
              P + 'before count 3 known none; final unknown -1 device-running dwc3 a 0x10f00000 b 0x00934554\n' +
              P + 'final dwc3 DCTL 0x10f00000 RUN_STOP 0 CSFTRST 0, DSTS 0x00934554 DEVCTRLHLT 0\n' +
              P + 'stop not stopped, ufs idle (0 pauses), usb timeout (10000 pauses)\n' +
              P + 'pil gate 0x3 (mpss y, adsp y, dma n, adopted n), finalize 1; mpss route disabled verdict stopped; adsp before stopped (why stopped), '
                  'hand-off stopped (why stopped)\n' +
              P + 'words 31594857 00000003 0502ffff 0103ffff 00002710 10f00000 00934554 00000013\n')
        check('0144 disk boot, all known (firmware vector "disk")', why_run(exe, data=words(vectors['disk'])),
              P + 'before count 3 known none; final count 3 known none a 0x00000000 b 0x00000000\n' +
              P + 'stop stopped, ufs idle (0 pauses), usb idle (0 pauses)\n' +
              P + 'pil gate 0xf (mpss y, adsp y, dma y, adopted y), finalize 1; mpss route disabled verdict stopped; adsp before stopped (why stopped), '
                  'hand-off stopped (why stopped)\n' +
              P + 'words 31594857 00000003 00000003 01010000 00000000 00000000 00000000 0000001f\n')
        stock = list(vectors['disk'])
        stock[7] |= 0x08000000
        check('0144 stock MPSS route, survey stopped', why_run(exe, data=words(stock)).splitlines()[2],
              P + 'pil gate 0xf (mpss y, adsp y, dma y, adopted y), finalize 1; mpss route stock-name+survey verdict stopped; '
                  'adsp before stopped (why stopped), hand-off stopped (why stopped)')
        stock[7] |= 0x40000000
        check('0144 stock MPSS route, survey running', why_run(exe, data=words(stock)).splitlines()[2],
              P + 'pil gate 0xf (mpss y, adsp y, dma y, adopted y), finalize 1; mpss route stock-name+survey verdict running; '
                  'adsp before stopped (why stopped), hand-off stopped (why stopped)')
        check('0144 sticky: the read before ExitBootServices unknown (firmware vector "sticky")', why_run(exe, data=words(vectors['sticky'])),
              P + 'before unknown -1 unmapped dwc3; final unknown -1 sticky none a 0xffffffff b 0x00000000\n' +
              P + 'stop stopped, ufs idle (0 pauses), usb idle (0 pauses)\n' +
              P + 'pil gate 0x1 (mpss y, adsp n, dma n, adopted n), finalize 1; mpss route disabled verdict stopped; adsp before unknown (why budget), '
                  'hand-off running (why item-rx)\n' +
              P + 'words 31594857 0202ffff 0100ffff 01010000 00000000 ffffffff 00000000 21060911\n')
        xhci = [0x31594857, 0x00000002, 0x0703ffff, 0x01070000, 0, 0x00000001, 0x00000000, 0x00000013]
        check('0144 xhci-running line', why_run(exe, data=words(xhci)).splitlines()[:3],
              [P + 'before count 2 known none; final unknown -1 xhci-running xhci a 0x00000001 b 0x00000000',
               P + 'final xhci USBCMD 0x00000001 RS 1, USBSTS 0x00000000 HCHalted 0',
               P + 'stop stopped, ufs idle (0 pauses), usb host-role (0 pauses)'])
        door = [0x31594857, 0x00000003, 0x0905ffff, 0x03010000 | 0xffff, 0x13880000, 0, 0x00000002, 0x00000003]
        check('0144 ufs-doorbell line', why_run(exe, data=words(door)).splitlines()[:3],
              [P + 'before count 3 known none; final unknown -1 ufs-doorbell ufs a 0x00000000 b 0x00000002',
               P + 'final ufs UTRLDBR 0x00000000 UTMRLDBR 0x00000002',
               P + 'stop not stopped, ufs timeout (5000 pauses), usb idle (0 pauses)'])
        odd = [0x31594857, 0x2a090007, 0x0b06ffff, 0x0a0bffff, 0, 1, 2, 0xf3ff0a00]
        check('0144 codes past the tables print "?"', why_run(exe, data=words(odd)).splitlines()[:3],
              [P + 'before count 7 ? ?; final unknown -1 ? ? a 0x00000001 b 0x00000002',
               P + 'stop not stopped, ufs ? (0 pauses), usb ? (0 pauses)',
               P + 'pil gate 0x0 (mpss n, adsp n, dma n, adopted n), finalize 0; mpss route disabled verdict ?; adsp before ? (why ?), hand-off ? (why ?)'])
        check('0144 zeroed placeholder: not written', why_run(exe, data=bytes(32)), P + 'not written (0x00000000)\n')
        check('0144 no property: absent (an ADT without the placeholder)', why_run(exe), P + 'absent\n')
        check('0144 malformed (16 bytes)', why_run(exe, data=bytes(16)), P + 'malformed 16 bytes\n')
        check('0144 malformed (36 bytes)', why_run(exe, data=words(vectors['want']) + bytes(4)), P + 'malformed 36 bytes\n')
        check('0144 no /chosen', why_run(exe, chosen=False), P + 'no /chosen\n')

    if a.kernel:
        blob = pathlib.Path(a.kernel).read_bytes()
        for fmt in (LINE_KEPT, LINE_SUM):
            check('kernel has %r' % fmt[:40], fmt.replace('\\n', '\n').encode() in blob, True)
        for fmt in WHY_FORMATS:
            check('kernel has %r' % fmt[:58], fmt.replace('\\n', '\n').encode() + b'\0' in blob, True)
        for fmt in LINE_HELD + LINE_HELD_SUM:
            check('kernel has %r' % fmt[:58], fmt.replace('\\n', '\n').encode() + b'\0' in blob, True)
        for name in ('device-running', 'ufs-doorbell', 'soft-reset', 'clock-partial', 'item-rx', 'gcc-ufs'):
            check('kernel has the name %r' % name, (b'\0' + name.encode() + b'\0') in blob, True)
    print('RESULT %s (%d failures)' % ('PASS' if not fails else 'FAIL', fails))
    return 1 if fails else 0


if __name__ == '__main__':
    sys.exit(main())
