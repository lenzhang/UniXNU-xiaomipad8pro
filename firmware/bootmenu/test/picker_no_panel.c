/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Older GOP-only EFI fixtures expose neither a panel nor wait-event
 * services. Fail if the menu calls the controller in those fixtures. */
#include "touch/controller.h"
#include <stdlib.h>
int panel_open(int portrait, int resume, uint32_t *x, uint32_t *y)
{
    (void)portrait;
    (void)resume;
    (void)x;
    (void)y;
    abort();
}
enum panel_result panel_step(uint64_t now, struct panel_sample *sample, unsigned *wait)
{
    (void)now;
    (void)sample;
    (void)wait;
    abort();
}
void panel_close(void) { abort(); }
