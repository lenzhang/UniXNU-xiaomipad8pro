// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/host/test_runner.cpp
// What the runner makes of cases that pass, fail, crash, hang and go away. This program is its own cases.
#include "../Runner.h"

#include <cassert>
#include "../expect/Color.h"
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <time.h>
#include <unistd.h>

static int behave(const std::string &how) {
    if (how == "pass") report(Passed, "");
    if (how == "refuse") report(Refused, "no such unit");
    if (how == "fail") report(Failed, "3, not 4");
    if (how == "mismatches") {
        for (char name[] = "a"; name[0] <= 'f'; name[0]++) report(Mismatched, name);
        report(Passed, "");
    }
    if (how == "unsupported") { report(AnswerNo, ""); report(Unsupported, "no such unit"); }
    if (how == "peer" || how == "lost") {
        report(PeerStarted, "");
        if (how == "peer") report(PeerFinished, "");
        report(Passed, "");
    }
    if (how == "pixel") {
        if (!near({0, 0, 1, 1}, {1, 0, 0, 1}, 0)) report(Mismatched, "blue for red");
        report(Passed, "");
    }
    if (how == "duplicate") { report(Passed, ""); report(Passed, ""); }
    if (how == "leave") puts("gave up");
    if (how == "talk") {                                   // more than a pipe holds
        for (int i = 0; i < 40000; i++) puts("a line of the driver's");
        report(Passed, "");
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1) return behave(argv[1]);
    auto check = [&](const char *how, const char *want, const char *reason) {
        Outcome got = runApart({argv[0], how}, 20);
        if (got.disposition == want && got.reason == reason) return;
        fprintf(stderr, "%s: %s %s\n", how, got.disposition.c_str(), got.reason.c_str());
        exit(1);
    };
    check("pass", "ok", "");
    check("refuse", "unexpected-refusal", "no such unit");
    check("unsupported", "unsupported", "no such unit");
    check("fail", "fail", "3, not 4");
    check("pixel", "fail", "blue for red");
    check("mismatches", "fail", "a\nb\nc\nd\ne\nf");
    check("duplicate", "unavailable", "invalid or duplicate result");
    check("leave", "unavailable", "ended without a result: gave up");
    check("peer", "ok", "");
    check("lost", "unavailable", "missing partner result");
    check("talk", "ok", "");
    assert(runApart({"/nonexistent"}, 1).disposition == "unavailable");
    // Exercise wait statuses directly. No actual crash, stuck process or crash reporter.
    using namespace std::string_literals;
    assert(judge("Y\0Uno\0"s, "", 0, false, 30).disposition == "unexpected-refusal");
    assert(judge("Uno\0"s, "", 0, false, 30).disposition == "unexpected-refusal");
    assert(judge("O\0Uno\0"s, "", 0, false, 30).disposition == "unsupported");
    assert(judge("Y\0Mbad\0P\0"s, "", 0, false, 30).support == "yes");
    assert(judge("P\0"s, "", 1 << 8, false, 30).disposition == "unavailable");
    assert(judge("P\0Mbad"s, "", 0, false, 30).disposition == "unavailable");
    assert(judge("N\0Mbad\0Uno\0"s, "", 0, false, 30).disposition == "fail");
    assert(judge("Mbad\0"s, "oops", SIGSEGV, false, 30).disposition == "crash");
    assert(judge("P\0"s, "", 0, true, 30).disposition == "timeout");
}
