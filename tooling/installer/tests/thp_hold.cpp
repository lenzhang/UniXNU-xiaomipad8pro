// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// patches/piano-thp-hold.patch on made-up frames (test_thp_hold.py): the finger processor as piano-thp-live runs it, 120 frames a second, then
// the interface's own reading of what it reports. A finger is 3 x 3 nodes, as in the port's tests: H in the middle, H / 2 and H / 4 around it.
#include "processor.hpp"
#include "input_map.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <set>
#include <vector>

namespace {
constexpr uint64_t kFrameNs = 8333333;

struct Finger {
    int row, column, height;
};

nvt::Calibration calibration() {   // the panel: 2136 x 3200 pixels, in tenths
    nvt::Calibration value{};
    for (int row = 0; row < nvt::kRows; ++row)
        value.row_map[row] = (2 * row + 1) * 2136 / (2 * nvt::kRows);
    for (int column = 0; column < nvt::kColumns; ++column)
        value.column_map[column] = (2 * column + 1) * 3200 / (2 * nvt::kColumns);
    value.row_maximum = 21360;
    value.column_maximum = 32000;
    value.edge_size = 100;
    value.edge_base = value.edge_gain = 1000;
    return value;
}

struct Glass {
    nvt::FingerProcessor processor{calibration()};
    touch_state_t ui{};
    int frames = 0;
    std::set<int> ids;
    std::vector<nvt::Slot> slots;
    std::array<int, nvt::kFingerSlots> id;
    std::vector<touch_point_t> presses;   // what the interface takes for taps
    int pressed = 0;

    Glass() {
        id.fill(-1);
        touch_range(&ui, 0, 31999, 0, 21359, 3200, 2136);
        show({}, 2);
    }

    void show(std::initializer_list<Finger> fingers, int mode = 4) { show(std::vector<Finger>(fingers), mode); }

    void show(const std::vector<Finger> &fingers, int mode = 4) {
        nvt::FingerFrame frame{uint16_t(frames), uint8_t(mode), {}};
        frame.matrix.fill(10000);
        for (const Finger &finger : fingers)
            for (int y = -1; y <= 1; ++y)
                for (int x = -1; x <= 1; ++x)
                    frame.matrix[(finger.row + y) * nvt::kColumns + finger.column + x] += finger.height >> (abs(x) + abs(y));
        const uint64_t now = 1000000000 + ++frames * kFrameNs;
        const auto update = processor.feed(frame, now);
        slots = update.result ? update.result->slots : std::vector<nvt::Slot>{};
        // UInputTouch::report: who is gone first, then who is there.
        const uint32_t ms = uint32_t(now / 1000000);
        auto event = [&](int type, int code, int value) { touch_feed(&ui, uint16_t(type), uint16_t(code), value, ms); };
        std::array<int, nvt::kFingerSlots> seen;
        seen.fill(-1);
        for (const auto &slot : slots)
            seen[slot.number] = slot.tracking_id;
        for (int number = 0; number < nvt::kFingerSlots; ++number)
            if (id[number] >= 0 && seen[number] < 0) {
                event(EV_ABS, ABS_MT_SLOT, number);
                event(EV_ABS, ABS_MT_TRACKING_ID, -1);
            }
        for (const auto &slot : slots) {
            ids.insert(slot.tracking_id);
            event(EV_ABS, ABS_MT_SLOT, slot.number);
            if (id[slot.number] != slot.tracking_id)
                event(EV_ABS, ABS_MT_TRACKING_ID, slot.tracking_id);
            event(EV_ABS, ABS_MT_POSITION_X, slot.contact.x);
            event(EV_ABS, ABS_MT_POSITION_Y, slot.contact.y);
        }
        event(EV_SYN, SYN_REPORT, 0);
        id = seen;
        touch_point_t at;
        int down, more = 1;
        while (more) {
            touch_pull(&ui, &at, &down, &more);
            if (down && !pressed)
                presses.push_back(at);
            pressed = down;
        }
    }

    void hold(int count, std::initializer_list<Finger> fingers) {
        while (count--)
            show(fingers);
    }

    // Frames without a finger until no contact is left.
    int lift() {
        int count = 0;
        while (++count < 50) {
            show({});
            if (slots.empty())
                break;
        }
        return count;
    }
};

int failures = 0;
void expect(bool right, const char *what, int got) {
    std::printf("%s: %s (%d)\n", right ? "ok" : "WRONG", what, got);
    failures += !right;
}
}

int main() {
    {   // GitHub issue #55: one press, its peak below 220 for a few frames and gone for one or two, again and again
        Glass g;
        for (int dip : {210, 160, 0, 190}) {
            g.hold(6, {{20, 30, 320}});
            g.hold(2, {{20, 30, dip}});
        }
        g.hold(6, {{20, 30, 320}});
        g.hold(8, {{20, 30, 200}});
        g.hold(6, {{20, 30, 320}});
        g.lift();
        expect(g.ids.size() == 1, "one press with weak frames is one contact", int(g.ids.size()));
        expect(g.presses.size() == 1, "and one tap for the interface", int(g.presses.size()));
    }
    {   // it does not start weaker than before
        Glass g;
        g.hold(20, {{20, 30, 290}});
        expect(g.ids.empty(), "a peak of 290 starts nothing", int(g.ids.size()));
    }
    {   // two taps: six frames without a finger are 58 ms from the last one of the first tap to the first one of the second
        for (int gap : {7, 6, 4, 3}) {
            Glass g;
            g.hold(8, {{20, 30, 600}});
            g.hold(gap, {});
            g.hold(8, {{20, 30, 600}});
            g.lift();
            expect(g.ids.size() == 2 && g.presses.size() == 2, "two taps on one key are two; frames between them", gap);
        }
    }
    {   // the same with what a finger leaves as it goes and brings as it comes: 150 at most is not held
        Glass g;
        g.hold(8, {{20, 30, 600}});
        for (int height : {350, 150, 80, 20, 60, 140, 400})
            g.show({{20, 30, height}});
        g.hold(8, {{20, 30, 600}});
        g.lift();
        expect(g.ids.size() == 2 && g.presses.size() == 2, "two taps 60 ms apart with slopes are two", int(g.ids.size()));
    }
    {   // the end of a contact
        Glass g;
        g.hold(8, {{20, 30, 600}});
        const int count = g.lift();
        expect(count == 3, "a finger that is gone ends in the third frame: 17 ms later than before", count);
        Glass residue;   // what stays behind and does not go away
        residue.hold(8, {{20, 30, 600}});
        int frames = 0;
        while (++frames < 200) {
            residue.show({{20, 30, 200}});
            if (residue.slots.empty())
                break;
        }
        expect(frames == 9, "what stays behind at 200 holds no contact for longer than the baseline takes", frames);
    }
    {   // "ll", "aa": a tap every 100 ms on one key, each coming and going with slopes, one with a weak frame in it: ten are ten
        Glass g;
        for (int tap = 0; tap < 10; ++tap)
            for (int height : {140, 360, 600, 210, 600, 340, 190, 90, 30, 0, 0, 20})
                g.show({{20, 30, height}});
        g.lift();
        expect(g.ids.size() == 10 && g.presses.size() == 10, "ten taps on one key, 100 ms apart, are ten", int(g.presses.size()));
    }
    {   // how late a real lift is: before, a contact ended at the frame with 190
        Glass g;
        g.hold(8, {{20, 30, 600}});
        g.show({{20, 30, 340}});
        int frames = 0;
        for (int height : {190, 90, 30, 0, 0, 0, 0, 0, 0}) {
            g.show({{20, 30, height}});
            if (++frames, g.slots.empty())
                break;
        }
        expect(frames == 4, "a lift with a slope ends three frames, 25 ms, later than before", frames);
    }
    {   // fast typing along a row: the first finger lifts, the second is still there and rolls a little towards it, the third comes down
        for (int gap : {1, 2}) {
            Glass g;
            const Finger first{20, 24, 600}, second{20, 30, 600}, third{20, 37, 600};
            g.hold(6, {first});
            g.hold(6, {first, second});
            g.hold(gap, {second});
            g.hold(6, {second, {20, 29, 60}, third});
            g.lift();
            expect(g.ids.size() == 3 && g.presses.size() == 3, "three keys in a row, one after the other, are three; frames after the first", gap);
            expect(g.presses.size() == 3 && abs(g.presses[1].x - 1626) < 20 && abs(g.presses[2].x - 2000) < 20, "and each at its own place",
                   g.presses.size() == 3 ? g.presses[2].x : -1);
        }
    }
    {   // another key at once: no drag, and both taps
        Glass g;
        g.hold(8, {{20, 30, 600}});
        g.show({});
        g.hold(8, {{20, 35, 600}});   // 267 pixels to the right, less than a key
        g.lift();
        expect(g.ids.size() == 2 && g.presses.size() == 2, "the next key is another tap", int(g.presses.size()));
        expect(g.presses.size() == 2 && abs(g.presses[1].x - g.presses[0].x - 267) < 20, "at its own place",
               g.presses.size() == 2 ? g.presses[1].x - g.presses[0].x : -1);
    }
    {   // two fingers close together, one of them weak now and then
        Glass g;
        for (int round = 0; round < 3; ++round) {
            g.hold(6, {{20, 30, 600}, {20, 34, 600}});
            g.hold(2, {{20, 30, 600}, {20, 34, 200}});
            g.hold(1, {{20, 30, 600}});
        }
        g.hold(2, {{20, 30, 600}, {20, 34, 600}});
        expect(g.ids.size() == 2 && g.slots.size() == 2, "two fingers four nodes apart stay two", int(g.ids.size()));
        int apart = g.slots.size() == 2 ? abs(g.slots[0].contact.x - g.slots[1].contact.x) / 10 : 0;
        expect(abs(apart - 213) < 20, "and each at its own place, pixels between them", apart);
        g.hold(1, {{20, 30, 600}});
        g.hold(1, {{20, 30, 600}});
        g.hold(1, {{20, 30, 600}});
        expect(g.slots.size() == 1, "one of them leaves, the other stays", int(g.slots.size()));
    }
    {   // a stroke goes on through a weak frame
        Glass g;
        for (int column = 20; column < 40; ++column)
            g.show({{20, column, column % 5 ? 600 : 200}});
        expect(g.ids.size() == 1, "a stroke of a node a frame is one contact", int(g.ids.size()));
    }
    return failures != 0;
}
