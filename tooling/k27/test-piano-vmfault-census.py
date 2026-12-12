#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile the 0157 counters, control and sampling logic directly from the patch."""
from pathlib import Path
import re
import subprocess
import tempfile

PATCH = Path(__file__).resolve().parents[2] / 'patches/k27/0157-k27-piano-vmfault-census.patch'

STUBS = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#undef assert
#define assert(x) ((x) ? (void)0 : _Exit(42))
#define MAX_CPUS 8
#define TUNABLE_WRITEABLE(type, name, key, value) type name = value
#define __improbable(x) (x)
#define os_atomic_inc(p, order) ((void)__atomic_fetch_add(p, 1, __ATOMIC_RELAXED))
#define os_atomic_load(p, order) __atomic_load_n(p, __ATOMIC_RELAXED)
#define os_atomic_store(p, value, order) __atomic_store_n(p, value, __ATOMIC_RELAXED)
#define scnprintf snprintf
static unsigned current, pins, calls;
static void disable_preemption(void) { ++pins; ++calls; }
static void enable_preemption(void) { assert(pins); --pins; }
static unsigned cpu_number(void) { assert(pins); return current; }

struct request { int write, input, output, error; };
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2, struct request *req)
static int sysctl_io_number(struct request *req, int old, size_t size, int *value, int *changed)
{
    assert(size == sizeof(*value));
    req->output = old;
    *changed = req->write;
    *value = req->input;
    return req->error;
}

typedef uint64_t pt_entry_t, vm_map_address_t, pmap_paddr_t;
typedef uint16_t pp_attr_t;
static pp_attr_t pp_attr_table[32];
#define PAGE_RATIO 1
#define ARM_PTE_PAGE_MASK 0x0000fffffffff000ULL
#define ARM_PTE_AF (1ULL << 10)
#define ARM_PTE_NG (1ULL << 11)
#define ARM_PTE_WIRED (1ULL << 58)
#define ARM_PTE_HINT (1ULL << 52)
#define ARM_PTE_SH(x) ((x) << 8)
#define ARM_PTE_SHMASK ARM_PTE_SH(3)
#define SH_OUTER_MEMORY 2
#define ARM_PTE_ATTRINDXMASK 0x1c
#define PP_ATTR_REFERENCED 0x40
#define PP_ATTR_MODIFIED 0x80
#define PP_ATTR_INTERNAL 0x100
#define PP_ATTR_REUSABLE 0x200
#define PP_ATTR_ALTACCT 0x400
#define PP_ATTR_MODFAULT 0x2000
#define pa_index(pa) ((pa) >> 12)
#define pa_valid(pa) (pa_index(pa) < 32)
#define pte_to_pa(x) ((x) & ARM_PTE_PAGE_MASK)
#define pte_is_valid(x) (((x) & 3) == 3)
'''

TEST = r'''
static void command(int input, int error, int expected)
{
    struct request req = {1, input, -1, error};
    int old = PIANO_VM_ACTIVE();
    assert(sysctl_piano_vmfault_census(NULL, NULL, 0, &req) == expected);
    assert(req.output == old);
    req.write = req.error = 0;
    assert(!sysctl_piano_vmfault_census(NULL, NULL, 0, &req));
    assert(req.output == (expected ? old : input == 1));
}

static void window(pt_entry_t *table, enum piano_vm_event expected)
{
    command(2, 0, 0);
    command(1, 0, 0);
    pt_entry_t before[16];
    memcpy(before, table, sizeof(before));
    for (unsigned i = 0; i < 16; i++) {
        piano_vm_window(&table[i], 0x20000 + 4096 * i, 4096);
    }
    piano_vm_window(&table[15], 0x2f000, 16384);
    assert(!memcmp(before, table, sizeof(before)));
    for (unsigned e = 0; e < PVM_COUNT; e++)
        assert(piano_vm_rows[current].events[e] == (e == expected));
}

int main(void)
{
    assert(!PIANO_VM_ACTIVE());
    PIANO_VM_COUNT(enter);
    assert(!calls);
    command(1, EFAULT, EFAULT);
    command(-1, 0, EINVAL);
    command(1, 0, 0);
    command(3, 0, EINVAL);
    for (unsigned i = 0; i < MAX_CPUS; i++) {
        current = i;
        assert(((uintptr_t)&piano_vm_rows[i] & 127) == 0);
        for (unsigned j = 0; j <= i; j++) {
#define COUNT(name) PIANO_VM_COUNT(name);
            PIANO_VM_EVENTS(COUNT)
#undef COUNT
        }
    }
    command(0, 0, 0);
    PIANO_VM_COUNT(pager);
    assert(calls == 36 * PVM_COUNT && !pins);
    char buf[8192];
    size_t n = piano_vm_format(buf, sizeof(buf));
    assert(n == strlen(buf) && strstr(buf, "enabled=0\ncpu=0 enter=1"));
    assert(strstr(buf, "\ncpu=7 enter=8 zero_fill=8 anon_cow=8 pager=8"));
    for (unsigned i = 0; i < MAX_CPUS; i++)
        for (unsigned e = 0; e < PVM_COUNT; e++) {
            assert(piano_vm_rows[i].events[e] == i + 1);
            piano_vm_rows[i].events[e] = UINT64_MAX;
        }
    assert(piano_vm_format(buf, sizeof(buf)) < 32 + (32 + 40 * PVM_COUNT) * MAX_CPUS);
    command(2, 0, 0);
    for (unsigned i = 0; i < MAX_CPUS; i++)
        for (unsigned e = 0; e < PVM_COUNT; e++) assert(!piano_vm_rows[i].events[e]);

    pt_entry_t table[16];
    for (unsigned i = 0; i < 16; i++) {
        table[i] = (4096 * (16 + i)) | 3 | ARM_PTE_NG | ARM_PTE_AF | ARM_PTE_SH(2);
        pp_attr_table[16 + i] = PP_ATTR_INTERNAL | PP_ATTR_REFERENCED;
    }
    window(table, PVM_eligible);
    const uint64_t flips[] = {1, 0x20000, 0x1000, ARM_PTE_AF, ARM_PTE_NG, ARM_PTE_WIRED,
                              ARM_PTE_HINT, 4, 1 << 6, 1 << 8, 1ULL << 54};
    const unsigned attrs[] = {PP_ATTR_INTERNAL, PP_ATTR_MODIFIED, PP_ATTR_REFERENCED,
                              PP_ATTR_MODFAULT, PP_ATTR_ALTACCT, PP_ATTR_REUSABLE};
    for (unsigned i = 0; i < 16; i++) {
        for (unsigned j = 0; j < sizeof(flips)/sizeof(*flips); j++) {
            table[i] ^= flips[j];
            window(table, j < 2 ? PVM_incomplete : j == 2 ? PVM_discontiguous : PVM_mixed);
            table[i] ^= flips[j];
        }
        for (unsigned j = 0; j < sizeof(attrs)/sizeof(*attrs); j++) {
            pp_attr_table[16+i] ^= attrs[j];
            window(table, PVM_mixed);
            pp_attr_table[16+i] ^= attrs[j];
        }
    }
    assert(!pins);
    puts("8 isolated CPUs, control/freeze/reset, 16 events, one sample/window, 272 leaf mutants passed");
}
'''


def extract(text):
    def additions(path):
        section = text.split('+++ b/' + path + '\n', 1)[1].split('diff --git ', 1)[0]
        return '\n'.join(line[1:] for line in section.splitlines() if line.startswith('+'))

    header = additions('osfmk/vm/piano_vmfault_census.h')
    resident = additions('osfmk/vm/vm_resident.c')
    pmap = additions('osfmk/arm/pmap/pmap.c')
    control = additions('bsd/dev/arm64/sysctl.c')
    fault = additions('osfmk/vm/vm_fault.c')
    for name in ('enter', 'zero_fill', 'obj_upgrade', 'obj_retry', 'obj_sleep', 'page_sleep', 'pager'):
        assert f'PIANO_VM_COUNT({name})' in fault
    assert fault.count('piano_vm_record(PVM_anon_cow)') == 2
    for name in ('pmap_enter', 'pmap_upgrade', 'pmap_contention', 'pmap_retry'):
        assert f'PIANO_VM_COUNT({name})' in pmap
    assert 'PIANO_VM_ACTIVE() && !is_altacct && !wired && spte == ARM_PTE_EMPTY' in pmap
    assert 'CTLTYPE_STRING | CTLFLAG_RD' in control and 'CTLFLAG_ANYBODY' not in control
    assert re.search(r'PIANO_VM_COUNT\(pmap_enter\);\s+PMAP_TRACE\(2, PMAP_CODE\(PMAP__ENTER\)', text)
    return '\n'.join([STUBS, header, resident[resident.index('TUNABLE_WRITEABLE'):],
                      control[control.index('static int'):control.index('SYSCTL_PROC')],
                      pmap[pmap.index('static __attribute__'):pmap.index('\n}') + 2], TEST])


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'census.c'
        code = extract(PATCH.read_text())
        src.write_text(code)
        binary = src.with_suffix('')
        build = ['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', src, '-o', binary]
        for flags in (['-O2'], ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
            subprocess.run(build + flags, check=True)
            subprocess.run([binary], check=True)
        mutations = [
            ('"piano-vmfault-census", 0', '"piano-vmfault-census", 1'),
            ('[cpu_number()]', '[cpu_number() & 0]'),
            ('value == 2', 'value == 42'),
            ('!= 0xf000', '!= 0xfff1'),
            ('PP_ATTR_MODIFIED | PP_ATTR_MODFAULT', 'PP_ATTR_MODIFIED'),
            ('split ? PVM_discontiguous', 'split ? PVM_mixed'),
        ]
        for original, mutant in mutations:
            assert code.count(original) == 1, original
            src.write_text(code.replace(original, mutant))
            subprocess.run(build + ['-O0'], check=True)
            if subprocess.run([binary], timeout=5).returncode != 42:
                raise RuntimeError(f'mutation escaped or crashed: {mutant}')
        print(f'{len(mutations)} implementation mutations caught')
