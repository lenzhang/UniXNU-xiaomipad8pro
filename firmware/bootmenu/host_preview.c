/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "apple_picker.h"

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

enum { NATIVE_W = 3200, NATIVE_H = 2136 };

static void input_tests(void)
{
    static const struct {
        uint16_t scan, character;
        enum picker_event event;
    } keys[] = {
        {0x04, 0, PICKER_PREVIOUS}, {0x01, 0, PICKER_PREVIOUS}, {0x80, 0, PICKER_PREVIOUS},
        {0x03, 0, PICKER_NEXT}, {0x02, 0, PICKER_NEXT}, {0x81, 0, PICKER_NEXT},
        {0, '\r', PICKER_CONFIRM}, {0, '\n', PICKER_CONFIRM}, {0, ' ', PICKER_CONFIRM},
        {0x17, 0, PICKER_BACK}, {0, '\b', PICKER_BACK}, {0, 0x1b, PICKER_BACK},
        {0, 'l', PICKER_LANGUAGE}, {0, 'L', PICKER_LANGUAGE},
        {0, 0, PICKER_IGNORE}, {0, 'x', PICKER_IGNORE}, {0x08, 0, PICKER_IGNORE},
        {0x0102, 0, PICKER_IGNORE}, {0x08, ' ', PICKER_IGNORE}
    };
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; ++i)
        assert(picker_event_from_uefi_key(keys[i].scan, keys[i].character) == keys[i].event);
    assert(picker_event_from_button(PICKER_BUTTON_VOLUME_UP) == PICKER_PREVIOUS);
    assert(picker_event_from_button(PICKER_BUTTON_VOLUME_DOWN) == PICKER_NEXT);
    assert(picker_event_from_button(PICKER_BUTTON_POWER) == PICKER_CONFIRM);
    assert(picker_event_from_button((enum picker_button)99) == PICKER_IGNORE);

    struct picker_state s;
    picker_init(&s, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 8000);
    assert(picker_handle(&s, picker_event_from_uefi_key(0, 'x'), 0) == PICKER_NO_ACTION);
    assert(s.remaining_ms == 8000 && s.selected == PICKER_MACOS);
    assert(picker_handle(&s, picker_event_from_button(PICKER_BUTTON_VOLUME_UP), 0) == PICKER_NO_ACTION);
    assert(s.remaining_ms == 0 && s.selected == PICKER_OPTIONS);
    assert(picker_handle(&s, picker_event_from_button(PICKER_BUTTON_POWER), 0) == PICKER_NO_ACTION);
    assert(s.in_options);
    assert(picker_handle(&s, picker_event_from_uefi_key(0, '\b'), 0) == PICKER_NO_ACTION);
    assert(!s.in_options && s.selected == PICKER_OPTIONS);
}

static void nav_tests(void)
{
    struct picker_state s;
    picker_init(&s, PICKER_OPTIONS, PICKER_AVAIL_MACOS | PICKER_AVAIL_ANDROID, PICKER_ALL_OPTIONS, 99999);
    assert(s.selected == PICKER_MACOS && s.remaining_ms == PICKER_MAX_COUNTDOWN_MS);
    assert(picker_handle(&s, PICKER_TICK, 0) == PICKER_NO_ACTION);
    assert(picker_handle(&s, PICKER_TICK, 8999) == PICKER_NO_ACTION && s.remaining_ms == 1);
    assert(picker_handle(&s, PICKER_TICK, 1) == PICKER_BOOT_MACOS);
    assert(picker_handle(&s, PICKER_TICK, UINT32_MAX) == PICKER_NO_ACTION);

    picker_init(&s, PICKER_ANDROID, PICKER_AVAIL_MACOS | PICKER_AVAIL_ANDROID, PICKER_ALL_OPTIONS, 8000);
    assert(picker_handle(&s, PICKER_TICK, UINT32_MAX) == PICKER_BOOT_ANDROID);
    picker_init(&s, PICKER_UBUNTU, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 0);
    assert(s.selected == PICKER_UBUNTU);
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_BOOT_UBUNTU);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION && s.selected == PICKER_WINDOWS);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION && s.selected == PICKER_OPTIONS);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION && s.selected == PICKER_MACOS);
    assert(picker_handle(&s, PICKER_PREVIOUS, 0) == PICKER_NO_ACTION && s.selected == PICKER_OPTIONS);
    assert(picker_handle(&s, PICKER_PREVIOUS, 0) == PICKER_NO_ACTION && s.selected == PICKER_WINDOWS);
    picker_init(&s, PICKER_UBUNTU, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 1);
    assert(picker_handle(&s, PICKER_TICK, 1) == PICKER_BOOT_UBUNTU);

    picker_init(&s, PICKER_UBUNTU, PICKER_AVAIL_MACOS | PICKER_AVAIL_ANDROID, PICKER_ALL_OPTIONS, 8000);
    assert(s.selected == PICKER_MACOS);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION && s.selected == PICKER_ANDROID);
    assert(!s.remaining_ms && picker_handle(&s, PICKER_TICK, 9000) == PICKER_NO_ACTION);
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_BOOT_ANDROID);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION && s.selected == PICKER_OPTIONS);
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_NO_ACTION && s.in_options);
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_INSTALL);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION);
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_FASTBOOT);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION);
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_SHUTDOWN);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION);
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_RESTART);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION && s.option == 4);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION && s.option == 0);
    assert(picker_handle(&s, PICKER_PREVIOUS, 0) == PICKER_NO_ACTION && s.option == 4);
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_NO_ACTION && !s.in_options);
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_NO_ACTION && s.in_options);
    assert(picker_handle(&s, PICKER_BACK, 0) == PICKER_NO_ACTION && !s.in_options);
    assert(s.selected == PICKER_OPTIONS);

    /* A menu without the maintenance system, or without Fastboot, leaves that entry out. */
    for (unsigned missing = PICKER_INSTALL; missing <= PICKER_FASTBOOT; ++missing) {
        static const enum picker_action all[] = {PICKER_INSTALL, PICKER_FASTBOOT, PICKER_SHUTDOWN, PICKER_RESTART};
        picker_init(&s, PICKER_OPTIONS, 0, PICKER_ALL_OPTIONS & ~(1u << missing), 8000);
        assert(s.selected == PICKER_OPTIONS && !s.remaining_ms);
        assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_NO_ACTION && s.in_options);
        for (unsigned i = 0; i < sizeof all / sizeof all[0]; ++i) {
            if (all[i] == missing)
                continue;
            assert(picker_handle(&s, PICKER_CONFIRM, 0) == all[i]);
            assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION);
        }
        assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_NO_ACTION && !s.in_options);
    }

    /* The maintenance system as the system of this start: the Options page opens on it and counts down. */
    picker_init(&s, PICKER_INSTALLER, PICKER_AVAIL_MACOS, PICKER_ALL_OPTIONS, 8000);
    assert(s.in_options && s.selected == PICKER_OPTIONS && s.option == 0 && s.remaining_ms == 8000);
    assert(picker_handle(&s, PICKER_TICK, 7999) == PICKER_NO_ACTION);
    assert(picker_handle(&s, PICKER_TICK, 1) == PICKER_INSTALL);
    picker_init(&s, PICKER_INSTALLER, PICKER_AVAIL_MACOS, PICKER_ALL_OPTIONS, 8000);
    assert(picker_handle(&s, PICKER_NEXT, 0) == PICKER_NO_ACTION && !s.remaining_ms && s.option == 1);
    picker_init(&s, PICKER_INSTALLER, PICKER_AVAIL_MACOS, PICKER_ALL_OPTIONS, 8000);
    assert(picker_handle(&s, PICKER_BACK, 0) == PICKER_NO_ACTION && !s.remaining_ms && !s.in_options);
    picker_init(&s, PICKER_INSTALLER, PICKER_AVAIL_MACOS, PICKER_ALL_OPTIONS & ~(1u << PICKER_INSTALL), 8000);
    assert(!s.in_options && s.selected == PICKER_MACOS && s.remaining_ms == 8000);

    /* L changes the language on both pages, stops the countdown and moves nothing. */
    picker_init(&s, PICKER_ANDROID, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 8000);
    assert(s.language == PICKER_CHINESE && s.notice == PICKER_NOTICE_NONE);
    assert(picker_handle(&s, PICKER_LANGUAGE, 0) == PICKER_NO_ACTION);
    assert(s.language == PICKER_ENGLISH && !s.remaining_ms && s.selected == PICKER_ANDROID);
    assert(picker_handle(&s, PICKER_LANGUAGE, 0) == PICKER_NO_ACTION && s.language == PICKER_CHINESE);
}

static int rect_contains(struct picker_rect r, int x, int y)
{
    return x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height;
}

static void expect_clip(const struct picker_surface *s, const struct picker_surface *full,
                        struct picker_rect clip)
{
    for (int y = 0; y < s->height; ++y) {
        size_t row = (size_t)y * s->stride_bytes;
        const uint8_t sentinel[] = {0x5a, 0x5a, 0x5a, 0x5a};
        for (int x = 0; x < s->width; ++x) {
            size_t offset = row + (size_t)x * 4;
            const uint8_t *expected = rect_contains(clip, x, y) ? full->pixels + offset : sentinel;
            assert(memcmp(s->pixels + offset, expected, 4) == 0);
        }
        size_t end = y == s->height - 1 ? s->bytes : row + s->stride_bytes;
        for (size_t i = row + (size_t)s->width * 4; i < end; ++i)
            assert(s->pixels[i] == 0x5a);
    }
}

static void render_tests(void)
{
    enum { WIDTH = 713, HEIGHT = 517, STRIDE = WIDTH * 4 + 17, GUARD = 64,
           BYTES = STRIDE * (HEIGHT - 1) + WIDTH * 4 };
    uint8_t *partial = malloc(BYTES + 2 * GUARD), *full = malloc(BYTES + 2 * GUARD);
    assert(partial && full);
    memset(partial, 0x5a, BYTES + 2 * GUARD);
    memset(full, 0x5a, BYTES + 2 * GUARD);
    struct picker_surface p = {partial + GUARD, BYTES, STRIDE, WIDTH, HEIGHT};
    struct picker_surface f = {full + GUARD, BYTES, STRIDE, WIDTH, HEIGHT};
    struct picker_state s;
    picker_init(&s, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 9000);
    assert(picker_render(&f, &s, NULL));
    assert(picker_dirty(&p, &s, &s).width == 0);
    struct picker_rect initial = picker_dirty(&p, NULL, &s);
    assert(initial.width == WIDTH && initial.height == HEIGHT);
    static const struct picker_rect clips[] = {
        {-50, -21, 420, 244}, {502, 155, INT_MAX, INT_MAX}, {0, 0, WIDTH, HEIGHT},
        {94, 191, 110, 108}, {364, 181, 88, 124},
        {-20, -20, 10, 10}, {INT_MIN, INT_MIN, INT_MAX, INT_MAX},
        {INT_MAX, INT_MAX, 7, 7}, {10, 10, -5, 7}
    };
    static const struct picker_rect intersections[] = {
        {0, 0, 370, 223}, {502, 155, WIDTH - 502, HEIGHT - 155}, {0, 0, WIDTH, HEIGHT},
        {94, 191, 110, 108}, {364, 181, 88, 124},
        {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}
    };
    for (unsigned i = 0; i < sizeof clips / sizeof clips[0]; ++i) {
        memset(p.pixels, 0x5a, p.bytes);
        assert(picker_render(&p, &s, clips + i));
        expect_clip(&p, &f, intersections[i]);
    }
    assert(picker_render(&p, &s, NULL));
    static const enum picker_event events[] = {
        PICKER_TICK, PICKER_TICK, PICKER_NEXT, PICKER_NEXT, PICKER_NEXT, PICKER_NEXT,
        PICKER_CONFIRM,
        PICKER_NEXT, PICKER_NEXT, PICKER_PREVIOUS, PICKER_PREVIOUS, PICKER_PREVIOUS,
        PICKER_LANGUAGE, PICKER_NEXT, PICKER_NEXT, PICKER_LANGUAGE, PICKER_BACK
    };
    for (unsigned i = 0; i < sizeof events / sizeof events[0]; ++i) {
        struct picker_state previous = s;
        assert(picker_handle(&s, events[i], 1200) == PICKER_NO_ACTION);
        struct picker_rect dirty = picker_dirty(&p, &previous, &s);
        if (events[i] == PICKER_TICK) {
            assert(dirty.width > 0 && dirty.width < WIDTH / 4);
            assert(dirty.height > 0 && dirty.height < HEIGHT / 10);
        }
        if (events[i] == PICKER_CONFIRM || events[i] == PICKER_BACK || events[i] == PICKER_LANGUAGE)
            assert(dirty.width == WIDTH && dirty.height == HEIGHT);
        assert(picker_render(&p, &s, &dirty));
        assert(picker_render(&f, &s, NULL));
        assert(memcmp(p.pixels, f.pixels, p.bytes) == 0);
    }
    for (unsigned i = 0; i < GUARD; ++i) {
        assert(partial[i] == 0x5a && partial[GUARD + BYTES + i] == 0x5a);
        assert(full[i] == 0x5a && full[GUARD + BYTES + i] == 0x5a);
    }
    expect_clip(&p, &f, initial);

    /* The countdown of the Options page, and every notice in both languages. */
    picker_init(&s, PICKER_INSTALLER, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 9000);
    struct picker_state counting = s;
    assert(picker_render(&p, &s, NULL) && picker_handle(&s, PICKER_TICK, 1200) == PICKER_NO_ACTION);
    struct picker_rect tick = picker_dirty(&p, &counting, &s);
    assert(tick.width > 0 && tick.width < WIDTH / 4 && tick.height > 0 && tick.height < HEIGHT / 10);
    assert(picker_render(&p, &s, &tick) && picker_render(&f, &s, NULL));
    assert(memcmp(p.pixels, f.pixels, p.bytes) == 0);
    for (unsigned i = 0; i < PICKER_LANGUAGES * PICKER_NOTICE_COUNT; ++i) {
        struct picker_state quiet = s, told = s;
        quiet.language = told.language = (enum picker_language)(i % PICKER_LANGUAGES);
        told.notice = (enum picker_notice)(i / PICKER_LANGUAGES);
        struct picker_rect all = picker_dirty(&p, &quiet, &told);
        assert(all.width == (told.notice ? WIDTH : 0));
        assert(picker_render(&p, &quiet, NULL) && picker_render(&f, &told, NULL));
        assert(!memcmp(p.pixels, f.pixels, p.bytes) == !told.notice);
    }
    /* The versions: below macOS, below Install or Repair, and both of a fallback below its notice, nowhere else; a partial repaint is the
     * full one; a text with a character that is not baked leaves the page as it is without one. */
    static const struct { int page; enum picker_version which; struct picker_rect at; /* design pixels */ } places[] = {
        {0, PICKER_VERSION_MACOS, {104, 611, 112, 18}}, {1, PICKER_VERSION_INSTALLER, {314, 579, 124, 18}},
        {0, PICKER_VERSION_FAILED, {640, 825, 320, 18}}
    };
    for (unsigned i = 0; i < 2 * sizeof places / sizeof places[0]; ++i) {
        unsigned at = i / 2;
        struct picker_state bare, shown;
        picker_init(&bare, places[at].page ? PICKER_INSTALLER : PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 9000);
        bare.notice = places[at].which == PICKER_VERSION_FAILED ? PICKER_NOTICE_MACOS_PREVIOUS : PICKER_NOTICE_NONE;
        if (places[at].which == PICKER_VERSION_FAILED)
            bare.versions[PICKER_VERSION_MACOS] = "1.3.11";
        shown = bare;
        shown.versions[places[at].which] = i % 2 ? "1.3.12-beta" : "10.23.45-rc1";
        struct picker_rect all = picker_dirty(&p, &bare, &shown);
        assert(all.width == WIDTH && all.height == HEIGHT);
        assert(picker_render(&p, &bare, NULL) && picker_render(&f, &shown, NULL));
        unsigned changed = 0;
        for (int y = 0; y < HEIGHT; ++y)
            for (int x = 0; x < WIDTH; ++x)
                if (memcmp(p.pixels + (size_t)y * STRIDE + 4 * x, f.pixels + (size_t)y * STRIDE + 4 * x, 4)) {
                    int dx = (int)((x + 0.5) * 1600 / WIDTH), dy = (int)((y + 0.5 - (HEIGHT - 1068.0 * WIDTH / 1600) / 2) * 1600 / WIDTH);
                    assert(rect_contains(places[at].at, dx, dy));
                    ++changed;
                }
        assert(i % 2 ? !changed : changed > 50);
        static const struct picker_rect half = {0, 0, WIDTH / 5, HEIGHT};
        assert(picker_render(&p, &shown, NULL) && picker_render(&p, &shown, &half) && !memcmp(p.pixels, f.pixels, p.bytes));
    }

    counting.notice = PICKER_NOTICE_COUNT;
    assert(!picker_render(&p, &counting, NULL));
    counting.notice = PICKER_NOTICE_NONE;
    counting.language = PICKER_LANGUAGES;
    assert(!picker_render(&p, &counting, NULL));
    counting.language = PICKER_CHINESE;
    counting.option = 1; /* nothing but Install or Repair counts down on this page */
    assert(!picker_render(&p, &counting, NULL));

    picker_init(&s, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 9000);
    picker_handle(&s, PICKER_PREVIOUS, 0);
    struct picker_state all_slots = s;
    picker_init(&s, PICKER_MACOS, PICKER_AVAIL_MACOS | PICKER_AVAIL_ANDROID, PICKER_ALL_OPTIONS, 9000);
    struct picker_rect relayout = picker_dirty(&p, &all_slots, &s);
    assert(relayout.width == WIDTH && relayout.height == HEIGHT);
    assert(picker_render(&p, &s, &relayout));
    assert(memcmp(p.pixels, f.pixels, p.bytes) != 0);
    struct picker_surface invalid = p;
    invalid.bytes -= 1;
    assert(!picker_render(&invalid, &s, NULL));
    invalid = p;
    invalid.stride_bytes = SIZE_MAX;
    assert(!picker_render(&invalid, &s, NULL));
    s.selected = PICKER_UBUNTU;
    assert(!picker_render(&p, &s, NULL));
    assert(picker_handle(&s, PICKER_CONFIRM, 0) == PICKER_NO_ACTION);
    free(full);
    free(partial);

    uint8_t one[4] = {1, 2, 3, 4};
    struct picker_surface tiny = {one, sizeof one, sizeof one, 1, 1};
    /* A mask whose four tiles leave the design center empty: the whole scene
     * projects into this one pixel and only the background may reach it. */
    picker_init(&s, PICKER_MACOS, PICKER_AVAIL_MACOS | PICKER_AVAIL_ANDROID | PICKER_AVAIL_WINDOWS,
                PICKER_ALL_OPTIONS, 9000);
    assert(picker_render(&tiny, &s, NULL));
    assert(one[0] == 0 && one[1] == 0 && one[2] == 0 && one[3] == 255);
}

static void be32(uint8_t *dest, uint32_t v)
{
    dest[0] = (uint8_t)(v >> 24);
    dest[1] = (uint8_t)(v >> 16);
    dest[2] = (uint8_t)(v >> 8);
    dest[3] = (uint8_t)v;
}

static int png_chunk(FILE *file, const char tag[4], const uint8_t *data, unsigned len)
{
    uint8_t field[4];
    be32(field, len);
    if (fwrite(field, 1, 4, file) != 4 || fwrite(tag, 1, 4, file) != 4)
        return 0;
    uLong crc = crc32(0, (const Bytef *)tag, 4);
    if (len) {
        if (fwrite(data, 1, len, file) != len)
            return 0;
        crc = crc32(crc, data, len);
    }
    be32(field, (uint32_t)crc);
    return fwrite(field, 1, 4, file) == 4;
}

static int write_png(const char *path, const struct picker_surface *surface, unsigned divisor)
{
    int width = surface->width / (int)divisor, height = surface->height / (int)divisor;
    size_t png_stride = 1 + (size_t)width * 3, raw_size = png_stride * height;
    uint8_t *raw = malloc(raw_size);
    uLongf compressed_size = compressBound((uLong)raw_size);
    uint8_t *compressed = malloc(compressed_size);
    if (!raw || !compressed) {
        free(raw);
        free(compressed);
        return 0;
    }
    for (int y = 0; y < height; ++y) {
        const uint8_t *upper = surface->pixels + (size_t)y * divisor * surface->stride_bytes;
        const uint8_t *lower = upper + surface->stride_bytes;
        uint8_t *dst = raw + (size_t)y * png_stride;
        *dst++ = 0; /* Unfiltered RGB row. */
        if (divisor == 1) {
            for (int x = 0; x < width; ++x, dst += 3, upper += 4) {
                assert(upper[3] == 255);
                dst[0] = upper[2];
                dst[1] = upper[1];
                dst[2] = upper[0];
            }
        } else {
            /* Average a 2x2 block from the native GOP surface. */
            for (int x = 0; x < width; ++x, dst += 3, upper += 8, lower += 8) {
                assert(upper[3] == 255 && upper[7] == 255 && lower[3] == 255 && lower[7] == 255);
                for (int c = 0; c < 3; ++c)
                    dst[2 - c] = (uint8_t)((upper[c] + upper[4 + c] + lower[c] + lower[4 + c] + 2) / 4);
            }
        }
    }
    int ok = compress2(compressed, &compressed_size, raw, (uLong)raw_size, Z_BEST_COMPRESSION) == Z_OK;
    free(raw);
    FILE *file = ok ? fopen(path, "wb") : NULL;
    if (file) {
        const uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
        uint8_t ihdr[] = {0, 0, 0, 0, 0, 0, 0, 0, 8, 2, 0, 0, 0};
        const uint8_t srgb = 0;
        be32(ihdr, (uint32_t)width);
        be32(ihdr + 4, (uint32_t)height);
        ok = fwrite(signature, 1, sizeof signature, file) == sizeof signature &&
             png_chunk(file, "IHDR", ihdr, sizeof ihdr) && png_chunk(file, "sRGB", &srgb, 1) &&
             png_chunk(file, "IDAT", compressed, (unsigned)compressed_size) &&
             png_chunk(file, "IEND", NULL, 0);
        if (fclose(file))
            ok = 0;
    } else {
        ok = 0;
    }
    free(compressed);
    return ok;
}

static int write_preview(const char *directory, const char *scene, const struct picker_surface *s)
{
    static const char *const suffixes[] = {".png", "-1600x1068.png"};
    for (unsigned i = 0; i < sizeof suffixes / sizeof suffixes[0]; ++i) {
        char path[4096];
        int length = snprintf(path, sizeof path, "%s/uefi-v6-%s%s", directory, scene, suffixes[i]);
        if (length < 0 || (size_t)length >= sizeof path || !write_png(path, s, i + 1))
            return 0;
        puts(path);
    }
    return 1;
}

/* The start menu as tablets have it: the installer writes no Fastboot entry and
 * most have no Windows; a menu built on a computer has every entry. */
enum {
    TABLET = PICKER_AVAIL_MACOS | PICKER_AVAIL_ANDROID | PICKER_AVAIL_UBUNTU,
    TABLET_OPTIONS = PICKER_ALL_OPTIONS & ~(1u << PICKER_FASTBOOT)
};

static const struct {
    const char *name;
    enum picker_item preferred;
    unsigned available, options;
    enum picker_notice notice;
    enum picker_language language;
    int portrait, page;     /* page: open Options; otherwise the menu as it comes up */
    const char *versions[PICKER_VERSIONS];
} scenes[] = {
    {"options-zh", PICKER_MACOS, TABLET, TABLET_OPTIONS, PICKER_NOTICE_NONE, PICKER_CHINESE, 0, 1, {0}},
    {"options-en", PICKER_MACOS, TABLET, TABLET_OPTIONS, PICKER_NOTICE_NONE, PICKER_ENGLISH, 0, 1, {0}},
    {"options-zh-portrait", PICKER_MACOS, TABLET, TABLET_OPTIONS, PICKER_NOTICE_NONE, PICKER_CHINESE, 1, 1, {0}},
    {"options-en-portrait", PICKER_MACOS, TABLET, TABLET_OPTIONS, PICKER_NOTICE_NONE, PICKER_ENGLISH, 1, 1, {0}},
    {"options-all-en", PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, PICKER_NOTICE_NONE, PICKER_ENGLISH, 0, 1, {0}},
    {"options-all-en-portrait", PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, PICKER_NOTICE_NONE, PICKER_ENGLISH, 1, 1, {0}},
    {"start-en", PICKER_MACOS, TABLET, TABLET_OPTIONS, PICKER_NOTICE_NONE, PICKER_ENGLISH, 0, 0, {0}},
    {"failed-zh", PICKER_INSTALLER, TABLET, TABLET_OPTIONS, PICKER_NOTICE_MACOS_INSTALL, PICKER_CHINESE, 0, 0, {0}},
    {"failed-en", PICKER_INSTALLER, TABLET, TABLET_OPTIONS, PICKER_NOTICE_MACOS_INSTALL, PICKER_ENGLISH, 0, 0, {0}},
    {"failed-zh-portrait", PICKER_INSTALLER, TABLET, TABLET_OPTIONS, PICKER_NOTICE_MACOS_INSTALL, PICKER_CHINESE, 1, 0, {0}},
    {"settings-en-portrait", PICKER_ANDROID, PICKER_AVAIL_ANDROID, TABLET_OPTIONS & ~(1u << PICKER_INSTALL), PICKER_NOTICE_SETTINGS, PICKER_ENGLISH, 1, 0, {0}},
    {"version-start-zh", PICKER_MACOS, TABLET, TABLET_OPTIONS, PICKER_NOTICE_NONE, PICKER_CHINESE, 0, 0, {"1.3.12", "1.3.12"}},
    {"version-start-en-portrait", PICKER_ANDROID, TABLET, TABLET_OPTIONS, PICKER_NOTICE_NONE, PICKER_ENGLISH, 1, 0, {"10.23.45-rc1", "1.3.12"}},
    {"version-options-zh", PICKER_MACOS, TABLET, TABLET_OPTIONS, PICKER_NOTICE_NONE, PICKER_CHINESE, 0, 1, {"1.3.12", "10.23.45-rc1"}},
    {"version-failed-en", PICKER_INSTALLER, TABLET, TABLET_OPTIONS, PICKER_NOTICE_MACOS_INSTALL, PICKER_ENGLISH, 0, 0, {"1.3.12", "1.3.13"}},
    {"version-previous-zh", PICKER_MACOS, TABLET, TABLET_OPTIONS, PICKER_NOTICE_MACOS_PREVIOUS, PICKER_CHINESE, 0, 0, {"1.3.11", "1.3.12", "1.3.12"}},
    {"version-previous-en-portrait", PICKER_MACOS, TABLET, TABLET_OPTIONS, PICKER_NOTICE_MACOS_PREVIOUS, PICKER_ENGLISH, 1, 0,
     {"10.23.44-rc2", "1.3.12", "10.23.45-rc1"}}
};

static int render_scenes(const char *directory, struct picker_surface *s)
{
    for (unsigned i = 0; i < sizeof scenes / sizeof scenes[0]; ++i) {
        struct picker_state state;
        picker_init(&state, scenes[i].preferred, scenes[i].available, scenes[i].options, 9000);
        state.notice = scenes[i].notice;
        state.language = scenes[i].language;
        memcpy(state.versions, scenes[i].versions, sizeof state.versions);
        picker_handle(&state, PICKER_TICK, 3200);
        if (scenes[i].page) {
            while (state.selected != PICKER_OPTIONS)
                picker_handle(&state, PICKER_NEXT, 0);
            picker_handle(&state, PICKER_CONFIRM, 0);
        }
        s->width = scenes[i].portrait ? NATIVE_H : NATIVE_W;
        s->height = scenes[i].portrait ? NATIVE_W : NATIVE_H;
        s->stride_bytes = (size_t)s->width * 4;
        char path[4096];
        int length = snprintf(path, sizeof path, "%s/uefi-v6-%s.png", directory, scenes[i].name);
        if (length < 0 || (size_t)length >= sizeof path || !picker_render(s, &state, NULL) || !write_png(path, s, 2))
            return 0;
        puts(path);
    }
    return 1;
}

static int render_previews(const char *directory)
{
    static const char *const names[] = {
        "macos", "hyperos", "ubuntu", "windows", "options", "options-sub"
    };
    struct picker_surface s = {NULL, (size_t)NATIVE_W * NATIVE_H * 4, NATIVE_W * 4, NATIVE_W, NATIVE_H};
    s.pixels = malloc(s.bytes);
    if (!s.pixels)
        return 0;
    struct picker_state state;
    picker_init(&state, PICKER_MACOS, PICKER_AVAIL_ALL, PICKER_ALL_OPTIONS, 9000);
    picker_handle(&state, PICKER_TICK, 3200);
    int ok = 1;
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
        if (!picker_render(&s, &state, NULL) || !write_preview(directory, names[i], &s)) {
            ok = 0;
            break;
        }
        if (!state.in_options)
            picker_handle(&state, state.selected == PICKER_OPTIONS ? PICKER_CONFIRM : PICKER_NEXT, 0);
    }
    ok = ok && render_scenes(directory, &s);
    free(s.pixels);
    return ok;
}

int main(int argc, char **argv)
{
    if (argc > 2) {
        fprintf(stderr, "usage: %s [preview-directory]\n", argv[0]);
        return 2;
    }
    input_tests();
    nav_tests();
    render_tests();
    puts("PASS: picker input, navigation, countdown, clipping, stride, dirty repaint and guards");
    if (argc == 2 && !render_previews(argv[1])) {
        fprintf(stderr, "could not write previews to %s\n", argv[1]);
        return 1;
    }
    return 0;
}
