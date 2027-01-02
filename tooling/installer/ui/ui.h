/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_INSTALLER_UI_H
#define PIANO_INSTALLER_UI_H

#include "lvgl.h"
#include "cJSON.h"

int ui_init(lv_display_t *disp, const char *font_path, int english);
/* Draws the screen named by msg's "screen"; takes ownership of msg. */
void ui_show(cJSON *msg);
/* Writes one action line to stdout; takes ownership of msg. */
void ui_send(cJSON *msg);

/* The line every page has at its bottom: version, build, model, page. */
void ui_version(char *out, size_t size);

/* Whether the page waits for somebody. */
int ui_asks(void);
/* The line about a touch screen that does not work, on every page from now on; 0 takes it away. */
void ui_touch_notice(int number);

/* The touch screen, main.c's: whether INDEV is its pointer, the fingers so far, and how long (ms) a finger has stayed that came down in A
 * as number AFTER + 1 or later. *DOWN: it is there now; 0: its contact broke off a moment ago and may come back. */
int ui_touch_is(const lv_indev_t *indev);
uint32_t ui_touch_contacts(void);
uint32_t ui_touch_held(const lv_area_t *a, uint32_t after, int *down);

/* Centre of the first label showing s, for headless test runs. */
int ui_locate(const char *s, lv_point_t *pt);

#endif
