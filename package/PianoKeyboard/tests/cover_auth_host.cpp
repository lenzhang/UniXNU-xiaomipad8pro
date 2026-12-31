// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the cover's authentication rounds (../CoverAuth.h).
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. cover_auth_host.cpp -o /tmp/cover_auth_host && /tmp/cover_auth_host
#include "CoverAuth.h"
#include <cstdio>
#include <cstring>

using namespace pianokeyboard;
using Do = CoverAuth::Do;
using Stage = CoverAuth::Stage;
static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

static const uint8_t kUid[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
static const uint8_t kChallenge[16] = {0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f, 0x90};
static bool zero(const uint8_t *p) { for (unsigned i = 0; i < 16; ++i) if (p[i]) return false; return true; }

static void whole(CoverAuth &a, uint64_t at)
{
  CHECK(a.request(0x64, true, AuthService::ready, at) == Do::sendInit && a.stage() == Stage::sentInit);
  CHECK(a.init(kUid, true, AuthService::ready, at + 10) == Do::sendS3t1 && a.stage() == Stage::sentS3t1);
  CHECK(a.challenge(kChallenge, at + 20) == Do::askToken && a.stage() == Stage::wantToken);
  CHECK(!memcmp(a.uid(), kUid, 16) && !memcmp(a.challenge(), kChallenge, 16));
  a.asked();
  CHECK(zero(a.uid()) && zero(a.challenge()));
  CHECK(a.token(a.round(), true) == Do::sendToken);
  a.tokenSent(at + 120);
  CHECK(a.stage() == Stage::done && !a.open() && !a.deadline());
}

int main()
{
  {  // the first request of a start: the service comes up for it and the round follows by itself
    CoverAuth a;
    CHECK(a.request(1, true, AuthService::off, 1000) == Do::startService && a.stage() == Stage::idle);
    CHECK(a.request(1, true, AuthService::starting, 1100) == Do::nothing);
    CHECK(a.service(AuthService::starting, 1200) == Do::nothing);
    CHECK(a.service(AuthService::ready, 3000) == Do::sendInit);
    CHECK(a.service(AuthService::ready, 3001) == Do::nothing);              // owed once
    CHECK(a.init(kUid, true, AuthService::ready, 3010) == Do::sendS3t1);
    CHECK(a.challenge(kChallenge, 3020) == Do::askToken);
    CHECK(a.token(a.round(), true) == Do::sendToken);
    CHECK(a.counters().unanswered == 2);                                    // until it is really sent
    a.tokenSent(3100);
    CHECK(a.counters().requests == 2 && a.counters().first == 2 && !a.counters().unanswered && a.counters().tokens == 1);
    CHECK(a.lastRequestMs() == 1100 && a.lastTokenMs() == 3100 && !a.counters().failed);
    whole(a, 60000);                                                       // a cover that asks again is answered again
    CHECK(a.counters().tokens == 2);
  }
  {  // off: counted, never answered (the log can still say how many went unanswered)
    CoverAuth a;
    for (unsigned i = 0; i < 8; ++i) CHECK(a.request(i < 2 ? 1 : 0x64, false, AuthService::off, 61000 * i) == Do::nothing);
    CHECK(a.init(kUid, false, AuthService::off, 500000) == Do::nothing && zero(a.uid()));
    CHECK(a.challenge(kChallenge, 500001) == Do::nothing && zero(a.challenge()));
    CHECK(a.counters().requests == 8 && a.counters().first == 2 && a.counters().unanswered == 8 && a.lastValue() == 0x64);
    CHECK(a.stage() == Stage::idle && !a.tick(900000));
  }
  {  // a service that failed answers nothing, and forgets what it owed
    CoverAuth a;
    CHECK(a.request(1, true, AuthService::off, 0) == Do::startService);
    CHECK(a.service(AuthService::failed, 10) == Do::nothing);
    CHECK(a.service(AuthService::ready, 20) == Do::nothing);
    CHECK(a.request(0x64, true, AuthService::failed, 61000) == Do::nothing && a.counters().unanswered == 2);
  }
  {  // a refused token, then one that comes for a round that is over
    CoverAuth a;
    a.request(1, true, AuthService::ready, 0);
    a.init(kUid, true, AuthService::ready, 1);
    a.challenge(kChallenge, 2);
    const uint32_t old = a.round();
    CHECK(a.token(old, false) == Do::nothing && a.stage() == Stage::idle && a.counters().failed == 1);
    CHECK(a.token(old, true) == Do::nothing && a.counters().stale == 1);
    whole(a, 100);
    CHECK(a.token(a.round(), true) == Do::nothing && a.counters().stale == 2);   // a second answer to a finished round
  }
  {  // steps out of order start nothing
    CoverAuth a;
    CHECK(a.challenge(kChallenge, 0) == Do::nothing && zero(a.challenge()));
    CHECK(a.init(kUid, true, AuthService::ready, 1) == Do::sendS3t1);       // the attach sequence's own init
    CHECK(a.init(kUid, true, AuthService::ready, 2) == Do::nothing);        // its repeat
    CHECK(a.challenge(kChallenge, 3) == Do::askToken && a.challenge(kChallenge, 4) == Do::nothing);
  }
  {  // a round that stands still ends once, from the last step
    CoverAuth a;
    a.request(1, true, AuthService::ready, 1000);
    CHECK(a.deadline() == 1000 + kAuthRoundMs && !a.tick(1000 + kAuthRoundMs - 1));
    a.init(kUid, true, AuthService::ready, 3000);
    CHECK(a.deadline() == 3000 + kAuthRoundMs && !a.tick(1000 + kAuthRoundMs));
    const uint32_t r = a.round();
    CHECK(a.tick(3000 + kAuthRoundMs) && !a.tick(3001 + kAuthRoundMs) && a.counters().failed == 1 && zero(a.uid()));
    CHECK(a.token(r, true) == Do::nothing && a.counters().stale == 1);
  }
  {  // the cover goes in the middle: its token is not sent to the next cover
    CoverAuth a;
    a.request(1, true, AuthService::ready, 0);
    a.init(kUid, true, AuthService::ready, 1);
    a.challenge(kChallenge, 2);
    const uint32_t r = a.round();
    a.detach();
    CHECK(a.stage() == Stage::idle && zero(a.uid()) && zero(a.challenge()) && !a.counters().unanswered);
    CHECK(a.token(r, true) == Do::nothing && a.counters().stale == 1);
    a.request(1, true, AuthService::ready, 10);
    CHECK(a.token(r, true) == Do::nothing && a.stage() == Stage::sentInit);
    a.detach();
    CHECK(a.request(1, true, AuthService::starting, 20) == Do::nothing);
    a.detach();
    CHECK(a.service(AuthService::ready, 30) == Do::nothing);                // nothing owed to a cover that left
  }
  {  // a new request while a round is open replaces it
    CoverAuth a;
    a.request(1, true, AuthService::ready, 0);
    a.init(kUid, true, AuthService::ready, 1);
    CHECK(a.request(0x64, true, AuthService::ready, 2) == Do::sendInit && a.stage() == Stage::sentInit && zero(a.uid()));
    CHECK(a.counters().failed == 1);
  }
  printf("%s: cover authentication rounds: %u checks\n", failures ? "FAIL" : "PASS", checks);
  return failures != 0;
}
