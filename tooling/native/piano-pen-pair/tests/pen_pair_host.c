// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PenPair.h's decisions, with made-up addresses.
#include <stdio.h>
#include "../PenPair.h"

static int checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL %d: %s\n", __LINE__, #x); } } while (0)

int main(void) {
    static const uint8_t mine[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0xab}, other[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0xac};
    uint8_t a[6];

    CHECK(penAddress("02:11:22:33:44:AB", a) && !memcmp(a, mine, 6));   // made up; privacy-scan: ok
    CHECK(penAddress("02-11-22-33-44-ab", a) && !memcmp(a, mine, 6));
    CHECK(penAddress("Public 02:11:22:33:44:AB", a) && !memcmp(a, mine, 6));   // made up; privacy-scan: ok
    CHECK(!penAddress("Random 02:11:22:33:44:AB", a));   // made up; privacy-scan: ok
    CHECK(!penAddress(NULL, a) && !penAddress("", a) && !penAddress("02:11:22:33:44", a) && !penAddress("02:11:22:33:44:A", a));
    CHECK(!penAddress("02:11:22:33:44:ABC", a) && !penAddress("02:11:22:33:44:XY", a) && !penAddress("02.11.22.33.44.AB", a));   // made up; privacy-scan: ok
    CHECK(!penAddress("00:00:00:00:00:00", a) && !penAddress("FF:FF:FF:FF:FF:FF", a));

    CHECK(penMatch(mine, mine, NULL) == kPenByAddress);              // an advertisement without a name
    CHECK(penMatch(mine, mine, "Anything") == kPenByAddress);
    CHECK(penMatch(mine, other, PEN_NAME) == kPenAnother);           // a neighbour's pen
    CHECK(penMatch(mine, other, "Headphones") == kPenNotIt);
    CHECK(penMatch(mine, NULL, PEN_NAME) == kPenByName);
    CHECK(penMatch(NULL, other, "xiaomi focus pen 2") == kPenByName);
    CHECK(penMatch(mine, NULL, NULL) == kPenNotIt && penMatch(NULL, NULL, "Xiaomi") == kPenNotIt);

    CHECK(penMayConnect(kPenByAddress, true));
    CHECK(!penMayConnect(kPenByAddress, false));                     // the user was not asked
    CHECK(!penMayConnect(kPenByName, true) && !penMayConnect(kPenAnother, true) && !penMayConnect(kPenNotIt, true));
    CHECK(penMayAccept(0, true, true) && !penMayAccept(0, true, false) && !penMayAccept(0, false, true));
    for (long type = -1; type < 8; ++type) CHECK(type == 0 || !penMayAccept(type, true, true));

    // Every way ends: three connections each, the agent's way first, then the public one.
    unsigned connections = 0;
    PenWay way = kWayAgent;
    for (unsigned attempts = 1;; ++attempts) {
        ++connections;
        const PenNext next = penNext(way, kLost, attempts);
        if (next == kGiveUp) break;
        if (next == kGoPublic) {
            way = kWayPublic;
            attempts = 0;
        }
        if (connections > 100) break;
    }
    CHECK(way == kWayPublic && connections == 2 * kPenAttempts);
    CHECK(penNext(kWayAgent, kRefused, 1) == kGoPublic && penNext(kWayAgent, kSilent, 1) == kGoPublic);
    CHECK(penNext(kWayPublic, kRefused, 1) == kGiveUp && penNext(kWayPublic, kSilent, 1) == kGiveUp);
    CHECK(penNext(kWayPublic, kNoQuestion, 1) == kGiveUp);
    CHECK(penWantsBond(0x05) && penWantsBond(0x0f) && !penWantsBond(0x02) && !penWantsBond(0));

    for (int e = 0; e < kEndCount; ++e) {
        const PenResult r = penResult((PenEnd)e);
        CHECK(r.name && r.text.en && r.text.zh && r.text.en[0] && r.text.zh[0]);
        CHECK((r.code == kExitDone) == (e == kEndDone || e == kEndSeen));
        for (int o = 0; o < e; ++o) CHECK(strcmp(r.name, penResult((PenEnd)o).name));
    }
    for (int p = 0; p < kPhaseEnd; ++p) CHECK(penPhaseText((PenPhase)p).en[0] && penPhaseText((PenPhase)p).zh[0] && penPhaseHint((PenPhase)p).zh[0]);

    PenStages s = {0};
    CHECK(!strcmp(penStage(s), "dock"));
    s.dock = true;      CHECK(!strcmp(penStage(s), "discovery"));
    s.found = true;     CHECK(!strcmp(penStage(s), "connection"));
    s.connected = true; CHECK(!strcmp(penStage(s), "pairing"));
    s.paired = true;    CHECK(!strcmp(penStage(s), "hid"));
    s.hid = true;       CHECK(!strcmp(penStage(s), "driver"));
    s.reports = true;   CHECK(!strcmp(penStage(s), "done"));

    printf("pen_pair_host: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
