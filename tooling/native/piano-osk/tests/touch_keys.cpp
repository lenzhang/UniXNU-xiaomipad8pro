// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for where the touch keyboard's keys are and what fingers on them send.
#ifndef HANDS
#define HANDS "../TouchHands.h"
#endif
#include HANDS
#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include <set>
#include <vector>

enum : unsigned { kA = 0x04, kB = 0x05, kShift = 0xe1, kRightShift = 0xe5, kOption = 0xe2, kCommand = 0xe3 };

static unsigned keyOf(unsigned usage) {
    for (unsigned key = 0; key < kTouchKeyCount; ++key)
        if (kTouchKeys[key].usage == usage) return key;
    assert(!"no such key");
    return 0;
}

// The panel: 236.8 x 158.1 mm by its touch descriptor (docs/drivers/touch.md), 1600 x 1068 points at its default scaling.
static void testFingers() {
    const double mm = 236.8 / 1600;
    const float screens[][2] = {{1600, 1068}, {1068, 1600}};
    for (const auto &screen : screens) {
        const float w = screen[0], h = touch_height(w, screen[1]);
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            const TouchRect r = touch_rect(key, kTouchWhole, w, h);
            assert(r.w * mm >= 9 && r.h * mm >= 9);
            // The forms of a letter, as many as have room: on the keyboard, over the letter's row, side by side.
            if (kTouchKeys[key].mac == kTouchNoCode || kTouchKeys[key].row == 0) continue;
            assert(touch_form_room(key, kTouchWhole) >= 8);
            for (unsigned count = 2; count <= touch_form_room(key, kTouchWhole); ++count)
                for (unsigned form = 0; form < count; ++form) {
                    const TouchRect f = touch_form_rect(key, form, count, kTouchWhole, w, h);
                    const TouchRect first = touch_form_rect(key, 0, count, kTouchWhole, w, h);
                    assert(f.x >= -0.01f && f.x + f.w <= w + 0.01f && f.y >= -0.01f && std::fabs(f.y + f.h - r.y) < 0.01f);
                    assert(f.w * mm >= 9 && f.h * mm >= 9 && std::fabs(std::fabs(f.x - first.x) - form * f.w) < 0.01f && first.x == r.x);
                }
        }
    }
    // Split landscape halves on the 1600 x 1068 panel: square keys >= 9 mm, and every letter's forms stay inside its half.
    const float tall = 1068.f, splitH = touch_height(tall, tall);
    for (const TouchPart part : {kTouchLeftHalf, kTouchRightHalf}) {
        const float partW = tall * kTouchPartQuarters[part] / kTouchRowQuarters;
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            const TouchRect r = touch_rect(key, part, partW, splitH);
            if (!r.w) continue;
            assert(r.w * mm >= 9 && r.h * mm >= 9);
            if (kTouchKeys[key].mac == kTouchNoCode || kTouchKeys[key].row == 0) continue;
            const unsigned room = touch_form_room(key, part);
            assert(room >= 4);
            for (unsigned count = 2; count <= room; ++count)
                for (unsigned form = 0; form < count; ++form) {
                    const TouchRect f = touch_form_rect(key, form, count, part, partW, splitH);
                    const TouchRect first = touch_form_rect(key, 0, count, part, partW, splitH);
                    assert(f.x >= -0.01f && f.x + f.w <= partW + 0.01f && f.y >= -0.01f && std::fabs(f.y + f.h - r.y) < 0.01f);
                    assert(f.w * mm >= 9 && std::fabs(std::fabs(f.x - first.x) - form * f.w) < 0.01f && std::fabs(first.x - r.x) < 0.01f);
                }
        }
    }
}

static void testLayout() {
    unsigned quarters[kTouchRows] = {}, row = 0;
    std::set<unsigned> usages;
    for (const TouchKey &key : kTouchKeys) {
        assert(key.row == row || key.row == row + 1);  // touch_rect takes a row's keys to be neighbours in the table
        row = key.row;
        quarters[row] += key.quarters;
        assert(usages.insert(key.usage).second);
        assert((key.name == nullptr) == (key.mac != kTouchNoCode));
    }
    for (unsigned sum : quarters) assert(sum == kTouchRowQuarters);

    const float screens[][2] = {{1600, 1068}, {1068, 1600}, {3200, 2136}, {2136, 3200}, {1066, 712}, {712, 1066}};
    for (const auto &screen : screens) {
        const float w = screen[0], h = touch_height(w, screen[1]);
        assert(h > 0 && h <= screen[1] * 0.4f);
        // In portrait there is room for square keys.
        if (w < screen[1]) assert(std::fabs(h / kTouchRows - w * 4 / kTouchRowQuarters) < 0.01f);
        double area = 0;
        for (unsigned a = 0; a < kTouchKeyCount; ++a) {
            const TouchRect r = touch_rect(a, kTouchWhole, w, h);
            assert(r.x >= 0 && r.y >= 0 && r.x + r.w <= w + 0.01f && r.y + r.h <= h + 0.01f);
            area += double(r.w) * r.h;
            assert(touch_hit(r.x + r.w / 2, r.y + r.h / 2, kTouchWhole, w, h) == a);
            for (unsigned b = 0; b < a; ++b) {
                const TouchRect o = touch_rect(b, kTouchWhole, w, h);
                assert(r.x + 0.01f >= o.x + o.w || o.x + 0.01f >= r.x + r.w || r.y + 0.01f >= o.y + o.h || o.y + 0.01f >= r.y + r.h);
            }
        }
        // As much as the keyboard and no overlap: no gap either.
        assert(std::fabs(area / (double(w) * h) - 1) < 1e-4);
        assert(touch_hit(-1, h / 2, kTouchWhole, w, h) == kTouchKeyCount && touch_hit(w / 2, h, kTouchWhole, w, h) == kTouchKeyCount);
    }
}

// The halves have every key of the whole between them and only the space bar twice, each as large as every other.
static void testHalves() {
    const float cell = 1240.f / kTouchRowQuarters, h = touch_height(1240, 1240);
    assert(h == 400);
    unsigned both = 0;
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        const TouchRect whole = touch_rect(key, kTouchWhole, 1240, h);
        float width = 0;
        unsigned parts = 0;
        for (const TouchPart part : {kTouchLeftHalf, kTouchRightHalf}) {
            const float w = cell * kTouchPartQuarters[part];
            const TouchRect r = touch_rect(key, part, w, h);
            if (!r.w) continue;
            ++parts;
            width += r.w;
            assert(r.x > -0.01f && r.x + r.w < w + 0.01f && r.y == whole.y && r.h == whole.h);
            assert(touch_hit(r.x + r.w / 2, r.y + r.h / 2, part, w, h) == key);
        }
        assert(std::fabs(width - whole.w) < 0.01f);
        both += parts == 2;
        assert(parts == 1 || (parts == 2 && kTouchKeys[key].usage == kTouchSpace));
    }
    assert(both == 1);
    // Left and right edges are straight, the inner ones follow the keys: past them is nothing.
    const float left = cell * kTouchPartQuarters[kTouchLeftHalf], right = cell * kTouchPartQuarters[kTouchRightHalf];
    const unsigned leftOf[] = {0x23, 0x17, 0x0a, 0x05, kTouchSpace}, rightOf[] = {0x24, 0x1c, 0x0b, 0x11, kTouchSpace};
    for (unsigned row = 0; row < kTouchRows; ++row) {
        const float y = h * (row + 0.5f) / kTouchRows;
        assert(kTouchKeys[touch_hit(0, y, kTouchLeftHalf, left, h)].row == row);
        assert(kTouchKeys[touch_hit(right - 1, y, kTouchRightHalf, right, h)].row == row);
        assert(touch_hit(cell * kTouchCut[row] - 1, y, kTouchLeftHalf, left, h) == keyOf(leftOf[row]));
        assert(touch_hit(cell * (kTouchCut[row] - kTouchPartStart[kTouchRightHalf]) + 1, y, kTouchRightHalf, right, h) == keyOf(rightOf[row]));
    }
    assert(touch_hit(left - 1, h * 0.3f, kTouchLeftHalf, left, h) == kTouchKeyCount);
}

// The input bits the descriptor declares, and a usage in them at the place the report has it.
static void testDescriptor() {
    unsigned size = 0, count = 0, input = 0, output = 0;
    for (unsigned i = 0; i < sizeof(kTouchDescriptor);) {
        const uint8_t item = kTouchDescriptor[i], length = item & 3;
        const uint8_t value = length ? kTouchDescriptor[i + 1] : 0;
        if ((item & 0xfc) == 0x74) size = value;
        if ((item & 0xfc) == 0x94) count = value;
        if ((item & 0xfc) == 0x80) input += size * count;
        if ((item & 0xfc) == 0x90) output += size * count;
        i += 1 + length;
    }
    assert(input == 8 * sizeof(TouchReport) && sizeof(TouchReport) == 13 && output == 8);
    for (const TouchKey &key : kTouchKeys)
        assert(key.usage < 8 * sizeof(TouchReport::keys) || (key.usage >= kTouchModifiers && key.usage < kTouchModifiers + 8) ||
               key.usage >= kTouchGlobe);
}

// Fingers on the keys, and the reports they sent.
struct Hands {
    TouchState state = {};
    std::vector<TouchReport> sent;

    void take(TouchReports out) {
        assert(out.count <= 3);
        for (unsigned i = 0; i < out.count; ++i) {
            // A modifier and a key never change together: which came first would be the system's guess.
            const TouchReport before = sent.empty() ? TouchReport{} : sent.back(), &after = out.report[i];
            const bool keys = memcmp(before.keys, after.keys, sizeof(after.keys)) || before.fn != after.fn;
            assert(keys != (before.modifiers != after.modifiers));
            sent.push_back(after);
        }
        assert(sent.empty() || !memcmp(&sent.back(), &state.now, sizeof(state.now)));
    }
    void down(unsigned usage) { take(touch_down(&state, keyOf(usage))); }
    void up(unsigned usage, bool tapped = true) { take(touch_up(&state, keyOf(usage), tapped)); }
    void tap(unsigned usage) { down(usage), up(usage); }
    bool has(unsigned usage) const {
        const TouchReport &r = state.now;
        return usage >= kTouchModifiers ? r.modifiers >> (usage - kTouchModifiers) & 1 : r.keys[usage / 8] >> usage % 8 & 1;
    }
    bool idle() const { return !state.now.modifiers && !state.now.fn && !memcmp(state.now.keys, TouchReport{}.keys, 11); }
};

static void testKeys() {
    Hands h;
    // The second key goes down before the first lifts, as in fast typing.
    h.down(kA), h.down(kB);
    assert(h.has(kA) && h.has(kB));
    h.up(kA);
    assert(!h.has(kA) && h.has(kB));
    h.up(kB);
    assert(h.idle() && h.sent.size() == 4);

    // A second finger on a key that is down types it again, and the key is up when both have lifted.
    h.sent.clear();
    h.down(kA), h.down(kA);
    assert(h.sent.size() == 3 && h.has(kA));
    h.up(kA);
    assert(h.has(kA));
    h.up(kA);
    assert(h.idle());

    h.down(kTouchGlobe);
    assert(h.state.now.fn == 1);
    h.up(kTouchGlobe);
    assert(h.idle());
}

static void testTappedModifiers() {
    Hands h;
    // For one key, up to its lift.
    h.tap(kShift);
    assert(h.has(kShift));
    h.down(kA);
    assert(h.has(kShift));
    h.up(kA);
    assert(h.idle());

    // The next key goes down first: without the shift.
    h.tap(kShift), h.down(kA), h.down(kB);
    assert(!h.has(kShift) && h.has(kA) && h.has(kB));
    h.up(kA), h.up(kB);
    assert(h.idle());

    // Two of them for the same key.
    h.tap(kCommand), h.tap(kShift);
    assert(h.has(kCommand) && h.has(kShift));
    h.tap(kA);
    assert(h.idle());

    // Tapped again: not for the next key, and an application that counts presses sees two.
    h.sent.clear();
    h.tap(kShift), h.tap(kShift);
    assert(h.idle() && h.sent.size() == 4);
    for (unsigned i = 0; i < 4; ++i) assert(h.sent[i].modifiers == (i % 2 ? 0 : 2));
    // A tapped one that is then held belongs to the finger.
    h.tap(kShift), h.down(kShift), h.tap(kA), h.tap(kB);
    assert(h.has(kShift));
    h.up(kShift);
    assert(h.idle());

    // The Globe key and caps lock are not the next key.
    h.tap(kShift), h.tap(kTouchGlobe), h.tap(kTouchCapsLock);
    assert(h.has(kShift));
    h.tap(kA);
    assert(h.idle());
}

static void testHeldModifiers() {
    Hands h;
    h.down(kShift), h.tap(kA), h.tap(kB);
    assert(h.has(kShift));
    h.up(kShift);  // short, but a key went down with it
    assert(h.idle());

    h.down(kShift), h.up(kShift, false);
    assert(h.idle());

    // Each shift is its own.
    h.down(kShift), h.down(kRightShift), h.up(kShift, false);
    assert(!h.has(kShift) && h.has(kRightShift));
    h.up(kRightShift, false);
    assert(h.idle());

    // One held, one tapped: the tapped one goes with the key, the held one stays.
    h.down(kOption), h.tap(kShift), h.tap(kA);
    assert(h.has(kOption) && !h.has(kShift));
    h.up(kOption);
    assert(h.idle());
}

static void testRelease() {
    Hands h;
    h.down(kShift), h.down(kA);
    const TouchReport none = {};
    TouchReports out = touch_release(&h.state);
    assert(out.count == 1 && !memcmp(&out.report[0], &none, sizeof(none)) && h.idle());
    // Nothing more to say, also when the fingers that were on the keys lift.
    assert(touch_release(&h.state).count == 0);
    assert(touch_up(&h.state, keyOf(kA), true).count == 0 && touch_up(&h.state, keyOf(kShift), true).count == 0 && h.idle());
}

static void testShortcut() {
    TouchReport out[4];
    touch_shortcut(0x0a, 0x20, out);   // Shift, Command and 3
    Hands h;
    for (const TouchReport &report : out) {
        h.state.now = report;
        h.take({{report}, 1});
        assert(h.has(0x20) == (&report == &out[1]));
        assert((h.has(kShift) && h.has(kCommand)) == (&report != &out[3]));
    }
    assert(h.idle());
}

// What the system types from the reports: the keys that go down, each with the modifiers of that moment.
struct Typist {
    TouchHands hands = {};
    TouchReport last = {};
    std::vector<unsigned> typed;  // usage | modifiers << 8

    void take(const TouchQueue &q) {
        assert(q.count <= sizeof(q.report) / sizeof(*q.report));
        for (unsigned i = 0; i < q.count; ++i) {
            const TouchReport &r = q.report[i];
            const bool keys = memcmp(last.keys, r.keys, sizeof(r.keys)) || last.fn != r.fn;
            assert(keys != (last.modifiers != r.modifiers));
            for (unsigned usage = 0; usage < 88; ++usage)
                if (r.keys[usage / 8] >> usage % 8 & 1 && !(last.keys[usage / 8] >> usage % 8 & 1)) typed.push_back(usage | r.modifiers << 8);
            last = r;
        }
        assert(!memcmp(&last, &hands.state.now, sizeof(last)));
    }
    void down(unsigned usage, bool holds = false) { take(touch_press(&hands, keyOf(usage), 800, 400, holds || usage == kTouchSpace)); }
    void up(unsigned usage, bool tapped = true, const TouchStroke *s = nullptr, unsigned n = 0) { take(touch_lift(&hands, keyOf(usage), tapped, s, n)); }
    void move(unsigned usage, float x, float y) { take(touch_move(&hands, keyOf(usage), kTouchWhole, x, y, 1600, 427)); }
    std::vector<unsigned> all() { std::vector<unsigned> t; t.swap(typed); return t; }
    bool idle() const { const TouchReport none = {}; return !memcmp(&last, &none, sizeof(none)); }
};
using Text = std::vector<unsigned>;
static const unsigned kUp = 2 << 8;  // left shift

static void testSpace() {
    Typist t;
    t.down(kTouchSpace);
    assert(t.typed.empty() && touch_is_on(&t.hands, keyOf(kTouchSpace)));
    t.up(kTouchSpace);
    assert(t.all() == Text({kTouchSpace}) && t.idle() && !touch_is_on(&t.hands, keyOf(kTouchSpace)));
    // The next letter comes before the space's finger lifts, and the last one's lifts after it came.
    t.down(kA), t.down(kTouchSpace), t.down(kB), t.up(kA), t.up(kTouchSpace), t.up(kB);
    assert(t.all() == Text({kA, kTouchSpace, kB}) && t.idle());
    // Command is still down when the space comes, and lifts first.
    t.down(kCommand), t.down(kTouchSpace), t.up(kCommand), t.up(kTouchSpace);
    assert(t.all() == Text({kTouchSpace | 8 << 8}) && t.idle());
    // Tapped before it, and two fingers in turn on the bar.
    t.down(kShift), t.up(kShift), t.down(kTouchSpace), t.up(kTouchSpace), t.down(kTouchSpace), t.down(kTouchSpace), t.up(kTouchSpace), t.up(kTouchSpace);
    assert(t.all() == Text({kTouchSpace | kUp, kTouchSpace, kTouchSpace}) && t.idle());
}

static void testCursor() {
    Typist t;
    t.down(kTouchSpace), t.move(kTouchSpace, 803, 400);
    t.take(touch_held(&t.hands, 0));
    assert(t.hands.kind == TOUCH_CURSOR && t.typed.empty());
    const float row = 427.0f / kTouchRows;
    t.move(kTouchSpace, 803 + row / 7 * 3.5f, 400);
    assert(t.all() == Text({kTouchRight, kTouchRight, kTouchRight}));
    t.move(kTouchSpace, 803 + row / 7 * 1.5f, 400);  // back by two from where it is: one is still owed
    assert(t.all() == Text({kTouchLeft}));
    t.move(kTouchSpace, 803 + row / 7 * 2, 400 + row / 3 * 1.1f);
    assert(t.all() == Text({kTouchDown}));
    // A long way comes in parts and is not lost.
    t.move(kTouchSpace, 803 + row / 7 * 12.5f, 400 + row / 3);
    assert(t.typed.size() == kTouchCursorSteps);
    t.move(kTouchSpace, 803 + row / 7 * 12.5f, 400 + row / 3);
    assert(t.all().size() == 10);
    // The rest of the hand comes to lie on the keys.
    t.down(kA), t.up(kA), t.up(kTouchSpace);
    assert(t.all().empty() && t.idle() && t.hands.kind == TOUCH_NO_HOLD);
    // With shift tapped before it the arrows select, and the shift is over with the finger.
    t.down(kShift), t.up(kShift), t.down(kTouchSpace), t.take(touch_held(&t.hands, 0)), t.move(kTouchSpace, 800 + row / 7 * 1.5f, 400), t.up(kTouchSpace);
    assert(t.all() == Text({kTouchRight | kUp}) && t.idle());
}

static void testForms() {
    const unsigned e = 0x08;
    const TouchStroke acute[2] = {{e, 4}, {e, 0}};
    Typist t;
    // Held and lifted where it is: the letter, once.
    t.down(e, true), t.take(touch_held(&t.hands, 5));
    assert(t.hands.kind == TOUCH_ALTERNATES && t.idle());
    t.up(e, false, acute, 2);
    assert(t.all() == Text({e}) && t.hands.kind == TOUCH_NO_HOLD);
    // The finger goes to the third form; the letter goes and the form comes, though shift was tapped for the letter.
    t.down(kShift), t.up(kShift), t.down(e, true), t.take(touch_held(&t.hands, 5));
    const TouchRect third = touch_form_rect(keyOf(e), 2, 5, kTouchWhole, 1600, 427);
    t.move(e, third.x + 1, third.y + 1);
    assert(t.hands.chosen == 2);
    t.move(e, 1599, 0);
    assert(t.hands.chosen == 4);
    t.move(e, 0, 0);
    assert(t.hands.chosen == 0);
    t.move(e, third.x + 1, 400);
    t.up(e, false, acute, 2);
    assert(t.all() == Text({e | kUp, kTouchDelete, e | 4 << 8, e}) && t.idle());
    // Nothing to choose from: the key stays down and repeats.
    t.down(kB, true), t.take(touch_held(&t.hands, 1));
    assert(!t.idle() && t.hands.kind == TOUCH_NO_HOLD);
    t.up(kB, false);
    assert(t.all() == Text({kB}) && t.idle());
    // Another letter while the forms are up: they close and it is typed.
    t.down(e, true), t.take(touch_held(&t.hands, 5)), t.move(e, third.x + 1, 0), t.down(kA), t.up(e, false, acute, 2), t.up(kA);
    assert(t.all() == Text({e, kA}) && t.idle());
}

static void testFlicks() {
    const unsigned q = 0x14, a = 0x04, w = 0x1a;
    const TouchStroke digit1[1] = {{0x1e, 0}};
    const TouchStroke atSign[1] = {{0x1f, 0x02}};  // Shift + 2
    Typist t;

    // 1. Downward flick on top-row Q -> releases 'q', enters TOUCH_FLICK, and lifting deletes 'q' and types '1'.
    t.down(q, true);
    touch_arm_flick(&t.hands, true);
    assert(t.hands.kind == TOUCH_WAITS && !t.idle());
    t.move(q, 804, 452);  // the key is 85.4 points high, three fifths of it 51.2
    assert(t.hands.kind == TOUCH_FLICK && t.idle());
    t.up(q, true, digit1, 1);
    assert(t.all() == Text({q, kTouchDelete, 0x1e}) && t.idle() && t.hands.kind == TOUCH_NO_HOLD);

    // 2. Natural angled thumb flick (~48 deg, dx = 48, dy = 53) on A -> '@' succeeds forgivingly and leaves modifiers clean.
    t.down(a, true);
    touch_arm_flick(&t.hands, true);
    t.move(a, 848, 453);
    assert(t.hands.kind == TOUCH_FLICK && t.idle());
    t.up(a, true, atSign, 1);
    assert(t.all() == Text({a, kTouchDelete, 0x1f | kUp}) && t.idle());

    // 3. Predominantly sideways movement (dx = 80, dy = 53 -> dy < |dx| * 0.72) is NOT a downward flick.
    t.down(w, true);
    touch_arm_flick(&t.hands, true);
    t.move(w, 880, 453);
    assert(t.hands.kind == TOUCH_WAITS && !t.idle());
    t.up(w, true, digit1, 1);
    assert(t.all() == Text({w}) && t.idle());

    // 4. Pausing long enough for alternates (chosen == 0) then pulling downward still transitions smoothly to TOUCH_FLICK.
    const unsigned e = 0x08;
    const TouchStroke digit3[1] = {{0x20, 0}};
    t.down(e, true);
    touch_arm_flick(&t.hands, true);
    t.take(touch_held(&t.hands, 5));
    assert(t.hands.kind == TOUCH_ALTERNATES && t.hands.chosen == 0);
    t.move(e, 804, 452);
    assert(t.hands.kind == TOUCH_FLICK && t.idle());
    t.up(e, false, digit3, 1);
    assert(t.all() == Text({e, kTouchDelete, 0x20}) && t.idle());

    // 5. Sliding back by more than half the way cancels an in-progress flick cleanly; less does not.
    t.down(q, true);
    touch_arm_flick(&t.hands, true);
    t.move(q, 800, 454);
    assert(t.hands.kind == TOUCH_FLICK && t.idle());
    t.move(q, 800, 427);
    assert(t.hands.kind == TOUCH_FLICK);
    t.move(q, 800, 425);
    assert(t.hands.kind == TOUCH_NO_HOLD && t.idle());
    t.up(q, false, digit1, 1);
    assert(t.all() == Text({q}) && t.idle());

    // 6. Unarmed press (e.g. modifier chord or non-flick key) ignores downward motion.
    t.down(q, true);
    touch_arm_flick(&t.hands, false);
    t.move(q, 800, 460);
    assert(t.hands.kind == TOUCH_WAITS && !t.idle());
    t.up(q, true, digit1, 1);
    assert(t.all() == Text({q}) && t.idle());
}

// Fingers as a touch panel reports them: one place every 1/240 s, a little off each time. A finger lands, stays 30 to 180 ms and lifts.
// While it lifts its contact rolls, mostly toward the hand, which is down the screen, by up to 3.5 mm. Typing fast, the next
// finger is down before this one is up, often by the other thumb. None of that may give a key's second character, on any keyboard;
// a pull down over the key always does.
static void testTraces() {
    // The last one: at "1800 x 1202" the floating keyboard's keys are the smallest there are, in millimetres.
    struct { const char *name; float w, h; TouchPart part; double wide = 1600; } boards[] = {
        {"landscape", 1600, touch_height(1600, 1068), kTouchWhole},
        {"portrait", 1068, touch_height(1068, 1600), kTouchWhole},
        {"left half", 1068.f * 33 / 62, touch_height(1068, 1068), kTouchLeftHalf},
        {"right half", 1068.f * 32 / 62, touch_height(1068, 1068), kTouchRightHalf},
        {"floating", 410, 219, kTouchWhole},
        {"floating, more space", 410, 219, kTouchWhole, 1800},
    };
    const TouchStroke second[1] = {{0x1e, 0}};  // 1
    struct Finger { unsigned usage; float x, y, slant, roll; int lands, lifts; bool pulls; };
    unsigned taps = 0, pulls = 0, overlaps = 0;
    double farthest = 0;
    for (const auto &b : boards) {
        const double ptPerMm = b.wide / 236.8;
        std::mt19937 dice(580);
        auto between = [&](double lo, double hi) { return lo + (hi - lo) * (dice() / 4294967295.0); };
        std::vector<unsigned> letters;
        for (unsigned key = 0; key < kTouchKeyCount; ++key)
            if (kTouchKeys[key].usage >= 0x04 && kTouchKeys[key].usage <= 0x1d && touch_rect(key, b.part, b.w, b.h).w > 0) letters.push_back(key);
        for (int round = 0; round < 200; ++round) {
            // Fifteen letters: 60 to 200 ms from one to the next, each finger down for 30 to 180 ms.
            std::vector<Finger> text;
            Text want;
            int at = 0, last = 0;
            for (int n = 0; n < 15; ++n) {
                unsigned key = letters[dice() % letters.size()];
                // Two fingers on one key are two boards' matter (touch_keyboard.m): here the key is free when it is pressed again.
                while (!text.empty() && kTouchKeys[key].usage == text.back().usage) key = letters[dice() % letters.size()];
                const TouchRect r = touch_rect(key, b.part, b.w, b.h);
                const bool pull = dice() % 10 == 0;
                Finger f = {};
                f.usage = kTouchKeys[key].usage;
                f.x = r.x + r.w * (float)between(0.1, 0.9), f.y = r.y + r.h * (float)between(0.1, 0.9);
                f.pulls = pull;
                f.roll = (float)(pull ? std::max(8.0 * b.h / kTouchRows / 85.4, 4.6) * between(1, 1.6) : between(-1, 3.5));
                f.slant = (float)between(-0.9, 0.9);  // sideways for each mm down
                // A pull is made alone, as a deliberate gesture is: it starts when the others are up and ends before the next.
                f.lands = pull ? std::max(at, last) + 5 : at;
                for (const Finger &o : text) if (o.usage == f.usage && o.lifts >= f.lands) f.lands = o.lifts + 1;
                f.lifts = f.lands + (int)between(pull ? 20 : 7, 43);
                if (f.lands < last) ++overlaps;
                last = std::max(last, f.lifts);
                at = (pull ? last + 5 : f.lands + (int)between(14, 48));
                text.push_back(f);
                want.push_back(f.usage);
                if (pull) want.push_back(kTouchDelete), want.push_back(0x1e), ++pulls;
                else ++taps, farthest = std::max(farthest, std::fabs((double)f.roll));
            }
            Typist t;
            for (int now = 0; now <= last; ++now)
                for (const Finger &f : text) {
                    const unsigned key = keyOf(f.usage);
                    if (now == f.lands) {
                        t.take(touch_press(&t.hands, key, f.x, f.y, true));
                        touch_arm_flick(&t.hands, true);
                    } else if (now > f.lands && now < f.lifts) {
                        // A tap stays and then rolls in its last 30 ms; a pull takes its whole time.
                        const int from = f.pulls ? f.lands : std::max(f.lands, f.lifts - 8);
                        const double part = now <= from ? 0 : double(now - from) / (f.lifts - 1 - from);
                        const double down = (f.roll * part + between(-0.15, 0.15)) * ptPerMm, side = f.slant * down;
                        t.take(touch_move(&t.hands, key, b.part, f.x + (float)side, f.y + (float)down, b.w, b.h));
                    } else if (now == f.lifts) {
                        t.take(touch_lift(&t.hands, key, true, second, 1));
                    }
                }
            const Text got = t.all();
            if (got != want) std::fprintf(stderr, "%s, round %d: a tap gave a second character or a pull gave none\n", b.name, round);
            assert(got == want && t.idle());
        }
    }
    assert(taps > 10000 && pulls > 1000 && overlaps > 3000 && farthest > 3.4);
    std::printf("  traces: %u taps (%u before the finger before was up, rolling up to %.1f mm) gave their letters, %u pulls their symbols\n",
                taps, overlaps, farthest, pulls);
}

// Ten fingers, each key down until some later one, in every overlap: what is typed is what was pressed, in that order.
static void testTenFingers() {
    std::mt19937 dice(1226);
    std::vector<unsigned> letters;
    for (const TouchKey &key : kTouchKeys)
        if (key.mac != kTouchNoCode || key.usage == kTouchSpace) letters.push_back(key.usage);
    for (int round = 0; round < 500; ++round) {
        Typist t;
        Text pressed;
        std::vector<unsigned> fingers;
        for (int n = 0; n < 200; ++n) {
            while (fingers.size() == 10 || (!fingers.empty() && dice() % 2)) {
                const size_t which = dice() % fingers.size();
                t.up(fingers[which], dice() % 2);
                fingers.erase(fingers.begin() + (long)which);
            }
            const unsigned usage = dice() % 6 ? letters[dice() % letters.size()] : unsigned(kTouchSpace);
            t.down(usage, true);
            pressed.push_back(usage), fingers.push_back(usage);
        }
        while (!fingers.empty()) t.up(fingers.back()), fingers.pop_back();
        assert(t.typed == pressed && t.idle());
    }
}

int main() {
    testLayout();
    testHalves();
    testFingers();
    testDescriptor();
    testKeys();
    testTappedModifiers();
    testHeldModifiers();
    testRelease();
    testShortcut();
    testSpace();
    testCursor();
    testForms();
    testFlicks();
    testTraces();
    testTenFingers();
    std::puts("touch keys PASS");
    return 0;
}
