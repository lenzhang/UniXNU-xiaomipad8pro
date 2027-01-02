// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// A tile of Screen Sharing's "High Performance" mode, 3840x544, HEVC (GitHub #71). Our decoder takes it in 4:2:0 and refuses it in 4:4:4.
// VideoToolbox then asks the next decoder of the list; PianoVideoEncoders.bundle stands behind that one. Here this Mac's VideoToolbox gets
// the bundle's function with the matching entries of its Info.plist, and decodes the 4:4:4 tile for a program that insists on hardware.
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "../vt/PianoVideoCodec.h"
#include "../vt/PianoVideoVTEncoderNames.h"

#define EXPECT(x) do { if (!(x)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

extern "C" {
OSStatus PianoVideoDecoderCreate(CMVideoCodecType codec, CFAllocatorRef allocator, CFTypeRef *decoder);
// Exported by VideoToolbox, not in its headers.
OSStatus VTRegisterVideoDecoderWithInfo(CMVideoCodecType codec, CFDictionaryRef info, decltype(&PianoVideoDecoderCreate) create);
OSStatus VTCopyVideoDecoderList(CFDictionaryRef options, CFArrayRef *list);
}

static NSDictionary *record() {
  NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:@"tooling/native/piano-video-encoders/Info.plist"];
  for (NSDictionary *r in info[@"CMClassImplementations"])
    if ([r[@"CMClassID"] isEqual:@"com.apple.videotoolbox.videodecoder"]) return r;
  return nil;
}

static NSMutableArray *assets;   // a track does not keep its asset

static AVAssetTrack *tile(NSString *name) {
  NSURL *url = [NSURL fileURLWithPath:[@"package/PianoVideo/tests/fixtures/tile" stringByAppendingPathComponent:name]];
  AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
  [assets = assets ?: [NSMutableArray new] addObject:asset];
  AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
  EXPECT(track.formatDescriptions.count == 1);
  const auto size = CMVideoFormatDescriptionGetDimensions((__bridge CMFormatDescriptionRef)track.formatDescriptions[0]);
  EXPECT(size.width == 3840 && size.height == 544);
  return track;
}

static bool chipTakes(AVAssetTrack *track) {
  CFDictionaryRef atoms = (CFDictionaryRef)CMFormatDescriptionGetExtension(
      (__bridge CMFormatDescriptionRef)track.formatDescriptions[0], kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms);
  NSData *hvcc = ((__bridge NSDictionary *)atoms)[@"hvcC"];
  pianovideo::codec::Config config;
  EXPECT(hvcc.length);
  return pianovideo::codec::parseHevc(static_cast<const uint8_t *>(hvcc.bytes), uint32_t(hvcc.length), config) &&
         config.s.width == 3840 && config.s.height == 544;
}

static unsigned pictures, wrong;
static void picture(void *, void *, OSStatus status, VTDecodeInfoFlags, CVImageBufferRef image, CMTime, CMTime) {
  if (status || !image) { ++wrong; return; }
  CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  const auto at = [&](size_t plane, size_t x, size_t y) {
    return int(static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, plane))[y * CVPixelBufferGetBytesPerRowOfPlane(image, plane) + x]);
  };
  const auto near = [](int a, int b) { return std::abs(a - b) <= 3; };
  bool good = CVPixelBufferGetWidthOfPlane(image, 1) == 3840 && CVPixelBufferGetHeightOfPlane(image, 1) == 544;
  for (size_t band = 0; good && band < 4; ++band)
    for (size_t y : {band * 136 + 8, band * 136 + 127})
      good = good && near(at(0, 20, y), int(64 + band * 32 + pictures * 4)) && near(at(0, 3830, y), at(0, 20, y)) &&
             near(at(1, 2 * 20, y), 60) && near(at(1, 2 * 21, y), 200) && near(at(1, 2 * 21 + 1, y), 180);
  CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  good ? ++pictures : ++wrong;
}

static OSStatus open(AVAssetTrack *track, NSString *decoder, VTDecompressionSessionRef *session) {
  NSMutableDictionary *want = [@{(id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder : @YES} mutableCopy];
  if (decoder) want[@"DecoderID"] = decoder;
  NSDictionary *out = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange)};
  const VTDecompressionOutputCallbackRecord callback{picture, nullptr};
  return VTDecompressionSessionCreate(nullptr, (__bridge CMFormatDescriptionRef)track.formatDescriptions[0], (__bridge CFDictionaryRef)want,
                                      (__bridge CFDictionaryRef)out, &callback, session);
}

int main() {
  @autoreleasepool {
    EXPECT(chipTakes(tile(@"tile-420.mp4")));
    AVAssetTrack *full = tile(@"tile-444.mp4");
    EXPECT(!chipTakes(full));

    NSDictionary *ours = record();
    EXPECT([ours[@"CMClassImplementationID"] isEqual:@"paravirtualized:" PIANO_VT_DECODER_HEVC_SOFTWARE]);
    // The service decodes in its own process; this program has the function in itself.
    NSMutableDictionary *info = [ours[@"CMMatchingInfo"] mutableCopy];
    [info removeObjectForKey:@"VTAllowSandboxedDecode"];
    info[@"CMClassImplementationID"] = ours[@"CMClassImplementationID"];
    VTDecompressionSessionRef session = nullptr;
    EXPECT(open(full, ours[@"CMClassImplementationID"], &session) != noErr);   // nobody has the name on a Mac
    EXPECT(VTRegisterVideoDecoderWithInfo(kCMVideoCodecType_HEVC, (__bridge CFDictionaryRef)info, PianoVideoDecoderCreate) == noErr);
    CFArrayRef list = nullptr;
    EXPECT(VTCopyVideoDecoderList(nullptr, &list) == noErr);
    NSString *name = nil;   // VideoToolbox adds to the name of a decoder registered at run time
    for (NSDictionary *d in (__bridge NSArray *)list)
      if ([d[@"DecoderID"] hasPrefix:ours[@"CMClassImplementationID"]]) name = d[@"DecoderID"];
    EXPECT(name != nil);
    EXPECT(open(full, name, &session) == noErr);
    CFTypeRef hardware = nullptr;
    VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, nullptr, &hardware);
    EXPECT(hardware != kCFBooleanTrue);   // it does not pass for the chip; Apple's software decoder leaves the question open

    AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:full.asset error:nil];
    AVAssetReaderTrackOutput *samples = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:full outputSettings:nil];
    [reader addOutput:samples];
    EXPECT([reader startReading]);
    while (CMSampleBufferRef sample = [samples copyNextSampleBuffer]) {
      if (CMSampleBufferGetNumSamples(sample)) EXPECT(VTDecompressionSessionDecodeFrame(session, sample, 0, nullptr, nullptr) == noErr);
      CFRelease(sample);
    }
    EXPECT(VTDecompressionSessionWaitForAsynchronousFrames(session) == noErr);
    EXPECT(pictures == 4 && !wrong);
    // A decoder that insists on nothing gets what it got before: the lowest rating is asked last.
    EXPECT([ours[@"CMMatchingInfo"][@"VTRating"] intValue] < 0);
    std::puts("HEVC tile 3840x544: 4:2:0 for the chip, 4:4:4 refused there and decoded in software, 4 pictures right");
  }
}
