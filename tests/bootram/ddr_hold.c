// SPDX-License-Identifier: BSD-2-Clause-Patent
// firmware/memory/PianoDdrHold.h over a model of the always-on processor's mailbox: a tablet with piano-ddr-max sends one message that
// takes the faster gears away, and on every other tablet no register is read or written and no page is mapped.
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef char CHAR8;
typedef uint16_t UINT16;
typedef uint32_t UINT32;
typedef uintptr_t UINTN;
typedef unsigned char BOOLEAN;
#define VOID void
#define STATIC static
#define CONST const
#define IN
#define TRUE 1
#define DEBUG_ERROR 1
#define DEBUG(x) log_line x

static char said[160];
static void log_line(int level, const char *format, ...) {
  va_list list;
  (void)level;
  va_start(list, format);
  vsnprintf(said, sizeof said, format, list);
  va_end(list);
}

enum { BOX = 0x100, UP = 0xffff };
static _Alignas(16) uint32_t ram[0x400 / 4], bell[0x10 / 4];
static struct { int unmapped, deaf, mapped, waits, messages; char text[65]; } world;

// The AOP answers between two looks at its mailbox.
static UINTN stall(UINTN us) {
  assert(us == 100);
  world.waits++;
  if (world.deaf) { return 0; }
  if (ram[0x24 / 4] == UP) { ram[0x28 / 4] = UP; }
  if (ram[0x2c / 4] == UP) { ram[0x14 / 4] = UP; }
  if (ram[0x18 / 4] == UP) { ram[0x30 / 4] = UP; }
  if (ram[BOX / 4]) {
    assert(ram[BOX / 4] == 64);
    memcpy(world.text, ram + BOX / 4 + 1, 64);
    world.messages++;
    ram[BOX / 4] = 0;
  }
  return 0;
}
static struct { UINTN (*Stall)(UINTN); } services = {stall}, *gBS = &services;

#define PIANO_DDR_AOSS ((uintptr_t)ram)
#define PIANO_DDR_IPCC ((uintptr_t)bell)
static int page(uintptr_t at) {
  assert(at == PIANO_DDR_AOSS || at == PIANO_DDR_IPCC);
  world.mapped++;
  return !world.unmapped;
}
#define PIANO_DDR_MAPPED(Page) page(Page)
#include "../../firmware/memory/PianoDdrHold.h"

static const char *hold(const char *line, int open) {
  memset(ram, 0, sizeof ram);
  memset(bell, 0xee, sizeof bell);
  world.mapped = world.waits = world.messages = 0;
  memset(world.text, 0, sizeof world.text);
  said[0] = 0;
  ram[0] = 0x4d41494c, ram[1] = 1, ram[0x0c / 4] = UP;
  ram[0x34 / 4] = 0x80, ram[0x38 / 4] = BOX;
  if (open) { ram[0x24 / 4] = ram[0x28 / 4] = ram[0x2c / 4] = ram[0x14 / 4] = ram[0x30 / 4] = UP; }
  PianoDdrHold(line);
  return world.text;
}

int main(void) {
  static const char *const none[] = {
    "", " ", "piano-island=1 piano-boot-args=macos", "piano-ddr-skip=4761", "piano-ddr-max", "piano-ddr-max=", "piano-ddr-max=0",
    "piano-ddr-max=2100", "piano-ddr-max=2092x", "piano-ddr-max=20920000000002092", "xpiano-ddr-max=2092", "piano-ddr-max =2092"};
  for (unsigned i = 0; i < sizeof none / sizeof none[0]; i++) {
    hold(none[i], 0);
    assert(!world.mapped && !world.waits && !world.messages && bell[3] == 0xeeeeeeee && !said[0] && !ram[0x24 / 4]);
  }

  // The channel is open when DarwinBoot runs, or it is opened here.
  for (int open = 0; open < 2; open++) {
    assert(!strcmp(hold("piano-ddr-max=2092", open), "{class: ddr, res: capped, val: 2092}"));
    assert(world.messages == 1 && world.mapped == 2 && bell[3] == 0 && ram[0x24 / 4] == UP && ram[0x2c / 4] == UP);
    assert(!strcmp(said, "DARWINBOOT: DDR limited to 2092 MHz by the AOP: 0, step 8\n"));
  }
  assert(!strcmp(hold("piano-island=1  piano-ddr-skip=4761 piano-ddr-max=547 a=b", 1), "{class: ddr, res: capped, val: 547}"));
  assert(!strcmp(hold("piano-ddr-max=3187 piano-ddr-max=4224", 1), "{class: ddr, res: capped, val: 3187}"));   // as PE_parse_boot_argn

  // Nobody answers, a strange mailbox, no mapping: macOS starts all the same, and the log says why.
  world.deaf = 1;
  hold("piano-ddr-max=2092", 1);
  assert(!world.messages && !ram[BOX / 4] && strstr(said, "-110"));
  hold("piano-ddr-max=2092", 0);
  assert(!world.messages && world.waits == 10000 && strstr(said, "-110"));
  world.deaf = 0, world.unmapped = 1;
  hold("piano-ddr-max=2092", 1);
  assert(!world.messages && !world.waits && bell[3] == 0xeeeeeeee && strstr(said, "not mapped"));

  for (unsigned i = 0; i < sizeof mPianoDdrMhz / sizeof mPianoDdrMhz[0]; i++) { printf("%u ", mPianoDdrMhz[i]); }
  puts("");
  return 0;
}
