// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from userland/camera-extension/tests/isp_host.c. Compare the app's
// displayed sample with the real provider's snapshot bytes at both sensors.
// All device operations below terminate in this process, including pool allocation.
#import <IOKit/IOKitLib.h>
#import <CoreVideo/CoreVideo.h>
#import "../PianoPreview.m"
#include <mach/mach_time.h>
#include <assert.h>
#include "../CameraLiveParallel.h"

static unsigned opens, closes, starts, releases, renders, frames, waits, sensor;
static uint8_t *ring;
static dispatch_semaphore_t waiting, stopped;
static BOOL standby;
static const unsigned gains[][2] = {{3072, 1024}, {12288, 1024}, {2048, 0}};
enum { perSession = sizeof gains / sizeof gains[0] };

static CVReturn heapPool(CFAllocatorRef a, CFDictionaryRef options, CFDictionaryRef attributes, CVPixelBufferPoolRef *pool)
{
  NSMutableDictionary *local = [(__bridge NSDictionary *)attributes mutableCopy];
  [local removeObjectForKey:(id)kCVPixelBufferIOSurfacePropertiesKey];
  [local removeObjectForKey:(id)kCVPixelBufferMetalCompatibilityKey];
  return CVPixelBufferPoolCreate(a, options, (__bridge CFDictionaryRef)local, pool);
}

static IOReturn fixtureCall(io_connect_t connection, uint32_t op, const void *input, size_t length, void *out, size_t *size)
{
  assert(connection == opens && opens == closes + 1);
  switch (op) {
    case kPianoCameraLiveMode:
      *(PianoCameraLiveMode *)out = (PianoCameraLiveMode){kPianoCameraLiveVersion, 0, 0, 0, 0, 30, 0, 0};
      return 0;
    case kPianoCameraLiveStart:
      assert(((const PianoCameraLiveStartArgs *)input)->sensor == sensor);
      ++starts;
      waits = 0;
      return 0;
    case kPianoCameraLiveWait: {
      if (waits == perSession) {
        if (standby && starts == 1) return kIOReturnOffline;
        dispatch_semaphore_signal(waiting);
        dispatch_semaphore_wait(stopped, DISPATCH_TIME_FOREVER);
        return kIOReturnNotOpen;
      }
      const BOOL rear = sensor == kPianoCameraRear;
      uint32_t w = rear ? kPianoRearWidth : kPianoFrontWidth, h = rear ? kPianoRearHeight : kPianoFrontHeight;
      uint32_t stride = rear ? kPianoRearStride : kPianoFrontStride;
      for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; x += 4) {
          uint8_t *g = ring + (size_t)y * stride + x / 4 * 5;
          for (unsigned i = 0; i < 4; ++i)
            g[i] = 32 + 64 * (y >= h / 2) + 32 * (x >= w / 2) + (i % 2 + y % 2) * (waits + 1);
          g[4] = (uint8_t)(x + y + waits);
        }
      *(PianoCameraLiveFrame *)out = (PianoCameraLiveFrame){
          .version=kPianoCameraLiveVersion, .sensor=sensor, .width=w, .height=h, .stride=stride, .black=64,
          .bayer=rear ? kPianoCameraGRBG : kPianoCameraBGGR, .gain=gains[waits][0], .gainUnit=gains[waits][1],
          .bytes=stride * h, .sequence=waits + 1, .sofTicks=mach_absolute_time()};
      ++waits;
      return 0;
    }
    case kPianoCameraLiveRelease:
      assert(((const PianoCameraLiveReleaseArgs *)input)->sequence == waits);
      ++releases;
      return 0;
    case kPianoCameraLiveStop:
      *(PianoCameraLiveStatus *)out = (PianoCameraLiveStatus){
          .version=kPianoCameraLiveVersion, .sensor=sensor, .state=kPianoCameraStopped, .cleanOff=1};
      if (!standby || starts != 1) dispatch_semaphore_signal(stopped);
      return 0;
    default: abort();
  }
}

// The mains choice reaches every new connection before its Start.
#include "CameraPreferencesFixture.h"
static unsigned properties;
static IOReturn fixtureProperty(io_connect_t connection, CFStringRef key, CFTypeRef value)
{
  assert(connection == opens && properties == starts && CFEqual(key, CFSTR("AntiBandingHz")) && [(__bridge NSNumber *)value intValue] == 60);
  ++properties;
  return 0;
}

#define IOConnectSetCFProperty fixtureProperty
#define CVPixelBufferPoolCreate heapPool
#define IOServiceGetMatchingService(...) ((io_service_t)1)
#define IORegistryEntryCreateCFProperty(...) NULL
#define IOObjectRelease(...) ((void)0)
#define IOServiceOpen(service, task, type, conn) (*(conn) = ++opens, 0)
#define IOServiceClose(conn) ((void)++closes)
#define IOConnectMapMemory64(conn,type,task,addr,size,options) \
  (*(size) = kPianoCameraSlots * (uint64_t)kPianoCameraSlotBytes, ring = calloc(1, *(size)), *(addr) = (uintptr_t)ring, 0)
#define IOConnectUnmapMemory64(...) (free(ring), ring = NULL)
#define IOConnectCallStructMethod fixtureCall
#define pianoLiveRenderParallel(...) (++renders, pianoLiveRenderParallel(__VA_ARGS__))
#define main providerMain
#include "../PianoCameraExtension.m"
#undef main

@interface PreviewSource : PianoStreamSource
@property(nonatomic, strong) PianoPreviewFrames *app;
@property(nonatomic, strong) NSData *snapshot;
@property(nonatomic) CVPixelBufferRef source;
@end
@implementation PreviewSource
- (void)acceptSource:(CVPixelBufferRef)pb sequence:(uint64_t)seq drops:(uint64_t)drops sof:(uint64_t)sof sourceNs:(uint64_t)ns
{
  self.source = pb;
  assert(!CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly));
  self.snapshot = [NSData dataWithBytes:CVPixelBufferGetBaseAddress(pb)
                                 length:CVPixelBufferGetHeight(pb) * CVPixelBufferGetBytesPerRow(pb)];
  CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  [super acceptSource:pb sequence:seq drops:drops sof:sof sourceNs:ns];
  self.source = NULL;
}
- (void)deliverSample:(CMSampleBufferRef)sample discontinuity:(CMIOExtensionStreamDiscontinuityFlags)flags hostTime:(uint64_t)ns
{
  assert(CMSampleBufferGetImageBuffer(sample) == self.source);
  assert(!CMTimeCompare(CMSampleBufferGetDuration(sample), CMTimeMake(1, 30)));
  assert(releases == frames + 1 && renders == releases);
  [self.app captureOutput:self.app.output didOutputSampleBuffer:sample fromConnection:(id)[NSObject new]];
  assert(self.app.latest == (__bridge id)sample);
}
@end

int main(int argc, char **argv)
{
  @autoreleasepool {
    gLog = OS_LOG_DEFAULT;
    standby = argc > 1;
    fixtureOverride = @60;
    waiting = dispatch_semaphore_create(0);
    stopped = dispatch_semaphore_create(0);
    PianoPreviewFrames *app = [PianoPreviewFrames new];
    const unsigned order[] = {kPianoCameraFront, kPianoCameraRear, kPianoCameraFront};
    for (unsigned i = 0; i < 3; ++i) {
      sensor = order[i];
      BOOL rear = sensor == kPianoCameraRear;
      PreviewSource *source = [[PreviewSource alloc] initWithWidth:rear ? 2040 : 1632 height:rear ? 1536 : 918 sensor:sensor];
      source.app = app;
      AVCaptureVideoDataOutput *old = app.output;
      id stale = app.latest;
      app.output = (id)[NSObject new];
      if (old) [app captureOutput:old didOutputSampleBuffer:(__bridge CMSampleBufferRef)stale fromConnection:(id)[NSObject new]];
      assert(!app.latest);
      __weak PreviewSource *weak = source;
      app.display = ^(CMSampleBufferRef sample, BOOL first) {
        PreviewSource *active = weak;
        CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sample);
        assert(CVPixelBufferGetPixelFormatType(pb) == kCVPixelFormatType_32BGRA);
        CFTypeRef tf = CVBufferCopyAttachment(pb, kCVImageBufferTransferFunctionKey, NULL);
        assert(tf && CFEqual(tf, kCVImageBufferTransferFunction_sRGB));
        CFRelease(tf);
        assert(!CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly));
        const uint8_t *base = CVPixelBufferGetBaseAddress(pb);
        size_t pitch = CVPixelBufferGetBytesPerRow(pb), w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
        assert(active.snapshot.length == h * pitch && !memcmp(active.snapshot.bytes, base, h * pitch));
        assert((base[h / 4 * pitch + w] > base[3 * h / 4 * pitch + 3 * w]) == rear);
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        ++frames;
      };
      CMIOExtensionStreamProperties *props = [CMIOExtensionStreamProperties streamPropertiesWithDictionary:@{}];
      // The AVFoundation device and CMIO stream both expose formats with
      // formatDescription. Exercise the app's selector on the provider list.
      id selected = nativePreviewFormat((id)source);
      assert(selected);
      props.activeFormatIndex = @([source.formats indexOfObjectIdenticalTo:selected]);
      props.frameDuration = props.maxFrameDuration = timeDictionary(CMTimeMake(1, 30));
      assert([source setStreamProperties:props error:NULL]);
      assert([source startStreamAndReturnError:NULL]);
      assert(!dispatch_semaphore_wait(waiting, dispatch_time(DISPATCH_TIME_NOW, 60 * NSEC_PER_SEC)));
      assert([source stopStreamAndReturnError:NULL]);
      assert(!ring && closes == opens && frames == starts * perSession);
    }
    assert(starts == (standby ? 4 : 3) && properties == starts && frames == renders && frames == releases);
    printf("PASS %u sessions %u RAW renders %u releases %u identical app/CMIO samples\n", starts, renders, releases, frames);
  }
  return 0;
}
