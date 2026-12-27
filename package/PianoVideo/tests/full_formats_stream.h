// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Included by stream_host.cpp to run the production HFI state machine.
static void fullFormatsStream() {
  {
    Fixture f;
    stageGeometry(f,320,240);
    f.peer.pscPoc=2; f.peer.pscProfile=17; f.peer.pscLevel=12;
    f.peer.n=8;
    CHECK(f.tx.nativeInput(f.sid,kAccessUnit,sizeof kAccessUnit,1));
    const int rc=f.tx.transaction();
    CHECK(!rc && f.tx.rawStarted && f.tx.expectedPoc==2 &&
          f.tx.expectedProfile==17 && f.tx.expectedLevel==12);
    if (!rc) {
      CHECK(f.peer.dpbs==8 && f.peer.ftbs==4);
      f.close();
    } else f.tx.shutdown();
  }
  {
    Fixture f;
    stageGeometry(f,320,240);
    std::vector<uint8_t> payload(8u<<20,0x55);
    CHECK(f.layout.inputBytes()>=payload.size());
    CHECK(!f.tx.nativeInput(f.sid,payload.data(),uint32_t(payload.size()+1),2));
    const bool accepted=f.tx.nativeInput(f.sid,payload.data(),uint32_t(payload.size()),2);
    CHECK(accepted);
    if (accepted) {
      CHECK(!f.tx.transaction());
      CHECK(f.peer.inputs[0][7]==payload.size());
      f.pump();
      CHECK(!f.tx.streamSubmit(payload.data(),uint32_t(payload.size()),3));
      CHECK(f.peer.etbs==2);
      f.close();
    }
  }
  {
    Fixture f;
    CHECK(f.layout.initHevc(320,256,8));
    auto &p=f.tx.psc;
    p.returned=0x2a; p.resolution=(320u<<16)|256; p.crop[1]=16;
    p.depth=0x80008; p.n=16;
    CHECK(f.tx.pscSupported());
    p.n=f.layout.maxN()+1; CHECK(!f.tx.pscSupported());
    p.n=4; p.depth=0xa000a; CHECK(!f.tx.pscSupported());
    p.depth=0x80008; p.crop[1]=18; CHECK(!f.tx.pscSupported());
    CHECK(f.layout.initHevc(720,5120,8));
  }
}
