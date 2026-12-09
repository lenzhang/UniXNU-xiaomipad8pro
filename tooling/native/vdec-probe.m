// SPDX-License-Identifier: GPL-2.0-or-later
// vdec-probe FILE [--seconds S] [--require-hw] [--no-alt-key] [--x420]
// Headless decode-only benchmark through public VideoToolbox: AVAssetReader passthrough samples
// into a VTDecompressionSession. VideoToolbox refuses VP9/AV1 decode in an ordinary client with
// -12906 unless the decoder specification carries "AllowAlternateDecoderSelection" (the string
// behind kVTVideoDecoderSpecification_AllowVP9Decode; AVAssetReader never sets it), so this probe
// sets it by default; --no-alt-key is the A/B control that reproduces the refusal.
// Prints one VDEC line: codec, size, hardware decoder in use, frames, errors, wall, fps, first frame.
#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <mach/mach_time.h>
#include <stdatomic.h>

static atomic_uint gFrames, gErrors, gDropped;
static atomic_int gFirstError;
static _Atomic uint64_t gFirstFrame;
static dispatch_semaphore_t gSlots;

static void decoded(void *ref, void *frameRef, OSStatus status, VTDecodeInfoFlags info, CVImageBufferRef image,
                    CMTime pts, CMTime duration) {
  (void)ref; (void)frameRef; (void)pts; (void)duration;
  if (status == noErr && image) {
    if (atomic_fetch_add(&gFrames, 1) == 0) atomic_store(&gFirstFrame, mach_absolute_time());
  } else if (info & kVTDecodeInfo_FrameDropped) {
    atomic_fetch_add(&gDropped, 1);
  } else {
    atomic_fetch_add(&gErrors, 1);
    int zero = 0;
    atomic_compare_exchange_strong(&gFirstError, &zero, (int)status);
  }
  dispatch_semaphore_signal(gSlots);
}

static double seconds(uint64_t a, uint64_t b, mach_timebase_info_data_t tb) {
  return (double)(b - a) * tb.numer / tb.denom / 1e9;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    const char *path = NULL;
    double maxS = 20;
    bool requireHw = false, altKey = true, x420 = false;
    for (int i = 1; i < argc; i++) {
      if (!strcmp(argv[i], "--seconds") && i + 1 < argc) maxS = atof(argv[++i]);
      else if (!strcmp(argv[i], "--require-hw")) requireHw = true;
      else if (!strcmp(argv[i], "--no-alt-key")) altKey = false;
      else if (!strcmp(argv[i], "--x420")) x420 = true;
      else if (argv[i][0] != '-' && !path) path = argv[i];
      else { fprintf(stderr, "usage: vdec-probe FILE [--seconds S] [--require-hw] [--no-alt-key] [--x420]\n"); return 2; }
    }
    if (!path) { fprintf(stderr, "usage: vdec-probe FILE [--seconds S] [--require-hw] [--no-alt-key] [--x420]\n"); return 2; }

    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:@(path)] options:nil];
    __block NSArray *tracks = nil;
    __block NSError *loadError = nil;
    dispatch_semaphore_t loaded = dispatch_semaphore_create(0);
    [asset loadTracksWithMediaType:AVMediaTypeVideo completionHandler:^(NSArray *t, NSError *e) {
      tracks = t; loadError = e; dispatch_semaphore_signal(loaded);
    }];
    dispatch_semaphore_wait(loaded, DISPATCH_TIME_FOREVER);
    if (!tracks.count) { printf("VDEC FAIL no-video-track %s\n", loadError ? loadError.description.UTF8String : "-"); return 1; }
    AVAssetTrack *track = tracks[0];
    CMVideoFormatDescriptionRef format = (__bridge CMVideoFormatDescriptionRef)track.formatDescriptions.firstObject;
    if (!format) { printf("VDEC FAIL no-format-description\n"); return 1; }
    FourCharCode codec = CMFormatDescriptionGetMediaSubType(format);
    CMVideoDimensions dim = CMVideoFormatDescriptionGetDimensions(format);
    char cc[5] = {(char)(codec >> 24), (char)(codec >> 16), (char)(codec >> 8), (char)codec, 0};

    NSMutableDictionary *spec = [NSMutableDictionary dictionary];
    if (altKey) spec[@"AllowAlternateDecoderSelection"] = @YES;
    if (requireHw) spec[(id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder] = @YES;
    else spec[(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder] = @YES;
    NSDictionary *dest = @{(id)kCVPixelBufferPixelFormatTypeKey: @(x420 ? 'x420' : '420v'),
                           (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    VTDecompressionOutputCallbackRecord cb = {decoded, NULL};
    VTDecompressionSessionRef session = NULL;
    OSStatus st = VTDecompressionSessionCreate(NULL, format, (__bridge CFDictionaryRef)spec,
                                               (__bridge CFDictionaryRef)dest, &cb, &session);
    if (st != noErr || !session) {
      printf("VDEC FAIL create %s codec %s %dx%d alt-key %d status %d\n", path, cc, dim.width, dim.height, altKey, (int)st);
      return 1;
    }
    CFBooleanRef hw = NULL;
    VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &hw);
    int usingHw = hw ? CFBooleanGetValue(hw) : -1;
    if (hw) CFRelease(hw);

    NSError *err = nil;
    AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&err];
    if (!reader) { printf("VDEC FAIL reader %s\n", err.description.UTF8String); return 1; }
    AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
    out.alwaysCopiesSampleData = NO;
    [reader addOutput:out];
    if (![reader startReading]) { printf("VDEC FAIL start %s\n", reader.error.description.UTF8String); return 1; }

    gSlots = dispatch_semaphore_create(8);
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t t0 = mach_absolute_time();
    unsigned submitted = 0, submitErrors = 0, stalls = 0;
    int firstSubmitError = 0;
    for (;;) {
      @autoreleasepool {
        CMSampleBufferRef sample = [out copyNextSampleBuffer];
        if (!sample) break;
        if (CMSampleBufferGetNumSamples(sample) == 0) { CFRelease(sample); continue; }
        if (dispatch_semaphore_wait(gSlots, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) stalls++;
        VTDecodeInfoFlags info = 0;
        OSStatus ds = VTDecompressionSessionDecodeFrame(session, sample, kVTDecodeFrame_EnableAsynchronousDecompression,
                                                        NULL, &info);
        if (ds != noErr) {
          if (!submitErrors++) firstSubmitError = (int)ds;
          dispatch_semaphore_signal(gSlots);
        }
        submitted++;
        CFRelease(sample);
      }
      if (seconds(t0, mach_absolute_time(), tb) > maxS) break;
      if (submitErrors > 16 && !atomic_load(&gFrames)) break;
    }
    VTDecompressionSessionWaitForAsynchronousFrames(session);
    uint64_t t1 = mach_absolute_time();
    [reader cancelReading];
    VTDecompressionSessionInvalidate(session);
    CFRelease(session);

    unsigned frames = atomic_load(&gFrames);
    double wall = seconds(t0, t1, tb);
    uint64_t ff = atomic_load(&gFirstFrame);
    printf("VDEC %s codec %s %dx%d alt-key %d hw %d submitted %u frames %u errors %u dropped %u submit-errors %u "
           "first-error %d first-submit-error %d stalls %u wall %.2f s fps %.1f first-frame %.0f ms\n",
           path, cc, dim.width, dim.height, altKey, usingHw, submitted, frames, atomic_load(&gErrors),
           atomic_load(&gDropped), submitErrors, atomic_load(&gFirstError), firstSubmitError, stalls, wall,
           wall > 0 ? frames / wall : 0, ff ? seconds(t0, ff, tb) * 1e3 : -1.0);
    return frames ? 0 : 1;
  }
}
