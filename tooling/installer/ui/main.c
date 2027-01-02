/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 yzddmr6
 * Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
 * boot/installer/ui/main.c. Changed: names and this panel's size. */
/* Touch front end of the on-tablet installer. The backend writes one JSON state per line on
 * stdin and reads one JSON action per line from stdout.
 *
 * --version prints the line every page has at its bottom, and ends.
 * Without --headless it draws on /dev/fb0 and reads touch from evdev. With --headless it renders
 * into memory and also takes test lines on stdin: {"tap":[x,y]}, {"press":[x,y]}, {"move":[x,y]}, {"release":1},
 * {"tap":"label"}, {"press":"label"}, {"key":"text"}, {"keycode":N}, {"touch":[[type,code,value],...],"ms":N} (the events of a touch
 * device whose ranges are the screen's pixels, and the time after them), {"touch_device":0|1}, {"touch_fault":N},
 * {"wait":ms} and {"shot":"file.ppm"}, points in pixels; time then advances only through them. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "lvgl.h"
#include "cJSON.h"
#include "ui.h"

#ifdef PIANO_UI_DEVICE
#include <linux/kd.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/stat.h>
#include <linux/input.h>
#endif
#include "input_map.h"

#define SCREEN_W 3200
#define SCREEN_H 2136
#define CURSOR_SIZE 28

static int headless;
static uint32_t fake_ms;
static lv_display_t *disp;
static uint8_t *shot_buf;
static touch_state_t touch;
static touch_watch_t watch;
static int touch_present, touch_fault;
static uint32_t tablet_keys; /* presses of the tablet's own keys */
static lv_indev_t *touch_indev;
static uint32_t key_q[512];
static int key_head, key_tail, key_pressed;
static uint32_t key_cur;
static int headless_key_held;
static uint32_t headless_held_code;
static lv_indev_t *headless_kbd;
static btn_state_t headless_btn_st;
static lv_indev_t *headless_btn;
static mouse_pos_t mouse_pos;
static mouse_btn_t headless_mouse_btn;
static lv_indev_t *headless_mouse;
static lv_obj_t *mouse_cursor;

static uint32_t tick_ms(void)
{
    if (headless)
        return fake_ms;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

void ui_send(cJSON *msg)
{
    char *s = cJSON_PrintUnformatted(msg);
    if (s) {
        fputs(s, stdout);
        fputc('\n', stdout);
        fflush(stdout);
        free(s);
    }
    cJSON_Delete(msg);
}

static void mouse_sync_cursor(void)
{
    if (!mouse_pos.moved || !disp)
        return;
    if (!mouse_cursor) {
        mouse_cursor = lv_obj_create(lv_display_get_layer_sys(disp));
        lv_obj_remove_style_all(mouse_cursor);
        lv_obj_set_size(mouse_cursor, CURSOR_SIZE, CURSOR_SIZE);
        lv_obj_set_style_radius(mouse_cursor, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(mouse_cursor, lv_color_hex(0xF2F4F8), 0);
        lv_obj_set_style_bg_opa(mouse_cursor, LV_OPA_90, 0);
        lv_obj_set_style_border_color(mouse_cursor, lv_color_hex(0x0A0B0E), 0);
        lv_obj_set_style_border_width(mouse_cursor, 4, 0);
        lv_obj_set_clickable(mouse_cursor, false);
        lv_obj_set_scrollable(mouse_cursor, false);
        lv_obj_set_ignore_layout(mouse_cursor, true);
        lv_obj_set_floating(mouse_cursor, true);
    }
    lv_obj_set_pos(mouse_cursor, mouse_pos.x - CURSOR_SIZE / 2, mouse_pos.y - CURSOR_SIZE / 2);
    lv_obj_set_hidden(mouse_cursor, false);
}

static void advance(uint32_t ms)
{
    for (uint32_t t = 0, step; t < ms; t += step) {
        step = ms - t < 10 ? ms - t : 10;
        fake_ms += step;
        lv_timer_handler();
    }
}

/* ---- the touch screen ---- */

#ifdef PIANO_UI_DEVICE
static void touch_drain(void);
#else
static void touch_drain(void)
{
}
#endif

static void touch_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    touch_point_t at;
    int pressed, more;
    (void)indev;
    touch_drain();
    touch_pull(&touch, &at, &pressed, &more);
    data->point.x = at.x;
    data->point.y = at.y;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->continue_reading = more;
}

int ui_touch_is(const lv_indev_t *indev)
{
    return indev && indev == touch_indev;
}

uint32_t ui_touch_contacts(void)
{
    touch_drain();
    return touch.contacts;
}

uint32_t ui_touch_held(const lv_area_t *a, uint32_t after, int *down)
{
    touch_drain(); /* what happened while a page was drawn comes before what the clock says */
    touch_state_t turned = touch;
    for (int i = 0; i < TOUCH_SLOTS; i++) { /* LVGL turns the pointer by itself */
        lv_point_t p = { turned.contact[i].from.x, turned.contact[i].from.y };
        lv_display_rotate_point(disp, &p);
        turned.contact[i].from.x = p.x;
        turned.contact[i].from.y = p.y;
    }
    return touch_held(&turned, a->x1, a->y1, a->x2, a->y2, after, tick_ms(), down);
}

static void touch_watch_tick(lv_timer_t *timer)
{
    static int shown;
    (void)timer;
    int notice = touch_watch(&watch, tick_ms(), touch_present, touch.contacts, tablet_keys, ui_asks(), touch_fault);
    if (notice == shown)
        return;
    shown = notice;
    fprintf(stderr, "touch notice %d\n", notice);
    ui_touch_notice(notice);
}

static void touch_init(void)
{
    touch_indev = lv_indev_create();
    lv_indev_set_type(touch_indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(touch_indev, touch_read);
    lv_indev_set_display(touch_indev, disp);
    lv_timer_create(touch_watch_tick, 500, NULL);
}

/* One finger of the headless run, as the events the device would send. */
static void finger(const lv_point_t *at)
{
    static int down, id;
    if (at && !down)
        touch_feed(&touch, EV_ABS, ABS_MT_TRACKING_ID, id++, fake_ms);
    if (at) {
        touch_feed(&touch, EV_ABS, ABS_MT_POSITION_X, at->x, fake_ms);
        touch_feed(&touch, EV_ABS, ABS_MT_POSITION_Y, at->y, fake_ms);
    } else {
        touch_feed(&touch, EV_ABS, ABS_MT_TRACKING_ID, -1, fake_ms);
    }
    touch_feed(&touch, EV_SYN, SYN_REPORT, 0, fake_ms);
    down = at != NULL;
}

static void write_shot(const char *path)
{
    lv_refr_now(disp);
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "cannot write %s: %s\n", path, strerror(errno));
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", SCREEN_W, SCREEN_H);
    uint8_t *row = malloc(SCREEN_W * 3);
    for (int y = 0; y < SCREEN_H; y++) {
        const uint8_t *src = shot_buf + (size_t)y * SCREEN_W * 4;
        for (int x = 0; x < SCREEN_W; x++) {
            row[x * 3] = src[x * 4 + 2];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4];
        }
        fwrite(row, 1, SCREEN_W * 3, f);
    }
    free(row);
    fclose(f);
}

static void push_key(uint32_t k)
{
    int cap = (int)(sizeof key_q / sizeof key_q[0]);
    int next = (key_tail + 1) % cap;
    if (next != key_head) {
        key_q[key_tail] = k;
        key_tail = next;
    }
}

static void flush_keys(void)
{
    uint32_t guard = 0;
    while ((key_pressed || key_head != key_tail) && guard < 20000) {
        advance(40);
        guard += 40;
    }
    advance(40);
}

static uint32_t parse_keycode(const cJSON *v)
{
    if (cJSON_IsNumber(v))
        return (uint32_t)v->valueint;
    if (!cJSON_IsString(v))
        return 0;
    if (!strcmp(v->valuestring, "enter"))
        return LV_KEY_ENTER;
    if (!strcmp(v->valuestring, "backspace"))
        return LV_KEY_BACKSPACE;
    if (!strcmp(v->valuestring, "tab") || !strcmp(v->valuestring, "down") || !strcmp(v->valuestring, "next"))
        return LV_KEY_NEXT;
    if (!strcmp(v->valuestring, "shift_tab") || !strcmp(v->valuestring, "up") || !strcmp(v->valuestring, "prev"))
        return LV_KEY_PREV;
    if (!strcmp(v->valuestring, "esc"))
        return LV_KEY_ESC;
    if (!strcmp(v->valuestring, "space"))
        return ' ';
    return 0;
}

static int test_line(cJSON *j)
{
    cJSON *v;
    lv_point_t at;
    if ((v = cJSON_GetObjectItem(j, "press")) || (v = cJSON_GetObjectItem(j, "tap"))) {
        if (cJSON_IsString(v)) {
            if (!ui_locate(v->valuestring, &at)) {
                fprintf(stderr, "no label \"%s\"\n", v->valuestring);
                exit(3);
            }
        } else {
            at.x = cJSON_GetArrayItem(v, 0)->valueint;
            at.y = cJSON_GetArrayItem(v, 1)->valueint;
        }
        finger(&at);
        advance(100);
        if (cJSON_GetObjectItem(j, "tap")) {
            finger(NULL);
            advance(100);
        }
    } else if ((v = cJSON_GetObjectItem(j, "move"))) {
        at.x = cJSON_GetArrayItem(v, 0)->valueint;
        at.y = cJSON_GetArrayItem(v, 1)->valueint;
        finger(&at);
        advance(100);
    } else if (cJSON_GetObjectItem(j, "release")) {
        finger(NULL);
        advance(100);
    } else if (cJSON_IsArray(v = cJSON_GetObjectItem(j, "touch"))) {
        cJSON *e, *ms = cJSON_GetObjectItem(j, "ms");
        cJSON_ArrayForEach(e, v) if (cJSON_GetArraySize(e) == 3)
            touch_feed(&touch, (uint16_t)cJSON_GetArrayItem(e, 0)->valueint, (uint16_t)cJSON_GetArrayItem(e, 1)->valueint,
                       cJSON_GetArrayItem(e, 2)->valueint, fake_ms);
        advance(ms ? (uint32_t)ms->valueint : 0);
    } else if ((v = cJSON_GetObjectItem(j, "touch_device"))) {
        touch_present = v->valueint;
        if (!touch_present)
            touch_gone(&touch);
    } else if ((v = cJSON_GetObjectItem(j, "touch_fault"))) {
        touch_fault = v->valueint;
    } else if ((v = cJSON_GetObjectItem(j, "key")) && cJSON_IsString(v)) {
        for (const unsigned char *p = (const unsigned char *)v->valuestring; *p; p++) {
            if (*p == '\b' || *p == 0x7f)
                push_key(LV_KEY_BACKSPACE);
            else if (*p == '\n' || *p == '\r')
                push_key(LV_KEY_ENTER);
            else if (*p == '\t')
                push_key(LV_KEY_NEXT);
            else
                push_key(*p);
        }
        flush_keys();
    } else if ((v = cJSON_GetObjectItem(j, "keycode"))) {
        uint32_t k = parse_keycode(v);
        if (k)
            push_key(k);
        flush_keys();
    } else if ((v = cJSON_GetObjectItem(j, "key_down"))) {
        uint32_t k = parse_keycode(v);
        if (k) {
            headless_held_code = k;
            headless_key_held = 1;
            advance(40);
        }
    } else if (cJSON_GetObjectItem(j, "key_up")) {
        headless_key_held = 0;
        advance(40);
    } else if ((v = cJSON_GetObjectItem(j, "btn_ev")) && cJSON_IsArray(v) && cJSON_GetArraySize(v) == 2) {
        uint16_t code = (uint16_t)cJSON_GetArrayItem(v, 0)->valueint;
        int32_t val = cJSON_GetArrayItem(v, 1)->valueint;
        btn_feed_key(&headless_btn_st, code, val, LV_KEY_PREV, LV_KEY_NEXT, LV_KEY_ENTER);
        tablet_keys += val == 1;
        advance(80);
    } else if ((v = cJSON_GetObjectItem(j, "rel")) && cJSON_IsArray(v) && cJSON_GetArraySize(v) == 2) {
        mouse_pos_move(&mouse_pos, REL_X, cJSON_GetArrayItem(v, 0)->valueint);
        mouse_pos_move(&mouse_pos, REL_Y, cJSON_GetArrayItem(v, 1)->valueint);
        mouse_sync_cursor();
        advance(80);
    } else if ((v = cJSON_GetObjectItem(j, "mouse_btn"))) {
        mouse_btn_feed(&headless_mouse_btn, v->valueint ? 1 : 0);
        advance(80);
    } else if ((v = cJSON_GetObjectItem(j, "wait"))) {
        advance((uint32_t)v->valueint);
    } else if ((v = cJSON_GetObjectItem(j, "shot"))) {
        write_shot(v->valuestring);
    } else {
        return 0;
    }
    return 1;
}

static void handle_line(char *line)
{
    cJSON *j = cJSON_Parse(line);
    if (!j || !cJSON_IsObject(j)) {
        fprintf(stderr, "ignored line: %.200s\n", line);
        cJSON_Delete(j);
        return;
    }
    if (headless && test_line(j)) {
        cJSON_Delete(j);
        return;
    }
    ui_show(j); /* takes ownership */
}

static void headless_flush(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    (void)a;
    (void)px;
    lv_display_flush_ready(d);
}

static void headless_key_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    int cap = (int)(sizeof key_q / sizeof key_q[0]);
    (void)indev;
    if (key_pressed) {
        data->key = key_cur;
        data->state = LV_INDEV_STATE_RELEASED;
        key_pressed = 0;
    } else if (key_head != key_tail) {
        key_cur = key_q[key_head];
        key_head = (key_head + 1) % cap;
        data->key = key_cur;
        data->state = LV_INDEV_STATE_PRESSED;
        key_pressed = 1;
    } else if (headless_key_held) {
        key_cur = headless_held_code;
        data->key = headless_held_code;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->key = key_cur;
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static void headless_btn_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    uint32_t k = 0;
    int pressed = 0, more = 0;
    (void)indev;
    btn_pull_key(&headless_btn_st, &k, &pressed, &more, LV_KEY_ENTER);
    data->key = k;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if (more)
        data->continue_reading = true;
}

static void headless_mouse_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    int pressed = 0, more = 0;
    (void)indev;
    mouse_btn_pull(&headless_mouse_btn, &pressed, &more);
    data->point.x = mouse_pos.x;
    data->point.y = mouse_pos.y;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if (more)
        data->continue_reading = true;
}

#ifdef PIANO_UI_DEVICE
/* The touch screen's input device. piano-thp-live makes it, and it goes away with that program: with the display's start, a read error of the
 * controller, a controller loaded again (touch.py). So the device is looked for again whenever there is none, for as long as this runs.
 * lv_evdev would not do: it takes one device and knows one finger. */
static struct {
    int fd;
    uint32_t came, before; /* when, and the fingers so far */
} touch_dev = { .fd = -1 };

#define TOUCH_STATE "/run/piano/touch-state" /* touch.py's finding: "T<n> ..." or "ok" */

/* PIANO_UI_TOUCH takes "swap", "flipx" and "flipy" for a touch frame that does not match the
 * panel's scan frame; the shipped kernel already reports in the scan frame. */
static void touch_setup(const struct input_absinfo *ax, const struct input_absinfo *ay)
{
    int x0 = ax->minimum, x1 = ax->maximum, y0 = ay->minimum, y1 = ay->maximum;
    const char *t = getenv("PIANO_UI_TOUCH");
    touch.swap = t && strstr(t, "swap");
    if (touch.swap) {
        int a = x0, b = x1;
        x0 = y0, x1 = y1, y0 = a, y1 = b;
    }
    if (t && strstr(t, "flipx")) {
        int a = x0;
        x0 = x1, x1 = a;
    }
    if (t && strstr(t, "flipy")) {
        int a = y0;
        y0 = y1, y1 = a;
    }
    touch_range(&touch, x0, x1, y0, y1, lv_display_get_original_horizontal_resolution(disp),
                lv_display_get_original_vertical_resolution(disp));
}

static void touch_drop(void)
{
    fprintf(stderr, "touch gone after %u ms, %u fingers\n", tick_ms() - touch_dev.came, touch.contacts - touch_dev.before);
    close(touch_dev.fd);
    touch_dev.fd = -1;
    touch_present = 0;
    touch_gone(&touch);
}

/* The kernel dropped events because this read too late: the slots as they are now. */
static void touch_resync(uint32_t now)
{
    static const uint16_t CODES[] = { ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y };
    for (size_t c = 0; c < sizeof CODES / sizeof CODES[0]; c++) {
        struct { uint32_t code; int32_t values[TOUCH_SLOTS]; } slots = { .code = CODES[c] };
        if (ioctl(touch_dev.fd, EVIOCGMTSLOTS(sizeof slots), &slots) < 0)
            return;
        for (int i = 0; i < TOUCH_SLOTS; i++) {
            touch_feed(&touch, EV_ABS, ABS_MT_SLOT, i, now);
            touch_feed(&touch, EV_ABS, CODES[c], slots.values[i], now);
        }
    }
    struct input_absinfo slot = { 0 };
    ioctl(touch_dev.fd, EVIOCGABS(ABS_MT_SLOT), &slot);
    touch_feed(&touch, EV_ABS, ABS_MT_SLOT, slot.value, now);
    touch_feed(&touch, EV_SYN, SYN_REPORT, 0, now);
}

static void touch_drain(void)
{
    static int dropped;
    struct input_event ev;
    ssize_t n = -1;
    if (touch_dev.fd < 0)
        return;
    while ((n = read(touch_dev.fd, &ev, sizeof ev)) == (ssize_t)sizeof ev) {
        uint32_t now = (uint32_t)(ev.input_event_sec * 1000 + ev.input_event_usec / 1000);
        if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
            dropped = 1;
        } else if (!dropped) {
            touch_feed(&touch, ev.type, ev.code, ev.value, now);
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            dropped = 0;
            touch_resync(now);
        }
    }
    if (n < 0 && errno != EAGAIN && errno != EINTR) {
        dropped = 0;
        touch_drop();
    }
}

static void touch_scan(lv_timer_t *timer)
{
    (void)timer;
    char path[32], state[8] = "";
    int fd = open(TOUCH_STATE, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (read(fd, state, sizeof state - 1) < 0)
            state[0] = 0;
        close(fd);
    }
    touch_fault = state[0] == 'T' ? atoi(state + 1) : 0;
    touch_drain();
    for (int i = 0; i < 32 && touch_dev.fd < 0; i++) {
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned long abs[EV_LONGS(ABS_MAX)] = { 0 }, props[EV_LONGS(INPUT_PROP_MAX)] = { 0 };
        struct input_absinfo ax, ay;
        int clock = CLOCK_MONOTONIC;
        /* INPUT_PROP_DIRECT: the keyboard cover's touchpad has fingers too, but no place on the screen. */
        int ok = ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs) >= 0 && EV_TEST_BIT(abs, ABS_MT_POSITION_X) &&
                 ioctl(fd, EVIOCGPROP(sizeof props), props) >= 0 && EV_TEST_BIT(props, INPUT_PROP_DIRECT) &&
                 ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) == 0 && ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) == 0 &&
                 ioctl(fd, EVIOCSCLOCKID, &clock) == 0;
        if (!ok) {
            close(fd);
            continue;
        }
        touch_dev.fd = fd;
        touch_dev.came = tick_ms();
        touch_dev.before = touch.contacts;
        touch_present = 1;
        touch_setup(&ax, &ay);
        touch_resync(tick_ms());
        fprintf(stderr, "touch %s %d..%d x %d..%d\n", path, ax.minimum, ax.maximum, ay.minimum, ay.maximum);
    }
}

/* LVGL 9.6.1's lv_evdev returns code + 0xFFFF for non-navigation keys, so map Linux EV_KEY codes
 * to ASCII (US QWERTY + Shift + CapsLock) directly for USB and Xiaomi Pogo magnetic keyboards. */
typedef struct {
    int fd;
    ino_t ino;
    lv_indev_t *indev;
    uint8_t shift;
    uint8_t caps;
    uint32_t q[64];
    int q_head, q_tail;
    uint8_t pressed;
    uint8_t enter_held;
    uint8_t enter_seen;
    uint8_t enter_release;
    uint32_t cur;
} kbd_dev_t;

static kbd_dev_t kbd_devs[32];

static uint32_t kbd_map_key(kbd_dev_t *d, uint16_t code)
{
    int shift = d->shift != 0;
    int alpha_upper = shift ^ (d->caps != 0);
    switch (code) {
    case KEY_BACKSPACE: return LV_KEY_BACKSPACE;
    case KEY_DELETE: return LV_KEY_DEL;
    case KEY_ENTER:
    case KEY_KPENTER: return LV_KEY_ENTER;
    case KEY_TAB: return shift ? LV_KEY_PREV : LV_KEY_NEXT;
    case KEY_ESC: return LV_KEY_ESC;
    case KEY_UP: return LV_KEY_PREV;
    case KEY_DOWN: return LV_KEY_NEXT;
    case KEY_LEFT: return LV_KEY_LEFT;
    case KEY_RIGHT: return LV_KEY_RIGHT;
    case KEY_HOME: return LV_KEY_HOME;
    case KEY_END: return LV_KEY_END;
    case KEY_SPACE: return ' ';
    case KEY_1: return shift ? '!' : '1';
    case KEY_2: return shift ? '@' : '2';
    case KEY_3: return shift ? '#' : '3';
    case KEY_4: return shift ? '$' : '4';
    case KEY_5: return shift ? '%' : '5';
    case KEY_6: return shift ? '^' : '6';
    case KEY_7: return shift ? '&' : '7';
    case KEY_8: return shift ? '*' : '8';
    case KEY_9: return shift ? '(' : '9';
    case KEY_0: return shift ? ')' : '0';
    case KEY_MINUS: return shift ? '_' : '-';
    case KEY_EQUAL: return shift ? '+' : '=';
    case KEY_LEFTBRACE: return shift ? '{' : '[';
    case KEY_RIGHTBRACE: return shift ? '}' : ']';
    case KEY_SEMICOLON: return shift ? ':' : ';';
    case KEY_APOSTROPHE: return shift ? '"' : '\'';
    case KEY_GRAVE: return shift ? '~' : '`';
    case KEY_BACKSLASH: return shift ? '|' : '\\';
    case KEY_COMMA: return shift ? '<' : ',';
    case KEY_DOT: return shift ? '>' : '.';
    case KEY_SLASH: return shift ? '?' : '/';
    case KEY_KP0: return '0';
    case KEY_KP1: return '1';
    case KEY_KP2: return '2';
    case KEY_KP3: return '3';
    case KEY_KP4: return '4';
    case KEY_KP5: return '5';
    case KEY_KP6: return '6';
    case KEY_KP7: return '7';
    case KEY_KP8: return '8';
    case KEY_KP9: return '9';
    case KEY_KPDOT: return '.';
    case KEY_KPMINUS: return '-';
    case KEY_KPPLUS: return '+';
    case KEY_KPSLASH: return '/';
    case KEY_KPASTERISK: return '*';
    default: break;
    }
    static const struct { uint16_t code; char ch; } LETTERS[] = {
        { KEY_Q, 'q' }, { KEY_W, 'w' }, { KEY_E, 'e' }, { KEY_R, 'r' }, { KEY_T, 't' },
        { KEY_Y, 'y' }, { KEY_U, 'u' }, { KEY_I, 'i' }, { KEY_O, 'o' }, { KEY_P, 'p' },
        { KEY_A, 'a' }, { KEY_S, 's' }, { KEY_D, 'd' }, { KEY_F, 'f' }, { KEY_G, 'g' },
        { KEY_H, 'h' }, { KEY_J, 'j' }, { KEY_K, 'k' }, { KEY_L, 'l' },
        { KEY_Z, 'z' }, { KEY_X, 'x' }, { KEY_C, 'c' }, { KEY_V, 'v' }, { KEY_B, 'b' },
        { KEY_N, 'n' }, { KEY_M, 'm' },
    };
    for (size_t i = 0; i < sizeof LETTERS / sizeof LETTERS[0]; i++) {
        if (LETTERS[i].code == code)
            return (uint32_t)(alpha_upper ? LETTERS[i].ch - ('a' - 'A') : LETTERS[i].ch);
    }
    return 0;
}

static void kbd_drop(kbd_dev_t *d)
{
    if (d->indev) {
        lv_indev_delete(d->indev);
        d->indev = NULL;
    }
    if (d->fd >= 0) {
        close(d->fd);
        d->fd = -1;
    }
    d->ino = 0;
    d->shift = d->caps = d->pressed = d->enter_held = d->enter_seen = d->enter_release = 0;
    d->q_head = d->q_tail = 0;
}

static void kbd_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    kbd_dev_t *d = lv_indev_get_user_data(indev);
    if (!d || d->fd < 0) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    struct input_event ev;
    int cap = (int)(sizeof d->q / sizeof d->q[0]);
    while (read(d->fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
        if (ev.type != EV_KEY)
            continue;
        if (ev.code == KEY_LEFTSHIFT || ev.code == KEY_RIGHTSHIFT) {
            uint8_t bit = ev.code == KEY_LEFTSHIFT ? 1 : 2;
            if (ev.value)
                d->shift |= bit;
            else
                d->shift &= (uint8_t)~bit;
            continue;
        }
        if (ev.code == KEY_CAPSLOCK && ev.value == 1) {
            d->caps ^= 1;
            continue;
        }
        if (ev.code == KEY_ENTER || ev.code == KEY_KPENTER) {
            if (ev.value == 1) {
                d->enter_held = 1;
                d->enter_seen = 0;
                d->enter_release = 0;
            } else if (ev.value == 0) {
                if (d->enter_seen) {
                    d->enter_release = 1;
                } else {
                    int next = (d->q_tail + 1) % cap;
                    if (next != d->q_head) {
                        d->q[d->q_tail] = LV_KEY_ENTER;
                        d->q_tail = next;
                    }
                }
                d->enter_held = 0;
                d->enter_seen = 0;
            }
            continue;
        }
        if (ev.value == 1 || ev.value == 2) {
            uint32_t k = kbd_map_key(d, ev.code);
            int next = (d->q_tail + 1) % cap;
            if (k && next != d->q_head) {
                d->q[d->q_tail] = k;
                d->q_tail = next;
            }
        }
    }
    if (d->enter_release) {
        d->cur = LV_KEY_ENTER;
        data->key = LV_KEY_ENTER;
        data->state = LV_INDEV_STATE_RELEASED;
        d->enter_release = 0;
        d->pressed = 0;
    } else if (d->pressed) {
        data->key = d->cur;
        data->state = LV_INDEV_STATE_RELEASED;
        d->pressed = 0;
    } else if (d->q_head != d->q_tail) {
        d->cur = d->q[d->q_head];
        d->q_head = (d->q_head + 1) % cap;
        data->key = d->cur;
        data->state = LV_INDEV_STATE_PRESSED;
        d->pressed = 1;
    } else if (d->enter_held) {
        d->enter_seen = 1;
        d->cur = LV_KEY_ENTER;
        data->key = LV_KEY_ENTER;
        data->state = LV_INDEV_STATE_PRESSED;
    } else {
        data->key = d->cur;
        data->state = LV_INDEV_STATE_RELEASED;
    }
    if (d->enter_release || d->pressed || d->q_head != d->q_tail)
        data->continue_reading = true;
}

/* Attach USB and Xiaomi Pogo magnetic keyboards as they appear, and drop vanished nodes so replug works. */
static void kbd_scan(lv_timer_t *timer)
{
    (void)timer;
    lv_group_t *grp = lv_group_get_default();
    for (int i = 0; i < 32; i++) {
        char path[32];
        struct stat st;
        kbd_dev_t *d = &kbd_devs[i];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        if (d->indev) {
            if (stat(path, &st) == 0 && st.st_ino == d->ino) {
                if (grp)
                    lv_indev_set_group(d->indev, grp);
                continue;
            }
            kbd_drop(d);
        }
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned long keys[EV_LONGS(KEY_MAX)] = { 0 };
        int ok = fstat(fd, &st) == 0 &&
                 ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) >= 0 &&
                 input_is_full_kbd(keys);
        if (!ok) {
            close(fd);
            continue;
        }
        d->fd = fd;
        d->ino = st.st_ino;
        d->indev = lv_indev_create();
        lv_indev_set_type(d->indev, LV_INDEV_TYPE_KEYPAD);
        lv_indev_set_read_cb(d->indev, kbd_read);
        lv_indev_set_user_data(d->indev, d);
        lv_indev_set_display(d->indev, disp);
        if (grp)
            lv_indev_set_group(d->indev, grp);
        fprintf(stderr, "kbd %s\n", path);
    }
}

/* Physical tablet keys (gpio-keys Volume Up/Down and pm8941_pwrkey Power): Volume navigates focus, Power clicks or holds 2 s. */
typedef struct {
    int fd;
    ino_t ino;
    lv_indev_t *indev;
    btn_state_t st;
} btn_dev_t;

static btn_dev_t btn_devs[32];

static void btn_drop(btn_dev_t *d)
{
    if (d->indev) {
        lv_indev_delete(d->indev);
        d->indev = NULL;
    }
    if (d->fd >= 0) {
        close(d->fd);
        d->fd = -1;
    }
    d->ino = 0;
    btn_state_reset(&d->st);
}

static void btn_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    btn_dev_t *d = lv_indev_get_user_data(indev);
    if (!d || d->fd < 0) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    struct input_event ev;
    while (read(d->fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
        if (ev.type == EV_KEY) {
            btn_feed_key(&d->st, ev.code, ev.value, LV_KEY_PREV, LV_KEY_NEXT, LV_KEY_ENTER);
            tablet_keys += ev.value == 1;
        }
    }
    uint32_t k = 0;
    int pressed = 0, more = 0;
    btn_pull_key(&d->st, &k, &pressed, &more, LV_KEY_ENTER);
    data->key = k;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if (more)
        data->continue_reading = true;
}

static void btn_scan(lv_timer_t *timer)
{
    (void)timer;
    lv_group_t *grp = lv_group_get_default();
    for (int i = 0; i < 32; i++) {
        char path[32];
        struct stat st;
        btn_dev_t *d = &btn_devs[i];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        if (d->indev) {
            if (stat(path, &st) == 0 && st.st_ino == d->ino) {
                if (grp)
                    lv_indev_set_group(d->indev, grp);
                continue;
            }
            btn_drop(d);
        }
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned long keys[EV_LONGS(KEY_MAX)] = { 0 };
        int ok = fstat(fd, &st) == 0 &&
                 ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) >= 0 &&
                 input_is_tablet_keys(keys);
        if (!ok) {
            close(fd);
            continue;
        }
        d->fd = fd;
        d->ino = st.st_ino;
        btn_state_reset(&d->st);
        d->indev = lv_indev_create();
        lv_indev_set_type(d->indev, LV_INDEV_TYPE_KEYPAD);
        lv_indev_set_read_cb(d->indev, btn_read);
        lv_indev_set_user_data(d->indev, d);
        lv_indev_set_display(d->indev, disp);
        if (grp)
            lv_indev_set_group(d->indev, grp);
        fprintf(stderr, "btn %s\n", path);
    }
}

/* USB mice and relative trackpads (EV_REL REL_X + REL_Y + BTN_LEFT, excluding multitouch panels). */
typedef struct {
    int fd;
    ino_t ino;
    lv_indev_t *indev;
    mouse_btn_t btn;
} mouse_dev_t;

static mouse_dev_t mouse_devs[32];

static void mouse_drop(mouse_dev_t *d)
{
    if (d->indev) {
        lv_indev_delete(d->indev);
        d->indev = NULL;
    }
    if (d->fd >= 0) {
        close(d->fd);
        d->fd = -1;
    }
    d->ino = 0;
    mouse_btn_reset(&d->btn);
}

static void mouse_read(lv_indev_t *indev, lv_indev_data_t *data)
{
    mouse_dev_t *d = lv_indev_get_user_data(indev);
    if (!d || d->fd < 0) {
        data->point.x = mouse_pos.x;
        data->point.y = mouse_pos.y;
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    struct input_event ev;
    uint8_t moved_before = mouse_pos.moved;
    int32_t x_before = mouse_pos.x, y_before = mouse_pos.y;
    while (read(d->fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
        if (ev.type == EV_REL && (ev.code == REL_X || ev.code == REL_Y))
            mouse_pos_move(&mouse_pos, ev.code, ev.value);
        else if (ev.type == EV_KEY && ev.code == BTN_LEFT)
            mouse_btn_feed(&d->btn, ev.value);
    }
    if (mouse_pos.moved != moved_before || mouse_pos.x != x_before || mouse_pos.y != y_before)
        mouse_sync_cursor();
    int pressed = 0, more = 0;
    mouse_btn_pull(&d->btn, &pressed, &more);
    data->point.x = mouse_pos.x;
    data->point.y = mouse_pos.y;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    if (more)
        data->continue_reading = true;
}

static void mouse_scan(lv_timer_t *timer)
{
    (void)timer;
    for (int i = 0; i < 32; i++) {
        char path[32];
        struct stat st;
        mouse_dev_t *d = &mouse_devs[i];
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        if (d->indev) {
            if (stat(path, &st) == 0 && st.st_ino == d->ino)
                continue;
            mouse_drop(d);
        }
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned long rel[EV_LONGS(REL_MAX)] = { 0 };
        unsigned long keys[EV_LONGS(KEY_MAX)] = { 0 };
        unsigned long abs_bits[EV_LONGS(ABS_MAX)] = { 0 };
        (void)ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs_bits), abs_bits);
        int ok = fstat(fd, &st) == 0 &&
                 ioctl(fd, EVIOCGBIT(EV_REL, sizeof rel), rel) >= 0 &&
                 ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) >= 0 &&
                 input_is_rel_mouse(rel, keys, abs_bits);
        if (!ok) {
            close(fd);
            continue;
        }
        d->fd = fd;
        d->ino = st.st_ino;
        mouse_btn_reset(&d->btn);
        d->indev = lv_indev_create();
        lv_indev_set_type(d->indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(d->indev, mouse_read);
        lv_indev_set_user_data(d->indev, d);
        lv_indev_set_display(d->indev, disp);
        fprintf(stderr, "mouse %s\n", path);
    }
}

static void device_init(void)
{
    mouse_pos_init(&mouse_pos, SCREEN_W, SCREEN_H);
    for (int i = 0; i < 32; i++) {
        kbd_devs[i].fd = -1;
        btn_devs[i].fd = -1;
        mouse_devs[i].fd = -1;
    }
    /* Keep fbcon's cursor and messages off the installer. */
    int tty = open("/dev/tty0", O_RDWR | O_CLOEXEC);
    if (tty >= 0)
        ioctl(tty, KDSETMODE, KD_GRAPHICS);
    /* No text is drawn from here on, so the consoles may take every message again (keep-picture.c held them back). */
    klogctl(8 /* SYSLOG_ACTION_CONSOLE_LEVEL */, NULL, 7);

    disp = lv_linux_fbdev_create();
    if (!disp || lv_linux_fbdev_set_file(disp, getenv("PIANO_UI_FB") ? getenv("PIANO_UI_FB") : "/dev/fb0") != LV_RESULT_OK) {
        fprintf(stderr, "no framebuffer\n");
        exit(1);
    }
    /* The panel scans 3200x2136 landscape; rotate a portrait framebuffer to it. */
    int32_t w = lv_display_get_horizontal_resolution(disp), h = lv_display_get_vertical_resolution(disp);
    lv_display_rotation_t rot = (w < h) ? LV_DISPLAY_ROTATION_90 : LV_DISPLAY_ROTATION_0;
    const char *r = getenv("PIANO_UI_ROTATE");
    if (r)
        rot = (lv_display_rotation_t)((atoi(r) / 90) & 3);
    lv_display_set_rotation(disp, rot);
    touch_init();
    lv_timer_ready(lv_timer_create(touch_scan, 500, NULL));
    lv_timer_ready(lv_timer_create(kbd_scan, 1000, NULL));
    lv_timer_ready(lv_timer_create(btn_scan, 1000, NULL));
    lv_timer_ready(lv_timer_create(mouse_scan, 1000, NULL));
}
#endif

static void headless_init(void)
{
    mouse_pos_init(&mouse_pos, SCREEN_W, SCREEN_H);
    btn_state_reset(&headless_btn_st);
    mouse_btn_reset(&headless_mouse_btn);
    disp = lv_display_create(SCREEN_W, SCREEN_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
    size_t size = (size_t)SCREEN_W * SCREEN_H * 4;
    shot_buf = malloc(size);
    lv_display_set_buffers(disp, shot_buf, NULL, size, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, headless_flush);
    touch_range(&touch, 0, SCREEN_W - 1, 0, SCREEN_H - 1, SCREEN_W, SCREEN_H);
    touch_present = 1;
    touch_init();
    headless_kbd = lv_indev_create();
    lv_indev_set_type(headless_kbd, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(headless_kbd, headless_key_read);
    lv_indev_set_display(headless_kbd, disp);
    headless_btn = lv_indev_create();
    lv_indev_set_type(headless_btn, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(headless_btn, headless_btn_read);
    lv_indev_set_display(headless_btn, disp);
    headless_mouse = lv_indev_create();
    lv_indev_set_type(headless_mouse, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(headless_mouse, headless_mouse_read);
    lv_indev_set_display(headless_mouse, disp);
}

static void usage(void)
{
    fprintf(stderr, "usage: piano-installer-ui [--headless] [--lang zh|en] [--font FILE] | --version\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *lang = "zh", *font = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--headless"))
            headless = 1;
        else if (!strcmp(argv[i], "--lang") && i + 1 < argc)
            lang = argv[++i];
        else if (!strcmp(argv[i], "--font") && i + 1 < argc)
            font = argv[++i];
        else if (!strcmp(argv[i], "--version")) {
            char line[256];
            ui_version(line, sizeof line);
            puts(line);
            return 0;
        } else
            usage();
    }
    lv_init();
    lv_tick_set_cb(tick_ms);
    if (headless)
        headless_init();
    else {
#ifdef PIANO_UI_DEVICE
        device_init();
#else
        fprintf(stderr, "this build only runs --headless\n");
        return 2;
#endif
    }
    if (ui_init(disp, font, !strcmp(lang, "en")) != 0)
        return 1;
    if (headless_kbd && lv_group_get_default())
        lv_indev_set_group(headless_kbd, lv_group_get_default());
    if (headless_btn && lv_group_get_default())
        lv_indev_set_group(headless_btn, lv_group_get_default());

    fcntl(0, F_SETFL, fcntl(0, F_GETFL) | O_NONBLOCK);
    static char buf[1 << 16];
    size_t len = 0;
    for (;;) {
        uint32_t wait = headless ? 0 : lv_timer_handler();
        struct pollfd pfd = { .fd = 0, .events = POLLIN };
        int timeout = headless ? -1 : (int)(wait > 50 ? 50 : wait);
        if (poll(&pfd, 1, timeout) <= 0)
            continue;
        ssize_t n = read(0, buf + len, sizeof(buf) - 1 - len);
        if (n == 0)
            return 0;
        if (n < 0) {
            if (errno == EAGAIN || errno == EINTR)
                continue;
            return 1;
        }
        len += (size_t)n;
        char *start = buf, *nl;
        while ((nl = memchr(start, '\n', len - (size_t)(start - buf)))) {
            *nl = 0;
            handle_line(start);
            start = nl + 1;
        }
        len -= (size_t)(start - buf);
        memmove(buf, start, len);
        if (len == sizeof(buf) - 1)
            len = 0;
        if (headless)
            advance(20);
    }
}
