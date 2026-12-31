// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from drivers/soc/torch/tests/torch_host.cpp. See ../UPSTREAM.
struct Fake {
  uint8_t reg[256] = {};
  unsigned reads = 0;
  std::vector<uint8_t> writes;
  bool corrupt = false, failSample = false;
  uint8_t hotAtLowest = 0, thrsh1Lowered = 0xff;

  static bool read(void *p, uint8_t r, uint8_t *v, unsigned n)
  {
    auto &f = *static_cast<Fake *>(p);
    ++f.reads;
    memcpy(v, f.reg + r, n);
    if (f.corrupt && r == kRegItarget0) *v ^= 1;
    if (r == kRegStatus2 && n == 1 && !(f.reg[kRegThermThrsh2] & kThrshMask)) {
      if (f.failSample) return false;
      *v |= f.hotAtLowest;
      f.thrsh1Lowered = f.reg[kRegThermThrsh1] & kThrshMask;
    }
    return true;
  }
  static bool write(void *p, uint8_t r, uint8_t v)
  {
    auto &f = *static_cast<Fake *>(p);
    f.writes.push_back(r);
    f.reg[r] = v;
    return true;
  }
  Bus bus() { return {this, read, write}; }
};

static void testModule()
{
  CHECK(kDefaultLevel == 2 && kHardMaxMa == 400 && kPianoChannelMask == 3);
  Fake f;
  Controller c(f.bus());
  for (unsigned ma = 10; ma <= 400; ma += 10) {
    auto r = c.on(itargetForMa(ma), clampForMa(400));
    CHECK(r.ok && r.writes == r.readbacks && f.reg[kRegChanEn] == 3);
    for (unsigned ch = 0; ch < 2; ++ch) CHECK(f.reg[kRegItarget0 + ch] == ma / 10 - 1);
    CHECK(maForItarget(itargetForMa(ma)) == ma);
  }
  f.corrupt = true;
  CHECK(!c.on(19, 39).ok);
  f.corrupt = false;
  auto off = c.off();
  CHECK(off.ok && off.writes == off.readbacks && !f.reg[kRegChanEn]);

  const std::vector<uint8_t> onOrder = {0x7a, 0x78, 0x7a, 0x78, 0x4e, 0x46, 0x4a, 0x4b,
                                        0xed, 0x42, 0x43, 0x49, 0x3e, 0x3f, 0x46, 0x4e};
  const std::vector<uint8_t> offOrder = {0x4e, 0x46, 0x42, 0x43};
  for (unsigned ch : {0u, 1u}) {
    Fake lamp;
    Torch torch(lamp.bus(), 400);
    lamp.reg[kRegStatus1] = 2u << (2 * ch);
    lamp.reg[kRegIntRtSts] = kRtFault;
    CHECK(torch.request(1, 400, 0).lit && torch.poll(1000).lit && lamp.reg[kRegChanEn] == 3);
    CHECK(lamp.writes == onOrder);
    lamp.writes.clear();
    lamp.reg[kRegStatus1] |= 1u << (2 * (1 - ch));
    CHECK(torch.poll(1001).lit && lamp.writes.empty() && torch.request(1002, 0, 0).steps.ok && lamp.writes == offOrder);
    CHECK(!lamp.reg[kRegModuleEn] && !lamp.reg[kRegChanEn]);
  }

  for (unsigned rev : {1u, 2u}) {
    Fake warm;
    warm.reg[kRegThermThrsh1] = 0x85;
    warm.reg[kRegThermThrsh2] = 0x44;
    warm.hotAtLowest = rev == 1 ? kSts2Otst1 : kSts2Otst2;
    Torch torch(warm.bus(), 400);
    Survey s;
    s.revision = rev;
    torch.checkBootState(0, s);
    CHECK(torch.request(1, 400, 0).ma == 400 && torch.poll(2000000).lit);
    CHECK(warm.thrsh1Lowered == (rev == 1 ? 3 : 0));
    CHECK(warm.writes == onOrder && warm.reg[kRegThermThrsh1] == 0x85 && warm.reg[kRegThermThrsh2] == 0x44);
    warm.writes.clear();
    warm.failSample = true;
    CHECK(!torch.request(2000001, 100, 1).lit && !warm.reg[kRegChanEn]);
    CHECK(warm.writes == std::vector<uint8_t>({0x7a, 0x78, 0x7a, 0x78, 0x4e, 0x46, 0x42, 0x43}));
    CHECK(warm.reg[kRegThermThrsh1] == 0x85 && warm.reg[kRegThermThrsh2] == 0x44);
  }
}
