// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeGeniSpi contributors. All rights reserved.
// Copyright (c) 2027 Leo Zhang.
// Origin: https://github.com/Allenwdk/NativeFocusPenPro 30cd94fb43578dc0f741b6e048b37c74c66763ff, UkePenRadioProtocol.c and .h. Changed: one
// header; the word of the charger and of the display after the setup (51, 61) go the same way; no function of its own to skip the last step.
//
// What the Focus Pen Pro (P81c) is told over Bluetooth at each connection before it writes on the panel: the tablet's address, two radio
// slots the pen gives, their timing and frequencies, the time. The values are what Xiaomi's BluetoothExtension sends. Every command is
// answered by its opcode with the top bit set, a length and that many bytes. 6f (never sent here) resets the pen.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PEN_RADIO_SERVICE "0000FE10-AA6C-462A-964A-7F2ED5B3E512"
#define PEN_RADIO_WRITE "0000FE11-AA6C-462A-964A-7F2ED5B3E512"
#define PEN_RADIO_NOTIFY "0000FE12-AA6C-462A-964A-7F2ED5B3E512"

enum { kRadioBytes = 32, kRadioSecondSlot = 10, kRadioSteps = 17 };
typedef enum { kRadioUnrelated, kRadioAccepted, kRadioInvalid, kRadioNoSlot } PenRadioReply;

typedef struct {
    unsigned step;              // kRadioSteps: set up
    uint8_t slots[2];
    bool lifted, screen;        // what the pen is to know
    bool toldLifted, toldScreen;    // and what it was told last
    uint8_t opcode, value;      // the command on its way
} PenRadio;

static const struct { uint8_t opcode, reply; } kRadioSetup[kRadioSteps] = {
    {0x61, 0}, {0x52, 1}, {0x00, 1}, {0x01, 2}, {0x02, 2}, {0x03, 3},
    {0x04, 1}, {0x30, 0}, {0x31, 0}, {0x32, 0},
    {0x04, 1}, {0x30, 0}, {0x31, 0}, {0x32, 0},
    {0x33, 0}, {0x51, 0}, {0x5f, 1},
};

static inline bool penRadioReady(const PenRadio *r) { return r->step >= kRadioSteps; }
// From the first slot on, a setup that stops in the middle is begun anew only over a new connection: the slots are taken.
static inline bool penRadioSpent(const PenRadio *r) { return r->step > 6 || (r->step == 6 && r->opcode == 0x04); }

// The next command into OUT; its length, 0 when there is nothing to say.
static inline size_t penRadioRequest(PenRadio *r, const uint8_t address[6], uint32_t unixSeconds, uint8_t out[kRadioBytes]) {
    uint8_t opcode = 0;
    bool value = true;      // the setup says "display on" and "lifted"; what is true is said after it
    if (!penRadioReady(r)) opcode = kRadioSetup[r->step].opcode;
    else if (r->lifted != r->toldLifted) opcode = 0x51, value = r->lifted;
    else if (r->screen != r->toldScreen) opcode = 0x61, value = r->screen;
    else return 0;
    r->opcode = opcode;
    r->value = value;
    const unsigned cycle = r->step >= kRadioSecondSlot;
    const uint8_t slot = r->slots[cycle];
    out[0] = opcode;
    out[1] = 0;
    switch (opcode) {
    case 0x61:      // the display
    case 0x51:      // off the charger
    case 0x5f:      // the double tap
        out[1] = 1;
        out[2] = value;
        break;
    case 0x30: {
        static const uint8_t timing[] = {0xa0, 0x1e, 0x3e, 0x17, 0x1a, 0x04, 0x1a};
        static const uint8_t intervals[] = {0x00, 0x00, 0x0d, 0x68, 0x00, 0x00, 0x05, 0x28, 0x00, 0x00, 0x0d, 0x68, 0xf4, 0x01};
        out[1] = kRadioBytes - 2;
        memcpy(out + 2, address, 6);
        out[8] = 3;
        out[9] = slot;
        memcpy(out + 10, timing, sizeof timing);
        out[17] = cycle ? 1 : 3;
        memcpy(out + 18, intervals, sizeof intervals);
        break;
    }
    case 0x31: {
        static const uint8_t frequency[] = {0x03, 0x9b, 0x6f, 0xef, 0x43, 0x28, 0x00};
        out[1] = 8;
        out[2] = slot;
        memcpy(out + 3, frequency, sizeof frequency);
        break;
    }
    case 0x32:
        out[1] = 3;
        out[2] = slot;
        out[3] = 0x28;
        out[4] = 0;
        break;
    case 0x33:
        out[1] = 4;
        for (unsigned i = 0; i < 4; ++i) out[2 + i] = (uint8_t)(unixSeconds >> (24 - 8 * i));
        break;
    }
    return (size_t)out[1] + 2;
}

static inline PenRadioReply penRadioAccept(PenRadio *r, const uint8_t *reply, size_t length) {
    if (!length || reply[0] != (r->opcode | 0x80)) return kRadioUnrelated;
    const uint8_t expected = penRadioReady(r) ? 0 : kRadioSetup[r->step].reply;
    if (length != (size_t)expected + 2 || reply[1] != expected) return kRadioInvalid;
    if (r->opcode == 0x5f && reply[2] != 1) return kRadioInvalid;
    if (r->opcode == 0x51) r->toldLifted = r->value;
    if (r->opcode == 0x61) r->toldScreen = r->value;
    if (penRadioReady(r)) return kRadioAccepted;
    if (r->opcode == 0x04) {
        const unsigned cycle = r->step >= kRadioSecondSlot;
        if (reply[2] == 0xff || (cycle && r->slots[0] == reply[2])) return kRadioNoSlot;
        r->slots[cycle] = reply[2];
    }
    ++r->step;
    return kRadioAccepted;
}

// No answer came. The double tap is the last step and the pen writes without it: then the setup is done all the same.
static inline bool penRadioSkip(PenRadio *r) {
    if (r->step != kRadioSteps - 1) return false;
    ++r->step;
    return true;
}
