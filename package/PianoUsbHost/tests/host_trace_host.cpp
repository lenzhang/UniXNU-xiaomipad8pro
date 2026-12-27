// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos, 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/soc/usb/host/tests/host_trace.cpp: its checks of the steps and of the loan's line; the persistent bytes are not here.
// HostTrace.h: what a loan leaves for the registry.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 -I../../include host_trace_host.cpp -o /tmp/host_trace_host && /tmp/host_trace_host
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "HostTrace.h"
using namespace pianousbhost::trace;

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); std::abort(); } } while (0)

int main()
{
  char loan[600];
  Trace w;
  w.advance(kSwitch, 10);   // nothing before a begin
  CHECK(w.step == kIdle);
  w.begin(10000);
  w.advance(kRelease, 10100);
  w.advance(kAppleUp, 13250);
  w.advance(kAppleUp, 14000);       // the first arrival counts
  w.advance(kSwitch, 14100);        // no step back
  w.advance(kReturn, 70120);
  w.end();
  loanLine(loan, sizeof loan, w);   // the steps survive the end
  CHECK(!strcmp(loan, "loan 1: 1 loan begun +0.0 s, 2 gadget release asked +0.1 s, 6 Apple xHCI running +3.2 s, "
                      "11 loan returning +60.1 s"));
  w.begin(80000);
  loanLine(loan, sizeof loan, w);
  CHECK(!strcmp(loan, "loan 2: 1 loan begun +0.0 s"));
  w.advance(kReturn, 80100);        // a loan that ended before it ran
  loanLine(loan, sizeof loan, w);
  CHECK(!strcmp(loan, "loan 2: 1 loan begun +0.0 s, 11 loan returning +0.1 s"));
  for (size_t size = 0; size < sizeof loan; ++size) {   // never past the buffer
    memset(loan, 'x', sizeof loan);
    CHECK(loanLine(loan, size, w) < (size ? size : 1) && loan[size] == 'x');
  }
  std::puts("usb-host-trace: ok");
}
