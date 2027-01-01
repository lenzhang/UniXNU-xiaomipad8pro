/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Hardware input fallback mapping and state machines for the on-tablet installer UI:
 *   1) Physical tablet keys (gpio-keys / pm8941_pwrkey: KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_POWER without KEY_A)
 *   2) USB relative mice and trackpads (EV_REL REL_X + REL_Y + BTN_LEFT without ABS_MT_POSITION_X)
 *   3) The touch screen: its fingers, the pointer made of them, the hold, and when the page says that it does not work
 * Kept free of OS-specific headers when <linux/input.h> is absent so host unit tests compile on macOS too. */
#ifndef PIANO_UI_INPUT_MAP_H
#define PIANO_UI_INPUT_MAP_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef EV_KEY
#define EV_SYN 0x00
#define SYN_REPORT 0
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
#define ABS_MT_SLOT 0x2f
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36
#define ABS_MT_TRACKING_ID 0x39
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

/* ---- the touch screen ---- */

#define TOUCH_SLOTS 10
#define TOUCH_QUEUE 32
/* This panel's contacts can break up for a frame or two under a finger that stays. One that comes back this soon and this near is the
 * same finger, and the gap does not count, but only where it had stayed for a while: quick taps never add up to a hold. */
#define TOUCH_GAP_MS 150
#define TOUCH_GAP_AFTER_MS 300
#define TOUCH_GAP_PX 120

typedef struct {
    int32_t x, y;
} touch_point_t;

typedef struct {
    touch_point_t at, from; /* where it is, and where it came down */
    uint32_t since, until;  /* when it came down, later by every gap taken out; when it lifted */
    uint32_t order;         /* 1, 2, 3 as they came down; 0: nothing to be continued */
    uint8_t down;
} touch_contact_t;

typedef struct {
    /* The device's frame as it comes in, up to SYN_REPORT. */
    struct { int32_t x, y; uint8_t down, fresh; } raw[TOUCH_SLOTS];
    int slot;
    touch_contact_t contact[TOUCH_SLOTS];
    uint32_t contacts; /* the fingers so far */
    int32_t x0, x1, y0, y1, w, h; /* the device's ranges (x1 < x0: mirrored), and the screen in pixels */
    uint8_t swap;
    /* The pointer follows the finger that came last, so that a palm resting on the glass does not hold the others back. Its presses and
     * releases wait here: a tap that came and went while a page was drawn is still one. */
    struct { touch_point_t at; uint8_t down, move; } q[TOUCH_QUEUE];
    int head, tail, leader;
    touch_point_t at;
    uint8_t down;
} touch_state_t;

static inline void touch_range(touch_state_t *s, int32_t x0, int32_t x1, int32_t y0, int32_t y1, int32_t w, int32_t h)
{
    s->x0 = x0, s->x1 = x1, s->y0 = y0, s->y1 = y1, s->w = w, s->h = h;
}

static inline int32_t touch_scale(int32_t v, int32_t from, int32_t to, int32_t pixels)
{
    int64_t p = from == to ? v : ((int64_t)v - from) * (pixels - 1) / (to - from);
    return (int32_t)(p < 0 ? 0 : p >= pixels ? pixels - 1 : p);
}

static inline touch_point_t touch_pixel(const touch_state_t *s, int32_t x, int32_t y)
{
    touch_point_t p = { touch_scale(s->swap ? y : x, s->x0, s->x1, s->w), touch_scale(s->swap ? x : y, s->y0, s->y1, s->h) };
    return p;
}

static inline void touch_push(touch_state_t *s, touch_point_t at, int down, int move)
{
    int last = (s->tail + TOUCH_QUEUE - 1) % TOUCH_QUEUE, next = (s->tail + 1) % TOUCH_QUEUE;
    if (s->head != s->tail && ((move && s->q[last].move) || next == s->head)) {
        s->q[last].at = at; /* only the last place of a move counts; a full queue keeps its last state */
        s->q[last].down = (uint8_t)down;
        return;
    }
    s->q[s->tail].at = at;
    s->q[s->tail].down = (uint8_t)down;
    s->q[s->tail].move = (uint8_t)move;
    s->tail = next;
}

/* The next state of the pointer; *out_more: another one waits. */
static inline void touch_pull(touch_state_t *s, touch_point_t *at, int *out_pressed, int *out_more)
{
    if (s->head != s->tail) {
        s->at = s->q[s->head].at;
        s->down = s->q[s->head].down;
        s->head = (s->head + 1) % TOUCH_QUEUE;
    }
    *at = s->at;
    *out_pressed = s->down;
    *out_more = s->head != s->tail;
}

static inline int touch_same(const touch_contact_t *c, touch_point_t at, uint32_t now)
{
    return !c->down && c->order && now - c->until <= TOUCH_GAP_MS && c->until - c->since >= TOUCH_GAP_AFTER_MS &&
           at.x - c->at.x <= TOUCH_GAP_PX && c->at.x - at.x <= TOUCH_GAP_PX &&
           at.y - c->at.y <= TOUCH_GAP_PX && c->at.y - at.y <= TOUCH_GAP_PX;
}

static inline void touch_frame(touch_state_t *s, uint32_t now)
{
    for (int i = 0; i < TOUCH_SLOTS; i++) {
        touch_contact_t *c = &s->contact[i];
        if (c->down && (!s->raw[i].down || s->raw[i].fresh)) {
            c->down = 0;
            c->until = now;
            if (s->leader == i + 1) {
                touch_push(s, c->at, 0, 0);
                s->leader = 0;
            }
        }
    }
    for (int i = 0; i < TOUCH_SLOTS; i++) {
        touch_contact_t *c = &s->contact[i];
        if (!s->raw[i].down)
            continue;
        touch_point_t at = touch_pixel(s, s->raw[i].x, s->raw[i].y);
        if (!c->down) {
            touch_contact_t is = { at, at, now, 0, 0, 1 };
            for (int k = 0; k < TOUCH_SLOTS && !is.order; k++)
                if (touch_same(&s->contact[k], at, now)) {
                    is.from = s->contact[k].from;
                    is.since = s->contact[k].since + (now - s->contact[k].until);
                    is.order = s->contact[k].order;
                    s->contact[k].order = 0;
                }
            if (!is.order)
                is.order = ++s->contacts;
            *c = is;
            if (s->leader)
                touch_push(s, s->contact[s->leader - 1].at, 0, 0);
            s->leader = i + 1;
            touch_push(s, at, 1, 0);
        } else if (at.x != c->at.x || at.y != c->at.y) {
            c->at = at;
            if (s->leader == i + 1)
                touch_push(s, at, 1, 1);
        }
        s->raw[i].fresh = 0;
    }
}

/* One event of the device; NOW is its time in ms. */
static inline void touch_feed(touch_state_t *s, uint16_t type, uint16_t code, int32_t value, uint32_t now)
{
    if (type == EV_SYN && code == SYN_REPORT) {
        touch_frame(s, now);
    } else if (type == EV_ABS && code == ABS_MT_SLOT) {
        s->slot = value;
    } else if (type == EV_ABS && s->slot >= 0 && s->slot < TOUCH_SLOTS) {
        if (code == ABS_MT_TRACKING_ID) {
            s->raw[s->slot].down = value >= 0;
            s->raw[s->slot].fresh = value >= 0;
        } else if (code == ABS_MT_POSITION_X) {
            s->raw[s->slot].x = value;
        } else if (code == ABS_MT_POSITION_Y) {
            s->raw[s->slot].y = value;
        }
    }
}

/* The device is gone: every finger is off, and none of them is continued. */
static inline void touch_gone(touch_state_t *s)
{
    if (s->leader)
        touch_push(s, s->contact[s->leader - 1].at, 0, 0);
    s->leader = s->slot = 0;
    memset(s->raw, 0, sizeof s->raw);
    memset(s->contact, 0, sizeof s->contact);
}

/* How long a finger has stayed that came down in X1..X2, Y1..Y2 (pixels) as contact AFTER + 1 or later; wherever it has moved since.
 * *DOWN: it is on the glass, and not in one of the gaps above. */
static inline uint32_t touch_held(const touch_state_t *s, int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t after, uint32_t now, int *down)
{
    uint32_t held = 0;
    *down = 0;
    for (int i = 0; i < TOUCH_SLOTS; i++) {
        const touch_contact_t *c = &s->contact[i];
        if (c->order <= after || c->from.x < x1 || c->from.x > x2 || c->from.y < y1 || c->from.y > y2)
            continue;
        if (!c->down && (now - c->until > TOUCH_GAP_MS || c->until - c->since < TOUCH_GAP_AFTER_MS))
            continue;
        int32_t ms = (int32_t)((c->down ? now : c->until) - c->since);
        if (ms > 0 && (uint32_t)ms >= held) {
            held = (uint32_t)ms;
            *down = c->down;
        }
    }
    return held;
}

/* When the page says that there is no touch, and its number on the line: 1 to 5 are touch.py's own findings, 6: no input device,
 * 7: no finger was ever seen and the tablet's keys are in use, or nobody has got past a page for a minute. */
#define TOUCH_SETTLED_MS 4000 /* a program that keeps ending has a device for a moment every time */
#define TOUCH_AWAY_MS 15000
#define TOUCH_UNUSED_MS 60000
#define TOUCH_KEYS 2 /* one press of the power key may be meant for the screen */

typedef struct {
    uint32_t away, came, asked; /* since when no device has worked; when this one came; since when a page has waited for somebody */
    uint32_t before;            /* the fingers seen before it */
    uint8_t started, present;
} touch_watch_t;

static inline int touch_watch(touch_watch_t *w, uint32_t now, int present, uint32_t contacts, uint32_t keys, int asks, int fault)
{
    if (!w->started)
        w->away = w->asked = now, w->started = 1;
    if (present && !w->present)
        w->came = now, w->before = contacts;
    w->present = (uint8_t)present;
    if (!asks)
        w->asked = now;
    if (present && (contacts != w->before || now - w->came >= TOUCH_SETTLED_MS))
        w->away = now;
    if (present && contacts != w->before)
        return 0;
    if (fault)
        return fault;
    if (now - w->away >= TOUCH_AWAY_MS)
        return 6;
    return !contacts && (keys >= TOUCH_KEYS || now - w->asked >= TOUCH_UNUSED_MS) ? 7 : 0;
}

#endif
