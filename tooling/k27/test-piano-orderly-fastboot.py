#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Run the own lines of k27's orderly Fastboot patch on the host: which shutdowns enter Fastboot, and that a request is taken once."""
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory

PATCH, = (Path(__file__).resolve().parents[2] / 'patches/k27').glob('*-k27-piano-orderly-fastboot.patch')
files = dict(re.findall(r'^diff --git a/(\S+) .*?\n(.*?)(?=^diff --git |\Z)', PATCH.read_text(), re.M | re.S))


def new_lines(path):
    return ''.join(line[1:] + '\n' for line in files[path].splitlines() if line[:1] in ('+', ' ') and line[:3] != '+++')


shutdown = new_lines('bsd/kern/kern_shutdown.c')
policy = shutdown[shutdown.index('\tif (orderly) {'):shutdown.index('\tpiano_boot_guard_orderly(howto')]
routines = new_lines('osfmk/arm64/machine_routines.c')
request = routines[routines.index('int piano_next_fastboot;'):routines.index('/*\n * k27 0080')]
PROGRAM = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static int began, applied;
static void piano_restart_begin(const char *who, int wait) { (void)who; CHECK(wait == 1); began++; }
static int piano_set_restart_reason(int reason, const char *who) { (void)who; CHECK(reason == 2 && began == 1); applied++; return 0; }
#define piano_halt_orderly_enter() ((void)0)
#define piano_halt_stage(t) ((void)0)
#define RB_HALT 8
#define os_atomic_xchg(p, v, m) __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL)
''' + request + 'static void shut(bool orderly, bool thermal, int howto) {\n' + policy + r'''}
int main(void) {
  for (int i = 0; i < 16; i++) {
    const bool armed = i & 1, orderly = i & 2, thermal = i & 4, off = i & 8;
    began = applied = 0;
    piano_next_fastboot = armed;
    shut(orderly, thermal, off ? RB_HALT : 0);
    CHECK(applied == (armed && orderly && !thermal && !off));
    if (!orderly) continue;
    CHECK(piano_next_fastboot == 0);   // a power-off drops it as well
    const int before = applied;
    shut(true, false, 0);
    CHECK(applied == before);
  }
  puts("PASS 16 shutdowns: Fastboot once, only for an orderly restart");
}
'''
with TemporaryDirectory() as temp:
    binary = Path(temp) / 'fastboot'
    subprocess.run(['clang', '-Wall', '-Werror', '-x', 'c', '-', '-o', binary], input=PROGRAM, text=True, check=True)
    subprocess.run([binary], check=True)
