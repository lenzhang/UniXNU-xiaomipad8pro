/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Hardware input fallback mapping and state machines for the on-tablet installer UI:
 *   1) Physical tablet keys (gpio-keys / pm8941_pwrkey: KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_POWER without KEY_A)
 *   2) USB relative mice and trackpads (EV_REL REL_X + REL_Y + BTN_LEFT without ABS_MT_POSITION_X)
 * Kept free of OS-specific headers when <linux/input.h> is absent so host unit tests compile on macOS too. */
#ifndef PIANO_UI_INPUT_MAP_H
#define PIANO_UI_INPUT_MAP_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef EV_KEY
#define EV_KEY 0x01
#define EV_REL 0x02
#define EV_ABS 0x03
#define EV_MAX 0x1f
#define KEY_ENTER 28
#define KEY_A 30
#define KEY_VOLUMEDOWN 114
#define KEY_VOLUMEUP 115
#define KEY_POWER 116
#define BTN_LEFT 0x110
#define KEY_MAX 0x2ff
#define REL_X 0x00
#define REL_Y 0x01
#define REL_MAX 0x0f
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36
#define ABS_MAX 0x3f
#endif

#define EV_LONGS(max_code) (((max_code) + 1) / (8 * sizeof(unsigned long)) + 1)
#define EV_TEST_BIT(arr, bit) \
    (((arr)[(bit) / (8 * sizeof(unsigned long))] >> ((bit) % (8 * sizeof(unsigned long)))) & 1UL)

static inline int input_is_full_kbd(const unsigned long *keys)
{
    return EV_TEST_BIT(keys, KEY_A) && EV_TEST_BIT(keys, KEY_ENTER);
}

static inline int input_is_tablet_keys(const unsigned long *keys)
{
    return !EV_TEST_BIT(keys, KEY_A) &&
           (EV_TEST_BIT(keys, KEY_VOLUMEUP) || EV_TEST_BIT(keys, KEY_VOLUMEDOWN) || EV_TEST_BIT(keys, KEY_POWER));
}

static inline int input_is_rel_mouse(const unsigned long *rel, const unsigned long *keys, const unsigned long *abs_bits)
{
    return EV_TEST_BIT(rel, REL_X) && EV_TEST_BIT(rel, REL_Y) &&
           EV_TEST_BIT(keys, BTN_LEFT) && !EV_TEST_BIT(abs_bits, ABS_MT_POSITION_X);
}

typedef struct {
    uint32_t q[64];
    int q_head, q_tail;
    uint8_t pressed;
    uint8_t enter_held;
    uint8_t enter_seen;
    uint8_t enter_release;
    uint32_t cur;
} btn_state_t;

static inline void btn_state_reset(btn_state_t *s)
{
    memset(s, 0, sizeof(*s));
}

static inline void btn_feed_key(btn_state_t *s, uint16_t code, int32_t value,
                                uint32_t lv_prev, uint32_t lv_next, uint32_t lv_enter)
{
    int cap = (int)(sizeof s->q / sizeof s->q[0]);
    if (code == KEY_POWER) {
        if (value == 1) {
            s->enter_held = 1;
            s->enter_seen = 0;
            s->enter_release = 0;
        } else if (value == 0) {
            if (s->enter_seen) {
                s->enter_release = 1;
            } else {
                int next = (s->q_tail + 1) % cap;
                if (next != s->q_head) {
                    s->q[s->q_tail] = lv_enter;
                    s->q_tail = next;
                }
            }
            s->enter_held = 0;
            s->enter_seen = 0;
        }
        return;
    }
    if (value == 1 || value == 2) {
        uint32_t mapped = code == KEY_VOLUMEUP ? lv_prev : (code == KEY_VOLUMEDOWN ? lv_next : 0);
        int next = (s->q_tail + 1) % cap;
        if (mapped && next != s->q_head) {
            s->q[s->q_tail] = mapped;
            s->q_tail = next;
        }
    }
}

static inline void btn_pull_key(btn_state_t *s, uint32_t *out_key, int *out_pressed, int *out_more, uint32_t lv_enter)
{
    int cap = (int)(sizeof s->q / sizeof s->q[0]);
    if (s->enter_release) {
        s->cur = lv_enter;
        *out_key = lv_enter;
        *out_pressed = 0;
        s->enter_release = 0;
        s->pressed = 0;
    } else if (s->pressed) {
        *out_key = s->cur;
        *out_pressed = 0;
        s->pressed = 0;
    } else if (s->q_head != s->q_tail) {
        s->cur = s->q[s->q_head];
        s->q_head = (s->q_head + 1) % cap;
        *out_key = s->cur;
        *out_pressed = 1;
        s->pressed = 1;
    } else if (s->enter_held) {
        s->enter_seen = 1;
        s->cur = lv_enter;
        *out_key = lv_enter;
        *out_pressed = 1;
    } else {
        *out_key = s->cur;
        *out_pressed = 0;
    }
    *out_more = (s->enter_release || s->pressed || s->q_head != s->q_tail) ? 1 : 0;
}

typedef struct {
    int32_t x, y;
    int32_t w, h;
    uint8_t moved;
} mouse_pos_t;

typedef struct {
    uint8_t down;
    uint8_t reported_down;
    uint8_t pending_click;
} mouse_btn_t;

static inline void mouse_pos_init(mouse_pos_t *p, int32_t w, int32_t h)
{
    p->w = w;
    p->h = h;
    p->x = w / 2;
    p->y = h / 2;
    p->moved = 0;
}

static inline void mouse_pos_move(mouse_pos_t *p, uint16_t code, int32_t delta)
{
    if (!delta)
        return;
    if (code == REL_X) {
        int64_t nx = (int64_t)p->x + delta;
        p->x = (int32_t)(nx < 0 ? 0 : (nx >= p->w ? p->w - 1 : nx));
        p->moved = 1;
    } else if (code == REL_Y) {
        int64_t ny = (int64_t)p->y + delta;
        p->y = (int32_t)(ny < 0 ? 0 : (ny >= p->h ? p->h - 1 : ny));
        p->moved = 1;
    }
}

static inline void mouse_btn_reset(mouse_btn_t *b)
{
    memset(b, 0, sizeof(*b));
}

static inline void mouse_btn_feed(mouse_btn_t *b, int32_t value)
{
    if (value == 1) {
        b->down = 1;
        if (!b->reported_down)
            b->pending_click = 1;
    } else if (value == 0) {
        b->down = 0;
    }
}

static inline void mouse_btn_pull(mouse_btn_t *b, int *out_pressed, int *out_more)
{
    if (b->down) {
        *out_pressed = 1;
        b->reported_down = 1;
        b->pending_click = 0;
        *out_more = 0;
    } else if (b->pending_click) {
        *out_pressed = 1;
        b->reported_down = 1;
        b->pending_click = 0;
        *out_more = 1;
    } else {
        *out_pressed = 0;
        b->reported_down = 0;
        *out_more = 0;
    }
}

#endif
