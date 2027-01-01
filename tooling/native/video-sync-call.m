// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 Leo Zhang.
// video-sync-call: does VTDecompressionSessionDecodeFrame keep its promise to a caller that does not ask for asynchronous
// decompression? The output handler must have run when the call returns (docs/drivers/video.md, "A synchronous caller").
//
//   clang -arch arm64 -mmacosx-version-min=15.0 -fobjc-arc -O2 -Wall -Wextra -Werror video-sync-call.m -framework Foundation
//     -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox -o video-sync-call
//   video-sync-call [-n SAMPLES] [-v] MOVIE...
//
// It reads each movie as Apple's video wallpaper player does (AVAssetReader without decoding, one session, CoreAnimation
// surfaces) and decodes the first SAMPLES (40) twice: with the synchronous flags (0, or 2 for a sample that is not to be
// displayed), then with the asynchronous flag. One line for each pass; -v adds one for each sample. Status 0: every
// synchronous call had its picture on return. Status 1: at least one did not. Status 2: a movie could not be tried.
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <stdatomic.h>

typedef struct {
  atomic_uint calls;
  atomic_bool returned;
  bool inCall, image;
  OSStatus status;
  VTDecodeInfoFlags info;
  CMTime pts, duration;
  OSType format;
  size_t width, height;
  bool hidden;
  CMTime samplePTS;
  OSStatus callStatus;
} Result;

static NSArray *samplesOf(AVAssetTrack *track, AVAsset *asset, NSUInteger limit) {
  NSError *error = nil;
  AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&error];
  if (!reader) { printf("  no reader: %s\n", error.localizedDescription.UTF8String); return nil; }
  AVAssetReaderTrackOutput *output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
  output.alwaysCopiesSampleData = NO;
  [reader addOutput:output];
  if (![reader startReading]) { printf("  reading: %s\n", reader.error.localizedDescription.UTF8String); return nil; }
  NSMutableArray *samples = [NSMutableArray array];
  CMSampleBufferRef sample;
  while (samples.count < limit && (sample = [output copyNextSampleBuffer])) {
    if (CMSampleBufferGetNumSamples(sample) == 1) [samples addObject:(__bridge id)sample];
    CFRelease(sample);
  }
  [reader cancelReading];
  return samples;
}

static bool hiddenSample(CMSampleBufferRef sample) {
  NSArray *list = (__bridge NSArray *)CMSampleBufferGetSampleAttachmentsArray(sample, false);
  return list.count && [list[0][(__bridge id)kCMSampleAttachmentKey_DoNotDisplay] boolValue];
}

// 0: every displayed sample's picture was there on return; 1: not; 2: no session.
static int pass(NSArray *samples, bool asynchronous, bool verbose) {
  VTDecompressionSessionRef session = NULL;
  NSDictionary *attributes = @{(id)kCVPixelBufferIOSurfaceCoreAnimationCompatibilityKey : @YES};
  const OSStatus made = VTDecompressionSessionCreate(NULL,
      CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)samples[0]), NULL,
      (__bridge CFDictionaryRef)attributes, NULL, &session);
  if (made) { printf("  no decoder: %d\n", (int)made); return 2; }
  CFTypeRef hardware = NULL;
  VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hardware);
  const unsigned count = (unsigned)samples.count;
  Result *results = calloc(count, sizeof *results);
  const CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();
  for (unsigned i = 0; i < count; ++i) {
    CMSampleBufferRef sample = (__bridge CMSampleBufferRef)samples[i];
    Result *r = &results[i];
    r->hidden = hiddenSample(sample);
    r->samplePTS = CMSampleBufferGetOutputPresentationTimeStamp(sample);   // behind the edit list, as the handler gets it
    const VTDecodeFrameFlags flags = (r->hidden ? kVTDecodeFrame_DoNotOutputFrame : 0) |
                                     (asynchronous ? kVTDecodeFrame_EnableAsynchronousDecompression : 0);
    r->callStatus = VTDecompressionSessionDecodeFrameWithOutputHandler(session, sample, flags, NULL,
        ^(OSStatus status, VTDecodeInfoFlags info, CVImageBufferRef image, CMTime pts, CMTime duration) {
          r->inCall = !atomic_load(&r->returned);
          r->status = status; r->info = info; r->pts = pts; r->duration = duration; r->image = image != NULL;
          if (image) {
            r->format = CVPixelBufferGetPixelFormatType(image);
            r->width = CVPixelBufferGetWidth(image); r->height = CVPixelBufferGetHeight(image);
          }
          atomic_fetch_add(&r->calls, 1);
        });
    atomic_store(&r->returned, true);
  }
  VTDecompressionSessionWaitForAsynchronousFrames(session);
  const double seconds = CFAbsoluteTimeGetCurrent() - began;
  VTDecompressionSessionInvalidate(session);
  CFRelease(session);
  unsigned shown = 0, inCall = 0, late = 0, without = 0, errors = 0, wrongTime = 0, twice = 0, first = 0;
  for (unsigned i = 0; i < count; ++i) {
    const Result *r = &results[i];
    const unsigned calls = atomic_load(&r->calls);
    if (verbose) {
      const uint32_t f = CFSwapInt32HostToBig(r->format);
      printf("  %3u pts %.4f %s call %d handler %u %s status %d info %u image %u pts %.4f duration %.4f %.4s %zux%zu\n", i,
             CMTimeGetSeconds(r->samplePTS), r->hidden ? "hidden" : "shown", (int)r->callStatus, calls,
             calls ? (r->inCall ? "in-call" : "LATE") : "NEVER", (int)r->status, (unsigned)r->info, r->image,
             CMTimeGetSeconds(r->pts), CMTimeGetSeconds(r->duration), r->format ? (const char *)&f : "-", r->width, r->height);
    }
    twice += calls > 1;
    errors += r->callStatus || (calls && r->status);
    if (r->hidden) continue;
    ++shown;
    if (!calls || !r->image) { ++without; continue; }
    if (r->inCall) { ++inCall; if (!first) first = i + 1; } else ++late;
    wrongTime += CMTimeCompare(r->pts, r->samplePTS) != 0;
  }
  printf("  %s hardware %d samples %u shown %u picture-on-return %u late %u without-picture %u errors %u wrong-time %u twice %u "
         "first-picture-on-return %u ms-a-sample %.1f\n", asynchronous ? "asynchronous" : "synchronous ",
         hardware == kCFBooleanTrue, count, shown, inCall, late, without, errors, wrongTime, twice, first, seconds * 1000 / count);
  if (hardware) CFRelease(hardware);
  free(results);
  return inCall == shown ? 0 : 1;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    NSUInteger limit = 40; bool verbose = false; int at = 1, worst = 0;
    for (; at < argc && argv[at][0] == '-'; ++at) {
      if (!strcmp(argv[at], "-v")) verbose = true;
      else if (!strcmp(argv[at], "-n") && at + 1 < argc) limit = strtoul(argv[++at], NULL, 10);
      else break;
    }
    if (at >= argc || argv[at][0] == '-' || !limit) { fprintf(stderr, "usage: video-sync-call [-n SAMPLES] [-v] MOVIE...\n"); return 64; }
    for (; at < argc; ++at) {
      @autoreleasepool {
        NSURL *url = [NSURL fileURLWithPath:@(argv[at])];
        printf("%s\n", url.lastPathComponent.UTF8String);
        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
#pragma clang diagnostic pop
        NSArray *samples = track ? samplesOf(track, asset, limit) : nil;
        if (!samples.count) { printf("  no samples\n"); worst = 2; continue; }
        const int synchronous = pass(samples, false, verbose);
        pass(samples, true, false);
        printf("  %s\n", synchronous == 0 ? "PASS" : synchronous == 1 ? "FAIL: a synchronous call returned without its picture" : "NOT TRIED");
        if (synchronous > worst) worst = synchronous;
      }
    }
    return worst;
  }
}
