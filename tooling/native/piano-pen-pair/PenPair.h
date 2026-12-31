// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// What piano-pen-pair decides and says, apart from Bluetooth, the registry and the window, so that tests/pen_pair_host.c covers it.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

// The M80p's name on the air, and its HID identity (package/PianoTouch/PenFrame.h, kPenVendorId and kPenProductId).
#define PEN_NAME "Xiaomi Focus Pen"
enum { kPenVendor = 0x0022, kPenProduct = 0x4d80 };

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
    bool hid;           // macOS made a HID device of this kind of pen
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

static inline PenText penPhaseText(PenPhase p) {
    static const PenText texts[] = {
        {"Waiting for Bluetooth…", "正在等待藍牙…"},
        {"Put the pen on the tablet's edge", "請把筆磁吸到平板邊緣"},
        {"Pair the pen on this tablet's charger?", "要配對磁吸在這台平板上的筆嗎？"},
        {"Looking for the pen…", "正在搜尋筆…"},
        {"Pen found. Connecting…", "已找到筆，正在連接…"},
        {"Connected. Waiting for the pairing…", "已連接，正在等待配對…"},
        {"Waiting for macOS to add the pen as an input device…", "正在等待 macOS 建立輸入裝置（HID）…"},
        {"", ""},
    };
    return texts[p];
}

static inline PenText penPhaseHint(PenPhase p) {
    static const PenText texts[] = {
        {"If macOS asks whether this app may use Bluetooth, allow it.", "如果 macOS 詢問是否允許使用藍牙，請按允許。"},
        {"Take the USB cable out first.", "請先拔掉 USB 線。"},
        {"macOS connects to the pen whose address the charger reads and keeps a bond with it. The pen's bond with another system may end.",
         "macOS 只會連接充電器讀到地址的那支筆，並保存配對。筆與另一個系統的配對可能會失效。"},
        {"If this takes long, lift the pen and put it back.", "如果等太久，請把筆拿起再貼回。"},
        {"Leave the pen where it is.", "請先不要移動筆。"},
        {"If macOS asks about the pen, answer there.", "如果 macOS 跳出配對詢問，請在該視窗回答。"},
        {"Lift the pen and press a side button.", "請拿起筆，按一下側鍵。"},
        {"", ""},
    };
    return texts[p];
}

// ---- how it ends ----

typedef enum {
    kEndDone, kEndSeen, kEndCancelled, kEndDeclined, kEndRadio, kEndDenied, kEndNoDock, kEndNoPen, kEndNoAddress, kEndConnection, kEndPairing,
    kEndNoQuestion, kEndHid, kEndDriver, kEndCount
} PenEnd;

enum { kExitDone = 0, kExitUsage = 2, kExitRadio = 3, kExitMissing = 4, kExitDenied = 5, kExitCancelled = 6, kExitBroken = 70 };

typedef struct { const char *name; int code; PenText text; } PenResult;

static inline PenResult penResult(PenEnd end) {
    static const PenResult results[kEndCount] = {
        [kEndDone] = {"done", kExitDone, {"The pen is paired and the driver uses it. Lift it and hold it near the screen.",
                                          "配對成功，驅動已接手。拿起筆靠近螢幕即可使用。"}},
        [kEndSeen] = {"seen", kExitDone, {"The pen on the charger is on the air. Nothing was connected.",
                                          "已收到這支筆的廣播。這次只掃描，沒有連接。"}},
        [kEndCancelled] = {"cancelled", kExitCancelled, {"Cancelled.", "已取消。"}},
        [kEndDeclined] = {"no-answer", kExitCancelled, {"Nobody answered, so nothing was paired.", "沒有收到確認，所以沒有配對。"}},
        [kEndRadio] = {"radio", kExitRadio, {"Bluetooth is off or does not answer. Turn it on and try again.",
                                             "藍牙已關閉或沒有回應。請開啟藍牙後重試。"}},
        [kEndDenied] = {"denied", kExitDenied, {"This app may not use Bluetooth. Allow it in System Settings, Privacy & Security, Bluetooth.",
                                                "這個 App 沒有藍牙權限。請到「系統設定 → 隱私權與安全性 → 藍牙」允許。"}},
        [kEndNoDock] = {"no-dock", kExitMissing, {"The charger has not read a pen. Take the USB cable out, put the pen on the edge and try again.",
                                                  "充電器沒有讀到筆。請拔掉 USB 線、貼好筆後重試。"}},
        [kEndNoPen] = {"no-pen", kExitMissing, {"The pen on the charger was not heard. Lift it, put it back and try again.",
                                                "沒有收到這支筆的廣播。請拿起再貼回，然後重試。"}},
        [kEndNoAddress] = {"no-address", kExitMissing, {"A pen was heard, but macOS did not tell its address, so it was left alone.",
                                                        "收到同款筆的廣播，但無法核對地址，所以沒有連接。"}},
        [kEndConnection] = {"connection", kExitMissing, {"The pen does not take the connection. Forget it on its other system and try again.",
                                                         "筆沒有接受連接。請在另一個系統忘記這支筆，然後重試。"}},
        [kEndPairing] = {"pairing", kExitMissing, {"The pen connected, but the pairing did not complete.", "筆已連上，但配對沒有完成。"}},
        [kEndNoQuestion] = {"no-question", kExitMissing, {"Nothing this app may do makes macOS pair the pen. Send the log.",
                                                          "macOS 沒有接受 App 的配對請求，而 App 能讀到的內容又不需要配對。請提供診斷日誌。"}},
        [kEndHid] = {"hid", kExitMissing, {"macOS did not add the pen as an input device. Forget it in System Settings, Bluetooth, and try again.",
                                           "macOS 沒有建立筆的輸入裝置。請在系統設定的藍牙中忘記這支筆，然後重試。"}},
        [kEndDriver] = {"driver", kExitMissing, {"macOS added the pen, but the pen driver did not take it. Send the log.",
                                                 "macOS 已建立輸入裝置，但手寫筆驅動沒有接手。請提供診斷日誌。"}},
    };
    return results[end];
}

// ---- what comes after a failure ----

typedef enum {
    kWayAgent,          // CoreBluetooth's pairing agent, which bluetoothd may refuse to an app
    kWayPublic,         // reading the pen: a value that needs a bond makes macOS ask the user
} PenWay;
typedef enum { kLost, kRefused, kSilent, kNoQuestion } PenTrouble;
typedef enum { kTryAgain, kGoPublic, kGiveUp } PenNext;
enum { kPenAttempts = 3 };      // connections for each way

static inline PenNext penNext(PenWay way, PenTrouble trouble, unsigned attempts) {
    if (trouble == kLost && attempts < kPenAttempts) return kTryAgain;
    return way == kWayAgent ? kGoPublic : kGiveUp;
}

// The answers of a GATT server that wants a bond first (Core Vol 3 Part F 3.4.1.1): authentication, authorization, key size, encryption.
static inline bool penWantsBond(long attError) { return attError == 0x05 || attError == 0x08 || attError == 0x0c || attError == 0x0f; }
