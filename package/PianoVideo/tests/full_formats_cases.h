// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Included by vt_cancel_host.cpp. Real transport, worker and Demt ACKs.
// Only the native peer records the bytes and visibility delivered to Iris.
namespace full_formats {
using Bytes = std::vector<uint8_t>;
using vtfixture::appendAtom;
static Bytes atom(uint32_t kind, const Bytes &body) {
  Bytes out;
  appendAtom(out, kind, body.data(), uint32_t(body.size()));
  return out;
}
static Bytes annex(const std::vector<Bytes> &units) {
  Bytes out;
  for (const auto &u : units) {
    out.insert(out.end(), {0,0,0,1});
    out.insert(out.end(), u.begin(), u.end());
  }
  return out;
}
struct Replay {
  Harness h{false};
  std::vector<Bytes> received;
  std::vector<unsigned> visibility;
  unsigned serial = 0;
  explicit Replay(bool direct = false) {
    native.reset();
    wideHeld = true;
    native.direct = direct;
    native.noShow = true; native.copyNoShow = !direct;
    native.submitLimit = UINT32_MAX;
    native.observe = [this](const uint8_t *au, uint32_t bytes, const pianovideo::codec::Picture &pic) {
      received.emplace_back(au, au + bytes);
      visibility.push_back(pic.hiddenOnly ? 2 : pic.hasHidden ? 1 : 0);
    };
    h.allowEmpty = true;
  }
  ~Replay() {
    if (h.workerThread.joinable()) {
      h.invalidating = true;
      h.requestType(cc("dinv"), 900);
      while (!h.dinvReplies) h.pump();
      h.workerThread.join();
      assert(!h.pending && !h.dinvStatus && !native.loans && native.closes == 1);
    }
    native.observe = {};
    wideHeld = false;
  }
  bool start(uint32_t tag, const Bytes &record, unsigned w = 1920, unsigned height = 1080, bool twice = false, bool duplicateParam = false) {
    if (h.createDecoder(tag) || replyStatus(h)) return false;
    const auto kind = tag == cc("avc1") ? cc("avcC") : tag == cc("av01") ? cc("av1C") :
                      tag == cc("vp09") ? cc("vpcC") : cc("hvcC");
    Bytes b(150 + (8 + record.size()) * (twice ? 2 : 1));
    Writer writer(b.data(), b.size());
    writer.header(cc("dsta"), FlagRequest, h.session()->uuid, 2);
    auto *p = b.data() + writer.size(), *d = p + 16;
    put32(p, b.size() - writer.size()); put32(p+4, cc("para"));
    put32(p+8, cc(",fds")); put32(p+12, cc("=fds"));
    put32(d, b.size() - writer.size() - 16); put32(d+4, tag); put32(d+32, (w << 16) | height);
    for (unsigned i = 0; i <= unsigned(twice); ++i) {
      auto *ext = d+86+i*(8+record.size());
      put32(ext, 8+record.size()); put32(ext+4, kind); memcpy(ext+8, record.data(), record.size());
    }
    if (duplicateParam) {
      const Bytes param(b.begin()+writer.size(),b.end());
      b.insert(b.end(),param.begin(),param.end());
    }
    kernelThreadJoinTarget = h.joinTarget;
    const int rc = h.ingress(b.data(), b.size());
    kernelThreadJoinTarget = nullptr;
    const bool ok = !rc && !replyStatus(h) && h.session()->started;
    h.messages.clear();
    return ok;
  }
  int send(const Bytes &au, Bytes meta = {}, bool reset = false, bool fragmented = false, bool options = false, bool display = false) {
    const auto id = ++serial;
    const auto token = h.token(id);
    const uint32_t one = 1;
    if (!options) appendAtom(meta, cc("nsmp"), &one, 4);
    if (reset) {
      Bytes value{'b','p','l','i','s','t','0','0',9};
      const auto dict = atom(cc("dict"), vtfixture::entry(10, cc("bulv"), value));
      appendAtom(meta, cc("satt"), dict.data(), dict.size());
    }
    appendAtom(meta, cc("sdat"), au.data(), au.size());
    auto sbf = atom(cc("sbuf"), meta);
    for (uint32_t at = 0; at < sbf.size();) {
      const uint32_t bytes = fragmented ? std::min<uint32_t>(sbf.size() - at, (2u << 20) - 256) : sbf.size();
      const bool last = at + bytes == sbf.size();
      Bytes chunk(bytes + 256);
      Writer w(chunk.data(), chunk.size());
      w.header(cc("dfrm"), last ? FlagRequest : 0x10u, h.session()->uuid, last ? 100 + id : 0);
      if (!at) {
        w.s64(cc(",frm"), token);
        if (options) { w.s32(cc(",dfl"), 3); w.u32(cc(",fop"), 0); }
        else w.u32(cc(",dfl"), display ? 1 : 3);
      }
      w.sample(cc(",sbf"), sbf.data() + at, bytes);
      assert(w.ok());
      if (int rc = h.ingress(w, chunk.data())) return rc;
      if (!last) assert(!native.accepted && !h.pending);
      at += bytes;
    }
    assert(h.completions.emplace(token, 0).second);
    ++h.pending;
    while (h.pending) h.pump();
    cadence_test::finish(h);
    assert(h.empties == h.admissions && !h.dbufs && !h.errors);
    return 0;
  }
};
static bool seek(bool direct, bool initial) {
  Replay r(direct);
  hevcfixture::Fixture f;
  if (!r.start(direct ? cc("hev1") : cc("hvc1"), f.hvcc)) return false;
  const auto unit = [&](unsigned type) { return avcfixture::lengthPrefixed({f.slice(type)}); };
  if (r.send(unit(1)) != kBadData) return false;
  if (!initial && r.send(unit(19))) return false;
  const auto cra = avcfixture::lengthPrefixed({f.slice(21), f.slice(21,2,0,0,1,1)});
  if (r.send(cra, {}, !initial)) return false;
  const auto prefix = initial ? r.h.session()->config.parameterBytes() : 0;
  const auto &out = r.received.back();
  if (out.at(prefix+4) != (initial ? 42 : 32) ||
      out.at(prefix+8+f.slice(21).size()) != (initial ? 42 : 32)) return false;
  const auto count = r.received.size();
  if (r.send(unit(8),{},false,false,false,true) || r.send(unit(9),{},false,false,false,true) || r.received.size() != count) return false;
  if (r.send(unit(6)) || r.send(unit(21)) || r.send(unit(8)) || r.send(unit(16)) || r.send(unit(9))) return false;
  return r.received.size() == count + 4 && r.h.empties == count + 7 &&
         native.opens == 1 && (!direct || native.arms == count + 4);
}
static int run() {
  unsigned total = 0, failed = 0;
  auto test = [&](const char *name, auto fn) {
    ++total;
    const bool pass = fn();
    failed += !pass;
    printf("%s %s\n", pass ? "PASS" : "FAIL", name);
    fflush(stdout);
  };
  const hevcfixture::Fixture f;
  const auto au = avcfixture::lengthPrefixed({f.slice()});
  test("padded-hvc1-cropped-SPS-window", [&] {
    Replay r;
    hevcfixture::Vui vui{.fullRange=true, .displayBottom=2};
    hevcfixture::Fixture crop(10,true,1920,1088,120,8,2,&vui);
    if (!r.start(cc("hvc1"), crop.hvcc, 1936, 1088)) return false;
    const auto &c = r.h.session()->config;
    return c.s.width == 1920 && c.s.height == 1080 && c.s.codedHeight == 1088 &&
           c.pixelFormat() == cc("xf20") && !r.send(avcfixture::lengthPrefixed({crop.slice()}));
  });
  test("hev1-all-sets-in-band-and-many-slices", [&] {
    Replay r;
    auto rec = f.hvcc, second = f.pps;
    second.back() ^= 0x40;
    ++rec[22]; hevcfixture::appendConfigArray(rec, 34, second);
    if (!r.start(cc("hev1"), rec, 1904, 1064)) return false;
    std::vector<Bytes> units{f.vps,f.sps,second};
    for (unsigned i=0; i<256; ++i) units.push_back(f.slice(19,2,0,0,1,i));
    if (r.send(avcfixture::lengthPrefixed(units))) return false;
    units.insert(units.begin(), {f.vps,f.sps,f.pps,second});
    const auto &c = r.h.session()->config;
    return r.received[0] == annex(units) && c.s.width == 1904 && c.pscWidth() == 1920;
  });
  test("avc-all-sets-short-length", [&] {
    Replay r;
    avcfixture::Stream a(320,240,21);
    Bytes record(a.avcc.begin(),a.avcc.begin()+8+a.sps.size());
    record[4] = 0xfd;
    record.push_back(100);
    std::vector<Bytes> sets{a.sps};
    for (unsigned i=0; i<100; ++i) {
      record.insert(record.end(), {0, uint8_t(a.pps.size())});
      record.insert(record.end(), a.pps.begin(), a.pps.end()); sets.push_back(a.pps);
    }
    Bytes idr = a.idr(), small{0,uint8_t(idr.size())};
    small.insert(small.end(), idr.begin(), idr.end()); sets.push_back(idr);
    return r.start(cc("avc1"), record, 320,240) && !r.send(small) && r.received[0] == annex(sets);
  });
  test("duplicate-image-description", [&] {
    Replay r;
    return r.start(cc("hvc1"),f.hvcc,1920,1080,false,true) && !r.send(au);
  });
  test("duplicate-start-main-still", [&] {
    Replay r;
    hevcfixture::Fixture still(8,true,1920,1080,120,0,2,nullptr,nullptr,3);
    return r.start(cc("hvc1"), still.hvcc, 1920,1080,true) && !r.send(au) && r.h.session()->config.hfiProfile()==1;
  });
  test("duplicate-benign-fdsc-and-sample-geometry", [&] {
    Replay r;
    const auto desc = atom(cc("fdsc"), vtfixture::sampleFormatBody(f.hvcc,false,true,cc("hev1"),9000,81));
    auto meta = desc;
    meta.insert(meta.end(),desc.begin(),desc.end());
    return r.start(cc("hvc1"),f.hvcc) && !r.send(au,meta) && r.received.size()==1;
  });
  test("ssiz-padding-and-truncation", [&] {
    Replay r;
    const uint32_t size = au.size();
    Bytes meta, padded = au;
    appendAtom(meta,cc("ssiz"),&size,4); padded.resize(size+21,0xcd);
    auto cut = au; cut.pop_back();
    if (!r.start(cc("hvc1"),f.hvcc) || r.send(cut) != kBadData || r.send(cut,meta) != kBadData || r.send(padded,meta)) return false;
    return r.received[0] == annex({f.vps,f.sps,f.pps,f.slice()});
  });
  test("optional-clock-and-frame-options", [&] {
    Replay r;
    return r.start(cc("hvc1"),f.hvcc) && !r.send(au,atom(cc("stia"),{1,2,3}),false,false,true);
  });
  test("fragmented-5MiB", [&] {
    Replay r;
    auto picture = f.slice();
    picture.resize(5u<<20,0x55);
    return r.start(cc("hvc1"),f.hvcc) && !r.send(avcfixture::lengthPrefixed({picture}),{},false,true) &&
           r.received[0] == annex({f.vps,f.sps,f.pps,picture});
  });
  test("fragment-error-recovery-and-invalidation", [&] {
    Replay r;
    if (!r.start(cc("hvc1"),f.hvcc)) return false;
    auto fragment = [&](unsigned id) {
      uint8_t bytes[128];
      Writer w(bytes,sizeof bytes);
      w.header(cc("dfrm"),0x10,r.h.session()->uuid,0);
      w.s64(cc(",frm"),r.h.token(id));
      w.sample(cc(",sbf"),au.data(),1);
      return r.h.ingress(w,bytes);
    };
    // The second first chunk is an invalid continuation. Its partial
    // payload must not be prepended to the next independent sample.
    return !fragment(70) && fragment(71)==kBadData && !r.send(au) &&
           r.received.size()==1 && !fragment(72);
  });
  test("initial-CRA-copy", [] {return seek(false,true);});
  test("initial-CRA-direct", [] {return seek(true,true);});
  test("seek-reset-copy", [] {return seek(false,false);});
  test("seek-reset-direct", [] {return seek(true,false);});
  test("av1-groups-config-prefix-hidden-then-shown", [] {
    Replay r;
    Bytes record{0x81,31,0x0c,0,0x0a,3,0,0,0};
    Bytes hidden{0x1a,2,0,0,0x22,2,0x90,0,0x22,1,0xff};
    Bytes mixed = hidden;
    mixed.insert(mixed.end(),{0x32,2,0x30,0});
    Bytes prefixed(record.begin()+4,record.end());
    prefixed.insert(prefixed.end(),hidden.begin(),hidden.end());
    return r.start(cc("av01"),record) && !r.send(hidden) && !r.send(mixed) &&
      r.h.session()->config.hfiLevel()==17 && r.received[0]==prefixed && r.received[1]==mixed &&
      r.visibility==std::vector<unsigned>({2,1}) && r.send({0x22,2,0x90,0})==kBadData;
  });
  test("vp9-short-hidden-superframe", [] {
    Replay r;
    return r.start(cc("vp09"),{1,0,0,0,0,41,0x83,1,1,1,0,0}) &&
      r.h.session()->config.pixelFormat()==cc("420f") && !r.send({0x80,0x49,0x83,0x42}) &&
      !r.send({0x84,0}) && !r.send({0x84,0,0x86,0,0xc1,2,2,0xc1}) &&
      r.visibility==std::vector<unsigned>({2,2,1});
  });
  printf("full-formats %u/%u passed\n", total-failed, total);
  return failed != 0;
}
}
