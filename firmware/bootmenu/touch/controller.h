// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum panel_contact { PANEL_UP, PANEL_DOWN, PANEL_CONFLICT };
struct panel_sample {
    uint32_t x, y;
    enum panel_contact contact;
};

enum panel_result { PANEL_FAILED, PANEL_WAIT, PANEL_MORE, PANEL_CHANGED };

int panel_open(int portrait, int resume, uint32_t *max_x, uint32_t *max_y);
enum panel_result panel_step(uint64_t now_ms, struct panel_sample *sample, unsigned *wait_ms);
void panel_close(void);

#ifdef __cplusplus
}
#endif
