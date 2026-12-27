# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the actual BEGIN writer against modeled frames and the retained RAM format."""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
PATCHES = HERE.parents[2] / 'patches/k27'
SERIAL = 'osfmk/console/serial_console.c'


def postimage():
    # Only the lines published by patch 0175 are needed for the topic's context.
    body = (PATCHES / '0175-k27-piano-panic-record.patch').read_text()
    body = body.split('diff --git a/' + SERIAL + ' ')[1].split('diff --git')[0]
    lines = []
    for line in body.splitlines(keepends=True):
        if line.startswith('@@ '):
            at = int(re.search(r'\+(\d+)', line)[1])
            lines.extend(['/* outside patch */\n'] * (at - 1 - len(lines)))
        elif lines and line.startswith((' ', '+')):
            lines.append(line[1:])
    return ''.join(lines)


PREAMBLE = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#define PPR_NOW() 0ull
#include "piano_panic_record.h"
#define scnprintf snprintf
#define cpu_number() 0
#define vm_kernel_slide 0x10000000ul
#define current_thread() 1
#define os_atomic_store(p,v,m) (*(p) = (v))
#define os_atomic_load(p,m) (*(p))
#define ml_set_interrupts_enabled(x) (x)
#define FALSE 0
typedef int boolean_t;
typedef uintptr_t vm_offset_t;
static uint64_t area[PPR_FRAMES * PPR_FRAME / 8], *piano_panic_area = area;
static struct ppr_gate piano_panic_gate;
static _Alignas(8) uint8_t piano_panic_first[PPR_BEGIN_BYTES], piano_panic_text[PPR_LOG_BYTES], readback[PPR_LOG_BYTES];
static uint32_t console_pstore_copies = PPR_RING_COPIES, console_pstore_cap = 4;
static uint64_t console_pstore_total = 6;
static const char console_pstore_data[] = "ilta";
static struct ppr_head piano_panic_head(uint32_t panics, uint32_t bytes, uint32_t total)
{
    return (struct ppr_head){ .panics = panics, .bytes = bytes, .total = total };
}
static uintptr_t frames[5][2];
#define __builtin_frame_address(x) (frames[0])
#define VM_KERNEL_ADDRESS(p) ((p) != NULL)
#define VM_KERNEL_STRIP_PTR(x) (x)
static unsigned validated;
static bool ml_validate_nofault(vm_offset_t address, size_t size)
{
    assert(size == sizeof(frames[0]));
    if (!validated) {
        struct ppr_reading r = ppr_read(area, PPR_BEGIN, readback);
        assert(r.state == PPR_INTACT && strstr((char *)readback, "lock owner mismatch\niltail"));
    }
    assert(address == (uintptr_t)frames[validated]);
    return validated++ < 5;
}
'''

CALLER = r'''
static void record(unsigned long caller, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    piano_panic_record_begin(fmt, &ap, caller);
    va_end(ap);
}
int main(void)
{
    uintptr_t pcs[40];
    for (unsigned i = 0; i < 40; i++) pcs[i] = 0xfffffff00a000000ull + vm_kernel_slide + i * 0x100u;
    for (unsigned i = 0; i < 5; i++) {
        frames[i][0] = (uintptr_t)&frames[i + 1];
        frames[i][1] = pcs[i];
    }
    record(pcs[2], "lock %s", "owner mismatch");
    record(pcs[1], "second panic");
    struct ppr_reading first = ppr_read(area, PPR_BEGIN, readback);
    assert(first.state == PPR_INTACT && first.head.string + 6 == first.bytes);
    assert(strstr((char *)readback, "lock owner mismatch <- 0a000300 0a000400\niltail"));
    assert(validated == 6 && console_pstore_copies == PPR_RING_PANIC_COPIES);
    assert(ppr_read(area, PPR_LOG, readback).state == PPR_INTACT && strstr((char *)readback, "second panic"));
    char line[PPR_STRING_BYTES] = "lock owner mismatch";
    const uintptr_t slide = vm_kernel_slide;
    size_t len = piano_panic_trace(line, 19, pcs, 2, 0, slide);
    assert(len == 40 && !memcmp(line + 19, " <- 0a000000 0a000100", 21));
    assert(piano_panic_trace(line, 19, pcs, 3, pcs[2], slide) == 19);
    assert(piano_panic_trace(line, 19, pcs, 0, pcs[2], slide) == 19);
    len = piano_panic_trace(line, 19, pcs, 40, pcs[2], slide);
    assert(len == 19 + 3 + 37 * 9 && !memcmp(line + len - 9, " 0a002700", 9));
    memset(line, 'x', sizeof(line));
    len = piano_panic_trace(line, PPR_STRING_BYTES - 1, pcs, 40, pcs[2], slide);
    assert(len == PPR_STRING_BYTES - 1 && line[947] == 'x' && !memcmp(line + 948, " <- 0a000300", 12));
    assert(!memcmp(line + len - 9, " 0a000a00", 9));
}
'''


class PanicCalls(unittest.TestCase):
    def test_record_begin(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / SERIAL
            path.parent.mkdir(parents=True)
            path.write_text(postimage())
            subprocess.run(['patch', '-s', '-F', '0', '-p1', '-i', PATCHES / '0187-k27-n63-panic-calls.patch'],
                           cwd=tmp, check=True)
            body = path.read_text()
            body = body[body.index('static uint32_t\npiano_panic_string'):body.index('/* The panic log, when its text')]
            path.write_text(PREAMBLE + body + CALLER)
            subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', HERE, path, '-o', 'calls'], cwd=tmp, check=True)
            subprocess.run(['./calls'], cwd=tmp, check=True)


if __name__ == '__main__':
    unittest.main()
