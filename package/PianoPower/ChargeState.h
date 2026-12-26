/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The effective charge surface: machdep.piano_power_charge starts with this line, so a verify reads the state and not the boot
 * line. source= says where the health VALUE came from (arg = the boot line gave it, default = the compiled default). full_charge:
 * no 80 % health limit, so the battery fills at the stock 4480 mV float. */
#ifndef PIANO_CHARGE_STATE_H
#define PIANO_CHARGE_STATE_H

#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>   // snprintf
#else
#include <stdio.h>
#endif

static inline int piano_charge_state_text(char *buf, unsigned cap, int healthGiven, unsigned health)
{
  return snprintf(buf, cap, "health=%u health_source=%s full_charge=%u\n", health ? 1u : 0u, healthGiven ? "arg" : "default",
                  health ? 0u : 1u);
}
#endif
