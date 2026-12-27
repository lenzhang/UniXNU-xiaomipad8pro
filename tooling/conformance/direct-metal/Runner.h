// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/Runner.h
// Runs one case in a process of its own, so that a crash or a hang is that case's result and nobody else's.
#pragma once
#include <string>
#include <vector>

// What a case tells its runner, on a descriptor of its own.
constexpr int reportDescriptor = 3;
enum Report : char {
    Passed = 'P', Failed = 'F', Mismatched = 'M', Unsupported = 'U', Refused = 'R',
    Unavailable = 'A', PeerStarted = 'B', PeerFinished = 'E', PeerCrashed = 'C',
    AnswerYes = 'Y', AnswerNo = 'N', OptionalProbe = 'O'
};
void report(Report kind, const char *text);

struct Outcome {
    std::string disposition;
    std::string reason;
    std::string support = "unqueried";
};
Outcome judge(const std::string &reports, const std::string &output, int status, bool hung, int seconds);

// Starts the program with these arguments, and kills it with everything it started when its time is up.
Outcome runApart(const std::vector<std::string> &arguments, int seconds);

// Starts a program that has the given descriptors of ours under other numbers. An errno value, or zero.
struct Descriptor {
    int given, as;
};
int spawn(const std::vector<std::string> &arguments, const std::vector<Descriptor> &descriptors, bool ownGroup, int *process);
