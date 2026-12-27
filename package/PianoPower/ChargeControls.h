// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos drivers/soc/power/ChargeControls.h, commit
// c3fdbb9ff853100af1d4471143fb9e86842a22a2. Piano: the two request forms of PianoPower::setProperties take the place of
// the donor's two keys, and ChargePolicy's own validation the place of ChargeModel's.
//
// The charge controls PianoPower takes through IORegistryEntrySetCFProperties, and who may set them. The caller is
// judged by the credentials of its task (PianoCallerPrivilege.h), never by its name:
// - ShipChargeLimitData, one number (0 off, 50..99 that stop, any other 80/75; piano_charge_config_ship): root, or the
//   user logged in at the console: the limit is the device owner's choice, made from the owner's login session. powerd's
//   write through AppleSmartBattery and the AppleSMC stand-in's 'BSCL' byte arrive as this form, in their caller's thread.
// - the six-key transaction: root only. Beside the limit it names the charging order (ChargeMode) and the test hold
//   (ChargeTestInhibitSeconds), which keeps the charger off so that a power measurement runs on the battery; nothing
//   outside such a test sets it.
// A request is judged whole before anything changes: a form the caller may not use, or a bad value, refuses all of it.
#pragma once
#include <stdint.h>
#include "ChargePolicy.h"
#include "../include/PianoCallerPrivilege.h"

namespace pianopower {
constexpr const char *kLimitKey = "ShipChargeLimitData";
constexpr unsigned kTransactionKeys = 6;
constexpr const char *kTransactionKey[kTransactionKeys] = {"ChargeLimitEnabled", "ChargeLimitStop", "ChargeLimitResume",
                                                           "ChargeMode", "ChargeTestInhibitSeconds", "ChargeConfigRevision"};
enum { kEnabled, kStop, kResume, kMode, kInhibit, kRevision };
constexpr uint64_t kInhibitMax = 180;   // seconds a test hold may last

struct ControlRequest {
    unsigned keys = 0;          // entries in the dictionary
    bool limit = false;         // the limit key is in it
    unsigned transaction = 0;   // how many of the six are in it
    bool numbers = true;        // every value read is an OSNumber
    uint64_t limitValue = 0, value[kTransactionKeys]{};
};
enum class ControlAnswer { Apply, BadArgument, NotPrivileged };

inline ControlAnswer judgeControls(const ControlRequest &r, CallerPrivilege who) {
    if (!r.limit && !r.transaction) return ControlAnswer::BadArgument;
    if ((r.limit && who == CallerPrivilege::None) || (r.transaction && who != CallerPrivilege::Root))
        return ControlAnswer::NotPrivileged;
    if (!r.numbers || r.keys != (r.limit ? 1 : kTransactionKeys) || (!r.limit && r.transaction != kTransactionKeys))
        return ControlAnswer::BadArgument;
    if (r.limit) return r.limitValue > UINT32_MAX ? ControlAnswer::BadArgument : ControlAnswer::Apply;
    for (const uint64_t v : r.value)
        if (v > UINT32_MAX) return ControlAnswer::BadArgument;
    PianoChargeConfig checked;
    piano_charge_config_default(&checked);
    if (r.value[kInhibit] > kInhibitMax ||
        piano_charge_config_transaction(&checked, unsigned(r.value[kEnabled]), unsigned(r.value[kStop]),
                                        unsigned(r.value[kResume]), unsigned(r.value[kMode]), r.value[kInhibit] != 0))
        return ControlAnswer::BadArgument;
    return ControlAnswer::Apply;
}
}
