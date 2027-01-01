// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// What piano-pen-pair decides and says, apart from Bluetooth and the registry, so that tests/pen_pair_host.c covers it. Piano Monitor shows
// the same texts: it reads the tool's "phase:" and "end: result=" lines (Panel/PianoPen.swift).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include "../../../package/PianoTouch/PenKind.h"   // which pens the touch driver takes: the driver's own word

// How the pens' names on the air begin: "Xiaomi Focus Pen", "Xiaomi Focus Pen Pro".
#define PEN_NAME "Xiaomi Focus Pen"

typedef struct { const char *en, *zh; } PenText;

// ---- which pen ----

// Six octets as written, most significant first. TEXT may carry the "Public " of bluetoothd's records. A random address, all zeroes or
// all ones is none.
static inline bool penAddress(const char *text, uint8_t out[6]) {
    static const char prefix[] = "Public ";
    if (!text) return false;
    if (!strncasecmp(text, prefix, sizeof(prefix) - 1)) text += sizeof(prefix) - 1;
    if (strlen(text) != 17) return false;
    unsigned any = 0, all = 0xff;
    for (unsigned i = 0; i < 6; ++i) {
        unsigned value = 0;
        for (unsigned n = 0; n < 2; ++n) {
            const char c = text[3 * i + n];
            const int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (digit < 0) return false;
            value = value << 4 | (unsigned)digit;
        }
        if (i < 5 && text[3 * i + 2] != ':' && text[3 * i + 2] != '-') return false;
        out[i] = (uint8_t)value;
        any |= value;
        all &= value;
    }
    return any && all != 0xff;
}

static inline bool penNamed(const char *name) { return name && !strncasecmp(name, PEN_NAME, sizeof(PEN_NAME) - 1); }

typedef enum {
    kPenNotIt,
    kPenByAddress,      // the pen that lies, or lay, on this tablet's charger
    kPenByName,         // a pen of this kind, no telling whose: one of the two addresses is not known
    kPenAnother,        // a pen of this kind with another address than the charger's
} PenMatch;

static inline PenMatch penMatch(const uint8_t *charger, const uint8_t *seen, const char *name) {
    if (charger && seen) return !memcmp(charger, seen, 6) ? kPenByAddress : penNamed(name) ? kPenAnother : kPenNotIt;
    return penNamed(name) ? kPenByName : kPenNotIt;
}

// Only the charger's own pen, and only once the user agreed. A name is never enough.
static inline bool penMayConnect(PenMatch match, bool consented) { return match == kPenByAddress && consented; }

// Whether this tool may answer macOS's question about a pairing: only the plain "connect?" (type 0) about that pen. A code to compare or
// type is macOS's own to handle.
static inline bool penMayAccept(long type, bool samePeer, bool consented) { return type == 0 && samePeer && consented; }

// ---- how far ----

typedef struct {
    bool dock;          // the charger read the pen's address
    bool found, connected, paired;
    bool hid;           // macOS made a HID device of the pen
    bool reports;       // PianoPenReports took it
} PenStages;

// The first stage that is missing.
static inline const char *penStage(PenStages s) {
    if (s.reports) return "done";
    if (s.hid) return "driver";
    if (s.paired) return "hid";
    if (s.connected) return "pairing";
    if (s.found) return "connection";
    return s.dock ? "discovery" : "dock";
}

typedef enum { kPhaseRadio, kPhaseDock, kPhaseAsk, kPhaseScan, kPhaseConnect, kPhasePair, kPhaseHid, kPhaseEnd } PenPhase;

static inline const char *penPhaseName(PenPhase p) {
    static const char *const names[] = {"radio", "dock", "ask", "scan", "connect", "pair", "hid", "end"};
    return names[p];
}

// What the user is to do or to wait for.
static inline PenText penPhaseText(PenPhase p) {
    static const PenText texts[] = {
        {"Waiting for Bluetooth…", "正在等待蓝牙…"},
        {"Take the USB cable out and put the pen on the tablet's edge", "请拔掉 USB 线，把笔吸到平板边上"},
        {"Pair the pen on this tablet's charger? Its pairing with another system may end.",
         "要配对吸在这台平板上的笔吗？笔和另一个系统的配对可能会失效。"},
        {"Looking for the pen… If this takes long, lift it and put it back", "正在找笔…等太久的话，把笔拿起来再吸回去"},
        {"Pen found, connecting…", "找到笔了，正在连接…"},
        {"Connected, pairing…", "已连接，正在配对…"},
        {"Paired. Lift the pen and press a side button", "已配对。请拿起笔，按一下侧键"},
        {"", ""},
    };
    return texts[p];
}

// ---- how it ends ----

typedef enum {
    kEndDone, kEndSeen, kEndCancelled, kEndDeclined, kEndSwapped, kEndRadio, kEndDenied, kEndNoAgent, kEndNoDock, kEndNoPen, kEndNoAddress, kEndConnection,
    kEndPairing, kEndHid, kEndDriver, kEndCount
} PenEnd;

enum { kExitDone = 0, kExitUsage = 2, kExitRadio = 3, kExitMissing = 4, kExitDenied = 5, kExitCancelled = 6 };

typedef struct { const char *name; int code; PenText text; } PenResult;

static inline PenResult penResult(PenEnd end) {
    static const PenResult results[kEndCount] = {
        [kEndDone] = {"done", kExitDone, {"The pen is paired and ready", "笔已配对，可以用了"}},
        [kEndSeen] = {"seen", kExitDone, {"The pen on the charger is on the air. Nothing was connected.", "收到了这支笔的广播。只是扫描，没有连接。"}},
        [kEndCancelled] = {"cancelled", kExitCancelled, {"Cancelled", "已取消"}},
        [kEndDeclined] = {"no-answer", kExitCancelled, {"Nobody answered, so nothing was paired", "没有人确认，所以没有配对"}},
        [kEndSwapped] = {"swapped", kExitCancelled, {"Another pen was put on the edge. Try again to pair that one",
                                                     "中途换了另一支笔。要配对这一支，请再点一次"}},
        [kEndRadio] = {"radio", kExitRadio, {"Bluetooth is off or does not answer. Turn it on and try again", "蓝牙没有打开，或者没有回应。请打开蓝牙再试"}},
        [kEndDenied] = {"denied", kExitDenied, {"macOS does not let the pairing program use Bluetooth. Please report this",
                                                "macOS 不让配对程序使用蓝牙。请反馈这个问题"}},
        [kEndNoAgent] = {"no-agent", kExitMissing, {"This macOS has no way for a program to pair a pen that we know. Please report this",
                                                    "这个版本的 macOS 没有我们认识的配对接口。请反馈这个问题"}},
        [kEndNoDock] = {"no-dock", kExitMissing, {"The charger has not read a pen. Take the USB cable out, put the pen on the edge and try again",
                                                  "没有读到吸在边上的笔。请拔掉 USB 线，把笔吸好再试"}},
        [kEndNoPen] = {"no-pen", kExitMissing, {"The pen was not heard over Bluetooth. Lift it, put it back and try again",
                                                "蓝牙没有收到这支笔。请把笔拿起来再吸回去，然后再试"}},
        [kEndNoAddress] = {"no-address", kExitMissing, {"A pen was heard, but nothing proves it is the one on the charger. Please report this",
                                                        "收到了一支同款笔，但不能确认就是吸着的那支。请反馈这个问题"}},
        [kEndConnection] = {"connection", kExitMissing, {"The pen does not take the connection. Forget it on its other system and try again",
                                                         "笔没有接受连接。请先在另一个系统里忘记这支笔，然后再试"}},
        [kEndPairing] = {"pairing", kExitMissing, {"The pen connected, but was not paired. Lift it, put it back and try again",
                                                   "笔连上了，但没有配对成功。请把笔拿起来再吸回去，然后再试"}},
        [kEndHid] = {"hid", kExitMissing, {"Paired, but the pen does not report. Forget it in System Settings, Bluetooth, and try again",
                                           "已配对，但笔没有发来数据。请在「系统设置 → 蓝牙」里忘记这支笔，然后再试"}},
        [kEndDriver] = {"driver", kExitMissing, {"macOS has the pen, but the pen driver did not take it. Please report this",
                                                 "macOS 已接上笔，但笔的驱动没有接手。请反馈这个问题"}},
    };
    return results[end];
}

// A connection that was lost is made again; a refused or unanswered pairing is not asked for twice.
enum { kPenAttempts = 3 };
typedef enum { kLost, kRefused, kSilent } PenTrouble;
static inline bool penTryAgain(PenTrouble trouble, unsigned attempts) { return trouble == kLost && attempts < kPenAttempts; }
