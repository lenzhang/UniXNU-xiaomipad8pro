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
  // Firmware may omit the optional properties for either packed codec.
  // A hidden-only AU completes once. A mixed AU recycles its first FBD
  // and owns its token until the visible picture actually arrives.
  for (bool av1 : {false,true}) {
    Fixture f;
    CHECK(av1 ? f.layout.initAv1(320,256,8) : f.layout.initVp9(320,256,8));
    f.peer.omitOptional=true;
    f.peer.n=f.tx.psc.n=av1?11:9;
    f.peer.pscResolution=f.tx.psc.resolution=(320u<<16)|256;
    f.peer.pscCrop1=f.tx.psc.crop[1]=16;
    f.tx.initialPsc=f.tx.psc;
    const uint8_t hiddenAv1[]={0x32,2,0x00,0};
    const uint8_t hiddenVp9[]={0x84,0};
    CHECK(f.tx.nativeInput(f.sid,av1?hiddenAv1:hiddenVp9,av1?sizeof hiddenAv1:sizeof hiddenVp9,
                           4,stream::Visibility::HiddenOnly));
    const int rc=f.tx.transaction();
    CHECK(!rc && f.tx.rawStarted);
    if (rc) { f.tx.shutdown(); continue; }
    f.peer.output(4,0x40); f.pump();
    SelfTest<Peer>::OutputFrame out;
    CHECK(f.tx.popOutput(out) && out.token==4 && !out.bytes);
    CHECK(!f.tx.releaseOutput(out.index,4));
    const uint8_t mixedAv1[]={0x32,2,0x00,0,0x32,2,0x30,0};
    const uint8_t mixedVp9[]={0x84,0,0x86,0,0xc1,2,2,0xc1};
    CHECK(!f.tx.streamSubmit(av1?mixedAv1:mixedVp9,av1?sizeof mixedAv1:sizeof mixedVp9,
                             5,stream::Visibility::Mixed));
    f.peer.output(5,0x40); f.pump();
    CHECK(!f.tx.popOutput(out) && f.tx.ledger.find(5));
    f.peer.output(5); f.pump();
    CHECK(f.tx.popOutput(out) && out.token==5 && out.bytes);
    CHECK(!f.tx.releaseOutput(out.index,5));
    CHECK(!f.tx.popOutput(out) && !f.tx.ledger.pending);
    f.close();
  }
}
