// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Real host CoreMedia format bridge and, when exported, PV sample serializer.
// No VT session, codec execution, device access or target-binary payload.
#include <CoreMedia/CoreMedia.h>
#include <CoreMedia/CMFormatDescriptionBridge.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <cassert>
#include <cstdio>
#include <vector>
#include "AvcEncodeFixture.h"
#include "AvcFixture.h"
#include "HEVCFixture.h"
#include "../VideoEncodeHEVC.h"
#include "../vt/PianoVideoVTContract.h"
#include "../vt/PianoVideoVTEncodeWire.h"
using namespace vtwire;
namespace contract=pianovideo::vtcontract;

static void encoderPixelBufferPool()
{
  vtwire::Plist plist;
  uint8_t bytes[pianovideo::vtencode::PixelAttributesMessageLimit];
  const int root = pianovideo::vtencode::attributes(plist, 320, 240);
  const auto size = plist.write(root, bytes, sizeof bytes);
  assert(size && size + HeaderBytes + 16 <= pianovideo::vtencode::PixelAttributesMessageLimit);
  const auto data = CFDataCreate(kCFAllocatorDefault, bytes, size);
  const auto decoded = CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, nullptr, nullptr);
  assert(decoded && CFGetTypeID(decoded) == CFDictionaryGetTypeID());
  const auto attrs = static_cast<CFDictionaryRef>(decoded);
  const auto formats = static_cast<CFArrayRef>(CFDictionaryGetValue(attrs, kCVPixelBufferPixelFormatTypeKey));
  assert(formats && CFGetTypeID(formats) == CFArrayGetTypeID() && CFArrayGetCount(formats) == 4);

  const auto checkPool = [](CFDictionaryRef attributes, OSType expected) {
    CVPixelBufferPoolRef pool = nullptr;
    CVPixelBufferRef pixel = nullptr;
    assert(CVPixelBufferPoolCreate(kCFAllocatorDefault, nullptr, attributes, &pool) == kCVReturnSuccess);
    assert(CVPixelBufferPoolCreatePixelBuffer(kCFAllocatorDefault, pool, &pixel) == kCVReturnSuccess);
    assert(CVPixelBufferGetWidth(pixel) == 320 && CVPixelBufferGetHeight(pixel) == 240);
    assert(CVPixelBufferGetPixelFormatType(pixel) == expected && CVPixelBufferGetIOSurface(pixel));
    if (expected == kCVPixelFormatType_420YpCbCr8PlanarFullRange) {
      assert(CVPixelBufferGetPlaneCount(pixel) == 3);
      for (size_t p = 0; p < 3; ++p) {
        const size_t width = p ? 160 : 320;
        assert(CVPixelBufferGetWidthOfPlane(pixel, p) == width);
        assert(CVPixelBufferGetHeightOfPlane(pixel, p) == (p ? 120 : 240));
        assert(CVPixelBufferGetBytesPerRowOfPlane(pixel, p) >= width);
      }
    }
    const bool tenBit = expected == pianovideo::enc::kX420;
    if (tenBit || expected == pianovideo::enc::k420v) {
      pianovideo::enc::Geometry g;
      assert(g.configure(320, 240, tenBit ? pianovideo::enc::CodecEncodeHevc : pianovideo::enc::CodecEncodeAvc,
                         pianovideo::enc::RcVbrCfr, tenBit));
      assert(CVPixelBufferLockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
      const auto y = uintptr_t(CVPixelBufferGetBaseAddressOfPlane(pixel, 0));
      const auto uv = uintptr_t(CVPixelBufferGetBaseAddressOfPlane(pixel, 1));
      assert(y && !(y & 4095) && uv - y == g.uvOffset);
      assert(CVPixelBufferGetBytesPerRowOfPlane(pixel, 0) == g.stride && CVPixelBufferGetBytesPerRowOfPlane(pixel, 1) == g.stride);
      assert(CVPixelBufferUnlockBaseAddress(pixel, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess);
    }
    CFRelease(pixel);
    CFRelease(pool);
  };
  const OSType expected[] = {kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                             kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                             kCVPixelFormatType_420YpCbCr8PlanarFullRange, kCVPixelFormatType_32BGRA};
  checkPool(attrs, expected[0]);
  for (CFIndex i = 0; i < CFArrayGetCount(formats); ++i) {
    auto request = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(request, kCVPixelBufferPixelFormatTypeKey, CFArrayGetValueAtIndex(formats, i));
    const void *inputs[] = {attrs, request};
    const auto array = CFArrayCreate(kCFAllocatorDefault, inputs, 2, &kCFTypeArrayCallBacks);
    CFDictionaryRef resolved = nullptr;
    assert(CVPixelBufferCreateResolvedAttributesDictionary(kCFAllocatorDefault, array, &resolved) == kCVReturnSuccess);
    checkPool(resolved, expected[i]);
    CFRelease(resolved);
    CFRelease(array);
    CFRelease(request);
  }
  CFRelease(decoded);
  CFRelease(data);
  vtwire::Plist main10;
  const auto main10Size = main10.write(pianovideo::vtencode::attributes(main10, 320, 240, true), bytes, sizeof bytes);
  assert(main10Size && main10Size + HeaderBytes + 16 <= pianovideo::vtencode::PixelAttributesMessageLimit);
  const auto main10Data = CFDataCreate(kCFAllocatorDefault, bytes, main10Size);
  const auto main10Attrs = CFPropertyListCreateWithData(kCFAllocatorDefault, main10Data, kCFPropertyListImmutable, nullptr, nullptr);
  assert(main10Attrs && CFGetTypeID(main10Attrs) == CFDictionaryGetTypeID());
  checkPool(static_cast<CFDictionaryRef>(main10Attrs), pianovideo::enc::kX420);
  CFRelease(main10Attrs);
  CFRelease(main10Data);
  std::puts("VT Epba CoreVideo pool PASS: VPU geometry for 420v and x420, resolved 420f, f420 and BGRA IOSurfaces");
}

static void checkEncodeFormat(uint32_t codec, CFStringRef configKey, const uint8_t *config, uint32_t configBytes,
                              const uint8_t *sample, uint32_t sampleBytes,
                              const std::vector<hevcfixture::Bytes> &sets)
{
  assert(configBytes && sampleBytes > 4 && be32(sample) == sampleBytes - 4);
  const auto data = CFDataCreate(nullptr, config, configBytes);
  const void *configKeys[] = {configKey}, *configValues[] = {data};
  const auto atoms = CFDictionaryCreate(nullptr, configKeys, configValues, 1,
                                        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  const void *extensionKeys[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms};
  const void *extensionValues[] = {atoms};
  const auto extensions = CFDictionaryCreate(nullptr, extensionKeys, extensionValues, 1,
                                             &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CMVideoFormatDescriptionRef format = nullptr;
  assert(!CMVideoFormatDescriptionCreate(nullptr, codec, 1920, 1080, extensions, &format));
  const auto dimensions = CMVideoFormatDescriptionGetDimensions(format);
  assert(dimensions.width == 1920 && dimensions.height == 1080);
  for (size_t i = 0; i < sets.size(); ++i) {
    const uint8_t *nal = nullptr;
    size_t length = 0, count = 0;
    int headerBytes = 0;
    const auto status = codec == cc("hvc1") ?
      CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, i, &nal, &length, &count, &headerBytes) :
      CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, i, &nal, &length, &count, &headerBytes);
    assert(!status && count == sets.size() && headerBytes == 4 &&
           length == sets[i].size() && !memcmp(nal, sets[i].data(), length));
  }
  CMBlockBufferRef block = nullptr;
  assert(!CMBlockBufferCreateWithMemoryBlock(nullptr, nullptr, sampleBytes, kCFAllocatorDefault, nullptr, 0,
                                            sampleBytes, 0, &block));
  assert(!CMBlockBufferReplaceDataBytes(sample, block, 0, sampleBytes));
  const CMSampleTimingInfo times{CMTimeMake(1, 30), CMTimeMake(-3, 30), CMTimeMake(-3, 30)};
  const size_t size = sampleBytes;
  CMSampleBufferRef buffer = nullptr;
  assert(!CMSampleBufferCreateReady(nullptr, block, format, 1, 1, &times, 1, &size, &buffer));
  assert(CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(buffer), times.presentationTimeStamp) == 0);
  assert(CMSampleBufferGetTotalSampleSize(buffer) == size);
  CFRelease(buffer);
  CFRelease(block);
  CFRelease(format);
  CFRelease(extensions);
  CFRelease(atoms);
  CFRelease(data);
}

static void encodeFormats()
{
  using namespace pianovideo::enc;
  const auto annexB = [](std::vector<hevcfixture::Bytes> sets, const hevcfixture::Bytes &slice) {
    sets.push_back(slice);
    hevcfixture::Bytes annex;
    for (const auto &nal : sets) {
      annex.insert(annex.end(), {0, 0, 1});
      annex.insert(annex.end(), nal.begin(), nal.end());
    }
    return annex;
  };

  using namespace encfixture;
  const std::vector<hevcfixture::Bytes> avcSets{{std::begin(sps), std::end(sps)}, {std::begin(pps), std::end(pps)}};
  const auto avcAnnex = annexB(avcSets, {std::begin(idr0), std::end(idr0)});
  AvcFraming avc;
  uint8_t avcC[AvcFraming::MaxAvcC], sample[512];
  const auto avcc = avc.convert(avcAnnex.data(), avcAnnex.size(), sample, sizeof sample);
  assert(avcc.sync);
  checkEncodeFormat(cc("avc1"), CFSTR("avcC"), avcC, avc.writeAvcC(avcC, sizeof avcC), sample, avcc.bytes, avcSets);

  const hevcfixture::Fixture f(8, false, 1920, 1088, 150, 8, 0);
  const std::vector<hevcfixture::Bytes> hevcSets{f.vps, f.sps, f.pps};
  const auto hevcAnnex = annexB(hevcSets, f.slice());
  HevcFraming hevc;
  uint8_t hvcC[HevcFraming::MaxHvcC];
  const auto hvcc = hevc.convert(hevcAnnex.data(), hevcAnnex.size(), sample, sizeof sample);
  assert(hvcc.sync);
  checkEncodeFormat(cc("hvc1"), CFSTR("hvcC"), hvcC, hevc.writeHvcC(hvcC, sizeof hvcC), sample, hvcc.bytes, hevcSets);
  std::puts("VT_ENCODE_COREMEDIA: avcC, hvcC and length-prefixed samples accepted by local CoreMedia");
}

// AVC-4K.md: CoreMedia's own ImageDescription of a 4K H.264 format (from its parameter sets) declines without the wide
// envelope and is admitted with it; a real length-prefixed 4K sample passes the private serializer when it is exported.
static unsigned avc4kFormats(bool serializer, void *createFn, void *appendFn, void *integerFn, void *flagsFn){
  using Create=OSStatus(*)(uint32_t,uint32_t,const uint8_t*,uint64_t,CMBlockBufferRef*,CFTypeRef*);
  using Append=OSStatus(*)(CFTypeRef,uint32_t,uint32_t,uint32_t,CMSampleBufferRef,void*,CMBlockBufferRef*);
  using Int=OSStatus(*)(CFTypeRef,uint32_t,int64_t);
  using UInt=OSStatus(*)(CFTypeRef,uint32_t,uint32_t);
  unsigned admitted=0;
  for(const auto &stream:{avcfixture::Stream(3840,2160,51,4,4),avcfixture::Stream(4096,2160,52,4,4,100,2176)}){
    const uint8_t *sets[]={stream.sps.data(),stream.pps.data()};const size_t sizes[]={stream.sps.size(),stream.pps.size()};
    CMFormatDescriptionRef format=nullptr;
    assert(!CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault,2,sets,sizes,4,&format));
    const auto dimensions=CMVideoFormatDescriptionGetDimensions(format);
    assert(CMFormatDescriptionGetMediaSubType(format)==cc("avc1")&&uint32_t(dimensions.width)==stream.width&&uint32_t(dimensions.height)==stream.height);
    CMBlockBufferRef description=nullptr;
    assert(!CMVideoFormatDescriptionCopyAsBigEndianImageDescriptionBlockBuffer(kCFAllocatorDefault,format,kCFStringEncodingUTF8,nullptr,&description));
    const auto bytes=CMBlockBufferGetDataLength(description);std::vector<uint8_t> message(HeaderBytes+16+bytes);uint8_t uuid[16]={};
    Writer w(message.data(),uint32_t(message.size()));w.header(cc("dsta"),FlagRequest,uuid,43);
    auto *parameter=message.data()+HeaderBytes;put32(parameter,uint32_t(16+bytes));put32(parameter+4,cc("para"));put32(parameter+8,cc(",fds"));put32(parameter+12,cc("=fds"));
    assert(!CMBlockBufferCopyDataBytes(description,0,bytes,parameter+16));CFRelease(description);
    pianovideo::codec::Config config;contract::FormatReport report;
    const bool narrow=contract::formatRequest(message.data(),uint32_t(message.size()),report,&config,true,false);
    std::printf("AVC4K_REAL_FORMAT %ux%u envelope=1080p accepted=%u decision=%s\n",stream.width,stream.height,unsigned(narrow),report.decision);
    assert(!narrow&&!strcmp(report.decision,"avc-native-envelope"));
    const bool wide=contract::formatRequest(message.data(),uint32_t(message.size()),report,&config,true,true);
    std::printf("AVC4K_REAL_FORMAT %ux%u envelope=4K accepted=%u decision=%s coded=%ux%u level=%u\n",stream.width,stream.height,unsigned(wide),
                report.decision,config.s.codedWidth,config.s.codedHeight,config.s.level);
    assert(wide&&config.s.width==stream.width&&config.s.height==stream.height&&config.s.codedHeight==stream.codedHeight);
    ++admitted;
    const auto au=avcfixture::lengthPrefixed({stream.idr(0,256),stream.idr(stream.macroblocks()/2,256)});
    CMBlockBufferRef data=nullptr;
    assert(!CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault,nullptr,au.size(),kCFAllocatorDefault,nullptr,0,au.size(),0,&data));
    assert(!CMBlockBufferReplaceDataBytes(au.data(),data,0,au.size()));
    CMSampleTimingInfo timing{CMTimeMake(1001,60000),CMTimeMake(0,60000),CMTimeMake(0,60000)};
    const size_t sampleSize=au.size();CMSampleBufferRef sample=nullptr;
    assert(!CMSampleBufferCreateReady(kCFAllocatorDefault,data,format,1,1,&timing,1,&sampleSize,&sample));CFRelease(data);
    if(serializer){
      CMBlockBufferRef block=nullptr,remaining=nullptr;CFTypeRef stream_=nullptr;
      assert(!reinterpret_cast<Create>(createFn)(cc("dfrm"),FlagRequest,uuid,60,&block,&stream_));
      assert(!reinterpret_cast<Int>(integerFn)(stream_,cc(",frm"),200)&&!reinterpret_cast<UInt>(flagsFn)(stream_,cc(",dfl"),0));
      assert(!reinterpret_cast<Append>(appendFn)(stream_,cc(",sbf"),6,2*1024*1024,sample,nullptr,&remaining)&&!remaining);
      std::vector<uint8_t> wire(CMBlockBufferGetDataLength(block));assert(!CMBlockBufferCopyDataBytes(block,0,wire.size(),wire.data()));
      contract::InputReport input;const bool valid=contract::inputRequest(wire.data(),uint32_t(wire.size()),input,&config);
      std::printf("AVC4K_REAL_SAMPLE %ux%u accepted=%u bytes=%zu decision=%s\n",stream.width,stream.height,unsigned(valid),wire.size(),input.decision);
      assert(valid&&input.picture.idr&&input.token==200);
      CFRelease(stream_);CFRelease(block);
    }
    CFRelease(sample);CFRelease(format);
  }
  return admitted;
}

static void chromeVp9Format() {
  constexpr uint8_t vpcc[] = {1, 0, 0, 0, 0, 51, 0x82, 1, 1, 1, 0, 0};
  const auto data = CFDataCreate(nullptr, vpcc, sizeof vpcc);
  const void *atomKeys[] = {CFSTR("vpcC")}, *atomValues[] = {data};
  const auto atoms = CFDictionaryCreate(nullptr, atomKeys, atomValues, 1,
                                        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  const int bits = 8, depth = 24;
  const auto bitsPerComponent = CFNumberCreate(nullptr, kCFNumberIntType, &bits);
  const auto colorDepth = CFNumberCreate(nullptr, kCFNumberIntType, &depth);
  const void *keys[] = {kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms,
    kCMFormatDescriptionExtension_ColorPrimaries, kCMFormatDescriptionExtension_TransferFunction,
    kCMFormatDescriptionExtension_YCbCrMatrix, kCMFormatDescriptionExtension_FullRangeVideo,
    CFSTR("BitsPerComponent"), kCMFormatDescriptionExtension_Depth};
  const void *values[] = {atoms, kCMFormatDescriptionColorPrimaries_ITU_R_709_2,
    kCMFormatDescriptionTransferFunction_ITU_R_709_2, kCMFormatDescriptionYCbCrMatrix_ITU_R_709_2,
    kCFBooleanFalse, bitsPerComponent, colorDepth};
  const auto extensions = CFDictionaryCreate(nullptr, keys, values, std::size(keys),
                                             &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CMVideoFormatDescriptionRef format = nullptr;
  assert(!CMVideoFormatDescriptionCreate(nullptr, cc("vp09"), 3840, 2160, extensions, &format));
  CMBlockBufferRef description = nullptr;
  assert(!CMVideoFormatDescriptionCopyAsBigEndianImageDescriptionBlockBuffer(
    nullptr, format, kCFStringEncodingUTF8, nullptr, &description));
  const auto bytes = CMBlockBufferGetDataLength(description);
  std::vector<uint8_t> message(HeaderBytes + 16 + bytes);
  uint8_t uuid[16] = {};
  Writer w(message.data(), uint32_t(message.size()));
  w.header(cc("dsta"), FlagRequest, uuid, 43);
  auto *parameter = message.data() + HeaderBytes;
  put32(parameter, uint32_t(16 + bytes));
  put32(parameter + 4, cc("para"));
  put32(parameter + 8, cc(",fds"));
  put32(parameter + 12, cc("=fds"));
  assert(!CMBlockBufferCopyDataBytes(description, 0, bytes, parameter + 16));
  pianovideo::codec::Config config;
  contract::FormatReport report;
  assert(!contract::formatRequest(message.data(), uint32_t(message.size()), report, &config, false));
  assert(report.declinedEnvelope && !strcmp(report.decision, "vp9-native-envelope"));
  assert(contract::formatRequest(message.data(), uint32_t(message.size()), report, &config, true));
  assert(config.vp9.width == 3840 && config.vp9.height == 2160 && config.vp9.profile == 0 &&
         config.vp9.levelByte == 51 && config.depth == 8);
  CFRelease(description);
  CFRelease(format);
  CFRelease(extensions);
  CFRelease(colorDepth);
  CFRelease(bitsPerComponent);
  CFRelease(atoms);
  CFRelease(data);
  std::puts("Chrome VP9 CoreMedia format PASS: 2160p profile 0 level 5.1 accepted with the wide reservation");
}

int main(){
  encoderPixelBufferPool();
  encodeFormats();
  chromeVp9Format();
  using Create=OSStatus(*)(uint32_t,uint32_t,const uint8_t*,uint64_t,CMBlockBufferRef*,CFTypeRef*);
  using Append=OSStatus(*)(CFTypeRef,uint32_t,uint32_t,uint32_t,CMSampleBufferRef,void*,CMBlockBufferRef*);
  using Int=OSStatus(*)(CFTypeRef,uint32_t,int64_t);
  using UInt=OSStatus(*)(CFTypeRef,uint32_t,uint32_t);
  auto create=reinterpret_cast<Create>(dlsym(RTLD_DEFAULT,"VTParavirtualizationCreateMessageAndByteStream"));
  auto append=reinterpret_cast<Append>(dlsym(RTLD_DEFAULT,"VTParavirtualizationMessageAppendCMSampleBufferWithLimitAndCopyRemainingData"));
  auto integer=reinterpret_cast<Int>(dlsym(RTLD_DEFAULT,"VTParavirtualizationMessageAppendSInt64"));
  auto flags=reinterpret_cast<UInt>(dlsym(RTLD_DEFAULT,"VTParavirtualizationMessageAppendUInt32"));
  const bool serializer=create&&append&&integer&&flags;
  unsigned formats=0,samples=0,declined=0;
  for(unsigned depth:{8u,10u})for(unsigned envelope=0;envelope<3;++envelope){
    hevcfixture::Fixture f(depth,true,envelope==1?3840:1920,envelope==1?2160:1080,envelope?183:120);
    const uint8_t *sets[]={f.vps.data(),f.sps.data(),f.pps.data()};
    const size_t sizes[]={f.vps.size(),f.sps.size(),f.pps.size()};CMFormatDescriptionRef format=nullptr;
    assert(!CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault,3,sets,sizes,4,nullptr,&format));
    assert(CMFormatDescriptionGetMediaSubType(format)==cc("hvc1"));
    CMBlockBufferRef description=nullptr;
    assert(!CMVideoFormatDescriptionCopyAsBigEndianImageDescriptionBlockBuffer(kCFAllocatorDefault,format,kCFStringEncodingUTF8,nullptr,&description));
    const auto bytes=CMBlockBufferGetDataLength(description);std::vector<uint8_t> message(HeaderBytes+16+bytes);uint8_t uuid[16]={};
    Writer w(message.data(),uint32_t(message.size()));w.header(cc("dsta"),FlagRequest,uuid,41);
    auto *parameter=message.data()+HeaderBytes;put32(parameter,uint32_t(16+bytes));put32(parameter+4,cc("para"));put32(parameter+8,cc(",fds"));put32(parameter+12,cc("=fds"));
    assert(!CMBlockBufferCopyDataBytes(description,0,bytes,parameter+16));CFRelease(description);
    pianovideo::codec::Config config;contract::FormatReport report;
    const bool accepted=contract::formatRequest(message.data(),uint32_t(message.size()),report,&config);
    std::printf("V9_REAL_FORMAT depth=%u accepted=%u codec=%08x bytes=%zu decision=%s\n",depth,unsigned(accepted),report.codec,bytes,report.decision);
    if(envelope){
      assert(!accepted&&!strcmp(report.decision,"hevc-native-envelope"));
      // dcan and dsta must use the same early rejection, including when a
      // caller bypasses inventory capability filtering.
      put32(message.data()+8,cc("dcan"));
      Header header;assert(vtwire::header(message.data(),uint32_t(message.size()),header)&&header.type==cc("dcan"));
      assert(!contract::formatRequest(message.data(),uint32_t(message.size()),report,&config));
      assert(!strcmp(report.decision,"hevc-native-envelope"));
      ++declined;
      // Replay the same CoreMedia description under production wide and
      // high-level settings. The narrow negative control above is intentional.
      for(auto type:{cc("dsta"),cc("dcan")}){
        put32(message.data()+8,type);
        assert(contract::formatRequest(message.data(),uint32_t(message.size()),report,&config,true,true,true));
        assert(config.depth==depth&&config.hevcHighLevel&&config.pixelFormat()==cc(depth==10?"x420":"420v"));
        assert(pianovideo::codec::nativeAdmitted(config,true));
      }
      std::printf("V9_REAL_FORMAT depth=%u accepted=1 wide=1 active=%ux%u level=%u decision=%s\n",
                  depth,config.s.width,config.s.height,config.s.level,report.decision);
      CFRelease(format);continue;
    }
    assert(accepted&&config.depth==depth&&config.s.width==1920&&config.s.height==1080);++formats;
    std::vector<uint8_t> au;hevcfixture::append(au,f.slice());CMBlockBufferRef data=nullptr;
    assert(!CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault,nullptr,au.size(),kCFAllocatorDefault,nullptr,0,au.size(),0,&data));
    assert(!CMBlockBufferReplaceDataBytes(au.data(),data,0,au.size()));
    CMSampleTimingInfo timing{CMTimeMake(3000,90000),CMTimeMake(0,90000),CMTimeMake(-3000,90000)};
    const size_t sampleSize=au.size();CMSampleBufferRef sample=nullptr;
    assert(!CMSampleBufferCreateReady(kCFAllocatorDefault,data,format,1,1,&timing,1,&sampleSize,&sample));CFRelease(data);
    if(serializer)for(unsigned mode:{0u,2u,1u,3u}){
      CMBlockBufferRef block=nullptr,remaining=nullptr;CFTypeRef stream=nullptr;
      assert(!create(cc("dfrm"),FlagRequest,uuid,50+mode,&block,&stream));
      assert(!integer(stream,cc(",frm"),100+mode)&&!flags(stream,cc(",dfl"),mode));
      assert(!append(stream,cc(",sbf"),6,2*1024*1024,sample,nullptr,&remaining)&&!remaining);
      std::vector<uint8_t> wire(CMBlockBufferGetDataLength(block));assert(!CMBlockBufferCopyDataBytes(block,0,wire.size(),wire.data()));
      contract::InputReport input;const bool valid=contract::inputRequest(wire.data(),uint32_t(wire.size()),input,&config);
      std::printf("V9_REAL_SAMPLE depth=%u flags=%u accepted=%u bytes=%zu decision=%s\n",depth,mode,unsigned(valid),wire.size(),input.decision);
      assert(valid&&input.flags==mode&&input.picture.idr&&input.token==100+mode);++samples;
      CFRelease(stream);CFRelease(block);
    }
    CFRelease(sample);CFRelease(format);
  }
  assert(formats==2&&declined==4);
  const unsigned avc4k=avc4kFormats(serializer,reinterpret_cast<void *>(create),reinterpret_cast<void *>(append),
                                    reinterpret_cast<void *>(integer),reinterpret_cast<void *>(flags));
  assert(avc4k==2);
  std::printf("V9d_REAL_SERIALIZER formats=%u declined=%u samples=%u avc4k=%u private-sample-wire=%s no-VT-session=1\n",formats,declined,samples,avc4k,serializer?"PASS":"SKIP-unexported");
}
