// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos drivers/common/privilege/tests/caller.cpp, commit
// c3fdbb9ff853100af1d4471143fb9e86842a22a2. Piano: the header name and the build line.
// callerPrivilege against a stand-in clientHasPrivilege that answers as XNU does. Run by run.sh.
#include "PianoCallerPrivilege.h"
#include <stdio.h>
#include <stdlib.h>

static int failures;
static void expect(const char *what, MockTask task, CallerPrivilege want) {
    static const char *name[] = {"None", "Console", "Root"};
    const CallerPrivilege got = callerPrivilege(&task);
    if (got == want) return;
    printf("FAIL %s: %s, expected %s\n", what, name[int(got)], name[int(want)]);
    failures++;
}

int main() {
    // The tablet's user is UID 501 and on the console unless a case says otherwise.
    expect("root", {0, 501, true}, CallerPrivilege::Root);
    expect("root, nobody on the console", {0, 501, false}, CallerPrivilege::Root);
    expect("console user", {501, 501, true}, CallerPrivilege::Console);
    expect("console user switched away", {501, 501, false}, CallerPrivilege::None);
    expect("another user", {502, 501, true}, CallerPrivilege::None);
    expect("nobody", {4294967294u, 501, true}, CallerPrivilege::None);
    if (failures) return EXIT_FAILURE;
    printf("caller privilege: ok\n");
    return 0;
}
