// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// energyact: the half of piano-energy (README.md) that works in the user's session. It needs no entitlement and no grant, sends no events
// and never reads a window's name or contents.
//   energyact check                 locked=0 hz=120 size=1600x1068 apps=4 (apps in the Dock besides the Finder: they stay open and count)
//   energyact rate [HZ]             the panel's rate; with HZ sets it at the same size, until the session ends
//   energyact brightness [0..1]     the built-in display's brightness; with a number sets it
//   energyact desktop SECONDS       hides the apps' windows, "M TIME begin desktop"; shows them again at the end or on SIGTERM
//   energyact video FILE SECONDS    plays FILE over and over in a window of its own, without its sound; "M TIME begin video" when it plays
//   energyact makeclip FILE         writes the test clip, 1920x1080, 30 pictures a second, 20 s of H.264 (build.sh does, on the Mac)
#import <AVFoundation/AVFoundation.h>
#import <AppKit/AppKit.h>
#include <dlfcn.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

static double nowMs(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static int failed(const char *why) { fprintf(stderr, "energyact: %s\n", why); return 1; }

static int check(void)
{
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    CGDisplayModeRef m = CGDisplayCopyDisplayMode(CGMainDisplayID());
    int apps = 0;
    for (NSRunningApplication *a in NSWorkspace.sharedWorkspace.runningApplications)
        apps += a.activationPolicy == NSApplicationActivationPolicyRegular && ![a.bundleIdentifier isEqual:@"com.apple.finder"];
    if (!session || !m) return failed("no session with a display");
    printf("locked=%d hz=%.0f size=%zux%zu apps=%d\n", [session[@"CGSSessionScreenIsLocked"] boolValue], CGDisplayModeGetRefreshRate(m),
           CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m), apps);
    CGDisplayModeRelease(m);
    return 0;
}

static int rate(const char *want)
{
    const CGDirectDisplayID d = CGMainDisplayID();
    CGDisplayModeRef now = CGDisplayCopyDisplayMode(d), pick = NULL;
    if (!now) return failed("no display");
    if (!want) { printf("%.0f\n", CGDisplayModeGetRefreshRate(now)); return 0; }
    NSArray *all = CFBridgingRelease(CGDisplayCopyAllDisplayModes(d, (__bridge CFDictionaryRef)@{(__bridge id)kCGDisplayShowDuplicateLowResolutionModes: @YES}));
    for (id each in all) {
        CGDisplayModeRef m = (__bridge CGDisplayModeRef)each;
        if (CGDisplayModeGetWidth(m) == CGDisplayModeGetWidth(now) && CGDisplayModeGetHeight(m) == CGDisplayModeGetHeight(now) &&
            CGDisplayModeGetPixelWidth(m) == CGDisplayModeGetPixelWidth(now) && lround(CGDisplayModeGetRefreshRate(m)) == atol(want)) pick = m;
    }
    if (!pick) return failed("the panel has no such rate at this size");
    CGDisplayConfigRef c;
    CGError e = CGBeginDisplayConfiguration(&c);
    if (!e) e = CGConfigureDisplayWithDisplayMode(c, d, pick, NULL);
    if (!e) e = CGCompleteDisplayConfiguration(c, kCGConfigureForSession);
    return e ? failed("the rate was refused") : 0;
}

static int brightness(const char *want)
{
    void *lib = dlopen("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices", RTLD_LAZY);
    int (*get)(CGDirectDisplayID, float *) = lib ? dlsym(lib, "DisplayServicesGetBrightness") : NULL;
    int (*set)(CGDirectDisplayID, float) = lib ? dlsym(lib, "DisplayServicesSetBrightness") : NULL;
    float v = 0;
    if (!get || !set) return failed("no DisplayServices");
    if (want && set(CGMainDisplayID(), strtof(want, NULL))) return failed("the brightness was refused");
    if (want) return 0;
    if (get(CGMainDisplayID(), &v)) return failed("no brightness to read");
    printf("%.4f\n", v);
    return 0;
}

// ---- the desktop alone

static volatile sig_atomic_t gStop;
static void onStop(int sig) { (void)sig; gStop = 1; }

static int desktop(double seconds)
{
    NSMutableArray<NSRunningApplication *> *hidden = [NSMutableArray array];
    signal(SIGTERM, onStop);
    signal(SIGINT, onStop);
    signal(SIGHUP, onStop);
    for (NSRunningApplication *a in NSWorkspace.sharedWorkspace.runningApplications)
        if (a.activationPolicy == NSApplicationActivationPolicyRegular && !a.hidden && [a hide]) [hidden addObject:a];
    printf("M %.3f begin desktop\n", nowMs());
    fflush(stdout);
    for (const double end = nowMs() + seconds * 1000; !gStop && nowMs() < end;) usleep(200000);
    for (NSRunningApplication *a in hidden) [a unhide];
    return 0;
}

// ---- video

static int video(NSString *path, double seconds)
{
    [NSApplication sharedApplication];
    NSApp.activationPolicy = NSApplicationActivationPolicyRegular;
    [NSApp finishLaunching];
    AVPlayerItem *item = [AVPlayerItem playerItemWithURL:[NSURL fileURLWithPath:path]];
    AVQueuePlayer *player = [AVQueuePlayer queuePlayerWithItems:@[]];
    AVPlayerLooper *looper = [AVPlayerLooper playerLooperWithPlayer:player templateItem:item];
    player.muted = YES;
    const NSRect visible = NSScreen.mainScreen.visibleFrame;
    // 16:9 and as wide as the desktop lets it be: what a person watches is not a stamp.
    const double w = fmin(visible.size.width, (visible.size.height - 40) * 16 / 9);
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(NSMidX(visible) - w / 2, visible.origin.y + 4, w, w * 9 / 16)
                                                   styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    AVPlayerLayer *layer = [AVPlayerLayer playerLayerWithPlayer:player];
    window.contentView.wantsLayer = YES;
    layer.frame = window.contentView.bounds;
    [window.contentView.layer addSublayer:layer];
    [window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    [player play];
    const double t0 = nowMs();
    BOOL begun = NO;
    // The process ends with SIGTERM: the window goes with it.
    while (nowMs() < t0 + seconds * 1000) @autoreleasepool {
        NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:0.25] inMode:NSDefaultRunLoopMode dequeue:YES];
        if (e) [NSApp sendEvent:e];
        if (looper.status == AVPlayerLooperStatusFailed || player.status == AVPlayerStatusFailed || player.currentItem.status == AVPlayerItemStatusFailed)
            return failed("the file does not play");
        if (!begun && layer.readyForDisplay && CMTimeGetSeconds(player.currentTime) > 0.2) {
            begun = YES;
            printf("M %.3f begin video\n", nowMs());
            fflush(stdout);
        }
        if (!begun && nowMs() > t0 + 20000) return failed("the file does not play");
    }
    return 0;
}

// A picture where a little of everything moves, so that the decoder and the compositor have work: a sliding gradient, bars, a noise band.
static int makeclip(NSString *path)
{
    enum { W = 1920, H = 1080, FPS = 30, SECONDS = 20 };
    NSError *error = nil;
    [NSFileManager.defaultManager removeItemAtPath:path error:nil];
    AVAssetWriter *writer = [AVAssetWriter assetWriterWithURL:[NSURL fileURLWithPath:path] fileType:AVFileTypeMPEG4 error:&error];
    AVAssetWriterInput *in = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:@{
        AVVideoCodecKey: AVVideoCodecTypeH264, AVVideoWidthKey: @(W), AVVideoHeightKey: @(H),
        AVVideoCompressionPropertiesKey: @{AVVideoAverageBitRateKey: @8000000, AVVideoMaxKeyFrameIntervalKey: @60}}];
    AVAssetWriterInputPixelBufferAdaptor *to = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:in
        sourcePixelBufferAttributes:@{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA), (id)kCVPixelBufferWidthKey: @(W), (id)kCVPixelBufferHeightKey: @(H)}];
    if (!writer) return failed("the clip cannot be written");
    [writer addInput:in];
    if (![writer startWriting]) return failed("the clip cannot be written");
    [writer startSessionAtSourceTime:kCMTimeZero];
    uint32_t noise = 1;
    for (int i = 0; i < FPS * SECONDS; i++) @autoreleasepool {
        CVPixelBufferRef b = NULL;
        while (!in.readyForMoreMediaData) usleep(2000);
        if (CVPixelBufferPoolCreatePixelBuffer(NULL, to.pixelBufferPool, &b)) return failed("no picture buffer");
        CVPixelBufferLockBaseAddress(b, 0);
        uint8_t *base = CVPixelBufferGetBaseAddress(b);
        const size_t stride = CVPixelBufferGetBytesPerRow(b);
        for (int y = 0; y < H; y++) {
            uint32_t *p = (uint32_t *)(void *)(base + (size_t)y * stride);
            for (int x = 0; x < W; x++) {
                uint32_t r = (uint32_t)(x + i * 6) / 8 & 255, g = (uint32_t)(y + i * 3) / 5 & 255, u = (uint32_t)(x + y + i * 9) / 12 & 255;
                if ((x + i * 12) % 480 < 60 && y > 300 && y < 780) r = g = u = 230;
                if (y > 900 && y < 1000) { noise = noise * 1664525 + 1013904223; r = g = u = noise >> 26 << 2; }
                p[x] = 0xff000000u | r << 16 | g << 8 | u;
            }
        }
        CVPixelBufferUnlockBaseAddress(b, 0);
        const BOOL ok = [to appendPixelBuffer:b withPresentationTime:CMTimeMake(i, FPS)];
        CVPixelBufferRelease(b);
        if (!ok) return failed("the clip cannot be written");
    }
    [in markAsFinished];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{ dispatch_semaphore_signal(done); }];
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    return writer.status == AVAssetWriterStatusCompleted ? 0 : failed("the clip cannot be written");
}

int main(int c, char **v)
{
    @autoreleasepool {
        const char *op = c > 1 ? v[1] : "";
        if (!strcmp(op, "check") && c == 2) return check();
        if (!strcmp(op, "rate") && c <= 3) return rate(c == 3 ? v[2] : NULL);
        if (!strcmp(op, "brightness") && c <= 3) return brightness(c == 3 ? v[2] : NULL);
        if (!strcmp(op, "desktop") && c == 3 && atof(v[2]) > 0) return desktop(atof(v[2]));
        if (!strcmp(op, "video") && c == 4 && atof(v[3]) > 0) return video(@(v[2]), atof(v[3]));
        if (!strcmp(op, "makeclip") && c == 3) return makeclip(@(v[2]));
        fprintf(stderr, "usage: see the head of energyact.m\n");
        return 64;
    }
}
