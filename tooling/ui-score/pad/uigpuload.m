// SPDX-License-Identifier: MIT
// uigpuload: a fixed GPU load under a dragged window (ui-score S3B, "drag over a busy window"; private REVIEW 20261214 #7).
//
//   uigpuload run SECONDS LOGFILE [PASSES ITERS FRACTION TARGET_MS]
//       a window of FRACTION of the main screen (default 0.85), drawn every frame with PASSES full-window passes of an ALU-bound
//       fragment shader (ITERS loop steps per pixel); one line per second and a summary into LOGFILE; quits after SECONDS.
//       ITERS 0 (the default): calibrated in the first 2 s to TARGET_MS of GPU time per frame (default 6: about 70 % of a 120 Hz
//       frame, so WindowServer's composites still find the ring between the load's), then fixed; the chosen value is logged.
//   uigpuload selftest [PASSES ITERS]                       no window: 30 frames into a 1024x1024 offscreen texture (host check)
//
// With a fixed ITERS two images compare on the same work (pass the calibrated value of a first run); the achieved GPU time per frame
// (GPUStartTime..GPUEndTime) and frames per second are reported next to it. Lines:
//   gpuload calibrate t=S iters=I gpu_ms_p50=..   (ITERS 0 only, up to four)
//   gpuload t=S frames=N fps=F gpu_ms_p50=.. gpu_ms_p95=.. iters=I
//   gpuload done frames=N seconds=S fps=F gpu_ms_p50=.. gpu_ms_p95=.. passes=P iters=I size=WxH result=ok|no-device|no-library|...
// Must run in the console user's GUI session (launchctl asuser) for run; selftest runs anywhere with a Metal device.
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static NSString *const kShader =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct V { float4 p [[position]]; float2 uv; };\n"
     "vertex V vs(uint id [[vertex_id]]) {\n"
     "  float2 q = float2((id << 1) & 2, id & 2);\n"
     "  V o; o.p = float4(q * 2.0 - 1.0, 0.0, 1.0); o.uv = q; return o;\n"
     "}\n"
     "fragment float4 fs(V in [[stage_in]], constant float2 &k [[buffer(0)]]) {\n"
     "  float2 z = in.uv * 3.0 + k.x;\n"
     "  float a = 0.0;\n"
     "  int n = int(k.y);\n"
     "  for (int i = 0; i < n; ++i) { z = float2(sin(z.x * 1.7 + a), cos(z.y * 1.3 - a)) + z * 0.5; a += 0.01 * dot(z, z); }\n"
     "  return float4(fract(a), fract(z.x), fract(z.y), 1.0);\n"
     "}\n";

typedef struct {
  id<MTLDevice> device;
  id<MTLCommandQueue> queue;
  id<MTLRenderPipelineState> pipeline;
  int passes, iters;
} Load;

static const char *loadInit(Load *l, MTLPixelFormat format)
{
  l->device = MTLCreateSystemDefaultDevice();
  if (!l->device) return "no-device";
  l->queue = [l->device newCommandQueue];
  NSError *error = nil;
  id<MTLLibrary> lib = [l->device newLibraryWithSource:kShader options:nil error:&error];
  if (!lib) {
    fprintf(stderr, "uigpuload: library: %s\n", error.localizedDescription.UTF8String ?: "?");
    return "no-library";
  }
  MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
  d.vertexFunction = [lib newFunctionWithName:@"vs"];
  d.fragmentFunction = [lib newFunctionWithName:@"fs"];
  d.colorAttachments[0].pixelFormat = format;
  l->pipeline = [l->device newRenderPipelineStateWithDescriptor:d error:&error];
  if (!l->pipeline) {
    fprintf(stderr, "uigpuload: pipeline: %s\n", error.localizedDescription.UTF8String ?: "?");
    return "no-pipeline";
  }
  return NULL;
}

// One frame: PASSES full-target passes (each clears, so every pass draws every pixel), into target.
static id<MTLCommandBuffer> encodeFrame(const Load *l, id<MTLTexture> target, float phase, int iters)
{
  id<MTLCommandBuffer> cb = [l->queue commandBuffer];
  for (int p = 0; p < l->passes; ++p) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:l->pipeline];
    const float k[2] = {phase + (float)p, (float)iters};
    [e setFragmentBytes:k length:sizeof k atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
  }
  return cb;
}

// SIGTERM/SIGINT (ui-score's quit_app: pkill -x): the render loop ends early and still writes its summary.
static volatile sig_atomic_t gStop;
static void onStop(int sig) { (void)sig; gStop = 1; }

// Per-frame GPU times (ms), filled by completion handlers.
#define MAX_SAMPLES 65536
static double gGpuMs[MAX_SAMPLES];
static atomic_uint gGpuCount;
static atomic_uint gFrames;

static void noteGpu(id<MTLCommandBuffer> cb)
{
  const double ms = (cb.GPUEndTime - cb.GPUStartTime) * 1000.0;
  if (cb.status != MTLCommandBufferStatusCompleted || ms <= 0) return;
  // A queue's completion handlers run one at a time: the slot is written before the count publishes it.
  const unsigned i = atomic_load(&gGpuCount);
  if (i >= MAX_SAMPLES) return;
  gGpuMs[i] = ms;
  atomic_store(&gGpuCount, i + 1);
}

static int cmpDouble(const void *a, const void *b)
{
  const double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}

// p50/p95 of samples [from, to)
static void percentiles(unsigned from, unsigned to, double *p50, double *p95)
{
  *p50 = *p95 = -1;
  if (to > MAX_SAMPLES) to = MAX_SAMPLES;
  if (to <= from) return;
  const unsigned n = to - from;
  double *v = malloc(n * sizeof *v);
  if (!v) return;
  memcpy(v, gGpuMs + from, n * sizeof *v);
  qsort(v, n, sizeof *v, cmpDouble);
  *p50 = v[(n - 1) / 2];
  *p95 = v[(unsigned)((n - 1) * 0.95)];
  free(v);
}

static int selftest(int passes, int iters)
{
  Load l = {.passes = passes, .iters = iters};
  const char *why = loadInit(&l, MTLPixelFormatBGRA8Unorm);
  if (why) {
    printf("gpuload done frames=0 seconds=0 fps=0 gpu_ms_p50=-1 gpu_ms_p95=-1 passes=%d iters=%d size=1024x1024 result=%s\n", passes,
           iters, why);
    return 2;
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1024 height:1024
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget;
  td.storageMode = MTLStorageModePrivate;
  id<MTLTexture> t = [l.device newTextureWithDescriptor:td];
  const CFTimeInterval t0 = CACurrentMediaTime();
  id<MTLCommandBuffer> last = nil;
  for (int i = 0; i < 30; ++i) {
    last = encodeFrame(&l, t, i * 0.1f, iters);
    [last addCompletedHandler:^(id<MTLCommandBuffer> cb) { noteGpu(cb); }];
    [last commit];
  }
  [last waitUntilCompleted];
  const double seconds = CACurrentMediaTime() - t0;
  double p50, p95;
  percentiles(0, atomic_load(&gGpuCount), &p50, &p95);
  const int ok = last.status == MTLCommandBufferStatusCompleted;
  printf("gpuload done frames=30 seconds=%.3f fps=%.1f gpu_ms_p50=%.3f gpu_ms_p95=%.3f passes=%d iters=%d size=1024x1024 result=%s\n",
         seconds, 30 / seconds, p50, p95, passes, iters, ok ? "ok" : "gpu-error");
  return ok ? 0 : 3;
}

@interface LoadView : NSView
@property(nonatomic) CAMetalLayer *metalLayer;
@end
@implementation LoadView
- (CALayer *)makeBackingLayer
{
  self.metalLayer = [CAMetalLayer layer];
  return self.metalLayer;
}
- (BOOL)wantsUpdateLayer { return YES; }
@end

static int runWindow(double seconds, const char *logPath, int passes, int fixedIters, double fraction, double targetMs)
{
  FILE *log = fopen(logPath, "w");
  if (!log) return 4;
  setvbuf(log, NULL, _IOLBF, 0);
  const int startIters = fixedIters ? fixedIters : 4;
  Load l = {.passes = passes, .iters = startIters};
  const char *why = loadInit(&l, MTLPixelFormatBGRA8Unorm);
  if (why) {
    const int iters = startIters;
    fprintf(log, "gpuload done frames=0 seconds=0 fps=0 gpu_ms_p50=-1 gpu_ms_p95=-1 passes=%d iters=%d size=0x0 result=%s\n", passes,
            iters, why);
    return 2;
  }
  [NSApplication sharedApplication];
  [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
  NSRect screen = NSScreen.mainScreen.frame;
  NSRect frame = NSInsetRect(screen, screen.size.width * (1 - fraction) / 2, screen.size.height * (1 - fraction) / 2);
  NSWindow *window = [[NSWindow alloc] initWithContentRect:frame
                                                 styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskResizable
                                                   backing:NSBackingStoreBuffered
                                                     defer:NO];
  window.title = @"uigpuload";
  LoadView *view = [[LoadView alloc] initWithFrame:(NSRect){NSZeroPoint, frame.size}];
  view.wantsLayer = YES;
  window.contentView = view;
  CAMetalLayer *layer = view.metalLayer;
  layer.device = l.device;
  layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
  layer.framebufferOnly = YES;
  const CGFloat scale = window.backingScaleFactor;
  layer.contentsScale = scale;
  layer.drawableSize = CGSizeMake(frame.size.width * scale, frame.size.height * scale);
  [window makeKeyAndOrderFront:nil];
  [NSApp activateIgnoringOtherApps:YES];
  const int width = (int)layer.drawableSize.width, height = (int)layer.drawableSize.height;

  // The render thread: nextDrawable paces it at the display's rate (or slower when the GPU is the limit).
  const CFTimeInterval t0 = CACurrentMediaTime();
  signal(SIGTERM, onStop);
  signal(SIGINT, onStop);
  [NSThread detachNewThreadWithBlock:^{
    unsigned lastFrames = 0, lastGpu = 0, calibGpu = 0;
    CFTimeInterval lastSay = t0, lastCalib = t0;
    int iters = startIters, steps = 0;
    for (;;) {
      @autoreleasepool {
        const CFTimeInterval now = CACurrentMediaTime();
        if (now - t0 >= seconds || gStop) break;
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) continue;
        // Calibration: every 0.5 s of the first 2 s, scale ITERS by target / measured GPU time (p50 of that half second).
        if (!fixedIters && steps < 4 && now - lastCalib >= 0.5) {
          const unsigned g = atomic_load(&gGpuCount);
          double p50, p95;
          percentiles(calibGpu, g, &p50, &p95);
          if (p50 > 0) {
            double next = iters * targetMs / p50;
            iters = next < 1 ? 1 : next > 2048 ? 2048 : (int)(next + 0.5);
            fprintf(log, "gpuload calibrate t=%.1f iters=%d gpu_ms_p50=%.3f\n", now - t0, iters, p50);
            steps++;
          }
          calibGpu = g, lastCalib = now;
        }
        id<MTLCommandBuffer> cb = encodeFrame(&l, drawable.texture, (float)(now - t0), iters);
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) { noteGpu(done); }];
        [cb presentDrawable:drawable];
        [cb commit];
        atomic_fetch_add(&gFrames, 1);
        if (now - lastSay >= 1.0) {
          const unsigned f = atomic_load(&gFrames), g = atomic_load(&gGpuCount);
          double p50, p95;
          percentiles(lastGpu, g, &p50, &p95);
          fprintf(log, "gpuload t=%.1f frames=%u fps=%.1f gpu_ms_p50=%.3f gpu_ms_p95=%.3f iters=%d\n", now - t0, f,
                  (f - lastFrames) / (now - lastSay), p50, p95, iters);
          lastFrames = f, lastGpu = g, lastSay = now;
        }
      }
    }
    usleep(200000);   // the last frames' completion handlers
    const double total = CACurrentMediaTime() - t0;
    double p50, p95;
    percentiles(0, atomic_load(&gGpuCount), &p50, &p95);
    const unsigned f = atomic_load(&gFrames);
    fprintf(log, "gpuload done frames=%u seconds=%.2f fps=%.1f gpu_ms_p50=%.3f gpu_ms_p95=%.3f passes=%d iters=%d size=%dx%d result=ok%s\n", f,
            total, f / total, p50, p95, passes, iters, width, height, gStop ? " stopped=signal" : "");
    fflush(log);
    exit(0);
  }];
  [NSApp run];
  return 0;
}

int main(int argc, char **argv)
{
  @autoreleasepool {
    if (argc >= 2 && !strcmp(argv[1], "selftest"))
      return selftest(argc > 2 ? atoi(argv[2]) : 2, argc > 3 ? atoi(argv[3]) : 48);
    if (argc >= 4 && !strcmp(argv[1], "run")) {
      const double seconds = atof(argv[2]);
      const int passes = argc > 4 ? atoi(argv[4]) : 2, iters = argc > 5 ? atoi(argv[5]) : 0;
      const double fraction = argc > 6 ? atof(argv[6]) : 0.85, targetMs = argc > 7 ? atof(argv[7]) : 6.0;
      if (seconds <= 0 || seconds > 600 || passes < 1 || passes > 16 || iters < 0 || iters > 4096 || fraction < 0.2 || fraction > 1.0 ||
          targetMs < 0.5 || targetMs > 100) {
        fprintf(stderr, "uigpuload: bad arguments\n");
        return 1;
      }
      return runWindow(seconds, argv[3], passes, iters, fraction, targetMs);
    }
    fprintf(stderr, "usage: uigpuload run SECONDS LOGFILE [PASSES ITERS FRACTION] | selftest [PASSES ITERS]\n");
    return 1;
  }
}
