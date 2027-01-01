// SPDX-License-Identifier: GPL-2.0-or-later
// The two strokes of pen-strokes.sh and what a picture of them says. No system calls: tests/strokes_host.cpp runs it on the Mac.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

// The writing area, in panel pixels from its top left corner: stroke A on the left, stroke B on the right, bare paper between them.
enum { AREA_W = 1500, AREA_H = 520, BOX_W = 680, GAP_X = 710, GAP_W = 80, B_X = 800, LEGS = 6, LEG_W = 90, PEN_FORCE = 3000,
       // B stops moving five times, tip down: a still screen can be read, and B is still being written. Shorter than the hold that makes a shape.
       HOVER_MS = 60, TIP_MS = 20, LEG_A_MS = 110, LEG_B_MS = 130, STILL_MS = 350, BETWEEN_MS = 250,
       B_DOWN_MS = HOVER_MS + TIP_MS + LEGS * LEG_A_MS + HOVER_MS + BETWEEN_MS + TIP_MS,
       B_UP_MS = B_DOWN_MS + LEGS * LEG_B_MS + (LEGS - 1) * STILL_MS, SCRIPT_MS = B_UP_MS + HOVER_MS };

static inline int leg_x(int left, int leg) { return left + 70 + leg * LEG_W; }
static inline int leg_y(int top, int leg) { return top + (leg % 2 ? 400 : 120); }

// For machdep.piano_touch_inject (package/PianoTouch/TouchInject.h). The length, or -1 when it does not fit.
static inline int strokes_script(char *out, size_t size, int x, int y)
{
    size_t n = 0;
#define PUT(...) do { int k = snprintf(out + n, size - n, __VA_ARGS__); if (k < 0 || (size_t)k >= size - n) return -1; n += (size_t)k; } while (0)
    for (int s = 0; s < 2; ++s) {
        const int left = x + (s ? B_X : 0);
        PUT("%s%d:p%d,%d", s ? " " : "", s ? BETWEEN_MS : HOVER_MS, leg_x(left, 0), leg_y(y, 0));
        PUT(" %d:p%d,%d,%d", TIP_MS, leg_x(left, 0), leg_y(y, 0), PEN_FORCE);
        for (int i = 1; i <= LEGS; ++i) {
            PUT(" %d:p%d,%d,%d", s ? LEG_B_MS : LEG_A_MS, leg_x(left, i), leg_y(y, i), PEN_FORCE);
            if (s && i < LEGS)
                PUT(" %d:p%d,%d,%d", STILL_MS, leg_x(left, i), leg_y(y, i), PEN_FORCE);
        }
        PUT(" %d:p%d,%d", HOVER_MS, leg_x(left, LEGS), leg_y(y, LEGS));
    }
#undef PUT
    return (int)n;
}

typedef struct {
    bool taken;
    double from, to;   // ms after the pen's script began
    int paper;         // brightness of the bare paper, 0 to 255
    int ink_a, ink_b;  // pixels of each box that are not the paper's color
} Picture;

// pixels: AREA_W x AREA_H, red green blue and one unused byte.
static inline Picture look_at(const uint8_t *pixels)
{
    Picture p = {.taken = true};
    int paper[3];
    for (int c = 0; c < 3; ++c) {
        int count[256] = {0}, n = 0, v = 0;
        for (int y = 40; y < 480; ++y)
            for (int x = GAP_X; x < GAP_X + GAP_W; ++x) ++count[pixels[(y * AREA_W + x) * 4 + c]];
        while ((n += count[v]) < 440 * GAP_W / 2) ++v;
        paper[c] = v;
    }
    p.paper = (paper[0] * 54 + paper[1] * 183 + paper[2] * 19) / 256;
    for (int y = 40; y < 480; ++y)
        for (int x = 20; x < AREA_W; ++x) {
            const int in_b = x >= B_X;
            if (!in_b && x >= BOX_W) continue;
            const uint8_t *q = pixels + (y * AREA_W + x) * 4;
            if (abs(q[0] - paper[0]) > 40 || abs(q[1] - paper[1]) > 40 || abs(q[2] - paper[2]) > 40) ++*(in_b ? &p.ink_b : &p.ink_a);
        }
    return p;
}

enum { A_STAYS = 0, A_VANISHES = 1, NO_WORD = 2 };

// During B: pictures begun and finished while its tip was down, its first 150 ms left out. One line of words on standard output.
static inline int judge(const char *source, Picture before, const Picture *all, int count, Picture after)
{
    int during = 0, gone = 0, changed = 0, least = before.taken ? INT32_MAX : 0, most_b = 0, paper = before.paper;
    for (int i = 0; i < count; ++i) {
        if (!all[i].taken || all[i].from < B_DOWN_MS + 150 || all[i].to > B_UP_MS - 30) continue;
        ++during;
        gone += all[i].ink_a < after.ink_a * 8 / 10;
        if (abs(all[i].paper - before.paper) > 40) ++changed, paper = all[i].paper;
        if (all[i].ink_a < least) least = all[i].ink_a;
        if (all[i].ink_b > most_b) most_b = all[i].ink_b;
    }
    const char *why = !before.taken || !after.taken ? "no picture from this source"
        : before.ink_a > 300 || before.ink_b > 300 ? "the area was not empty before: start with a new drawing"
        : after.ink_a < 1500 || after.ink_b < 1500 ? "the finished strokes are not in its last picture: nothing was drawn, or this source cannot see the note"
        : !during ? "no picture while B was written" : NULL;
    if (!why && !changed && most_b < 300) why = "its pictures do not show B while it is written";
    if (why) {
        printf("NO WORD  %s: %s (A %d and B %d pixels at the end)\n", source, why, after.ink_a, after.ink_b);
        return NO_WORD;
    }
    printf("%s  %s: A has %d pixels; while B was written at least %d; gone in %d of %d pictures; the paper (brightness %d) ",
           gone || changed ? "FAIL" : "PASS", source, after.ink_a, least, gone, during, before.paper);
    if (changed) printf("was %d in %d of them\n", paper, changed);
    else printf("stayed\n");
    return gone || changed ? A_VANISHES : A_STAYS;
}
