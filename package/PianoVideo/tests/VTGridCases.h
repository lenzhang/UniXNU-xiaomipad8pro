// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Runs through the same decoder selector and native peer as vt_cancel_host.
#pragma once
namespace gridtest {
static void negotiation() {
  native.reset();
  Harness h(false);
  const hevcfixture::Fixture tile(8,true,320,240);
  assert(!h.createDecoder(cc("hvc1")) && replyStatus(h)==0);
  h.messages.clear();
  assert(!h.startAvc(320,240,tile.hvcc.data(),unsigned(tile.hvcc.size()),true,cc("dsts")));
  const int result=replyStatus(h);
  std::fprintf(stderr,"dsts status %d messages %zu native prepares %u\n",result,h.messages.size(),native.prepares.load());
  assert(!result && h.messages.size()==2 && native.prepares==1);
  const auto &wire=h.messages.front();
  Header hdr;
  assert(header(wire.data(),unsigned(wire.size()),hdr) && hdr.type==cc("TDsr") && !hdr.flags && !hdr.request);
  assert(!std::memcmp(hdr.uuid,h.session()->uuid,16));
  Param canvas,limits;
  assert(param(wire.data(),unsigned(wire.size()),cc(",cba"),canvas));
  assert(param(wire.data(),unsigned(wire.size()),cc(",tdr"),limits));
  std::printf("TDsr bytes %zu canvas %u requirements %u\n",wire.size(),canvas.size,limits.size);
  h.requestType(cc("dinv"),3);
  h.workerThread.join();
  assert(!replyStatus(h) && native.closes==1);
  native.reset();
}
}
