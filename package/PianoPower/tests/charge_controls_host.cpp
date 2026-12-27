// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos drivers/soc/power/tests/controls.cpp, commit
// c3fdbb9ff853100af1d4471143fb9e86842a22a2. Piano: the limit and the six-key transaction in place of the donor's two keys.
// Who may set PianoPower's charge controls (ChargeControls.h). PianoPower queues a control only when judgeControls
// answers Apply, so a refused request leaves every value as it was. Run by charge-controls.sh.
#include "ChargeControls.h"
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
using namespace pianopower;

static const CallerPrivilege nobody = CallerPrivilege::None, console = CallerPrivilege::Console,
                             root = CallerPrivilege::Root;

static ControlRequest limit(uint64_t v) {
    ControlRequest r; r.keys = 1; r.limit = true; r.limitValue = v; return r;
}
static ControlRequest transaction(std::initializer_list<uint64_t> v = {1, 80, 75, 1, 0, 0}) {
    ControlRequest r; r.keys = r.transaction = kTransactionKeys;
    unsigned i = 0; for (uint64_t x : v) r.value[i++] = x;
    return r;
}
static ControlRequest both() {
    ControlRequest r = transaction(); ++r.keys; r.limit = true; r.limitValue = 80; return r;
}
static int failures;
static void expect(const char *what, ControlAnswer got, ControlAnswer want) {
    static const char *name[] = {"Apply", "BadArgument", "NotPrivileged"};
    if (got == want) return;
    printf("FAIL %s: %s, expected %s\n", what, name[int(got)], name[int(want)]);
    failures++;
}

int main() {
    const ControlAnswer apply = ControlAnswer::Apply, bad = ControlAnswer::BadArgument,
                        denied = ControlAnswer::NotPrivileged;

    // A process that is neither root nor the console user changes nothing, whatever it sends.
    expect("nobody limit", judgeControls(limit(80), nobody), denied);
    expect("nobody limit off", judgeControls(limit(0), nobody), denied);
    expect("nobody transaction", judgeControls(transaction(), nobody), denied);
    expect("nobody both", judgeControls(both(), nobody), denied);
    expect("nobody bad transaction", judgeControls(transaction({1, 30, 20, 1, 0, 0}), nobody), denied);

    // The console user: the limit, not the charging order or the test hold.
    expect("console limit", judgeControls(limit(80), console), apply);
    expect("console limit off", judgeControls(limit(0), console), apply);
    expect("console limit on (BSCL)", judgeControls(limit(1), console), apply);
    expect("console hold", judgeControls(transaction({1, 80, 75, 1, 60, 0}), console), denied);
    expect("console resume", judgeControls(transaction({1, 80, 75, 1, 0, 0}), console), denied);
    ControlRequest part = transaction(); part.keys = part.transaction = 1;
    expect("console, the hold key alone", judgeControls(part, console), denied);
    // The limit in the same request is not taken either.
    expect("console both", judgeControls(both(), console), denied);

    // Root: powerd's limit, and a test tool over the development shell.
    expect("root limit", judgeControls(limit(75), root), apply);
    expect("root hold", judgeControls(transaction({1, 80, 75, 1, 180, 7}), root), apply);
    expect("root resume", judgeControls(transaction(), root), apply);

    // Values are checked for every key before any is stored.
    expect("limit wraps to 80", judgeControls(limit((uint64_t(1) << 32) + 80), console), bad);
    expect("hold too long", judgeControls(transaction({1, 80, 75, 1, 181, 0}), root), bad);
    expect("hold wraps to 0", judgeControls(transaction({1, 80, 75, 1, uint64_t(1) << 32, 0}), root), bad);
    expect("stop below range", judgeControls(transaction({1, 49, 45, 1, 0, 0}), root), bad);
    expect("resume above stop", judgeControls(transaction({1, 80, 85, 1, 0, 0}), root), bad);
    expect("mode 3", judgeControls(transaction({1, 80, 75, 3, 0, 0}), root), bad);
    expect("root, both forms at once", judgeControls(both(), root), bad);
    ControlRequest text = limit(80); text.numbers = false;
    expect("limit not a number", judgeControls(text, console), bad);
    ControlRequest extra = limit(80); ++extra.keys;
    expect("limit beside an unknown key", judgeControls(extra, console), bad);
    ControlRequest five = transaction(); five.keys = five.transaction = 5;
    expect("five of six keys", judgeControls(five, root), bad);
    expect("no control", judgeControls(ControlRequest(), root), bad);

    if (failures) return EXIT_FAILURE;
    printf("charge_controls_host: ok\n");
    return 0;
}
