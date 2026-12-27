// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Run the real boot, debug-queue drain, fault and teardown paths on the register model.
#define main bringup_suite
#include "bringup_host.cpp"
#undef main

int main()
{
  testram::bind();
  {
    Run x;
    CHECK(x.go() == kOk);
    x.m->lines.clear();
    CHECK(x.b->teardown(&x.mem) == kOk && x.m->allOff() && !x.b->dmaHeld);
    std::printf("healthy teardown %zu lines\n", x.m->lines.size());
    for (const auto &line : x.m->lines) std::printf("%s\n", line.c_str());
    CHECK(x.m->lines.empty());
  }
  {
    Run x;
    x.m->pixelTableAvailable = true;
    CHECK(x.go() == kOk);
    auto &b = *x.b;
    auto &m = *x.m;
    std::printf("core start %zu lines\n", m.lines.size());
    CHECK(m.lines.size() == 1 && m.logged("native core ready: firmware video-firmware.vpu35.model"));
    m.lines.clear();
    for (unsigned i = 0; i < 40; ++i) {
      char message[32];
      std::snprintf(message, sizeof message, "firmware line %u", i);
      m.debugLine(message);
      b.drainDebug();
      CHECK(b.checkFault() == kOk && vsmmu::tlbSync(b.ops, b.plan.cb()));
    }
    std::printf("40 healthy polls %zu lines\n", m.lines.size());
    CHECK(m.lines.empty());
    m.lines.clear();
    CHECK(b.pixelRouted.bank);
    m.R(kSmmu + b.pixelPlan.cb() + vsmmu::kFsr) = 2;
    m.R(kSmmu + b.pixelPlan.cb() + vsmmu::kFarLo) = 0x83a7f000;
    CHECK(b.checkFault(false, 17) == kErrFault);
    CHECK(b.rep.pixelFsr == 2 && !b.rep.primaryFsr);
    CHECK(m.logged("seen by session 00000011") && m.logged("83a7f000") && m.logged("CBFRSYNRA"));
    const auto first = m.lines;
    CHECK(b.checkFault(false, 17) == kErrFault && m.lines == first);
    m.f.tlbStuck = true;
    CHECK(!vsmmu::tlbSync(b.ops, b.plan.cb()) && m.logged("bank sync") && m.logged("timed out"));
    b.v3fail(kStepHfiWait, kErrFault);
    unsigned expected = 8;  // newest 32 of 40
    for (const auto &line : m.lines)
      if (line.starts_with("fw: ")) CHECK(line == "fw: firmware line " + std::to_string(expected++));
    CHECK(expected == 40);
  }
  {
    Run x;
    x.m->f.fwNoVersion = true;
    CHECK(x.go() == kErrHfiTimeout);
    CHECK(x.m->logged("fw: VIDEO: system init") && x.m->logged("init 1 init-failed 0 version 0"));
    CHECK(x.m->logged("first-error -20 stage 48"));
  }
  return failures != 0;
}
