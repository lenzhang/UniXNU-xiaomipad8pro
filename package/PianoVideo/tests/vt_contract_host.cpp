// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I ../vt vt_contract_host.cpp -o /tmp/vt_contract_host && /tmp/vt_contract_host
#include "full_formats_qualification.h"
#include "PianoVideoVTContract.h"
#include "PianoVideoVTClient.h"
#include "HEVCFixture.h"
#include "VTFrameFixture.h"
using namespace vtfixture;
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
using namespace pianovideo;
static int failures;
#define CHECK(x) do { if(!(x)){std::printf("FAIL line %d: %s\n",__LINE__,#x); ++failures;} } while(0)
// Our synthesized headers isolate each admission boundary; actual Apple wire
// serialization and every compressed packet are also checked by video-v6 --self-test.
struct BitWriter {
  std::vector<uint8_t> raw; unsigned bit = 0;
  void put(uint32_t value, unsigned n) {
    for (unsigned i = n; i; --i) { if (!bit) raw.push_back(0); raw.back() |= ((value >> (i - 1)) & 1) << (7 - bit); bit = (bit + 1) % 8; }
  }
  void ue(uint32_t n) { ++n; unsigned bits = 0; for (auto v = n; v; v >>= 1) ++bits; put(0,bits-1); put(n,bits); }
  void se(int n) { ue(n <= 0 ? uint32_t(-2*n) : uint32_t(2*n-1)); }
  std::vector<uint8_t> nal(uint8_t header) {
    put(1,1); while (bit) put(0,1);
    std::vector<uint8_t> out{header}; unsigned zeros = 0;
    for (auto b:raw) { if (zeros >= 2 && b <= 3) { out.push_back(3); zeros=0; } out.push_back(b); zeros=b?0:zeros+1; }
    return out;
  }
};
static std::vector<uint8_t> makeSps(unsigned profile=77,unsigned poc=0,unsigned refs=2,unsigned width=19,bool fields=false,bool crop=false,unsigned reorder=1) {
  BitWriter b; b.put(profile,8);b.put(profile==66?0xc0:0x40,8);b.put(13,8);b.ue(0);b.ue(0);b.ue(poc);if(!poc)b.ue(1);
  b.ue(refs);b.put(0,1);b.ue(width);b.ue(14);b.put(!fields,1);b.put(1,1);b.put(crop,1);
  b.put(1,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);b.put(0,1);
  b.put(1,1);b.put(1,1);b.ue(0);b.ue(0);b.ue(9);b.ue(9);b.ue(reorder);b.ue(refs);
  return b.nal(0x67);
}
static std::vector<uint8_t> makePps(bool entropy=true,unsigned groups=0,bool redundant=false,unsigned sps=0) {
  BitWriter b;b.ue(0);b.ue(sps);b.put(entropy,1);b.put(0,1);b.ue(groups);b.ue(1);b.ue(0);b.put(1,1);b.put(2,2);
  b.se(-2);b.se(0);b.se(-2);b.put(1,1);b.put(0,1);b.put(redundant,1);return b.nal(0x68);
}
static std::vector<uint8_t> avcc(const std::vector<uint8_t> &s,const std::vector<uint8_t> &p) {
  std::vector<uint8_t> out{1,s[1],s[2],s[3],0xff,0xe1,uint8_t(s.size()>>8),uint8_t(s.size())};
  out.insert(out.end(),s.begin(),s.end());out.push_back(1);out.push_back(uint8_t(p.size()>>8));out.push_back(uint8_t(p.size()));out.insert(out.end(),p.begin(),p.end());return out;
}
static std::vector<uint8_t> picture(const avc::Config &c,unsigned type,unsigned frame,unsigned poc,unsigned firstMb=0,bool idr=false,bool reference=true,unsigned pps=0) {
  BitWriter b;b.ue(firstMb);b.ue(type);b.ue(pps);b.put(frame,c.s.frameBits);if(idr)b.ue(0);if(!c.s.pocType)b.put(poc,c.s.pocBits);
  return b.nal(uint8_t((reference?0x60:0)|(idr?5:1)));
}
static void appendNal(std::vector<uint8_t> &out,const std::vector<uint8_t> &nal) {
  const auto at=out.size();out.resize(at+4);vtwire::put32(out.data()+at,uint32_t(nal.size()));out.insert(out.end(),nal.begin(),nal.end());
}
static void streamTests() {
  const auto s=makeSps(), p=makePps();auto conf=avcc(s,p);avc::Config c;
  CHECK(avc::config(conf.data(),uint32_t(conf.size()),c));CHECK(c.valid()&&c.pocType==0&&c.hfiProfile()==2&&c.hfiLevel()==4&&c.s.maxReorder==1&&c.s.maxDpb==2);
  codec::Config wrapped;CHECK(codec::parseAvc(conf.data(),uint32_t(conf.size()),wrapped));
  auto formatBody=sampleFormatBody(conf);vtwire::Atom fdsc;fdsc.type=vtwire::cc("fdsc");fdsc.body=formatBody.data();fdsc.size=uint32_t(formatBody.size());
  CHECK(vtcontract::sampleFormat(fdsc,wrapped));
  { const auto twice=sampleFormatBody(conf,false,true);   // the same record twice says one thing
    fdsc.body=twice.data();fdsc.size=uint32_t(twice.size());CHECK(vtcontract::sampleFormat(fdsc,wrapped)); }
  for(auto bad:{sampleFormatBody(conf,true),sampleFormatBody(avcc(makeSps(77,2),p))}){
    fdsc.body=bad.data();fdsc.size=uint32_t(bad.size());CHECK(!vtcontract::sampleFormat(fdsc,wrapped));
  }
  auto invalidFormat=formatBody;invalidFormat[8]^=1;fdsc.body=invalidFormat.data();fdsc.size=uint32_t(invalidFormat.size());CHECK(!vtcontract::sampleFormat(fdsc,wrapped));
  fdsc.body=formatBody.data();for(unsigned n=0;n<formatBody.size();++n){fdsc.size=n;CHECK(!vtcontract::sampleFormat(fdsc,wrapped));}
  CHECK(c.same(c));avc::Config different=c;different.pps[2]^=1;CHECK(!c.same(different));
  CHECK(!avc::config(nullptr,0,different));
  for(auto invalid:{makeSps(100),makeSps(77,0,17),makeSps(77,0,2,120),makeSps(77,0,2,19,true),makeSps(77,0,2,19,false,true)}){
    auto bad=avcc(invalid,p);CHECK(!avc::config(bad.data(),uint32_t(bad.size()),different));
  }
  for(auto invalid:{makePps(true,1),makePps(true,0,true),makePps(true,0,false,1)}){
    auto bad=avcc(s,invalid);CHECK(!avc::config(bad.data(),uint32_t(bad.size()),different));
  }
  for(unsigned i:{0u,5u}){auto bad=conf;bad[i]^=1;CHECK(!avc::config(bad.data(),uint32_t(bad.size()),different));}
  // The record's copies of profile, compatibility and level are not compared with the SPS (avc_config_host.cpp).
  for(unsigned i:{1u,2u,3u}){auto other=conf;other[i]^=1;CHECK(avc::config(other.data(),uint32_t(other.size()),different)&&c.same(different));}
  for(unsigned n=0;n<conf.size();++n)CHECK(!avc::config(conf.data(),n,different));
  std::vector<uint8_t> samples[4];
  appendNal(samples[0],{0x09,0x10});appendNal(samples[0],{0x06,0x80});appendNal(samples[0],picture(c,2,0,0,0,true));
  appendNal(samples[1],picture(c,0,1,6));appendNal(samples[2],picture(c,1,2,2,0,false,false));appendNal(samples[3],picture(c,1,2,4,0,false,false));
  for(auto &sample:samples){
    avc::Picture pic;CHECK(avc::accessUnit(sample.data(),uint32_t(sample.size()),c,&pic));
    std::vector<uint8_t> normalized(sample.size()+c.parameterBytes());
    auto bytes=vtcontract::normalize(sample.data(),uint32_t(sample.size()),normalized.data(),uint32_t(normalized.size()),wrapped,true);
    CHECK(bytes==normalized.size()&&avc::normalized(normalized.data(),bytes,c));
    CHECK(!vtcontract::normalize(sample.data(),uint32_t(sample.size()),normalized.data(),bytes-1,wrapped,true));
    normalized[5]^=1;CHECK(!avc::normalized(normalized.data(),bytes,c));
    vtcontract::InputReport report;
    for(unsigned flags:{0u,1u,2u,3u,4u,5u,6u,8u,9u,11u,15u}) {auto request=frameRequest(sample,flags);CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped)&&report.flags==flags&&report.hasToken&&report.token==124);}
    // Unknown decode flags are the caller's hints.
    for(unsigned flags:{16u,17u,0x80000001u}) {auto request=frameRequest(sample,flags);CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped)&&report.flags==flags);}
    for(auto request:{frameRequest(sample,1,2),frameRequest(sample,1,1,1)})CHECK(!vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped)&&!report.transportReject);
    // IINA.md: FFmpeg/mpv sample buffers carry 0 size and 0 timing entries, so Apple's
    // serializer sends neither ssiz nor stia. Both are optional; when absent the sample size
    // is the AU data length and a sample without timestamps leaves the media clock unset. Either
    // atom alone is still checked byte-exact when present, so these shapes stay accepted.
    for(unsigned mask:{0u,1u,2u}){
      auto request=frameRequest(sample,1,1,0,72,nullptr,mask);
      CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped)&&report.hasToken&&
        !strcmp(report.decision,"accept")&&report.sampleTableAbsent==(mask==0u));
    }
    for(unsigned mask:{0u,2u,4u,6u,14u}){
      const auto request=frameRequest(sample,1,1,0,72,nullptr,mask);
      CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped));
      const auto expected=(mask&8)?FrameClock::Decode:(mask&2)?FrameClock::Presentation:
                          (mask&4)?FrameClock::OutputPresentation:FrameClock::None;
      CHECK(report.clock.source==expected);
      if(mask)CHECK(report.clock.epoch==7 && report.clock.us==((mask&8)?-1000000:-500000));
    }
    // A size past the data is refused, with or without the other atom. A timing entry of another length and an
    // identical second atom lose no picture.
    for(unsigned mask:{1u,3u}){auto request=frameRequest(sample,1,1,1,72,nullptr,mask);
      CHECK(!vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped)&&!strcmp(report.decision,"sample-metadata"));}
    for(unsigned mask:{2u,3u})for(unsigned bytes:{71u,80u}){auto request=frameRequest(sample,1,1,0,bytes,nullptr,mask);
      CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped)&&report.clock.source==(bytes<72?FrameClock::None:FrameClock::Presentation));}
    for(unsigned mask:{1u,2u,3u}){auto request=frameRequest(sample,1,1,0,72,nullptr,mask,true);
      CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped));}
    // nsmp == 1 stays required even when both optional atoms are gone.
    {auto request=frameRequest(sample,1,2,0,72,nullptr,0);
     CHECK(!vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&wrapped)&&!strcmp(report.decision,"sample-metadata"));}
    for(unsigned i=0;i<sample.size();++i)CHECK(!avc::accessUnit(sample.data(),i,c));
  }
  // Multiple slices must retain one picture, strictly increasing MB addresses.
  auto multiple=samples[1];appendNal(multiple,picture(c,0,1,6,120));CHECK(avc::accessUnit(multiple.data(),uint32_t(multiple.size()),c));
  for(auto nal:{picture(c,0,1,6,0),picture(c,0,1,6,300),picture(c,0,2,6,120),picture(c,0,1,8,120),picture(c,0,1,6,120,false,false),picture(c,0,1,6,120,false,true,1)}){
    auto bad=samples[1];appendNal(bad,nal);CHECK(!avc::accessUnit(bad.data(),uint32_t(bad.size()),c));
  }
  // One picture may mix slice types; what else a sample may carry is in avc_config_host.cpp.
  {auto mixed=samples[1];appendNal(mixed,picture(c,2,1,6,120));CHECK(avc::accessUnit(mixed.data(),uint32_t(mixed.size()),c));}
  for(auto nal:{makeSps(77,2),std::vector<uint8_t>{0x05,0x80}}){auto bad=std::vector<uint8_t>{};appendNal(bad,nal);appendNal(bad,picture(c,2,0,0,0,true));CHECK(!avc::accessUnit(bad.data(),uint32_t(bad.size()),c));}
  auto empty=std::vector<uint8_t>{};appendNal(empty,s);appendNal(empty,p);CHECK(!avc::accessUnit(empty.data(),uint32_t(empty.size()),c));
  auto protectedHeader=samples[1];protectedHeader[4]|=0x80;CHECK(!avc::accessUnit(protectedHeader.data(),uint32_t(protectedHeader.size()),c));
  auto badLength=samples[1];vtwire::put32(badLength.data(),uint32_t(badLength.size()));CHECK(!avc::accessUnit(badLength.data(),uint32_t(badLength.size()),c));
  // Every bit of the admitted parameter record is bounded even on malformed
  // input; sanitizer runs exercise this same parser used by the kernel.
  for(unsigned i=0;i<conf.size()*8;++i){auto mutated=conf;mutated[i/8]^=uint8_t(1u<<(i%8));avc::Config parsed;(void)avc::config(mutated.data(),uint32_t(mutated.size()),parsed);}
  uint8_t forbidden[]={0x61,0,0,1};CHECK(!avc::ebsp(forbidden,sizeof forbidden));forbidden[3]=3;CHECK(!avc::ebsp(forbidden,sizeof forbidden));
  uint8_t escaped[]={0x61,0,0,3,2};CHECK(avc::ebsp(escaped,sizeof escaped));escaped[4]=4;CHECK(!avc::ebsp(escaped,sizeof escaped));
}
static void formatScratchTests() {
  using namespace vtwire;
  auto exercise=[](const codec::Config &active,const std::vector<uint8_t> &sample,
                   const std::vector<uint8_t> &matching,const std::vector<uint8_t> &changed) {
    const auto format=[&](const std::vector<uint8_t> &parameters) {
      return sampleFormatBody(parameters,false,false,active.format(),active.s.width,active.s.height);
    };
    const auto original=active;
    codec::Config scratch;
    for(bool matches:{true,false,true}) {
      const auto description=format(matches?matching:changed);
      const auto request=frameRequest(sample,1,1,0,72,&description);
      vtcontract::InputReport report,control;
      CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&active,&scratch)==matches);
      CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),control,&active)==matches);
      CHECK(!strcmp(report.decision,matches?"accept":"sample-format-change"));
      CHECK(!strcmp(report.decision,control.decision)&&active.same(original));
      CHECK(active.same(scratch)==matches);
    }
  };
  const auto matchingAvc=avcc(makeSps(),makePps());
  codec::Config avc;
  CHECK(codec::parseAvc(matchingAvc.data(),uint32_t(matchingAvc.size()),avc));
  std::vector<uint8_t> sample;
  pianovideo::avc::Config syntax;
  CHECK(pianovideo::avc::config(matchingAvc.data(),matchingAvc.size(),syntax));
  appendNal(sample,picture(syntax,2,0,0,0,true));
  exercise(avc,sample,matchingAvc,avcc(makeSps(77,0,2,18),makePps()));
  for(unsigned depth:{8u,10u}) {
    hevcfixture::Fixture fixture(depth),changed(depth==8?10:8);
    codec::Config hevc;
    CHECK(codec::parseHevc(fixture.hvcc.data(),uint32_t(fixture.hvcc.size()),hevc));
    sample.clear();hevcfixture::append(sample,fixture.slice());
    exercise(hevc,sample,fixture.hvcc,changed.hvcc);
  }
}
// dsta fixes the display aperture. A sample description can repeat the coded
// size, the displayed size, or another display hint without resizing the pool.
static void displayGeometryTests() {
  using namespace vtwire;
  using Bytes = std::vector<uint8_t>;
  unsigned rows = 0;
  auto exercise = [&](uint32_t tag, const Bytes &record, const Bytes &changed, const Bytes &sample,
                      unsigned width, unsigned visible, unsigned coded, unsigned padded) {
    Bytes ext;
    appendAtom(ext, tag == cc("avc1") ? cc("avcC") : cc("hvcC"), record.data(), record.size());
    ImageDescription d;
    d.codec = tag; d.width = width; d.height = visible;
    d.extensions = ext.data(); d.extensionsSize = ext.size();
    codec::Config control, active, scratch;
    CHECK(vtcontract::format(d, nullptr, &control));
    const auto outside = sampleFormatBody(record, false, false, tag, session::kMaxDecodeWidth + 2, visible);
    Atom oversized{cc("fdsc"), outside.data(), uint32_t(outside.size())};
    bool overEnvelope = false;
    CHECK(vtcontract::sampleFormat(oversized, control, scratch, &overEnvelope) && !overEnvelope);   // a presentation size
    CHECK(vtcontract::sampleFormat(oversized, control));
    for (auto start : {visible, padded, visible - 8}) {
      d.height = start;
      CHECK(vtcontract::format(d, nullptr, &active));
      const auto expected = start < visible ? start : visible;
      CHECK(active.s.height == expected && active.s.codedHeight == coded && active.s.bottom == coded - expected);
      CHECK(vtcontract::continues(control, active) == (expected == visible));
      CHECK(active.pscWidth() == width && active.pscHeight() == (active.isHevc() ? visible : expected));
      CHECK(codec::sessionMbpf(active) == codec::sessionMbpf(control));
      CHECK(codec::shownMacroblocks(active) == codec::macroblocks(width, expected));
      for (bool stringKey : {false, true}) for (auto height : {visible, padded, visible - 8}) {
        auto submit = [&](const Bytes &parameters, bool accept) {
          const auto body = sampleFormatBody(parameters, false, false, tag, width, height, stringKey);
          Atom fdsc{cc("fdsc"), body.data(), uint32_t(body.size())};
          CHECK(vtcontract::sampleFormat(fdsc, active) == accept);
          const auto request = frameRequest(sample, 1, 1, 0, 72, &body);
          vtcontract::InputReport report;
          CHECK(vtcontract::inputRequest(request.data(), request.size(), report, &active, &scratch) == accept);
          CHECK(!strcmp(report.decision, accept ? "accept" : "sample-format-change"));
          CHECK(active.s.height == expected && active.s.bottom == coded - expected);
        };
        submit(changed, false);
        submit(record, true);
        ++rows;
      }
    }
  };
  const auto record = avcc(makeSps(), makePps());
  avc::Config avc;
  CHECK(avc::config(record.data(), record.size(), avc));
  Bytes idr;
  appendNal(idr, picture(avc, 2, 0, 0, 0, true));
  exercise(cc("avc1"), record, avcc(makeSps(77, 2), makePps()), idr, 320, 240, 240, 256);
  for (unsigned depth : {8u, 10u}) {
    for (unsigned crop : {0u, 8u}) {
      const hevcfixture::Fixture fixture(depth, true, 1920, 1080 + crop, 120, crop);
      const hevcfixture::Fixture changed(depth, false, 1920, 1080 + crop, 120, crop);
      Bytes sample;
      hevcfixture::append(sample, fixture.slice());
      for (auto tag : {cc("hvc1"), cc("hev1")})
        exercise(tag, fixture.hvcc, changed.hvcc, sample, 1920, 1080, 1080 + crop, 1088);
    }
    // Only 1080 visible rows fit the mapped UV plane, even with a padded Y plane.
    native::Layout l;
    l.codec = cc("hvc1"); l.format = depth == 10 ? cc("x420") : cc("420v"); l.bitdepth = depth;
    l.width = l.codedWidth = 1920; l.height = 1080; l.codedHeight = l.scanlines = 1088;
    l.stride = l.width * (depth == 10 ? 2 : 1);
    l.uvOffset = l.stride * l.scanlines; l.bytes = l.uvOffset + l.stride * (l.height / 2);
    CHECK(vtcontract::layout(l, l.bytes));
    l.height = 1088;
    CHECK(!vtcontract::layout(l, l.bytes));
  }
  if (!failures) std::printf("VT_DISPLAY_GEOMETRY_PASS %u changed/clean pairs\n", rows);
}
static void hevcContractTests() {
  using namespace vtwire;
  for(unsigned depth:{8u,10u}){
    hevcfixture::Fixture fixture(depth);codec::Config cfg;
    CHECK(codec::parseHevc(fixture.hvcc.data(),uint32_t(fixture.hvcc.size()),cfg));
    std::vector<uint8_t> sample;hevcfixture::append(sample,fixture.slice());
    for(bool stringKey:{false,true}){
      auto body=sampleFormatBody(fixture.hvcc,false,false,cc("hvc1"),1920,1080,stringKey);
      Atom fdsc{cc("fdsc"),body.data(),uint32_t(body.size())};CHECK(vtcontract::sampleFormat(fdsc,cfg));
      for(unsigned flags:{0u,1u,2u,3u}){
        auto request=frameRequest(sample,flags,1,0,72,&body);vtcontract::InputReport report;
        CHECK(vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&cfg)&&report.picture.idr&&report.flags==flags);
      }
    }
    for(auto body:{sampleFormatBody(fixture.hvcc,true,false,cc("hvc1"),1920,1080),
                   sampleFormatBody(fixture.hvcc,false,false,cc("avc1"),1920,1080)}){
      Atom fdsc{cc("fdsc"),body.data(),uint32_t(body.size())};CHECK(!vtcontract::sampleFormat(fdsc,cfg));
      auto request=frameRequest(sample,0,1,0,72,&body);vtcontract::InputReport report;
      CHECK(!vtcontract::inputRequest(request.data(),uint32_t(request.size()),report,&cfg)&&!strcmp(report.decision,"sample-format-change"));
    }
    hevcfixture::Fixture other(depth==8?10:8);auto changed=sampleFormatBody(other.hvcc,false,false,cc("hvc1"),1920,1080);
    Atom fdsc{cc("fdsc"),changed.data(),uint32_t(changed.size())};CHECK(!vtcontract::sampleFormat(fdsc,cfg));
    std::vector<uint8_t> extensions;appendAtom(extensions,cc("hvcC"),fixture.hvcc.data(),uint32_t(fixture.hvcc.size()));extensions.resize(extensions.size()+4);
    ImageDescription d;d.codec=cc("hvc1");d.width=1920;d.height=1080;d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());
    codec::Config parsed;vtcontract::FormatReport report;CHECK(vtcontract::format(d,&report,&parsed)&&parsed.same(cfg)&&report.terminalZero);
    d.codec=cc("hev1");CHECK(vtcontract::format(d,&report,&parsed)&&parsed.same(cfg));
    const auto hev1=sampleFormatBody(fixture.hvcc,false,false,cc("hev1"),1920,1080);
    std::vector<uint8_t> inBand;
    for(const auto &nal:{fixture.vps,fixture.sps,fixture.pps,fixture.slice()})hevcfixture::append(inBand,nal);
    auto request=frameRequest(inBand,1,1,0,72,&hev1);
    vtcontract::InputReport input;
    CHECK(vtcontract::inputRequest(request.data(),request.size(),input,&parsed)&&input.picture.idr);
    inBand[4+fixture.vps.size()-1]^=1; // parameter set no longer matches hvcC
    request=frameRequest(inBand,1,1,0,72,&hev1);
    CHECK(vtcontract::inputRequest(request.data(),request.size(),input,&parsed)&&input.picture.idr);   // the firmware reads the stream's own
    d.codec=cc("hvc1");
    --d.width;CHECK(!vtcontract::format(d,&report,&parsed));++d.width;
    const auto original=extensions;extensions.insert(extensions.end()-4,original.begin(),original.end()-4);
    d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());CHECK(vtcontract::format(d,&report,&parsed)&&parsed.same(cfg));   // twice the same record
    extensions[original.size()-4+30]^=1;CHECK(!vtcontract::format(d,&report,&parsed));   // two that differ
    // The declared level refuses no picture the core holds.
    for(const auto &outside:{hevcfixture::Fixture(depth,true,3840,2160,183),
                            hevcfixture::Fixture(depth,true,3840,2160,120),
                            hevcfixture::Fixture(depth,true,1920,1080,183)}) {
      codec::Config wide;CHECK(codec::parseHevc(outside.hvcc.data(),uint32_t(outside.hvcc.size()),wide));
      CHECK(codec::nativeAdmitted(wide) && codec::nativeAdmitted(wide,true));
      std::vector<uint8_t> ext;appendAtom(ext,cc("hvcC"),outside.hvcc.data(),uint32_t(outside.hvcc.size()));
      ImageDescription large;large.codec=cc("hvc1");large.width=wide.s.width;large.height=wide.s.height;
      large.extensions=ext.data();large.extensionsSize=uint32_t(ext.size());
      CHECK(vtcontract::format(large,&report,&parsed)&&!strcmp(report.decision,"accept"));
    }
    hevcfixture::Fixture higher(depth,true,3840,2160,186);
    codec::Config outside;
    CHECK(codec::parseHevc(higher.hvcc.data(),uint32_t(higher.hvcc.size()),outside) && codec::nativeAdmitted(outside,true));
    CHECK(codec::nativeAdmitted(cfg));
  }
}
static std::vector<uint8_t> hevcFormatRequest(uint32_t type, const std::vector<uint8_t> &extensions,
                                              unsigned width, unsigned height) {
  using namespace vtwire;
  const uint32_t imageBytes = 86 + extensions.size();
  std::vector<uint8_t> request(HeaderBytes + 16 + imageBytes);
  uint8_t uuid[16] = {};
  Writer writer(request.data(), request.size());
  writer.header(type, FlagRequest, uuid, 103);
  auto *para = request.data() + HeaderBytes;
  put32(para, 16 + imageBytes);
  put32(para + 4, cc("para"));
  put32(para + 8, cc(",fds"));
  put32(para + 12, cc("=fds"));
  auto *image = para + 16;
  put32(image, imageBytes);
  put32(image + 4, cc("hvc1"));
  put32(image + 32, (width << 16) | height);
  memcpy(image + 86, extensions.data(), extensions.size());
  return request;
}
static void hevcLevel61Tests() {
  using namespace vtwire;
  using namespace hevcfixture;
  codec::Config config;
  vtcontract::FormatReport report;
  unsigned rows = 0;
  const auto check = [&](const Bytes &hvcc, unsigned width, unsigned height, bool wide, bool enabled, const char *decision) {
    Bytes extensions;
    appendAtom(extensions, cc("hvcC"), hvcc.data(), hvcc.size());
    const auto request = hevcFormatRequest(cc("dsta"), extensions, width, height);
    const bool accepted = !strcmp(decision, "accept");
    CHECK(vtcontract::formatRequest(request.data(), request.size(), report, &config, wide, false, enabled) == accepted);
    CHECK(!strcmp(report.decision, decision));
    if (accepted) {
      CHECK(report.admission == codec::Admission::Wide && codec::nativeAdmitted(config, true));
      CHECK(config.hevcHighLevel == (config.s.level > session::kWideHevcLevel));
    }
    ++rows;
  };
  const Vui rate60{.scale=60,.ticks=1}, rate240{.scale=240,.ticks=1};
  for (unsigned depth : {8u, 10u}) {
    for (unsigned level : {156u, 180u, 183u}) {
      const Fixture f(depth, true, 3840, 2160, level, 0, 2, &rate60);
      check(f.hvcc, 3840, 2160, true, false, "accept");
      check(f.hvcc, 3840, 2160, true, true, "accept");
      CHECK(config.s.level == level && config.hfiLevel() == (level == 156 ? 9u : level == 180 ? 10u : 11u));
    }
  }
  check(Fixture(10,true,3840,2160,186).hvcc, 3840, 2160, true, false, "accept");
  check(Fixture(10,true,3840,2160,186).hvcc, 3840, 2160, true, true, "accept");
  check(Fixture(10,true,1920,1080,183).hvcc, 1920, 1080, false, true, "accept");
  check(Fixture(10,true,8192,4352,183).hvcc, 8192, 4352, true, true, "accept");
  check(Fixture(10,true,8194,4320,183).hvcc, 8194, 4320, true, true, "dimensions");
  check(Fixture(10,true,3840,2184,183,24).hvcc, 3840, 2160, true, true, "accept");   // inside the 8K envelope (coded 2184, crop 24)
  check(Fixture(10,true,3840,4360,183,24).hvcc, 3840, 2160, true, true, "accept");   // the container shows a part of it
  check(Fixture(10,true,8192,4360,183).hvcc, 8192, 4320, true, true, "hvcC-configuration");   // more macroblocks than the core
  check(Fixture(10,true,3840,2176,183,16,2,&rate60).hvcc, 3840, 2160, true, true, "accept");
  check(Fixture(10,true,3840,2160,183,0,2,&rate60,nullptr,0,false,7).hvcc,
        3840, 2160, true, true, "accept");
  check(Fixture(8,true,3840,2160,183,0,2,&rate60,nullptr,3).hvcc, 3840, 2160, true, true, "accept");
  check(Fixture(9,true,3840,2160,183).hvcc, 3840, 2160, true, true, "hvcC-configuration");
  check(Fixture(10,true,3840,2160,183,0,2,&rate240,&rate60).hvcc,
        3840, 2160, true, true, "accept");
  check(Fixture(10,true,3840,2160,150,0,2,&rate60).hvcc, 3840, 2160, true, true, "accept");
  check(Fixture(10,true,3840,2160,153,0,2,&rate240).hvcc, 3840, 2160, true, true, "accept");

  const Fixture f(10,true,3840,2160,183,0,2,&rate240);
  auto hvcc = f.hvcc;
  hvcc[19] = 240;
  hvcc[21] |= 0x40; // constantFrameRate with avgFrameRate = 240 * 256
  check(hvcc, 3840, 2160, true, false, "accept");
  check(hvcc, 3840, 2160, true, true, "accept");
  CHECK(report.rate.num == 240 && report.rate.den == 1 && report.rate.workload == codec::kCoreMbps);
  const auto description = sampleFormatBody(hvcc, false, false, cc("hvc1"), 3840, 2160);
  Bytes sample;
  append(sample, f.slice());
  const auto frame = frameRequest(sample,1,1,0,72,&description,11);
  vtcontract::InputReport input;
  CHECK(vtcontract::inputRequest(frame.data(), frame.size(), input, &config) && input.clock.source == FrameClock::Decode);
  CHECK(!vtcontract::inputRequest(frame.data(), frame.size(), input, &config, nullptr, sample.size()-1));
  CHECK(vtcontract::inputRequest(frame.data(), frame.size(), input, &config));
  unsigned sequences = 0;
  for (unsigned requested : {120u, 240u, 241u}) {
    Cadence cadence;
    uint32_t measured = 0, mbps = 0;
    bool tripped = false;
    for (unsigned i = 0; i <= 192; ++i) {
      FrameClock stamp = input.clock;
      stamp.us += int64_t(i) * 1000000 / requested;
      uint32_t window, demand;
      tripped |= cadence.observe(stamp, window, config.s.maxReorder, 32400, codec::kCoreMbps, &demand);
      if (window) { measured = window; mbps = demand; }
    }
    CHECK(measured >= requested * 1000 - 5 && measured <= requested * 1000 + 5);
    CHECK(tripped == (requested > 240));
    CHECK((mbps <= codec::kCoreMbps) == (requested <= 240));
    ++sequences;
  }
  if (!failures) std::printf("VT_HEVC_L61_PASS %u admission rows, %u media-clock sequences and AU cap\n", rows, sequences);
}
static void hevcConfigSeiTests() {
  using namespace vtwire;
  using namespace hevcfixture;
  const Bytes sei = encoderInfoSei();
  for (bool wide : {false, true}) {
    const unsigned width = wide ? 3840 : 1920, height = wide ? 2160 : 1080, level = wide ? 153 : 120;
    const Vui timing{.ticks=1};
    const Fixture f(8, true, width, height, level, 0, 2, &timing), changed(8, false, width, height, level, 0, 2, &timing);
    Bytes fourArrays = f.hvcc;
    ++fourArrays[22];
    appendConfigArray(fourArrays, 0x27, sei);
    Bytes invalid = fourArrays;
    invalid.pop_back(); // Truncated configuration NAL, regardless of SEI payload type.
    const auto extensions = [](const Bytes &config) {
      Bytes out;
      appendAtom(out, cc("hvcC"), config.data(), config.size());
      return out;
    };
    const auto start = hevcFormatRequest(cc("dsta"), extensions(fourArrays), width, height);
    codec::Config control, active, candidate;
    vtcontract::FormatReport format;
    CHECK(codec::parseHevc(f.hvcc.data(), f.hvcc.size(), control));
    CHECK(vtcontract::formatRequest(start.data(), start.size(), format, &active, wide));
    CHECK(active.same(control) && active.parameterBytes() == control.parameterBytes());
    // Exercise the descriptor and Config::same() predicates used by active dcan.
    for (const auto &config : {f.hvcc, fourArrays, changed.hvcc, invalid}) {
      const auto request = hevcFormatRequest(cc("dcan"), extensions(config), width, height);
      const bool parsed = vtcontract::formatRequest(request.data(), request.size(), format, &candidate, wide);
      CHECK(parsed == (config != invalid));
      CHECK((parsed && active.same(candidate)) == (config == f.hvcc || config == fourArrays));
    }
    for (unsigned depth : {8u, 10u}) {
      const Vui full{.fullRange=true, .ticks=1};
      const Fixture coded(depth, true, width, height, level, 0, 2, &full);
      const auto request = hevcFormatRequest(cc("dsta"), extensions(coded.hvcc), width, height);
      CHECK(vtcontract::formatRequest(request.data(), request.size(), format, &candidate, wide));
      CHECK(candidate.pixelFormat() == cc(depth == 10 ? "xf20" : "420f"));
    }
    for (auto kind : {cc("sinf"), cc("avcC"), cc("colr")}) {
      auto ext = extensions(fourArrays);
      const uint8_t fullRange[] = {'n', 'c', 'l', 'x', 0, 1, 0, 1, 0, 1, 0x80};
      appendAtom(ext, kind, fullRange, kind == cc("colr") ? sizeof(fullRange) : 0);
      const auto request = hevcFormatRequest(cc("dsta"), ext, width, height);
      if (kind == cc("colr")) {
        CHECK(vtcontract::formatRequest(request.data(), request.size(), format, &candidate, wide));
        CHECK(candidate.pixelFormat() == cc("420v")); // explicit limited-range SPS
        const Fixture noVui(8, true, width, height, level);
        ext = extensions(noVui.hvcc);
        appendAtom(ext, kind, fullRange, sizeof fullRange);
        const auto container = hevcFormatRequest(cc("dsta"), ext, width, height);
        CHECK(vtcontract::formatRequest(container.data(), container.size(), format, &candidate, wide));
        CHECK(candidate.pixelFormat() == cc("420f"));
        continue;
      }
      CHECK(!vtcontract::formatRequest(request.data(), request.size(), format, &candidate, wide));
      CHECK(!strcmp(format.decision, "protected-or-codec-mismatch"));
    }

    for (bool stringKey : {false, true}) {
      const auto description = sampleFormatBody(fourArrays, false, false, cc("hvc1"), width, height, stringKey);
      for (unsigned type : {16u, 20u, 21u}) {
        Bytes sample;
        append(sample, f.slice(type));
        const auto request = frameRequest(sample, 1, 1, 0, 72, &description);
        vtcontract::InputReport input;
        CHECK(vtcontract::inputRequest(request.data(), request.size(), input, &control));
        CHECK(input.picture.nalType == type && input.picture.idr == (type == 20));
        Bytes expected(sample.size() + control.parameterBytes()), actual(expected.size());
        CHECK(vtcontract::normalize(sample.data(), sample.size(), expected.data(), expected.size(), control, true) == expected.size());
        CHECK(vtcontract::normalize(sample.data(), sample.size(), actual.data(), actual.size(), active, true) == actual.size());
        codec::Picture picture;
        CHECK(actual == expected && codec::normalized(actual.data(), actual.size(), active, &picture));
        CHECK(picture.nalType == type && picture.idr == (type == 20));
      }
      Bytes sample;
      append(sample, f.slice());
      for (const auto &config : {changed.hvcc, invalid}) {
        const auto bad = sampleFormatBody(config, false, false, cc("hvc1"), width, height, stringKey);
        const auto request = frameRequest(sample, 1, 1, 0, 72, &bad);
        vtcontract::InputReport input;
        CHECK(!vtcontract::inputRequest(request.data(), request.size(), input, &active));
        CHECK(!strcmp(input.decision, "sample-format-change"));
      }
    }
  }
  if (!failures) std::puts("VT_HEVC_CONFIG_SEI_PASS fds fdsc indexed/string dcan equality narrow/wide IDR-only start byte-identical");
}
// Independent reader for the bplist object graph emitted to Apple. Check the
// actual nested capability dictionary and inventory, not string substrings.
struct PlistView {
  const uint8_t *p;uint32_t n;uint64_t count,top,table;unsigned offsetBytes,refBytes;
  PlistView(const uint8_t *bytes,uint32_t size):p(bytes),n(size){
    CHECK(n>=40&&!memcmp(p,"bplist00",8));const uint8_t *t=p+n-32;
    offsetBytes=t[6];refBytes=t[7];count=vtwire::be64(t+8);top=vtwire::be64(t+16);table=vtwire::be64(t+24);
    CHECK(offsetBytes&&offsetBytes<=8&&refBytes==1&&top<count&&table+count*offsetBytes<=n-32);
  }
  uint64_t offset(uint64_t id)const{CHECK(id<count);uint64_t at=0;for(unsigned i=0;i<offsetBytes;++i)at=(at<<8)|p[table+id*offsetBytes+i];CHECK(at<table);return at;}
  const uint8_t *body(uint64_t id,unsigned kind,uint64_t &length)const{
    uint64_t at=offset(id);const uint8_t tag=p[at++];CHECK((tag>>4)==kind);length=tag&15;
    if(length==15){const unsigned bytes=1u<<(p[at++]&15);length=0;for(unsigned i=0;i<bytes;++i)length=(length<<8)|p[at++];}
    CHECK(at+length<=table);return p+at;
  }
  bool string(uint64_t id,const char *value)const{uint64_t bytes;const uint8_t *b=body(id,5,bytes);return strlen(value)==bytes&&!memcmp(b,value,bytes);}
  uint64_t key(uint64_t dict,const char *name)const{uint64_t size;const uint8_t *b=body(dict,13,size);for(uint64_t i=0;i<size;++i)if(string(b[i],name))return b[size+i];CHECK(false);return 0;}
  int64_t integer(uint64_t id)const{uint64_t at=offset(id);CHECK(p[at]==0x13);return int64_t(vtwire::be64(p+at+1));}
};
static void gridWriterTests() {
  using namespace vtwire;
  constexpr unsigned cap=vtcontract::gridReplyCapacity();
  uint8_t uuid[16]={0xf1,0x23};
  unsigned cases=0;
  for(bool wide:{false,true}) for(unsigned depth:{8,10}) {
    const hevcfixture::Fixture fixture(depth);
    codec::Config cfg;
    CHECK(codec::parseHevc(fixture.hvcc.data(),unsigned(fixture.hvcc.size()),cfg));
    Plist scratch;
    uint8_t wire[cap];
    Writer out(wire,cap);
    CHECK(vtcontract::gridReply(out,uuid,cfg,wide,scratch));
    if(!out.ok())return;
    const unsigned needed=out.size();
    Header h;
    CHECK(header(wire,needed,h)&&h.type==cc("TDsr")&&!h.flags&&!h.request&&!memcmp(h.uuid,uuid,16));
    Param canvas,requirements;
    CHECK(param(wire,needed,cc(",cba"),canvas)&&canvas.type==cc("=pls"));
    CHECK(param(wire,needed,cc(",tdr"),requirements)&&requirements.type==cc("=pls"));
    CHECK(needed==HeaderBytes+32+canvas.size+requirements.size);
    PlistView c(canvas.value,canvas.size),r(requirements.value,requirements.size);
    uint64_t count;
    const auto *formats=c.body(c.key(c.top,"PixelFormatType"),10,count);
    CHECK(count&&c.integer(formats[0])==cc(depth==8?"420v":"x420"));
    c.body(c.key(c.top,"IOSurfaceProperties"),13,count);
    CHECK(r.p[r.offset(r.key(r.top,"DecoderCanClipEdges"))]==9);
    auto limit=[&](const char *key){return r.integer(r.key(r.top,key));};
    CHECK(limit("MaximumTileWidth")== (wide?8192:1920) && limit("MaximumTileHeight")== (wide?8192:1080));
    CHECK(limit("MaximumCanvasWidth")==8192 && limit("MaximumCanvasHeight")==8192);
    CHECK(limit("MaximumCanvasRowBytes")==16384);
    CHECK(limit("TileWidthPixelAlignment")==2 && limit("TileHeightPixelAlignment")==2 && limit("TileByteAlignment")==1);
    for(auto key:{"MinimumTileWidth","MinimumTileHeight","MinimumDecodableWidth","MinimumDecodableHeight"})CHECK(limit(key)==96);
    for(unsigned n=0;n<=needed;++n){
      uint8_t guard[cap+2];memset(guard,0x5b,sizeof guard);
      Writer trial(guard+1,n);
      const bool fits=vtcontract::gridReply(trial,uuid,cfg,wide,scratch);
      CHECK(fits==(n==needed)&&trial.ok()==fits);
      CHECK(guard[0]==0x5b&&guard[n+1]==0x5b);
      if(fits)CHECK(trial.size()==needed&&!memcmp(guard+1,wire,needed));
      ++cases;
    }
  }
  std::printf("TDsr checked capacities %u writer bound %u\n",cases,cap);
}
static void capabilitiesTests(bool wide,bool hevcL61=false){
  using namespace vtwire;uint8_t bytes[4096];Plist p;
  const int items[]={vtcontract::inventoryEntry(p,false,wide,hevcL61),vtcontract::inventoryEntry(p,true,wide,hevcL61)};
  const int top=p.array(items,2);const uint32_t size=p.write(top,bytes,sizeof bytes);CHECK(size);
  PlistView view(bytes,size);uint64_t count;const auto *entries=view.body(view.top,10,count);CHECK(count==2);
  for(unsigned hevc=0;hevc<2;++hevc){
    const auto id=entries[hevc];CHECK(view.string(view.key(id,"CMClassImplementationID"),hevc?"com.unixnu.pianovideo.decoder.hevc":"com.unixnu.pianovideo.decoder.avc"));
    CHECK(view.integer(view.key(id,"VTRating"))==400&&bytes[view.offset(view.key(id,"IsPreferredInternalPlugin"))]==8);
    uint64_t codecs;const auto *types=view.body(view.key(id,"VTCodecType"),10,codecs);CHECK(codecs==(hevc?2u:1u)&&view.string(types[0],hevc?"hvc1":"avc1"));
    if(hevc)CHECK(view.string(types[1],"hev1"));
    const auto cap=view.key(id,"VTDecoderCapabilities"),profiles=view.key(cap,"VTSupportedProfiles");
    uint64_t number;const auto *values=view.body(profiles,10,number);CHECK(number==3u && view.integer(values[2])==(hevc?3:100));
    CHECK(view.integer(values[0])==(hevc?1:66)&&view.integer(values[1])==(hevc?2:77));
    const auto per=view.key(cap,"VTPerProfileSupport");
    for(const char *profile:hevc?std::vector<const char *>{"1","2","3"}:std::vector<const char *>{"66","77","100"}){
      const auto support=view.key(per,profile);CHECK(bytes[view.offset(view.key(support,"VTIsHardwareAccelerated"))]==9);
      const int level=hevc?(wide?(hevcL61?186:153):120):(wide?62:42);   // AVC advertises its admission ceiling, 6.2, with the 8K envelope
      CHECK(view.integer(view.key(support,"VTMaxDecodeLevel"))==level);
      CHECK(view.integer(view.key(support,"VTMaxPlaybackLevel"))==level);
    }
  }
}
// ---------------------------------------------------------------------------
// Row 66 R1: the refused-message note of the paravirtualization user client. A wallpaper that
// yielded to a player stays parked/lease-pending and keeps asking; the transport keeps refusing
// its dfrm, and the paravirt selector used to log one full line per refused message (plus a
// snapshot under the frame log). This builds the real user-client translation unit over the
// kernel shim with a scripted host transport, so a burst of refusals lands on exactly the
// boundary the bound lives on. The busy/lease answer itself stays the VTHost tests' business
// (tests/vt_cancel_host.cpp parkCases and friends).
#include "vt_cancel_kernel_shim.h"
#define PIANO_VIDEO_VT_PARAVIRT_HOST_TEST
#include "../vt/PianoVideoVTParavirt.cpp"

static std::atomic<int> stubHostRc{0};   // every message's transport answer, chosen by the case
// What the scripted transport does with a message. Unset, it answers at once with the case's status; a
// concurrency case installs a script that parks the calling thread inside the call, or holds the threads of
// one round at a barrier.
struct TransportScript { virtual ~TransportScript() = default; virtual int answer() = 0; };
static std::atomic<TransportScript *> transportScript{nullptr};
static void *stubTransport;   // the client opened last, and its way back to the guest
static bool (*stubSend)(void *, const uint8_t *, uint32_t);
extern "C" {
bool droidvm_vthost_available() {return true;}
void *droidvm_vthost_client_open(void *transport, bool (*send)(void *, const uint8_t *, uint32_t), void *, int,
                                 vtclient::Identity) {
  stubTransport = transport;
  stubSend = send;
  return new pianovideo::SamplePool;
}
void droidvm_vthost_client_close(void *host) {delete static_cast<pianovideo::SamplePool *>(host);}
pianovideo::SamplePool *droidvm_vthost_sample_pool(void *host) {return static_cast<pianovideo::SamplePool *>(host);}
void droidvm_vthost_uuid_removed(void *, const uint8_t *) {}
int droidvm_vthost_message(void *, const uint8_t *, uint32_t, const uint32_t *, unsigned) {
  if (TransportScript *script = transportScript.load()) return script->answer();
  return stubHostRc.load();
}
}

struct StubTask { int pid; };
static int stubTaskPid(proc_t process) { return static_cast<StubTask *>(process)->pid; }

// One opened paravirt user client: the real initWithTask/start/selectors with the scripted
// transport behind selector 3. Selector 0 built exactly one send buffer, the last one in the
// shim's list, so a case writes its message bytes straight into the place the kernel reads them.
static const uint8_t kSession[16] = {0x5e,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};   // the UUID it registers and sends under
struct ParavirtClient {
  AppleVideoToolboxParavirtualizationUserClient *uc = nullptr;
  IOBufferMemoryDescriptor *send = nullptr;
  IODataQueueMemory *queue = nullptr;   // as the guest maps it
  StubTask task;
  explicit ParavirtClient(int pid) : task{pid} {
    proc_pid_hook = stubTaskPid;
    uc = new AppleVideoToolboxParavirtualizationUserClient();   // the kernel's OSTypeAlloc zeroes the object first
    CHECK(uc->initWithTask(&task, nullptr, 0, nullptr));
    CHECK(uc->start(nullptr));
    uint64_t bytes = 0x4000, out[4];
    IOExternalMethodArguments a{};
    a.scalarInputCount = 1; a.scalarInput = &bytes; a.scalarOutputCount = 4; a.scalarOutput = out;
    CHECK(uc->externalMethod(0, &a, nullptr, nullptr, nullptr) == kIOReturnSuccess && a.scalarOutputCount == 3);
    send = IOBufferMemoryDescriptor::allocated.back();
    queue = reinterpret_cast<IODataQueueMemory *>(uintptr_t(out[2]));
    CHECK(send && send->data.size() >= vtwire::HeaderBytes);
    IOExternalMethodArguments u{};
    u.structureInput = kSession; u.structureInputSize = sizeof kSession;
    CHECK(uc->externalMethod(1, &u, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  }
  ~ParavirtClient() { uc->clientClose(); uc->free(); uc->release(); }
};

// One request through the real selector 3 without a CHECK, so a case can send from its own thread and read
// the result afterwards: the session UUID the client registered and one request id, answered by whatever the
// scripted transport does. Any type passes under that UUID; dfrm is the wallpaper's.
struct Sent { bool posted = false, matched = false; uint64_t status = 0; };
static Sent postMessage(ParavirtClient &c, uint64_t request, uint32_t type = vtwire::cc("dfrm")) {
  vtwire::Writer w(static_cast<uint8_t *>(c.send->getBytesNoCopy()), uint32_t(c.send->data.size()));
  w.header(type, vtwire::FlagRequest, kSession, request);
  Sent s;
  s.posted = w.ok() && w.size() == vtwire::HeaderBytes;
  uint64_t length = vtwire::HeaderBytes;
  IOExternalMethodArguments a{};
  a.scalarInputCount = 1; a.scalarInput = &length; a.scalarOutputCount = 1; a.scalarOutput = &s.status;
  s.posted = s.posted && c.uc->externalMethod(3, &a, nullptr, nullptr, nullptr) == kIOReturnSuccess;
  s.matched = s.status == uint64_t(int64_t(stubHostRc.load()));
  return s;
}
static void sendDfrm(ParavirtClient &c, uint64_t request) {
  const Sent s = postMessage(c, request);
  CHECK(s.posted && s.matched);
}
// The same with a request type of the case's choosing.
static void sendTyped(ParavirtClient &c, uint64_t request, uint32_t type) {
  const Sent s = postMessage(c, request, type);
  CHECK(s.posted && s.matched);
}

// The trace snapshots this pid's messages took: ring records written under its pid.
static unsigned countSnapshots(uint32_t pid) {
  unsigned found = 0;
  for (const auto &r : droidvm_vtpv_log) if (r.pid == pid) ++found;
  return found;
}

// The record of one of a pid's requests in a ring, or null (a dropped record is all zero, as a never-used slot).
static const droidvm_vtpv_record *recordIn(const droidvm_vtpv_record *ring, unsigned entries, uint32_t pid, uint64_t request) {
  for (unsigned i = 0; i < entries; ++i) if (ring[i].pid == pid && ring[i].request == request) return ring + i;
  return nullptr;
}
// The kept records of the trace ring, and the copies that are inside their transport call right now.
static const droidvm_vtpv_record *keptRecord(uint32_t pid, uint64_t request) {
  return recordIn(droidvm_vtpv_log, LogEntries, pid, request);
}
static const droidvm_vtpv_record *inFlightRecord(uint32_t pid, uint64_t request) {
  return recordIn(droidvm_vtpv_inflight, InFlightEntries, pid, request);
}

// The capture region publish() allocates: one slot per kept message, its length at +0, its direction at +4
// and the message itself at +8. Whether a request is the captured message of its type and direction.
static bool captured(uint32_t direction, uint32_t type, uint64_t request) {
  if (!capture) return false;
  IOLockLock(captureLock);
  const auto *region = static_cast<const uint8_t *>(capture->getBytesNoCopy());
  bool found = false;
  for (unsigned i = 0; i < CaptureEntries; ++i) {
    const uint8_t *slot = region + i * CaptureBytes;
    uint32_t used = 0, dir = 0;
    memcpy(&used, slot, 4);
    memcpy(&dir, slot + 4, 4);
    if (used && dir == direction && big32(slot + 8 + 8) == type && big64(slot + 8 + 32) == request) found = true;
  }
  IOLockUnlock(captureLock);
  return found;
}

// A transport call that never returns: the sending thread is parked inside droidvm_vthost_message(), as the
// real transport parks on a session lock whose holder is stuck, until the case lets it go. `parked()` is
// true once the thread is in there, and everything it wrote before the call is visible to the case then.
struct BlockedTransport : TransportScript {
  std::mutex mutex;
  std::condition_variable signal;
  unsigned arrived = 0;   // the threads parked inside the call
  bool go = false;
  int answer() override {
    std::unique_lock<std::mutex> held(mutex);
    ++arrived;
    signal.notify_all();
    signal.wait(held, [this] { return go; });
    return stubHostRc.load();
  }
  // True once that many senders are parked: everything they wrote before their call is visible to the case then.
  bool parked(unsigned parties = 1) {
    std::unique_lock<std::mutex> held(mutex);
    return signal.wait_for(held, std::chrono::seconds(20), [this, parties] { return arrived >= parties; });
  }
  void release() {
    std::lock_guard<std::mutex> held(mutex);
    go = true;
    signal.notify_all();
  }
};
// One message sent on its own thread, with that thread's kernel log kept for the case. The destructor lets a
// parked call return and joins, so a failed CHECK cannot leave the thread behind.
struct ParkedSender {
  BlockedTransport &transport;
  std::vector<std::string> log;
  Sent sent;
  std::thread thread;
  ParkedSender(BlockedTransport &t, ParavirtClient &c, uint64_t request) : transport(t),
      thread([this, &c, request] { ioLogCapture = &log; sent = postMessage(c, request); }) {}
  ~ParkedSender() { if (thread.joinable()) { transport.release(); thread.join(); } }
};

// Every thread of one round inside the transport at once, then answered together: they leave the call
// together and meet in refusedNote(), as the user clients of one pid can in the kernel. Spinning, not
// sleeping, keeps them as close together as the barrier left them; the wait is bounded, so a thread that
// never arrives cannot hang the test.
struct BarrierTransport : TransportScript {
  const unsigned parties;
  std::atomic<unsigned> arrived{0};
  std::atomic<bool> go{false};
  explicit BarrierTransport(unsigned n) : parties(n) {}
  int answer() override {
    if (arrived.fetch_add(1) + 1 == parties) go.store(true);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!go.load() && std::chrono::steady_clock::now() < deadline) {}
    return stubHostRc.load();
  }
};

// One round: that many user clients of one pid, each sending one request on its own thread, all refused.
// The kernel log lines of every thread come back in one list.
static std::vector<std::string> raceRound(int pid, unsigned parties, uint64_t request) {
  std::vector<std::unique_ptr<ParavirtClient>> clients;
  for (unsigned i = 0; i < parties; ++i) clients.emplace_back(new ParavirtClient(pid));
  BarrierTransport barrier(parties);
  transportScript = &barrier;
  std::vector<std::vector<std::string>> logs(parties);
  std::vector<Sent> sents(parties);
  std::vector<std::thread> threads;
  for (unsigned i = 0; i < parties; ++i)
    threads.emplace_back([&, i] { ioLogCapture = &logs[i]; sents[i] = postMessage(*clients[i], request + i); });
  std::vector<std::string> lines;
  for (unsigned i = 0; i < parties; ++i) {
    threads[i].join();
    CHECK(sents[i].posted && sents[i].matched);
    lines.insert(lines.end(), logs[i].begin(), logs[i].end());
  }
  transportScript = nullptr;
  return lines;
}
constexpr unsigned RaceRounds = 200;

// The decision lines of a captured log by kind: the refused first lines (the summary line carries the same
// decision words, so it is told apart first), the summary lines, the per-message trace lines ("received count")
// and the accepted decision lines.
struct NoteLines { unsigned full = 0, summary = 0, perMessage = 0, dispatched = 0; };
static NoteLines noteLines(const std::vector<std::string> &log) {
  NoteLines n;
  for (const auto &line : log) {
    const bool refused = line.find("decision host-transport-rejected status ") != std::string::npos;
    if (refused && line.find("summary pid ") != std::string::npos) ++n.summary;
    else if (refused) ++n.full;
    if (line.find("received count ") != std::string::npos) ++n.perMessage;
    if (line.find("decision host-dispatched status 0") != std::string::npos) ++n.dispatched;
  }
  return n;
}

static void refusedNoteTests() {
  const int parkStatus = -12903;   // kBadState: the parked/lease-pending dfrm answer
  // The kernel's own attach: the service is published with its capture region, as a client finds it.
  CHECK(capture && captureLock);   // attachTests() published
  {
    // The burst a parked wallpaper drives: 1000 refused messages from one pid give today's
    // full line once, then one summary line per 60 s carrying the refusals since it.
    ParavirtClient wallpaper(101);
    std::vector<std::string> log;
    ioLogCapture = &log;
    stubHostRc = parkStatus;
    testClockMs = 1;   // the test clock's own epoch, off the real steady clock
    for (unsigned i = 0; i < 1000; ++i) sendDfrm(wallpaper, 109);
    CHECK(log.size() == 1);   // the first refusal keeps today's line, byte for byte, and nothing else
    CHECK(log.front() == "PianoVideoVT V5c: send-event request 109 flags 1 decision host-transport-rejected status -12903\n");
    CHECK(countSnapshots(101) == 1);
    testClockMs = 61000;   // one window later the next refused message earns the summary line
    sendDfrm(wallpaper, 109);
    CHECK(log.size() == 2);   // at most two lines out of the burst: the first and the summary
    CHECK(log.back() == "PianoVideoVT V5c: send-event request 109 flags 1 decision host-transport-rejected status -12903 summary pid 101 refusals 1000\n");
    CHECK(countSnapshots(101) == 2);   // the snapshot follows the note events, not the messages
    testClockMs = 0;
    ioLogCapture = nullptr;
  }
  {
    // Two pids each get their own first line; a pid's later refusals stay quiet.
    ParavirtClient first(102), second(103);
    std::vector<std::string> log;
    ioLogCapture = &log;
    stubHostRc = parkStatus;
    sendDfrm(first, 201);
    sendDfrm(second, 202);
    CHECK(log.size() == 2);
    CHECK(log.front() == "PianoVideoVT V5c: send-event request 201 flags 1 decision host-transport-rejected status -12903\n");
    CHECK(log.back() == "PianoVideoVT V5c: send-event request 202 flags 1 decision host-transport-rejected status -12903\n");
    sendDfrm(first, 203);
    CHECK(log.size() == 2);
    ioLogCapture = nullptr;
  }
  {
    // Under the frame log an accepted message still logs and samples per message, and a
    // refused one keeps the full first line: nothing else about the logging changed.
    ParavirtClient player(104);
    std::vector<std::string> log;
    ioLogCapture = &log;
    pianovideo::decodeQuiet = 0;
    stubHostRc = 0;
    sendDfrm(player, 301);
    stubHostRc = parkStatus;
    sendDfrm(player, 302);
    unsigned perMessage = 0, dispatched = 0, refusedFull = 0;
    for (const auto &line : log) {
      if (line.find("received count ") != std::string::npos) ++perMessage;
      if (line.find("decision host-dispatched status 0") != std::string::npos) ++dispatched;
      if (line.find("decision host-transport-rejected status -12903") != std::string::npos) ++refusedFull;
    }
    CHECK(perMessage == 2);      // both messages keep their per-message trace line
    CHECK(dispatched == 1);     // the accepted one's own decision line
    CHECK(refusedFull == 1);    // the refused one keeps today's full line
    CHECK(countSnapshots(104) == 2);   // the accepted message (every one) and the refused first
    pianovideo::decodeQuiet = 1;
    ioLogCapture = nullptr;
  }
  {
    // Under the frame log the bound is the same: a burst of refusals keeps the first refusal's full line
    // once and adds nothing until a summary is due, while every message keeps its per-message trace line
    // and an accepted one its own decision line.
    ParavirtClient parked(105);
    std::vector<std::string> log;
    ioLogCapture = &log;
    pianovideo::decodeQuiet = 0;
    stubHostRc = parkStatus;
    testClockMs = 1;
    for (unsigned i = 0; i < 500; ++i) sendDfrm(parked, 401);
    NoteLines lines = noteLines(log);
    CHECK(lines.full == 1 && lines.summary == 0);   // the frame log used to log every quiet refusal again
    CHECK(lines.perMessage == 500);
    testClockMs = 61000;   // one window later the next refusal is the summary
    sendDfrm(parked, 401);
    lines = noteLines(log);
    CHECK(lines.full == 1 && lines.summary == 1 && lines.perMessage == 501);
    CHECK(log.back() == "PianoVideoVT V5c: send-event request 401 flags 1 decision host-transport-rejected status -12903 summary pid 105 refusals 500\n");
    stubHostRc = 0;
    sendDfrm(parked, 402);
    lines = noteLines(log);
    CHECK(lines.full == 1 && lines.summary == 1 && lines.perMessage == 502 && lines.dispatched == 1);
    CHECK(log.back() == "PianoVideoVT V5c: send-event request 402 flags 1 decision host-dispatched status 0\n");
    testClockMs = 0;
    pianovideo::decodeQuiet = 1;
    ioLogCapture = nullptr;
  }
  {
    // What the transport's answer decides: the real capture takes a refused message on this pid's first
    // refusal and on each summary line only, never per message, the frame log or not; an accepted message
    // is captured under the frame log only. Each type is fresh here, so the capture keeps exactly that request.
    ParavirtClient picker(107);
    stubHostRc = parkStatus;
    testClockMs = 1;
    sendTyped(picker, 501, vtwire::cc("dcan"));   // the first refusal
    CHECK(captured(0, vtwire::cc("dcan"), 501));
    sendTyped(picker, 502, vtwire::cc("dsta"));   // a quiet refusal
    CHECK(!captured(0, vtwire::cc("dsta"), 502));
    testClockMs = 61000;   // one window later
    sendTyped(picker, 503, vtwire::cc("dsta"));   // the summary line
    CHECK(captured(0, vtwire::cc("dsta"), 503) && !captured(0, vtwire::cc("dsta"), 502));
    stubHostRc = 0;
    sendTyped(picker, 504, vtwire::cc("decs"));   // accepted, the frame log off
    CHECK(!captured(0, vtwire::cc("decs"), 504));
    pianovideo::decodeQuiet = 0;
    sendTyped(picker, 505, vtwire::cc("decs"));   // accepted under the frame log
    CHECK(captured(0, vtwire::cc("decs"), 505));
    pianovideo::decodeQuiet = 1;
    testClockMs = 0;
  }
  {
    // A transport call that never returns. The request's record and the received count exist before the
    // call, and under the frame log the received-count line is logged already: the evidence of what went
    // into the stuck call does not wait for the call to come back.
    ParavirtClient stuck(106);
    stubHostRc = parkStatus;
    testClockMs = 1;
    const uint32_t before = droidvm_vtpv_messages;
    BlockedTransport blocked;
    transportScript = &blocked;
    pianovideo::decodeQuiet = 0;
    ParkedSender sender(blocked, stuck, 401);
    CHECK(blocked.parked());
    CHECK(droidvm_vtpv_messages == before + 1);
    const droidvm_vtpv_record *inFlight = inFlightRecord(106, 401);
    CHECK(inFlight && inFlight->seq == before && inFlight->type == vtwire::cc("dfrm") && inFlight->flags == vtwire::FlagRequest);
    CHECK(noteLines(sender.log).perMessage == 1);   // logged before the call, not after it
    pianovideo::decodeQuiet = 1;
    blocked.release();
    sender.thread.join();
    transportScript = nullptr;
    CHECK(sender.sent.posted && sender.sent.matched);
    CHECK(!inFlightRecord(106, 401));   // the call is over: the in-flight copy is dropped
    CHECK(keptRecord(106, 401) && countSnapshots(106) == 1);   // a first refusal keeps a ring record
    // The next refusal is in its slot while its call runs too; it comes back quiet and leaves nothing.
    {
      BlockedTransport again;
      transportScript = &again;
      ParkedSender next(again, stuck, 402);
      CHECK(again.parked() && inFlightRecord(106, 402));
      again.release();
      next.thread.join();
    }
    transportScript = nullptr;
    CHECK(!inFlightRecord(106, 402) && !keptRecord(106, 402) && keptRecord(106, 401) && countSnapshots(106) == 1);
    // An accepted message is in its slot while its call runs as well; without the frame log it leaves nothing.
    stubHostRc = 0;
    {
      BlockedTransport again;
      transportScript = &again;
      ParkedSender next(again, stuck, 403);
      CHECK(again.parked() && inFlightRecord(106, 403));
      again.release();
      next.thread.join();
    }
    transportScript = nullptr;
    CHECK(!inFlightRecord(106, 403) && !keptRecord(106, 403));
    // One window after its first refusal the pid's next refusal is the summary event, and it stays.
    stubHostRc = parkStatus;
    testClockMs = 61000;
    sendDfrm(stuck, 404);
    CHECK(keptRecord(106, 404) && countSnapshots(106) == 2);
    testClockMs = 0;
  }
  {
    // Two clients inside their transport call at once, a player and a parked wallpaper: each request sits in
    // its own client's in-flight slot, so neither can displace the other.
    ParavirtClient player(108), wallpaper(109);
    BlockedTransport blocked;
    transportScript = &blocked;
    ParkedSender first(blocked, player, 601), second(blocked, wallpaper, 602);
    CHECK(blocked.parked(2));
    CHECK(inFlightRecord(108, 601) && inFlightRecord(109, 602));
  }
  transportScript = nullptr;
  CHECK(!inFlightRecord(108, 601) && !inFlightRecord(109, 602));
  stubHostRc = parkStatus;
  {
    // Two user clients of one pid send their first refusal at once: exactly one first line, whichever
    // thread the ledger meets first. Without one lock for the ledger both threads could claim a slot
    // (two first lines), or the second could read its slot before the first line's window was set and
    // report a summary as this pid's first line.
    unsigned first = 0, summaries = 0;
    for (unsigned round = 0; round < RaceRounds; ++round) {
      const NoteLines lines = noteLines(raceRound(400 + int(round), 2, 1000 + round * 2));
      first += lines.full;
      summaries += lines.summary;
    }
    CHECK(first == RaceRounds);
    CHECK(summaries == 0);
  }
  {
    // Two user clients of one pid cross a 60 s boundary together: exactly one summary line. Without the
    // lock both threads could pass the window check before either moved it, and one boundary would be
    // logged twice.
    unsigned first = 0, summaries = 0;
    for (unsigned round = 0; round < RaceRounds; ++round) {
      const int pid = 700 + int(round);
      testClockMs = 1;
      { ParavirtClient opener(pid); sendDfrm(opener, 5000 + round * 4); }   // the pid's first refusal, one window back
      testClockMs = 61001;
      const NoteLines lines = noteLines(raceRound(pid, 2, 5002 + round * 4));
      first += lines.full;
      summaries += lines.summary;
    }
    testClockMs = 0;
    CHECK(first == 0);
    CHECK(summaries == RaceRounds);
  }
}

static bool kernelGrantListNames(const char *name) {
  if (!name) return false;
  const size_t nameLength = strlen(name);
  const char *member = vtclient::GrantList;
  while (*member) {
    const char *comma = strchr(member, ',');
    const size_t memberLength = comma ? size_t(comma - member) : strlen(member);
    if (memberLength == nameLength && !memcmp(name, member, nameLength)) return true;
    if (!comma) break;
    member = comma + 1;
  }
  return false;
}
static void grantListTests() {
  using namespace vtclient;
  CHECK(!strcmp(GrantList,"com.apple.WebKit,Google Chrome He"));
  CHECK(sizeof GrantName == 17 && sizeof ChromeGrantName == 17); // 16 characters plus NUL, MAXCOMLEN's limit
  for (const char *name : {"com.apple.WebKit", "Google Chrome He"}) CHECK(kernelGrantListNames(name));
  for (const char *name : {"", "com.apple.WebKi", "com.apple.WebKitX", "com.apple.WebKit.GPU",
                           "Google Chrome H", "Google Chrome Hex", "Google Chrome Helper", "Google Chrome Helper (GPU)",
                           "XGoogle Chrome He", "Google Chrome He ", "com.apple.WebKit,Google Chrome He", "VTDecoderXPCService"})
    CHECK(!kernelGrantListNames(name));
  CHECK(!kernelGrantListNames(nullptr));
}

// The attachment while another thread loads kexts (PianoUsbHost's does, at the same moment of a start): it registers no class by
// itself, so it cannot meet the loader in the middle. The classes come with the kext's own module start (W-569).
static void attachTests() {
  OSMetaClass::loaderRuns = true;
  CHECK(piano_video_vt_attach() == 0);
  CHECK(droidvm_vtpv_stage == 2);
  CHECK(!OSMetaClass::hung && !OSMetaClass::stalledLock);
  CHECK(OSMetaClass::registrations == 0);
  CHECK(piano_video_vt_attach() == -1);   // once
  OSMetaClass::loaderRuns = false;
}

// VideoProcessing reads a string list, so the bytes end in a zero; a node that says what it is keeps its own word.
static void guestBusTests() {
  publishGuestBus();   // no device tree: nothing to do
  IORegistryEntry::bus = new IORegistryEntry;
  publishGuestBus();
  CHECK(IORegistryEntry::bus->compatible == std::string("arm-io,vmapple", 15));
  IORegistryEntry::bus->compatible = "arm-io,other";
  publishGuestBus();
  CHECK(IORegistryEntry::bus->compatible == "arm-io,other");
  OSSafeReleaseNULL(IORegistryEntry::bus);
}

// VideoToolbox's reader (VTParavirtualizationSupport 27.3.1): one notification, then messages until the queue is empty or a handler
// refuses one, then selector 4. From yzddmr6/onepluspad-2pro-macos drivers/soc/video/tests/vt_client_host.cpp, d9c11147.
static void readerStopsAtARefusedMessage() {
  ParavirtClient c(77);
  IODataQueueMemory &queue = *c.queue;
  auto *entries = reinterpret_cast<uint8_t *>(&queue) + offsetof(IODataQueueMemory, queue);
  unsigned &posted = IOSharedDataQueue::notifications, taken = 0, placed = 0;
  posted = 0;
  const auto ready = [&] {
    IOExternalMethodArguments none{};
    CHECK(c.uc->externalMethod(4, &none, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  };
  const auto read = [&] {
    for (bool refused = false; !refused && queue.head != queue.tail;) {
      uint32_t size;
      memcpy(&size, entries + queue.head, sizeof size);
      refused = entries[queue.head + sizeof size] == 'x';
      queue.head += uint32_t(sizeof size) + size;
      placed += !refused;
    }
    ready();
  };
  const uint8_t message[] = {'a'}, refused[] = {'x'};
  for (const uint8_t *m : {refused, refused, message, message}) CHECK(stubSend(stubTransport, m, 1));
  while (taken != posted) { ++taken; read(); }
  CHECK(placed == 2 && posted == 3);
  CHECK(stubSend(stubTransport, message, 1));   // empty again: the queue's own notification
  while (taken != posted) { ++taken; read(); }
  CHECK(placed == 3 && posted == 4);
  // A reader without memory for the next message leaves it there: it is told once more, and once for each message sent after that.
  CHECK(stubSend(stubTransport, message, 1) && posted == 5);
  while (taken != posted && taken < 20) { ++taken; ready(); }
  CHECK(posted == 6);
  CHECK(stubSend(stubTransport, message, 1) && posted == 6);
  ready();
  ready();
  CHECK(posted == 7);
  while (taken != posted) { ++taken; read(); }
  CHECK(placed == 5 && posted == 7);
}

int main() {
  guestBusTests();
  attachTests();
  readerStopsAtARefusedMessage();
  gridWriterTests();
  grantListTests();
  refusedNoteTests();
  streamTests();displayGeometryTests();hevcContractTests();hevcConfigSeiTests();capabilitiesTests(false);capabilitiesTests(true);
  hevcLevel61Tests();capabilitiesTests(false,true);capabilitiesTests(true,true);
  uint8_t sample[252], au[287];
  vtwire::put32(sample,248); memcpy(sample+4,session::kAccessUnit+38,248);
  CHECK(vtcontract::sample(sample,sizeof sample));
  CHECK(vtcontract::normalize(sample,sizeof sample,au,sizeof au)==287);
  CHECK(vtcontract::normalizedAu(au,sizeof au));
  CHECK(!vtcontract::sample(sample,251));
  sample[4]=0x61; CHECK(!vtcontract::sample(sample,252)); sample[4]=0x65;
  au[4]^=1; CHECK(!vtcontract::normalizedAu(au,287)); au[4]^=1;
  au[80]=0; au[81]=0; au[82]=1; CHECK(!vtcontract::normalizedAu(au,287));
  std::vector<uint8_t> huge(vtcontract::kMaxAuBytes+1); CHECK(!vtcontract::normalizedAu(huge.data(),uint32_t(huge.size())));
  native::Layout l; CHECK(vtcontract::layout(l,l.bytes)); l.uvOffset=92160; CHECK(!vtcontract::layout(l,l.bytes));
  CHECK(vtcontract::extent(0,384,240,320,92160)); CHECK(!vtcontract::extent(UINT64_MAX,384,240,320,92160));
  CHECK(!vtcontract::extent(0,UINT64_MAX,240,320,92160));
  vtcontract::Surface s; s.size=115200;s.id=1;s.format=vtwire::cc("420v");s.planes=2;
  s.plane[0]={320,240,0,320,0};s.plane[1]={160,120,76800,320,0}; CHECK(vtcontract::surface(s));
  auto full = s;
  full.format = vtwire::cc("420f");
  CHECK(vtcontract::surface(full,320,240,full.format));
  full.format = vtwire::cc("xf20");
  CHECK(!vtcontract::surface(full,320,240,full.format)); // short rows
  full.size *= 2; full.plane[0].stride *= 2; full.plane[1].stride *= 2; full.plane[1].offset *= 2;
  CHECK(vtcontract::surface(full,320,240,full.format));
  --full.size;
  CHECK(!vtcontract::surface(full,320,240,full.format));
  const auto allocation=s.size;s.size=uint64_t(vtcontract::kMaxSurfaceBytes)+1;CHECK(!vtcontract::surface(s));s.size=allocation;
  s.plane[1].nonlinear=1;CHECK(!vtcontract::surface(s));s.plane[1].nonlinear=0;
  s.plane[1].offset=76801;CHECK(!vtcontract::surface(s));
  vtcontract::State st; CHECK(!st.accept());st.started=true;CHECK(st.accept());CHECK(!st.accept());CHECK(st.success());
  st.cancel();CHECK(!st.success());CHECK(st.complete());CHECK(!st.complete());CHECK(!st.accept());
  vtcontract::State finished;finished.started=true;finished.finish();CHECK(!finished.terminal&&finished.accept());finished.finish();CHECK(finished.terminal&&!finished.accept());
  uint8_t ext[46]={};vtwire::put32(ext,46);vtwire::put32(ext+4,vtwire::cc("avcC"));
  const uint8_t prefix[]={1,66,0xc0,13,0xff,0xe1,0,22};memcpy(ext+8,prefix,8);memcpy(ext+16,session::kAccessUnit+4,22);
  ext[38]=1;ext[39]=0;ext[40]=5;memcpy(ext+41,session::kAccessUnit+30,5);
  vtwire::ImageDescription d;d.codec=vtwire::cc("avc1");d.width=320;d.height=240;d.extensions=ext;d.extensionsSize=46;
  CHECK(vtcontract::format(d));d.width=321;CHECK(!vtcontract::format(d));d.width=320;ext[9]=100;CHECK(vtcontract::format(d));
  ext[9]=66;
  {
    std::vector<uint8_t> metadata(ext,ext+sizeof ext);
    for (unsigned i=0; i<160; ++i) {
      const auto start=metadata.size(); metadata.resize(start+8);
      vtwire::put32(metadata.data()+start,8); vtwire::put32(metadata.data()+start+4,vtwire::cc("free"));
    }
    auto extended=d; extended.extensions=metadata.data(); extended.extensionsSize=uint32_t(metadata.size());
    CHECK(vtcontract::format(extended));
    --extended.extensionsSize; CHECK(!vtcontract::format(extended));
  }
  // QuickTime's zero-u32 is legal only at an extension boundary and at EOF.
  std::vector<uint8_t> extensions(ext,ext+sizeof ext);extensions.resize(50);
  d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());
  vtcontract::FormatReport report;
  CHECK(vtcontract::format(d,&report)&&report.terminalZero&&report.atomBytes==46&&report.avcBytes==38);
  CHECK(!vtcontract::atoms(d.extensions,d.extensionsSize)); // not a global atoms relaxation
  for(unsigned n=1;n<=8;++n){
    extensions.resize(46+n);d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());
    CHECK(vtcontract::format(d)==(n==4));
  }
  extensions.resize(50);extensions.back()=1;d.extensions=extensions.data();d.extensionsSize=50;CHECK(!vtcontract::format(d));
  extensions.back()=0;
  // Reject hidden atoms after a terminator, two avcC that differ, protection and HEVC.
  extensions.insert(extensions.end(),ext,ext+46);d.extensions=extensions.data();d.extensionsSize=uint32_t(extensions.size());CHECK(!vtcontract::format(d));
  extensions.assign(ext,ext+46);extensions.insert(extensions.end(),ext,ext+46);extensions.resize(96);
  d.extensions=extensions.data();d.extensionsSize=96;CHECK(vtcontract::format(d));   // the same avcC twice
  extensions[46+12]^=1;CHECK(!vtcontract::format(d));
  for(auto kind:{vtwire::cc("sinf"),vtwire::cc("hvcC")}){
    extensions.assign(ext,ext+46);extensions.resize(58);vtwire::put32(extensions.data()+46,8);vtwire::put32(extensions.data()+50,kind);
    d.extensions=extensions.data();d.extensionsSize=58;CHECK(!vtcontract::format(d));
  }
  // A valid atom body ending in zero4 is not mistaken for a terminator.
  extensions.assign(ext,ext+46);extensions.resize(62);vtwire::put32(extensions.data()+46,16);vtwire::put32(extensions.data()+50,vtwire::cc("free"));
  d.extensions=extensions.data();d.extensionsSize=62;CHECK(vtcontract::format(d,&report)&&!report.terminalZero&&report.atomBytes==62);
  uint8_t request[256]={},requestUuid[16]={};vtwire::Writer requestHeader(request,sizeof request);
  requestHeader.header(vtwire::cc("dsta"),vtwire::FlagRequest,requestUuid,103);
  auto *p=request+vtwire::HeaderBytes;vtwire::put32(p,16+136);vtwire::put32(p+4,vtwire::cc("para"));
  vtwire::put32(p+8,vtwire::cc(",fds"));vtwire::put32(p+12,vtwire::cc("=fds"));
  auto *fds=p+16;vtwire::put32(fds,136);vtwire::put32(fds+4,vtwire::cc("avc1"));fds[32]=1;fds[33]=64;fds[35]=240;
  memcpy(fds+86,ext,46);const uint32_t requestBytes=vtwire::HeaderBytes+16+136;
  codec::Config fixtureConfig;
  CHECK(vtcontract::formatRequest(request,requestBytes,report,&fixtureConfig)&&report.terminalZero&&!strcmp(report.decision,"accept"));
  vtwire::put32(request+8,vtwire::cc("dcan"));CHECK(vtcontract::formatRequest(request,requestBytes,report));
  fds[33]=65;CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"dimensions"));fds[33]=64;
  vtwire::put32(fds+4,vtwire::cc("hvc1"));CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"hvcC-missing-or-duplicate"));vtwire::put32(fds+4,vtwire::cc("avc1"));
  vtwire::put32(fds,135);CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"declared-size"));vtwire::put32(fds,136);
  vtwire::put32(p+12,vtwire::cc("=dat"));CHECK(!vtcontract::formatRequest(request,requestBytes,report)&&!strcmp(report.decision,"fds-type"));vtwire::put32(p+12,vtwire::cc("=fds"));
  CHECK(!vtcontract::formatRequest(request,requestBytes-1,report));
  uint8_t wire[256]={},uuid[16]={};vtwire::Writer msg(wire,sizeof wire);msg.header(vtwire::cc("dfrm"),vtwire::FlagRequest,uuid,1);msg.s64(vtwire::cc(",frm"),0);
  CHECK(vtcontract::message(wire,msg.size()));msg.s64(vtwire::cc(",frm"),1);CHECK(!vtcontract::message(wire,msg.size()));
  CHECK(!vtcontract::message(wire,msg.size()-1));
  {
    uint8_t many[4096]; vtwire::Writer fields(many,sizeof many);
    fields.header(vtwire::cc("dfrm"),vtwire::FlagRequest,uuid,1);
    fields.s64(vtwire::cc(",frm"),1);
    for (unsigned i=0; i<150; ++i) fields.s64(0x78595000+i, i);
    CHECK(fields.ok() && vtcontract::message(many,fields.size()));
    CHECK(!vtcontract::message(many,fields.size()-1));
    fields.s64(vtwire::cc(",frm"),2);
    CHECK(fields.ok() && !vtcontract::message(many,fields.size()));
  }
  // The decoded PV envelope: ,frm=s64, ,dfl=u32, ,sbf=sbf containing
  // sbuf with sibling timing/format metadata and raw sdat. Never an HFI ring.
  std::vector<uint8_t> frame(1024);vtwire::Writer fh(frame.data(),uint32_t(frame.size()));
  fh.header(vtwire::cc("dfrm"),vtwire::FlagRequest,uuid,109);fh.s64(vtwire::cc(",frm"),0x123456789abcdefLL);fh.u32(vtwire::cc(",dfl"),1);
  auto *fp=frame.data()+fh.size();const uint32_t sampleEnvelope=8+8+24+8+sizeof sample;
  vtwire::put32(fp,16+sampleEnvelope);vtwire::put32(fp+4,vtwire::cc("para"));vtwire::put32(fp+8,vtwire::cc(",sbf"));vtwire::put32(fp+12,vtwire::cc("=sbf"));
  auto *sb=fp+16;vtwire::put32(sb,sampleEnvelope);vtwire::put32(sb+4,vtwire::cc("sbuf"));
  vtwire::put32(sb+8,32);vtwire::put32(sb+12,vtwire::cc("opts"));
  auto *sd=sb+40;vtwire::put32(sd,8+sizeof sample);vtwire::put32(sd+4,vtwire::cc("sdat"));memcpy(sd+8,sample,sizeof sample);
  const uint32_t fn=fh.size()+16+sampleEnvelope;vtcontract::InputReport input;
  CHECK(vtcontract::inputRequest(frame.data(),fn,input,&fixtureConfig)&&input.hasToken&&input.token==0x123456789abcdefLL&&input.bytes==252&&!memcmp(input.data,sample,252));
  vtwire::put32(sd+8,512);CHECK(!vtcontract::inputRequest(frame.data(),fn,input,&fixtureConfig)&&input.hasToken&&!strcmp(input.decision,"sample-not-qualified"));vtwire::put32(sd+8,248);
  CHECK(!vtcontract::inputRequest(frame.data(),fn-1,input,&fixtureConfig));
  vtwire::put32(fp+12,vtwire::cc("=dat"));CHECK(!vtcontract::inputRequest(frame.data(),fn,input,&fixtureConfig)&&input.hasToken&&!strcmp(input.decision,"sample-parameter"));vtwire::put32(fp+12,vtwire::cc("=sbf"));
  vtwire::put32(sd+4,vtwire::cc("free"));CHECK(!vtcontract::inputRequest(frame.data(),fn,input,&fixtureConfig)&&!strcmp(input.decision,"sdat-layout"));vtwire::put32(sd+4,vtwire::cc("sdat"));
  vtwire::put32(frame.data()+vtwire::HeaderBytes+12,vtwire::cc("=u32"));
  CHECK(!vtcontract::inputRequest(frame.data(),fn,input,&fixtureConfig)&&!input.hasToken);vtwire::put32(frame.data()+vtwire::HeaderBytes+12,vtwire::cc("=s64"));
  // Exactly the first tablet request's six bytes, not just a mutated valid AU.
  const uint8_t badSample[]={0,0,2,0,0x65,0x88};
  vtwire::put32(sd,14);memcpy(sd+8,badSample,sizeof badSample);vtwire::put32(sb,54);vtwire::put32(fp,70);
  CHECK(!vtcontract::inputRequest(frame.data(),fh.size()+70,input,&fixtureConfig)&&input.hasToken&&input.bytes==6&&!strcmp(input.decision,"sample-not-qualified"));
  // Reproduce malformed -> Wait(empty finish) -> oversize -> Wait -> valid
  // -> repeat -> terminal drain. Reject completions retain their own tokens
  // and do not consume or overwrite the accepted AU's completion state.
  vtcontract::State life;life.started=true;vtcontract::RejectedFrames rejects;vtcontract::RejectedFrame rejected;
  CHECK(rejects.push(11,-12909));life.finish();CHECK(!life.terminal&&!life.accepted);
  CHECK(rejects.pop(rejected)&&rejected.token==11&&rejected.error==-12909);CHECK(!rejects.pop(rejected));
  CHECK(rejects.push(12,-12909));life.finish();CHECK(!life.terminal&&!life.accepted);
  CHECK(rejects.pop(rejected)&&rejected.token==12);CHECK(life.accept());CHECK(life.success());
  CHECK(!life.accept()&&rejects.push(14,-12903));CHECK(rejects.pop(rejected)&&rejected.token==14);CHECK(life.success());
  CHECK(life.complete()&&!life.complete());life.finish();CHECK(life.terminal&&!life.accept());
  for(unsigned i=0;i<vtcontract::RejectedFrames::Capacity;++i)CHECK(rejects.push(100+i,-12909));
  CHECK(!rejects.push(999,-12909)); // fail transport, never silently discard
  for(unsigned i=0;i<vtcontract::RejectedFrames::Capacity;++i)CHECK(rejects.pop(rejected)&&rejected.token==100+i);
  CHECK(!rejects.pop(rejected)&&!rejects.push(1,0));
  // Wraparound and cancellation settle each outstanding rejection separately.
  CHECK(rejects.push(21,-12909)&&rejects.push(22,-12903));life.cancel();
  CHECK(rejects.pop(rejected)&&rejected.token==21);CHECK(rejects.pop(rejected)&&rejected.token==22);CHECK(!rejects.pop(rejected));
  uint8_t plist[48]={};memcpy(plist,"bplist00",8);plist[8]=0x5f;plist[9]=0x1f;plist[16]=8;
  plist[22]=1;plist[23]=1;vtwire::put64(plist+24,1);vtwire::put64(plist+32,0);vtwire::put64(plist+40,16);
  char name[96];CHECK(!vtwire::plistString(plist,sizeof plist,name,sizeof name));
  // PV JPEG (VT-JCAP.md): the 48-byte jcap request VTParavirtualizedJPEGSessionCreate sends (flags 1, the session's own UUID,
  // no parameter) passes the layout gate and gets exactly a 27.3 host's no-hardware answer: the reply flag, the same UUID and
  // request, ,err -17506 and no ,jca dictionary (68 bytes, the size of every status reply).
  {
    uint8_t jcap[vtwire::HeaderBytes]; const uint8_t session[16]={0x5e,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
    vtwire::Writer jw(jcap,sizeof jcap); jw.header(vtwire::cc("jcap"),vtwire::FlagRequest,session,100); CHECK(jw.ok()&&jw.size()==48);
    vtwire::Header jh; CHECK(vtwire::header(jcap,jw.size(),jh)&&vtcontract::message(jcap,jw.size()));
    CHECK(vtcontract::jpegMessage(jh.type)&&vtcontract::jpegMessage(vtwire::cc("jdec"))&&vtcontract::jpegMessage(vtwire::cc("jenc")));
    for(uint32_t other:{vtwire::cc("dcap"),vtwire::cc("decs"),vtwire::cc("dfrm"),vtwire::cc("jpeg"),vtwire::cc("meps")})CHECK(!vtcontract::jpegMessage(other));
    uint8_t reply[128]; const uint32_t rn=vtcontract::jpegReply(jh,reply,sizeof reply); CHECK(rn==68);
    vtwire::Header rh; CHECK(vtwire::header(reply,rn,rh)&&rh.type==vtwire::cc("jcap")&&rh.flags==vtwire::FlagReply&&rh.request==100&&!memcmp(rh.uuid,session,16));
    int32_t err=0; CHECK(vtwire::paramS32(reply,rn,vtwire::cc(",err"),err)&&err==-17506&&err==vtcontract::kNoHardwareJpeg);
    vtwire::Param caps; CHECK(!vtwire::param(reply,rn,vtwire::cc(",jca"),caps)&&vtcontract::message(reply,rn));
    CHECK(!vtcontract::jpegReply(jh,reply,67)); // a reply that does not fit is refused whole, never truncated
  }
  formatScratchTests();
  if(failures)return 1;std::puts("PianoVideo V9 contract: AVC regression HEVC fdsc index112/string profiles metadata sync flags protection DRC layout PV-JPEG-no-hardware PASS; refused-note 9/9; format scratch 9/9");return 0;
}
