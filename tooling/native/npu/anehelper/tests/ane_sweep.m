// SPDX-License-Identifier: BSD-2-Clause-Patent
// ane_sweep: what the system's own clients get from the neural engine, measured against the system's own CPU runtime.
// The CPU result is the reference, so no expected-output file is needed and coverage and correctness come together.
//
//   ane_sweep nets LISTFILE [--timeout SECONDS] [--jobs N] [--planes FOLDER]
//       every network of the list (one path per line, "path|configuration" selects a configuration; # = comment), each
//       in a child process with a time limit: one plan on the engine the way a direct client (Vision) builds it, one on
//       the CPU, the same pseudo-random inputs (noise, then smooth: a/b fields), all outputs compared. One "net" line per network, then a "summary" line.
//       A network that takes or gives two-plane pictures has no CPU result (the runtime has no CPU form of plane_rw). It gets
//       pictures (a scene, a ramp, noise) and its line has digests of what went in and came out (planes_in=, planes_out=);
//       with --planes every output is also written to FOLDER/<network>/ (bytes of each plane, or float32), for judge_sweep.py
//       to compare with the same run on a Mac's engine. The other networks the CPU cannot run are written there too.
//   ane_sweep vision [--timeout SECONDS] [--only TEXT] [--save-image FILE.png]
//       one request per child on a picture the tool draws: the everyday features, then the requests and revisions that
//       exist only while an engine is advertised. One "vision" line each; compare two runs with the ms= field cut off.
//   ane_sweep coreml-async MODELC [--timeout SECONDS]
//       a waited prediction, one with a completion handler, one batch; do all complete, and do they agree.
//   ane_sweep state      what the frameworks see of an engine in this process
//
// Lines go to stdout. The frameworks' own chatter in the children is dropped unless --log FILE collects it.
// The exit status is 0 when the sweep itself ran, whatever it found; read the lines.
#import <CoreML/CoreML.h>
#include <CommonCrypto/CommonDigest.h>
#import <CoreText/CoreText.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#import <Vision/Vision.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <math.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <poll.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static double now_ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-6; }

// ---- child side: one key=value line per fact, the last value of a key counts ----
enum { kReportFd = 3 };
static void put(const char *key, const char *fmt, ...)
{
    char v[1200], line[1400];
    va_list ap; va_start(ap, fmt); vsnprintf(v, sizeof v, fmt, ap); va_end(ap);
    for (char *p = v; *p; p++) if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    const int n = snprintf(line, sizeof line, "%s=%s\n", key, v);
    (void)!write(kReportFd, line, (size_t)n);          // one write per line: the parent sees whole lines even after a crash
}

// ---- engine calls made by this process, counted at the client class every framework uses ----
static struct { _Atomic int compiles, compile_failed, loads, load_failed, evals, eval_failed, no_wait; } calls;
static NSString *first_error;
static NSMutableArray<NSString *> *asked;          // the models loaded or compiled, in order, once each; "!" in front: refused
// The two-plane pictures among a loaded program's tensors: "<procedure>|<tensor>" -> [width, height].
static NSMutableDictionary<NSString *, NSArray<NSNumber *> *> *pictures;
static void note_pictures(id model)
{
    NSDictionary *said = [model valueForKey:@"modelAttributes"];
    for (NSDictionary *net in said[@"NetworkStatusList"]) for (NSString *side in @[@"LiveInputList", @"LiveOutputList"]) for (NSDictionary *t in net[side]) {
        if ([t[@"4CCFormat"] unsignedIntValue] != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) continue;
        if (!pictures) pictures = [NSMutableDictionary dictionary];
        pictures[[NSString stringWithFormat:@"%@|%@", net[@"Name"], [t[@"Name"] componentsSeparatedByString:@"@"][0]]] = @[t[@"Width"], t[@"Height"]];
    }
}
static void note_model(id model, BOOL ok)
{
    if (ok) @synchronized([NSProcessInfo processInfo]) { note_pictures(model); }
    NSURL *u = [model respondsToSelector:NSSelectorFromString(@"modelURL")] ? [model valueForKey:@"modelURL"] : nil;
    NSString *name = u.lastPathComponent.length ? u.lastPathComponent : @"?";
    if ([name hasPrefix:@"model."] || [name isEqualToString:@"main"]) name = [u.URLByDeletingLastPathComponent.lastPathComponent stringByAppendingPathComponent:name];
    if (!ok) name = [@"!" stringByAppendingString:name];
    @synchronized([NSProcessInfo processInfo]) { if (!asked) asked = [NSMutableArray array]; if (![asked containsObject:name]) [asked addObject:name]; }
}
static void note_error(NSError *e)
{
    @synchronized([NSProcessInfo processInfo]) { if (!first_error) first_error = e ? [e description] : @"no error object"; }
}
static void count_calls(void)
{
    dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW);
    Class c = NSClassFromString(@"_ANEClient");
    for (NSString *name in @[@"loadModel:options:qos:error:", @"loadRealTimeModel:options:qos:error:", @"compileModel:options:qos:error:"]) {
        const BOOL compile = [name hasPrefix:@"compile"];
        SEL s = NSSelectorFromString(name);
        Method m = class_getInstanceMethod(c, s);
        if (!m) continue;
        BOOL (*was)(id, SEL, id, id, unsigned, NSError **) = (void *)method_getImplementation(m);
        method_setImplementation(m, imp_implementationWithBlock(^BOOL(id me, id model, id opts, unsigned qos, NSError **err) {
            NSError *__autoreleasing local = nil;
            const BOOL ok = was(me, s, model, opts, qos, err ? err : &local);
            note_model(model, ok);
            if (compile) calls.compiles++; else calls.loads++;
            if (!ok) { if (compile) calls.compile_failed++; else calls.load_failed++; note_error(err ? *err : local); }
            return ok;
        }));
    }
    SEL s = NSSelectorFromString(@"evaluateWithModel:options:request:qos:error:");
    Method m = class_getInstanceMethod(c, s);
    if (m) {
        BOOL (*was)(id, SEL, id, id, id, unsigned, NSError **) = (void *)method_getImplementation(m);
        method_setImplementation(m, imp_implementationWithBlock(^BOOL(id me, id model, id opts, id req, unsigned qos, NSError **err) {
            NSError *__autoreleasing local = nil;
            if ([req valueForKey:@"completionHandler"]) calls.no_wait++;
            const BOOL ok = was(me, s, model, opts, req, qos, err ? err : &local);
            calls.evals++;
            if (!ok) { calls.eval_failed++; note_error(err ? *err : local); }
            return ok;
        }));
    }
}
static void put_calls(void)
{
    put("compiles", "%d/%d", calls.compiles - calls.compile_failed, calls.compiles);
    if (asked) put("networks", "%.700s", [asked componentsJoinedByString:@","].UTF8String);
    put("loads", "%d/%d", calls.loads - calls.load_failed, calls.loads);
    put("evals", "%d/%d", calls.evals - calls.eval_failed, calls.evals);
    if (first_error) put("client_error", "%.500s", first_error.UTF8String);
}

// ---- Espresso's C interface (the subset Vision uses) ----
typedef struct { void *plan; int index; } EspNet;
typedef struct { int domain, status; const char *text; } EspError;   // returned by value
typedef struct {
    void *data, *reserved;
    uint64_t dim[4], stride[4];
    uint64_t width, height, channels, batch, sequence;
    uint64_t s_width, s_height, s_channels, s_batch, s_sequence;      // strides in elements
    int storage;
} EspBuffer;
static struct {
    void *(*create_context)(int engine, int device);
    void *(*create_plan)(void *ctx, int priority);
    int (*add_network)(void *plan, const char *path, int storage, EspNet *net);
    int (*select_configuration)(EspNet net, const char *name);
    int (*build)(void *plan);
    int (*execute)(void *plan);
    EspError (*error_info)(void *plan);
    const char *(*input_name)(EspNet net, size_t i);
    const char *(*output_name)(EspNet net, size_t i);
    int (*bind)(EspNet net, const char *name, EspBuffer *b, int in_flags, int out_flags, int storage);
    int (*bind_picture)(EspNet net, const char *name, CVPixelBufferRef picture);          // for the next run only
    int (*plan_destroy)(void *plan);
    int (*context_destroy)(void *ctx);
} esp;
static int esp_open(void)
{
    void *h = dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_NOW);
    if (!h) return -1;
    const struct { void *slot; const char *name; } want[] = {
        {&esp.create_context, "espresso_create_context"}, {&esp.create_plan, "espresso_create_plan"}, {&esp.add_network, "espresso_plan_add_network"},
        {&esp.select_configuration, "espresso_network_select_configuration"}, {&esp.build, "espresso_plan_build"}, {&esp.execute, "espresso_plan_execute_sync"},
        {&esp.error_info, "espresso_plan_get_error_info"}, {&esp.input_name, "espresso_get_input_blob_name"}, {&esp.output_name, "espresso_get_output_blob_name"},
        {&esp.bind, "espresso_network_bind_buffer"}, {&esp.bind_picture, "espresso_network_bind_direct_cvpixelbuffer"}, {&esp.plan_destroy, "espresso_plan_destroy"}, {&esp.context_destroy, "espresso_context_destroy"}};
    for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
        void *f = dlsym(h, want[i].name);
        if (!f) return -1;
        memcpy(want[i].slot, &f, sizeof f);
    }
    return 0;
}

enum { kMaxBlobs = 256 };
enum { kEspCPU = 0, kEspEngine = 0x2717 };                        // +[VNEspressoHelpers espressoEngineForComputeDevice:]
enum { kStorageCPU = 0x10020, kStorageEngine = 0x10010 };          // float32; float16, what Vision passes for the engine
enum { kBindInput = 0x10000, kBindOutput = 0x20000, kBindCaller = 0x10000 };
typedef struct {
    const char *side, *config; void *ctx, *plan; EspNet net; int n_in, n_out, n_pictures;
    EspBuffer in[64], out[kMaxBlobs]; char *in_name[64], *out_name[kMaxBlobs];
    CVPixelBufferRef in_picture[64], out_picture[kMaxBlobs];       // instead of the buffer
} Side;

static uint64_t count_of(const EspBuffer *b)
{
    return b->width * b->height * b->channels * (b->batch ? b->batch : 1) * (b->sequence ? b->sequence : 1);
}
// The place of logical element (s, n, c, y, x), numbered in that order, whatever the strides of this side are.
static uint64_t place(const EspBuffer *b, uint64_t i)
{
    const uint64_t x = i % b->width, y = (i /= b->width) % b->height, c = (i /= b->height) % b->channels, n = b->batch ? (i /= b->channels) % b->batch : 0,
                   s = b->sequence && b->batch ? i / b->batch : 0;
    return s * b->s_sequence + n * b->s_batch + c * b->s_channels + y * b->s_height + x * b->s_width;
}
static int side_fail(Side *s, const char *what, int rc)
{
    char key[40];
    const EspError why = s->plan ? esp.error_info(s->plan) : (EspError){0, 0, ""};
    snprintf(key, sizeof key, "%s_error", s->side);
    put(key, "%s rc=%d status=%d %.600s", what, rc, why.status, why.text ? why.text : "");
    put(s->side, "%s-failed", what);
    return -1;
}
static int side_build(Side *s, const char *side, int engine, int storage, const char *path, const char *config)
{
    s->side = side; s->config = config ? config : "default";
    const double t0 = now_ms();
    s->ctx = esp.create_context(engine, -1);
    if (!s->ctx) return side_fail(s, "context", -1);
    s->plan = esp.create_plan(s->ctx, 0);
    if (!s->plan) return side_fail(s, "plan", -1);
    int rc = esp.add_network(s->plan, path, storage, &s->net);
    if (rc) return side_fail(s, "open", rc);
    if (config && (rc = esp.select_configuration(s->net, config))) return side_fail(s, "configuration", rc);
    if ((rc = esp.build(s->plan))) return side_fail(s, "build", rc);
    char key[40];
    snprintf(key, sizeof key, "build_ms_%s", side);
    put(key, "%.0f", now_ms() - t0);
    put(side, "built");
    return 0;
}
// The picture for a tensor the engine's program takes or gives as one, else NULL.
static CVPixelBufferRef side_picture(Side *s, const char *name)
{
    if (strcmp(s->side, "engine")) return NULL;
    for (NSString *key in pictures) {
        NSArray<NSString *> *part = [key componentsSeparatedByString:@"|"], *procedure = [part[0] componentsSeparatedByString:@"@"];
        if (strcmp(part[1].UTF8String, name) || (procedure.count > 1 && strcmp(procedure.lastObject.UTF8String, s->config))) continue;
        CVPixelBufferRef b = NULL;
        CVPixelBufferCreate(NULL, pictures[key][0].unsignedLongValue, pictures[key][1].unsignedLongValue, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
                            (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &b);
        s->n_pictures += b != NULL;
        return b;
    }
    return NULL;
}
static int side_bind(Side *s, int rebind)
{
    int rc;
    const char *name;
    for (size_t i = 0; !rebind && i < 64 && (name = esp.input_name(s->net, i)); i++) {
        s->in_name[i] = strdup(name); s->n_in = (int)i + 1;
        if ((s->in_picture[i] = side_picture(s, name))) continue;
        if ((rc = esp.bind(s->net, name, &s->in[i], kBindInput, kBindCaller, 0x10000))) return side_fail(s, "bind-input", rc);
    }
    for (size_t i = 0; i < kMaxBlobs && (name = esp.output_name(s->net, i)); i++) {
        if (!rebind) { s->out_name[i] = strdup(name); s->n_out = (int)i + 1; s->out_picture[i] = side_picture(s, name); }
        if (s->out_picture[i]) continue;
        memset(&s->out[i], 0, sizeof s->out[i]);
        if ((rc = esp.bind(s->net, name, &s->out[i], kBindOutput, kBindCaller, 0x10000))) return side_fail(s, "bind-output", rc);
    }
    if (!s->n_in || !s->n_out) return side_fail(s, s->n_in ? "no-output" : "no-input", 0);
    return 0;
}
// Two input patterns, both a function of the input's name and the element's place only. Noise: uniform values in [0, 1).
// Smooth: a few slow waves per channel in [0, 1], nearer to a picture. Noise drives many networks far from what they
// were trained on, where rounding alone separates even Apple's own engine from Apple's CPU runtime; smooth does so less.
enum { kNoise, kSmooth, kPatterns };
static uint64_t mix(uint64_t z)
{
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u; z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
    return z ^ (z >> 31);
}
static float unit(uint64_t z) { return (float)(mix(z) >> 40) / 16777216.f; }
// Pictures. Whole numbers only: the same bytes on every system. The scene has what a photograph has: large soft shapes with
// ever finer and weaker detail, hard edges, a little grain, muted colours, in the video range; the ramp has every byte value
// at every place's neighbour, the noise every value anywhere. A second picture shows the first one moved, as the next frame.
enum { kScene, kRamp, kGrain, kPicturePatterns };
static const char *const kPictureNames[] = {"scene", "ramp", "noise"};
static int soft(uint32_t x, uint32_t y, uint32_t cell, uint32_t seed)          // 0..255, corners of a grid joined smoothly
{
    const uint32_t gx = x / cell, gy = y / cell, fx = x % cell * 256 / cell, fy = y % cell * 256 / cell;
    const uint32_t wx = fx * fx * (768 - 2 * fx) >> 16, wy = fy * fy * (768 - 2 * fy) >> 16;
#define CORNER(dx, dy) ((uint32_t)(mix(((uint64_t)seed << 48) + ((uint64_t)(gy + dy) << 24) + gx + dx + 1) >> 56))
    const uint32_t top = CORNER(0, 0) * (256 - wx) + CORNER(1, 0) * wx, low = CORNER(0, 1) * (256 - wx) + CORNER(1, 1) * wx;
#undef CORNER
    return (int)((top * (256 - wy) + low * wy) >> 16);
}
static int scene(uint32_t x, uint32_t y, uint32_t w, int channel)               // x, y, w in luma pixels
{
    const uint32_t big = w / 3 + 1, seed = 11 + (uint32_t)channel * 97;
    if (channel) return 128 + (soft(x, y, big, seed) - 128) * 45 / 128 + (soft(x, y, big / 5 + 1, seed + 1) - 128) * 14 / 128;
    int v = 126 + (soft(x, y, big, seed) - 128) * 70 / 128 + (soft(x, y, big / 4 + 1, seed + 1) - 128) * 30 / 128 + (soft(x, y, big / 16 + 1, seed + 2) - 128) * 16 / 128 +
            (soft(x, y, 5, seed + 3) - 128) * 8 / 128 + (int)(mix(((uint64_t)y << 32) + x + 5) >> 62) - 1;
    if (soft(x, y, big / 2 + 1, seed + 4) > 150) v += 28;                       // objects with hard edges
    if ((x + 3 * y) % (big / 3 + 7) < 3) v -= 40;                               // thin lines
    return v < 16 ? 16 : v > 235 ? 235 : v;
}
static void fill_picture(CVPixelBufferRef b, int pattern, uint32_t frame)
{
    const uint32_t w = (uint32_t)CVPixelBufferGetWidth(b), h = (uint32_t)CVPixelBufferGetHeight(b), dx = frame * (w / 40 + 1), dy = frame * (h / 60 + 1);
    CVPixelBufferLockBaseAddress(b, 0);
    for (size_t p = 0; p < 2; p++) {
        uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(b, p);
        const size_t row = CVPixelBufferGetBytesPerRowOfPlane(b, p), step = p ? 2 : 1;
        for (uint32_t y = 0; y < h / step; y++) for (uint32_t x = 0; x < w; x++) {
            const uint32_t px = (uint32_t)(x / step), c = p ? x % 2 : 0;
            base[y * row + x] = (uint8_t)(pattern == kScene ? scene(px * (uint32_t)step + dx, y * (uint32_t)step + dy, w, p ? 1 + (int)c : 0)
                                          : pattern == kRamp ? px + dx + (y + dy) * 3 + c * 85 : (uint32_t)(mix(((uint64_t)(frame * 4 + p * 2 + c + 1) << 48) + ((uint64_t)y << 24) + px) >> 56));
        }
    }
    CVPixelBufferUnlockBaseAddress(b, 0);
}
// The bytes of a picture's planes without the padding of their rows.
static NSData *plane_bytes(CVPixelBufferRef b, size_t p)
{
    const size_t w = CVPixelBufferGetWidthOfPlane(b, p) * (p ? 2 : 1), h = CVPixelBufferGetHeightOfPlane(b, p);
    NSMutableData *d = [NSMutableData dataWithLength:w * h];
    CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    const uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(b, p);
    const size_t row = CVPixelBufferGetBytesPerRowOfPlane(b, p);
    for (size_t y = 0; y < h; y++) memcpy((uint8_t *)d.mutableBytes + y * w, base + y * row, w);
    CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    return d;
}
static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
// Before every run: a picture is bound for one run only. Outputs start with bytes a run has to replace.
static int side_pictures(Side *s, int pattern)
{
    char *order[64];
    int n = 0, rc;
    for (int k = 0; k < s->n_in; k++) if (s->in_picture[k]) order[n++] = s->in_name[k];
    qsort(order, (size_t)n, sizeof *order, by_name);                             // x0 before x1: the frames' order in time
    for (int k = 0; k < s->n_in; k++) if (s->in_picture[k]) {
        int frame = 0;
        while (order[frame] != s->in_name[k]) frame++;
        fill_picture(s->in_picture[k], pattern, (uint32_t)frame);
        if ((rc = esp.bind_picture(s->net, s->in_name[k], s->in_picture[k]))) return side_fail(s, "bind-input", rc);
    }
    for (int k = 0; k < s->n_out; k++) if (s->out_picture[k]) {
        CVPixelBufferLockBaseAddress(s->out_picture[k], 0);
        for (size_t p = 0; p < 2; p++) memset(CVPixelBufferGetBaseAddressOfPlane(s->out_picture[k], p), 0xa5, CVPixelBufferGetBytesPerRowOfPlane(s->out_picture[k], p) * CVPixelBufferGetHeightOfPlane(s->out_picture[k], p));
        CVPixelBufferUnlockBaseAddress(s->out_picture[k], 0);
        if ((rc = esp.bind_picture(s->net, s->out_name[k], s->out_picture[k]))) return side_fail(s, "bind-output", rc);
    }
    return 0;
}
static int side_fill(Side *s, int pattern)
{
    for (int k = 0; k < s->n_in; k++) {
        if (s->in_picture[k]) continue;
        EspBuffer *b = &s->in[k];
        if (!b->data || b->storage != 0x10020) return side_fail(s, "input-storage", b->storage);
        uint64_t seed = 0xcbf29ce484222325u;
        for (const char *p = s->in_name[k]; *p; p++) seed = (seed ^ (uint8_t)*p) * 0x100000001b3u;
        const uint64_t n = count_of(b), plane = b->width * b->height;
        float *d = b->data, wave[3][4] = {{0}};
        for (uint64_t i = 0; i < n; i++) {
            float v = unit(seed + (i + 1) * 0x9e3779b97f4a7c15u);
            if (pattern == kSmooth) {
                const uint64_t channel = i / plane, x = i % plane % b->width, y = i % plane / b->width;
                if (i % plane == 0) for (int w = 0; w < 3; w++) for (int c = 0; c < 4; c++) wave[w][c] = unit(seed + channel * 64 + (uint64_t)(w * 4 + c) + 1);
                v = 0.5f;
                for (int w = 0; w < 3; w++) v += (0.05f + 0.1f * wave[w][0]) * sinf(6.2831853f * (wave[w][1] + (0.5f + 2.5f * wave[w][2]) * (float)x / (float)b->width + (0.5f + 2.5f * wave[w][3]) * (float)y / (float)b->height));
            }
            d[place(b, i)] = v;
        }
    }
    return 0;
}
static int side_run(Side *s, int pattern, double *best_ms)
{
    if (side_fill(s, pattern) || side_pictures(s, pattern)) return -1;          // before every run: a plan may reuse the memory of its inputs
    const double t0 = now_ms();
    const int rc = esp.execute(s->plan);
    const double ms = now_ms() - t0;
    if (rc) return side_fail(s, "run", rc);
    if (!*best_ms || ms < *best_ms) *best_ms = ms;
    char key[40];
    snprintf(key, sizeof key, "ms_%s", s->side);
    put(key, "%.2f", *best_ms);
    put(s->side, "ok");
    return side_bind(s, 1);                       // outputs whose shape is known only after the run
}

typedef struct { double cosine, max_diff, rel_diff; uint64_t not_finite; int flat, compared; const char *worst; int apart; char problem[300]; } Match;
static Match match_outputs(const Side *cpu, const Side *engine)
{
    Match m = {.cosine = 1, .worst = "-"};
    for (int k = 0; k < cpu->n_out; k++) {
        const EspBuffer *r = &cpu->out[k], *e = NULL;
        for (int j = 0; j < engine->n_out; j++) if (!strcmp(engine->out_name[j], cpu->out_name[k])) e = &engine->out[j];
        const uint64_t n = count_of(r);
        if (!n) continue;
        if (!e || count_of(e) != n) { snprintf(m.problem, sizeof m.problem, "shape of %s: %llu against %llu", cpu->out_name[k], e ? count_of(e) : 0, n); return m; }
        if (!r->data || !e->data || r->storage != 0x10020 || e->storage != 0x10020) { snprintf(m.problem, sizeof m.problem, "storage of %s: 0x%x 0x%x", cpu->out_name[k], e->storage, r->storage); return m; }
        const float *re = r->data, *ee = e->data;
        double ab = 0, aa = 0, bb = 0, max_d = 0, max_r = 0, lo = INFINITY, hi = -INFINITY;
        for (uint64_t i = 0; i < n; i++) {
            const double a = re[place(r, i)], b = ee[place(e, i)];
            if (!isfinite(a) || !isfinite(b)) { m.not_finite += !(isnan(a) && isnan(b)) && a != b; continue; }
            ab += a * b; aa += a * a; bb += b * b;
            max_d = fmax(max_d, fabs(a - b)); max_r = fmax(max_r, fabs(a));
            lo = fmin(lo, a); hi = fmax(hi, a);
        }
        const double cosine = aa == 0 && bb == 0 ? 1 : aa == 0 || bb == 0 ? 0 : ab / sqrt(aa * bb);
        if (!(hi > lo) && n > 1) m.flat++;          // one value everywhere: agreement says little
        // An output that is practically zero on both sides has no direction to compare: it agrees within Float16 rounding of values near 1.
        // Few numbers point the same way whatever they are (one number always does): those are compared by value.
        if ((!(cosine >= 0.995) && max_d > 1e-3) || (n <= 8 && max_d > 0.01 + 0.02 * max_r)) m.apart++;
        if (!m.compared++ || cosine < m.cosine) { m.cosine = cosine; m.worst = cpu->out_name[k]; }
        m.max_diff = fmax(m.max_diff, max_d);
        m.rel_diff = fmax(m.rel_diff, max_r > 0 ? max_d / max_r : max_d > 0 ? INFINITY : 0);
    }
    if (!m.compared) snprintf(m.problem, sizeof m.problem, "no output with data");
    return m;
}

// What one run gave where there is no CPU result: a digest of every input picture and of every output, and with a folder the
// outputs themselves, one file each: PATTERN.TENSOR.PLANE.WIDTHxHEIGHT.u8, or PATTERN.TENSOR.WxHxCxN.f32.
static NSMutableArray<NSString *> *went_in, *came_out;
static void add_digest(NSMutableArray *to, const char *pattern, CC_SHA256_CTX *c)
{
    unsigned char d[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(d, c);
    [to addObject:[NSString stringWithFormat:@"%s:%02x%02x%02x%02x%02x%02x%02x%02x", pattern, d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]]];
}
static void keep(NSString *folder, NSString *name, NSData *d, CC_SHA256_CTX *c)
{
    CC_SHA256_Update(c, name.UTF8String, (CC_LONG)strlen(name.UTF8String) + 1);
    CC_SHA256_Update(c, d.bytes, (CC_LONG)d.length);
    if (folder && ![d writeToFile:[folder stringByAppendingPathComponent:[name stringByReplacingOccurrencesOfString:@"/" withString:@"_"]] atomically:NO]) put("planes", "not-written");
}
static void side_keep(const Side *s, const char *pattern, NSString *folder)
{
    CC_SHA256_CTX in, out;
    CC_SHA256_Init(&in); CC_SHA256_Init(&out);
    if (!went_in) { went_in = [NSMutableArray array]; came_out = [NSMutableArray array]; }
    char *order[kMaxBlobs];
    for (int k = 0; k < s->n_in; k++) order[k] = s->in_name[k];
    qsort(order, (size_t)s->n_in, sizeof *order, by_name);
    for (int i = 0; i < s->n_in; i++) for (int k = 0; k < s->n_in; k++) if (order[i] == s->in_name[k]) for (size_t p = 0; s->in_picture[k] && p < 2; p++)
        keep(nil, [NSString stringWithFormat:@"%s.%zu", s->in_name[k], p], plane_bytes(s->in_picture[k], p), &in);
    for (int k = 0; k < s->n_out; k++) order[k] = s->out_name[k];
    qsort(order, (size_t)s->n_out, sizeof *order, by_name);
    for (int i = 0; i < s->n_out; i++) for (int k = 0; k < s->n_out; k++) if (order[i] == s->out_name[k]) {
        const EspBuffer *b = &s->out[k];
        CVPixelBufferRef picture = s->out_picture[k];
        for (size_t p = 0; picture && p < 2; p++)
            keep(folder, [NSString stringWithFormat:@"%s.%s.%s.%zux%zu.u8", pattern, s->out_name[k], p ? "uv" : "y", CVPixelBufferGetWidthOfPlane(picture, p) * (p ? 2 : 1), CVPixelBufferGetHeightOfPlane(picture, p)], plane_bytes(picture, p), &out);
        if (picture || !b->data || b->storage != 0x10020) continue;
        const uint64_t n = count_of(b);
        NSMutableData *d = [NSMutableData dataWithLength:n * sizeof(float)];
        for (uint64_t j = 0; j < n; j++) ((float *)d.mutableBytes)[j] = ((const float *)b->data)[place(b, j)];
        keep(folder, [NSString stringWithFormat:@"%s.%s.%llux%llux%llux%llu.f32", pattern, s->out_name[k], b->width, b->height, b->channels, n / (b->width * b->height * b->channels)], d, &out);
    }
    add_digest(went_in, pattern, &in); add_digest(came_out, pattern, &out);
    put("planes_in", "%s", [went_in componentsJoinedByString:@","].UTF8String); put("planes_out", "%s", [came_out componentsJoinedByString:@","].UTF8String);
}
// "VideoProcessing.framework/x.espresso.net" as one folder's name, the configuration behind an "@".
static NSString *folder_of(NSString *root, const char *path, const char *config)
{
    NSString *p = [@(path) stringByReplacingOccurrencesOfString:@"/Versions/A/" withString:@"/"];
    NSRange at = [p rangeOfString:@"System/Library/"];
    if (at.length) p = [p substringFromIndex:NSMaxRange(at)];
    p = [[p stringByReplacingOccurrencesOfString:@"/" withString:@"_"] stringByAppendingFormat:@"@%s", config ? config : "default"];
    p = [root stringByAppendingPathComponent:p];
    return [NSFileManager.defaultManager createDirectoryAtPath:p withIntermediateDirectories:YES attributes:nil error:NULL] ? p : nil;
}

static int child_net(const char *spec, const char *planes)
{
    char *path = strdup(spec), *config = strchr(path, '|');
    static Side engine, cpu;
    double engine_ms = 0, cpu_ms = 0;
    if (config) *config++ = 0;
    put("stage", "open");
    count_calls();
    if (esp_open()) { put("engine", "no-runtime"); return 1; }
    put("stage", "engine-build");
    const int engine_ok = !side_build(&engine, "engine", kEspEngine, kStorageEngine, path, config) && !side_bind(&engine, 0);
    put_calls();
    put("stage", "cpu-build");
    const int cpu_ok = !side_build(&cpu, "cpu", kEspCPU, kStorageCPU, path, config) && !side_bind(&cpu, 0);
    if (engine_ok && (engine.n_pictures || !cpu_ok)) {
        // Nothing to compare with here: its outputs are digested, and kept with --planes.
        NSString *folder = planes[0] ? folder_of(@(planes), path, config) : nil;
        if (planes[0] && !folder) put("planes", "not-written");
        put("pictures", "%d", engine.n_pictures);
        enum { kRuns = 3 };
        for (int p = 0; p < (engine.n_pictures ? kPicturePatterns : kPatterns); p++) {
            put("stage", "engine-run");
            for (int k = 0; k < (p ? 1 : kRuns); k++) if (side_run(&engine, p, &engine_ms)) { put_calls(); put("stage", "done"); return 0; }
            side_keep(&engine, engine.n_pictures ? kPictureNames[p] : p == kNoise ? "noise" : "smooth", folder);
        }
        put_calls();
        put("stage", "done");
        return 0;
    }
    Match m[kPatterns] = {{0}};
    int both = 0;
    for (int p = 0; p < kPatterns; p++) {
        put("stage", "cpu-run");
        const int cpu_ran = cpu_ok && !side_run(&cpu, p, &cpu_ms);
        put("stage", "engine-run");
        const int engine_ran = engine_ok && !side_run(&engine, p, &engine_ms);
        put_calls();
        if (!cpu_ran || !engine_ran) break;
        put("stage", "compare");
        m[p] = match_outputs(&cpu, &engine);
        if (m[p].problem[0]) { put("compare", "%s", m[p].problem); break; }
        both++;
    }
    if (both == kPatterns) {
        const Match *n = &m[kNoise], *s = &m[kSmooth];
        put("outputs", "%d", n->compared);
        put("cos", "%.6f/%.6f", n->cosine, s->cosine);
        put("max_diff", "%.3g/%.3g", n->max_diff, s->max_diff);
        put("rel_diff", "%.3g/%.3g", n->rel_diff, s->rel_diff);
        put("worst", "%s", s->cosine < n->cosine ? s->worst : n->worst);
        put("not_finite", "%llu/%llu", n->not_finite, s->not_finite);
        put("flat", "%d/%d", n->flat, s->flat);
        put("agree", "%d", !n->apart && !s->apart && !n->not_finite && !s->not_finite);
        put("compare", "done");
    }
    put("stage", "done");
    return 0;
}

// ---- Vision ----
typedef struct { const char *cls; unsigned long revision; int gated; } VisionCase;
static const VisionCase kVision[] = {
    {"VNRecognizeTextRequest", 0, 0}, {"VNDetectFaceRectanglesRequest", 0, 0}, {"VNDetectFaceLandmarksRequest", 0, 0}, {"VNGeneratePersonSegmentationRequest", 0, 0},
    {"VNGeneratePersonInstanceMaskRequest", 0, 0}, {"VNGenerateAttentionBasedSaliencyImageRequest", 0, 0}, {"VNGenerateObjectnessBasedSaliencyImageRequest", 0, 0},
    {"VNDetectHumanBodyPoseRequest", 0, 0}, {"VNDetectHumanHandPoseRequest", 0, 0}, {"VNDetectAnimalBodyPoseRequest", 0, 0}, {"VNRecognizeAnimalsRequest", 0, 0},
    {"VNDetectHumanRectanglesRequest", 0, 0}, {"VNGenerateForegroundInstanceMaskRequest", 0, 0}, {"VNClassifyImageRequest", 0, 0}, {"VNGenerateImageFeaturePrintRequest", 0, 0},
    {"VNCalculateImageAestheticsScoresRequest", 0, 0},
    // Offered only while an engine of generation 13 or later is advertised (27.3: the callers of +supportsExecution).
    {"VNDetectScreenGazeRequest", 2, 1}, {"VNGenerateImageSegmentationRequest", 1, 1}, {"VNDetectLensSmudgeRequest", 1, 1},
    {"VNRecognizeFoodAndDrinkRequest", 0xdecaf001, 1}, {"VNRecognizeFoodAndDrinkRequest", 0xdecaf002, 1}, {"VNRecognizeAnimalsRequest", 0xdecaf001, 1},
    {"VNRecognizeAnimalsRequest", 0xdecaf002, 1}, {"VNRecognizeAnimalHeadsRequest", 0xdecaf000, 1}, {"VNRecognizeAnimalHeadsRequest", 0xdecaf001, 1},
    {"VNDetectHumanHeadRectanglesRequest", 0xdecaf002, 1}, {"VNDetectHumanHeadRectanglesRequest", 0xdecaf003, 1}, {"VNDetectHumanRectanglesRequest", 0xdecaf001, 1},
    {"VNDetectHumanRectanglesRequest", 0xdecaf002, 1}, {"VNDetectFaceRectanglesRequest", 0xdecaf003, 1}, {"VNDetectFaceRectanglesRequest", 0xdecaf006, 1},
    {"VNRecognizeSportBallsRequest", 0xdecaf000, 1}, {"VNRecognizeSportBallsRequest", 0xdecaf001, 1},
    // The callers of three networks with a form of their own: whole-number outputs (shotflow 46860), a chain of two
    // operations (detector_print_mixed26), 8-bit pixels both ways (cnn_emoji_mlscaler; MediaAnalysis's request, not Vision's).
    {"VNDetectFaceRectanglesRequest", 0xdecaf000, 1},
    {"VNCreateDetectionprintRequest", 1, 1},
    {"MADMLScalingRequest", 0, 1}};
enum { kVisionCases = sizeof kVision / sizeof *kVision };
// What the caller of one of those three gets when its network is refused (seen with a helper that refuses them).
static const char *on_refusal(const VisionCase *v)
{
    if (!strcmp(v->cls, "MADMLScalingRequest")) return "an NSError, 'Failed to initialize model', and no picture";
    return (v->revision == 0xdecaf000 && !strcmp(v->cls, "VNDetectFaceRectanglesRequest")) || !strcmp(v->cls, "VNCreateDetectionprintRequest") ? "an NSError of performRequests:, no other way is tried" : NULL;
}

static void draw_text(CGContextRef c, NSString *s, CGFloat size, CGFloat x, CGFloat y, const char *font)
{
    CTFontRef f = CTFontCreateWithName((__bridge CFStringRef)@(font), size, NULL);
    NSAttributedString *a = [[NSAttributedString alloc] initWithString:s attributes:@{(id)kCTFontAttributeName: (__bridge id)f}];
    CTLineRef line = CTLineCreateWithAttributedString((__bridge CFAttributedStringRef)a);
    CGContextSetTextPosition(c, x, y);
    CTLineDraw(line, c);
    CFRelease(line); CFRelease(f);
}
// People, animals, food, a ball and text, drawn with the system's own fonts on a plain background.
static CGImageRef draw_picture(void)
{
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, 1280, 960, 8, 0, space, (uint32_t)kCGImageAlphaPremultipliedLast);
    const CGFloat ramp[] = {0.72, 0.83, 0.95, 1, 0.93, 0.95, 0.90, 1};
    CGGradientRef g = CGGradientCreateWithColorComponents(space, ramp, NULL, 2);
    CGContextDrawLinearGradient(c, g, CGPointMake(0, 960), CGPointMake(0, 0), 0);
    // Chosen by what Vision finds in each on its own: a face; a person with face, body and hands; a dog's body; a cat.
    draw_text(c, @"\U0001F935\U0001F3FB\u200D\u2642\uFE0F", 330, 20, 480, "AppleColorEmoji");
    draw_text(c, @"\U0001F9CD\U0001F3FC\u200D\u2642\uFE0F", 420, 400, 440, "AppleColorEmoji");
    draw_text(c, @"\U0001F415", 330, 860, 470, "AppleColorEmoji");
    draw_text(c, @"\U0001F355", 200, 40, 190, "AppleColorEmoji");
    draw_text(c, @"\u26BD\uFE0F", 200, 330, 190, "AppleColorEmoji");
    draw_text(c, @"\U0001F408", 330, 700, 130, "AppleColorEmoji");
    draw_text(c, @"\U0001F590\U0001F3FD", 210, 1050, 50, "AppleColorEmoji");
    draw_text(c, @"Neural sweep 2026", 64, 60, 90, "Helvetica-Bold");
    draw_text(c, @"quick brown fox 0123456789", 44, 60, 30, "Helvetica");
    CGImageRef image = CGBitmapContextCreateImage(c);
    CGGradientRelease(g); CGContextRelease(c); CGColorSpaceRelease(space);
    return image;
}

static NSString *buffer_digest(CVPixelBufferRef b)
{
    CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    const size_t w = CVPixelBufferGetWidth(b), h = CVPixelBufferGetHeight(b), row = CVPixelBufferGetBytesPerRow(b);
    const OSType t = CVPixelBufferGetPixelFormatType(b);
    const uint8_t *p = CVPixelBufferGetBaseAddress(b);
    double cell[4] = {0};
    for (size_t y = 0; y < h; y++) for (size_t x = 0; x < w; x++) {
        double v = 0;
        if (t == kCVPixelFormatType_OneComponent8) v = p[y * row + x];
        else if (t == kCVPixelFormatType_OneComponent32Float) { float f; memcpy(&f, p + y * row + 4 * x, 4); v = f; }
        else if (t == kCVPixelFormatType_32BGRA) v = (p[y * row + 4 * x] + p[y * row + 4 * x + 1] + p[y * row + 4 * x + 2] + p[y * row + 4 * x + 3]) / 4.;
        else if (t == kCVPixelFormatType_OneComponent16Half) { _Float16 f; memcpy(&f, p + y * row + 2 * x, 2); v = (double)f; }
        cell[(y * 2 / h) * 2 + x * 2 / w] += v;
    }
    CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    const double q = (double)w * (double)h / 4;
    return [NSString stringWithFormat:@"%zux%zu/%c%c%c%c mean[%.2f %.2f %.2f %.2f]", w, h, (char)(t >> 24) ?: ' ', (char)(t >> 16) ?: ' ', (char)(t >> 8) ?: ' ',
            (char)t ?: ' ', cell[0] / q, cell[1] / q, cell[2] / q, cell[3] / q];
}
static NSString *result_digest(NSArray *results)
{
    NSMutableArray<NSString *> *d = [NSMutableArray array];
    for (id r in results) {
        if (d.count == 4) break;
        NSString *one = NSStringFromClass([r class]);
        if ([r isKindOfClass:VNRecognizedTextObservation.class]) one = [NSString stringWithFormat:@"'%@'", [[r topCandidates:1].firstObject string]];
        else if ([r isKindOfClass:VNClassificationObservation.class]) one = [NSString stringWithFormat:@"%@:%.2f", [r identifier], [r confidence]];
        else if ([r isKindOfClass:VNPixelBufferObservation.class]) one = buffer_digest([(VNPixelBufferObservation *)r pixelBuffer]);
        else if ([r isKindOfClass:VNInstanceMaskObservation.class]) one = [NSString stringWithFormat:@"instances %lu %@", [r allInstances].count, buffer_digest([(VNInstanceMaskObservation *)r instanceMask])];
        else if ([r isKindOfClass:VNFeaturePrintObservation.class]) {
            const VNFeaturePrintObservation *f = r;
            double sum = 0, sq = 0;
            for (NSUInteger i = 0; f.elementType == VNElementTypeFloat && i < f.elementCount; i++) { float v; memcpy(&v, (const char *)f.data.bytes + 4 * i, 4); sum += (double)v; sq += (double)v * (double)v; }
            one = [NSString stringWithFormat:@"print %lu sum %.1f norm %.2f", f.elementCount, sum, sqrt(sq)];
        } else if ([r respondsToSelector:NSSelectorFromString(@"detectionprint")]) {
            id print = [r valueForKey:@"detectionprint"];
            one = @"tensors";
            for (NSString *key in [[print valueForKey:@"tensorKeys"] sortedArrayUsingSelector:@selector(compare:)]) {
                id t = ((id (*)(id, SEL, id, NSError **))objc_msgSend)(print, NSSelectorFromString(@"tensorForKey:error:"), key, NULL);
                NSData *data = [t valueForKey:@"descriptorData"];
                double sum = 0, sq = 0;
                for (NSUInteger i = 0; i < data.length / 4; i++) { float v; memcpy(&v, (const char *)data.bytes + 4 * i, 4); sum += (double)v; sq += (double)v * (double)v; }
                one = [one stringByAppendingFormat:@" %@ %lu sum %.1f norm %.2f", key, data.length / 4, sum, sqrt(sq)];
            }
        } else if ([r isKindOfClass:VNRecognizedPointsObservation.class]) {
            NSDictionary<id, VNRecognizedPoint *> *pts = [r recognizedPointsForGroupKey:VNRecognizedPointGroupKeyAll error:NULL];
            double x = 0, y = 0; int n = 0;
            for (VNRecognizedPoint *p in pts.allValues) if (p.confidence > 0.2f) { x += p.x; y += p.y; n++; }
            one = [NSString stringWithFormat:@"points %d centre %.2f,%.2f", n, n ? x / n : 0, n ? y / n : 0];
        } else if ([r isKindOfClass:VNDetectedObjectObservation.class]) {
            const CGRect b = [r boundingBox];
            NSString *label = [r isKindOfClass:VNRecognizedObjectObservation.class] ? [[(VNRecognizedObjectObservation *)r labels].firstObject identifier] : @"";
            const NSUInteger marks = [r isKindOfClass:VNFaceObservation.class] ? [(VNFaceObservation *)r landmarks].allPoints.pointCount : 0;
            one = [NSString stringWithFormat:@"%@%@box %.2f,%.2f %.2fx%.2f", label ?: @"", marks ? [NSString stringWithFormat:@"landmarks %lu ", marks] : (label.length ? @" " : @""),
                   b.origin.x, b.origin.y, b.size.width, b.size.height];
        } else if ([r respondsToSelector:NSSelectorFromString(@"overallScore")]) one = [NSString stringWithFormat:@"score %.2f", [[r valueForKey:@"overallScore"] doubleValue]];
        else if ([r respondsToSelector:@selector(confidence)]) one = [NSString stringWithFormat:@"%@ %.2f", one, (double)[(VNObservation *)r confidence]];
        [d addObject:one];
    }
    return [NSString stringWithFormat:@"%lu [%@]", results.count, [d componentsJoinedByString:@"; "]];
}
static NSString *index_list(NSIndexSet *s)
{
    NSMutableArray *a = [NSMutableArray array];
    [s enumerateIndexesUsingBlock:^(NSUInteger i, BOOL *stop) { (void)stop; [a addObject:i > 0xffff ? [NSString stringWithFormat:@"0x%lx", i] : @(i).stringValue]; }];
    return [a componentsJoinedByString:@","];
}

// MediaAnalysis's scaler, run in this process by the task its service makes of a request: the drawn face, 160 x 160 to 320 x 320.
static int child_scaling(void)
{
    dlopen("/System/Library/PrivateFrameworks/MediaAnalysis.framework/MediaAnalysis", RTLD_NOW);
    Class request = NSClassFromString(@"MADMLScalingRequest"), asset = NSClassFromString(@"VCPMADServiceImageAsset"), task = NSClassFromString(@"VCPMADMLScalingTask");
    SEL make = NSSelectorFromString(@"initWithScaledImageWidth:scaledImageHeight:"), wrap = NSSelectorFromString(@"assetWithPixelBuffer:orientation:identifier:clientBundleID:clientTeamID:"),
        prepare = NSSelectorFromString(@"taskWithRequest:imageAsset:andSignpostPayload:"), run_it = NSSelectorFromString(@"run");
    if (![request instancesRespondToSelector:make] || ![asset respondsToSelector:wrap] || ![task respondsToSelector:prepare] || ![task instancesRespondToSelector:run_it]) { put("rc", "absent"); put("stage", "done"); return 0; }
    CVPixelBufferRef b = NULL;
    CVPixelBufferCreate(NULL, 160, 160, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)@{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &b);
    CVPixelBufferLockBaseAddress(b, 0);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef c = CGBitmapContextCreate(CVPixelBufferGetBaseAddress(b), 160, 160, 8, CVPixelBufferGetBytesPerRow(b), space, (uint32_t)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGContextDrawImage(c, CGRectMake(-10, -190, 512, 384), draw_picture());
    CGContextRelease(c); CGColorSpaceRelease(space);
    CVPixelBufferUnlockBaseAddress(b, 0);
    double ms[2] = {0};
    id result = nil;
    for (int run = 0; run < 2; run++) {
        put("stage", run ? "perform-warm" : "perform-first");
        id of = ((id (*)(id, SEL, CVPixelBufferRef, uint32_t, id, id, id))objc_msgSend)(asset, wrap, b, 1, @"sweep", @"sweep", @"sweep");
        id r = ((id (*)(id, SEL, NSUInteger, NSUInteger))objc_msgSend)([request alloc], make, 320, 320), t = ((id (*)(id, SEL, id, id, id))objc_msgSend)(task, prepare, r, of, @"");
        const double t0 = now_ms();
        const int rc = ((int (*)(id, SEL))objc_msgSend)(t, run_it);
        ms[run] = now_ms() - t0;
        put_calls();
        NSError *e = [r valueForKey:@"error"];
        result = [[r valueForKey:@"results"] firstObject];
        if (rc || e || !result) { put("rc", "error"); put("error", "%ld %.700s", (long)e.code, e ? e.description.UTF8String : "no result"); put("ms", "%.0f", ms[run]); put("stage", "done"); return 0; }
    }
    CVPixelBufferRef out = ((CVPixelBufferRef (*)(id, SEL))objc_msgSend)(result, NSSelectorFromString(@"pixelBuffer"));
    put("rc", "ok");
    put("result", "1 [%s]", out ? buffer_digest(out).UTF8String : "no picture");
    put("ms", "%.0f/%.0f", ms[0], ms[1]);
    put("stage", "done");
    return 0;
}
static int child_vision(int index)
{
    if (index < 0 || index >= kVisionCases) return 2;
    const VisionCase *v = &kVision[index];
    put("stage", "create");
    count_calls();
    if (!strcmp(v->cls, "MADMLScalingRequest")) return child_scaling();
    Class cls = NSClassFromString(@(v->cls));
    if (!cls) { put("rc", "absent"); put("stage", "done"); return 0; }
    VNRequest *req = [[cls alloc] init];
    if (v->revision) {
        // -setRevision: raises for a revision that is not offered here; -setRevision:error: says so instead.
        SEL s = NSSelectorFromString(@"setRevision:error:");
        NSError *e = nil;
        BOOL ok;
        if ([req respondsToSelector:s]) ok = ((BOOL (*)(id, SEL, NSUInteger, NSError **))objc_msgSend)(req, s, v->revision, &e);
        else @try { req.revision = v->revision; ok = YES; } @catch (NSException *x) { ok = NO; }
        if (!ok) {
            NSMutableIndexSet *have = [[cls supportedRevisions] mutableCopy];
            if ([cls respondsToSelector:NSSelectorFromString(@"privateRevisionsSet")]) [have addIndexes:[cls valueForKey:@"privateRevisionsSet"] ?: [NSIndexSet indexSet]];
            put("rc", "revision-not-offered"); put("result", "offered %s", index_list(have).UTF8String); put("stage", "done");
            return 0;
        }
    }
    put("revision", req.revision > 0xffff ? "0x%lx" : "%lu", (unsigned long)req.revision);
    if ([req isKindOfClass:VNRecognizeTextRequest.class]) [(VNRecognizeTextRequest *)req setRecognitionLanguages:@[@"en-US"]];
    if ([req respondsToSelector:NSSelectorFromString(@"setTargetPoints:")]) [req setValue:@[[[VNPoint alloc] initWithX:0.8 y:0.65]] forKey:@"targetPoints"];
    if ([req respondsToSelector:NSSelectorFromString(@"setScreenSize:")]) ((void (*)(id, SEL, CGSize))objc_msgSend)(req, NSSelectorFromString(@"setScreenSize:"), CGSizeMake(0.24, 0.16));
    // The drawn face is too plain for the request's own older face finder: name the place (the finder's network is in the network list).
    if ([req isKindOfClass:VNDetectFaceLandmarksRequest.class]) [(VNDetectFaceLandmarksRequest *)req setInputFaceObservations:@[[VNFaceObservation observationWithBoundingBox:CGRectMake(0.09, 0.55, 0.11, 0.15)]]];
    CGImageRef image = draw_picture();
    double ms[2] = {0};
    for (int run = 0; run < 2; run++) {
        put("stage", run ? "perform-warm" : "perform-first");
        VNImageRequestHandler *h = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
        NSError *e = nil;
        const double t0 = now_ms();
        const BOOL ok = [h performRequests:@[req] error:&e];
        ms[run] = now_ms() - t0;
        put_calls();
        if (!ok) { put("rc", "error"); put("error", "%ld %.700s", (long)e.code, e.description.UTF8String); put("ms", "%.0f", ms[run]); put("stage", "done"); return 0; }
    }
    put("rc", "ok");
    put("result", "%s", result_digest(req.results).UTF8String);
    put("ms", "%.0f/%.0f", ms[0], ms[1]);
    put("stage", "done");
    return 0;
}

// ---- Core ML: the request path without wait ----
static NSArray<NSNumber *> *numbers(id<MLFeatureProvider> f)
{
    NSMutableArray *a = [NSMutableArray array];
    for (NSString *name in [f.featureNames.allObjects sortedArrayUsingSelector:@selector(compare:)]) {
        MLMultiArray *m = [f featureValueForName:name].multiArrayValue;
        for (NSInteger i = 0; i < m.count; i++) [a addObject:m[i]];
    }
    return a;
}
static double largest_difference(NSArray<NSNumber *> *a, NSArray<NSNumber *> *b)
{
    double d = a.count && a.count == b.count ? 0 : INFINITY;
    for (NSUInteger i = 0; d < INFINITY && i < a.count; i++) d = fmax(d, fabs(a[i].doubleValue - b[i].doubleValue));
    return d;
}
static MLDictionaryFeatureProvider *model_input(MLModelDescription *d, int seed)
{
    NSMutableDictionary *in = [NSMutableDictionary dictionary];
    for (NSString *name in d.inputDescriptionsByName) {
        MLMultiArrayConstraint *c = d.inputDescriptionsByName[name].multiArrayConstraint;
        if (!c) return nil;
        MLMultiArray *a = [[MLMultiArray alloc] initWithShape:c.shape dataType:c.dataType error:NULL];
        for (NSInteger i = 0; i < a.count; i++) a[i] = @((double)((i * 7919) % 1009) / 1009 * (seed + 1) / 4);      // not a permutation: a model may only add up
        in[name] = a;
    }
    return [[MLDictionaryFeatureProvider alloc] initWithDictionary:in error:NULL];
}
static int child_async(const char *path, int limit)
{
    count_calls();
    put("stage", "load");
    const BOOL older = [NSFileManager.defaultManager fileExistsAtPath:[@(path) stringByAppendingPathComponent:@"model.espresso.net"]];
    put("format", older ? "neural-network" : "not-the-older-format");
    MLModelConfiguration *config = [MLModelConfiguration new];
    config.computeUnits = MLComputeUnitsCPUAndNeuralEngine;
    NSError *e = nil;
    MLModel *m = [MLModel modelWithContentsOfURL:[NSURL fileURLWithPath:@(path)] configuration:config error:&e];
    if (!m) { put("load", "failed"); put("error", "%.700s", e.description.UTF8String); put("stage", "done"); return 0; }
    put("load", "ok");
    enum { kBatch = 4 };
    NSMutableArray *inputs = [NSMutableArray array], *want = [NSMutableArray array];
    for (int i = 0; i < kBatch; i++) { id x = model_input(m.modelDescription, i); if (!x) { put("load", "input is not an array"); put("stage", "done"); return 0; } [inputs addObject:x]; }
    // 1. waited, once per input: the values the other two paths must reproduce
    put("stage", "waited");
    double t0 = now_ms();
    for (id x in inputs) {
        id<MLFeatureProvider> y = [m predictionFromFeatures:x error:&e];
        if (!y) { put("waited", "error %.600s", e.description.UTF8String); put_calls(); put("stage", "done"); return 0; }
        [want addObject:numbers(y)];
    }
    put("waited", "ok %.2fms engine-evals=%d no-wait=%d", (now_ms() - t0) / kBatch, calls.evals, calls.no_wait);
    // The check has teeth only when the model is not constant.
    put("distinct_inputs", "%s", largest_difference(want[0], want[1]) > 0 ? "yes" : "NO");
    const int evals0 = calls.evals, wait0 = calls.no_wait;
    // 2. completion handler
    put("stage", "handler");
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSArray *got = nil; __block NSError *why = nil; __block _Atomic int arrivals = 0;
    t0 = now_ms();
    [m predictionFromFeatures:inputs[1] completionHandler:^(id<MLFeatureProvider> y, NSError *x) {
        if (arrivals++ == 0) { got = y ? numbers(y) : nil; why = x; }
        dispatch_semaphore_signal(done);
    }];
    const int late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)limit * NSEC_PER_SEC / 3)) != 0;
    const double handler_ms = now_ms() - t0;
    if (!late) usleep(200000);          // a second arrival would be a fault of its own
    if (late) put("handler", "NO-COMPLETION within %ds", limit / 3);
    else if (!got) put("handler", "error %.600s", why.description.UTF8String);
    else put("handler", "ok %.2fms arrivals=%d max_diff=%.4g engine-evals=%d no-wait=%d", handler_ms, arrivals, largest_difference(got, want[1]), calls.evals - evals0, calls.no_wait - wait0);
    // 3. batch, on a thread of its own so that a lost completion is reported and not waited for
    put("stage", "batch");
    const int evals1 = calls.evals, wait1 = calls.no_wait;
    dispatch_semaphore_t batch_done = dispatch_semaphore_create(0);
    __block id<MLBatchProvider> out = nil; __block NSError *batch_error = nil;
    MLArrayBatchProvider *batch = [[MLArrayBatchProvider alloc] initWithFeatureProviderArray:inputs];
    t0 = now_ms();
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *x = nil; out = [m predictionsFromBatch:batch error:&x]; batch_error = x; dispatch_semaphore_signal(batch_done); });
    if (dispatch_semaphore_wait(batch_done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)limit * NSEC_PER_SEC / 3))) put("batch", "NO-COMPLETION within %ds", limit / 3);
    else if (!out) put("batch", "error %.600s", batch_error.description.UTF8String);
    else {
        double d = out.count == kBatch ? 0 : INFINITY;
        for (NSInteger i = 0; i < out.count && i < kBatch; i++) d = fmax(d, largest_difference(numbers([out featuresAtIndex:i]), want[(NSUInteger)i]));
        put("batch", "ok %.2fms results=%ld max_diff=%.4g engine-evals=%d no-wait=%d", now_ms() - t0, (long)out.count, d, calls.evals - evals1, calls.no_wait - wait1);
    }
    put_calls();
    put("stage", "done");
    return 0;
}

// ---- parent side ----
enum { kMaxKeys = 40 };
typedef struct { pid_t pid; int fd, used, ended, timed_out, status; double deadline; char buf[1 << 16]; char *key[kMaxKeys], *val[kMaxKeys]; int n; const char *subject; } Job;
static char self_path[4096];
static int log_fd = -1;

static const char *val(const Job *j, const char *key, const char *otherwise)
{
    for (int i = 0; i < j->n; i++) if (!strcmp(j->key[i], key)) return j->val[i];
    return otherwise;
}
static void take_line(Job *j, char *line)
{
    char *eq = strchr(line, '=');
    if (!eq) return;
    *eq = 0;
    for (int i = 0; i < j->n; i++) if (!strcmp(j->key[i], line)) { free(j->val[i]); j->val[i] = strdup(eq + 1); return; }
    if (j->n < kMaxKeys) { j->key[j->n] = strdup(line); j->val[j->n++] = strdup(eq + 1); }
}
static void job_read(Job *j)
{
    const ssize_t got = read(j->fd, j->buf + j->used, sizeof j->buf - 1 - (size_t)j->used);
    if (got <= 0) { close(j->fd); j->fd = -1; return; }
    j->used += (int)got; j->buf[j->used] = 0;
    char *at = j->buf, *nl;
    while ((nl = strchr(at, '\n'))) { *nl = 0; take_line(j, at); at = nl + 1; }
    j->used = (int)strlen(at);
    memmove(j->buf, at, (size_t)j->used + 1);
}
static int job_start(Job *j, const char *const *args, int seconds)
{
    int p[2];
    memset(j, 0, sizeof *j);
    j->fd = -1;
    if (pipe(p)) return -1;
    fcntl(p[0], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t a;
    posix_spawn_file_actions_init(&a);
    posix_spawn_file_actions_addopen(&a, 0, "/dev/null", O_RDONLY, 0);
    if (log_fd >= 0) { posix_spawn_file_actions_adddup2(&a, log_fd, 1); posix_spawn_file_actions_adddup2(&a, log_fd, 2); }
    else { posix_spawn_file_actions_addopen(&a, 1, "/dev/null", O_WRONLY, 0); posix_spawn_file_actions_addopen(&a, 2, "/dev/null", O_WRONLY, 0); }
    if (p[1] != kReportFd) { posix_spawn_file_actions_adddup2(&a, p[1], kReportFd); posix_spawn_file_actions_addclose(&a, p[1]); }
    else posix_spawn_file_actions_addinherit_np(&a, kReportFd);
    const int rc = posix_spawn(&j->pid, self_path, &a, NULL, (char *const *)args, environ);
    posix_spawn_file_actions_destroy(&a);
    close(p[1]);
    if (rc) { close(p[0]); j->pid = 0; return -1; }
    j->fd = p[0];
    j->deadline = now_ms() + seconds * 1e3;
    return 0;
}
// Advance a job by up to wait_ms; 1 when it is over. A job past its time limit is killed (its own PID only).
static int job_step(Job *j, int wait_ms)
{
    if (j->fd >= 0) {
        struct pollfd f = {j->fd, POLLIN, 0};
        if (poll(&f, 1, wait_ms) > 0) job_read(j);
    } else usleep(2000);
    if (!j->ended && waitpid(j->pid, &j->status, WNOHANG) == j->pid) j->ended = 1;
    if (j->ended) { while (j->fd >= 0) { struct pollfd f = {j->fd, POLLIN, 0}; if (poll(&f, 1, 0) <= 0) { close(j->fd); j->fd = -1; } else job_read(j); } return 1; }
    if (now_ms() > j->deadline) { j->timed_out = 1; kill(j->pid, SIGKILL); waitpid(j->pid, &j->status, 0); j->ended = 1; if (j->fd >= 0) { close(j->fd); j->fd = -1; } return 1; }
    return 0;
}
static void job_free(Job *j) { for (int i = 0; i < j->n; i++) { free(j->key[i]); free(j->val[i]); } j->n = 0; }
// "" when the child finished its work, else how it ended and where.
static NSString *bad_end(const Job *j)
{
    if (j->timed_out) return [NSString stringWithFormat:@"timeout@%s", val(j, "stage", "start")];
    if (WIFSIGNALED(j->status)) return [NSString stringWithFormat:@"crash-signal-%d@%s", WTERMSIG(j->status), val(j, "stage", "start")];
    if (strcmp(val(j, "stage", ""), "done")) return [NSString stringWithFormat:@"exit-%d@%s", WEXITSTATUS(j->status), val(j, "stage", "start")];
    return @"";
}

// The first line of every mode: which engine, if any, this run is about.
static int mode_state(void)
{
    Class info = (dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW), NSClassFromString(@"_ANEDeviceInfo"));
    int engines = 0;
    for (id d in MLAllComputeDevices()) engines += [d isKindOfClass:MLNeuralEngineComputeDevice.class];
    printf("state system=\"%s\" hasANE=%d class=%s%s coreml_engines=%d\n", NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String,
           ((BOOL (*)(id, SEL))objc_msgSend)(info, NSSelectorFromString(@"hasANE")), [[info valueForKey:@"aneSubType"] description].UTF8String ?: "-",
           [[info valueForKey:@"aneSubTypeVariant"] description].UTF8String ?: "", engines);
    fflush(stdout);
    return 0;
}

// same       it ran on the engine and all outputs agree with the CPU for both inputs (cosine >= 0.995, or by value where cosine says nothing; nothing finite on one side only)
// differs    it ran on the engine and does not agree: a fault, or a network whose result for these inputs is rounding
//            noise. Tell them apart by the same line of a Mac's real engine.
// refused    the engine plan was not built: what a direct client shows its user as an error
// failed     the engine plan was built and the run failed
// no-engine  it ran, and no part of it was given to the engine
// no-reference  the CPU runtime itself does not run this network with these inputs: planes_out= is what the engine gave (judge_sweep.py)
static const char *kVerdicts[] = {"same", "differs", "refused", "failed", "no-engine", "no-reference", "timeout", "crash"};
enum { kVerdictCount = sizeof kVerdicts / sizeof *kVerdicts };
static int net_verdict(const Job *j)
{
    if (j->timed_out) return 6;
    if (bad_end(j).length) return 7;
    const char *e = val(j, "engine", "");
    if (strstr(e, "build-failed")) return !strcmp(val(j, "cpu", ""), "ok") ? 2 : 5;
    if (strcmp(val(j, "cpu", ""), "ok")) return 5;
    if (strstr(e, "run-failed")) return 3;
    if (strcmp(e, "ok")) return 2;
    if (!strcmp(val(j, "loads", "0/0"), "0/0")) return 4;
    return !strcmp(val(j, "agree", "0"), "1") ? 0 : 1;
}
static int mode_nets(const char *list, int seconds, int jobs, const char *planes)
{
    NSString *text = [NSString stringWithContentsOfFile:@(list) encoding:NSUTF8StringEncoding error:NULL];
    if (!text) { fprintf(stderr, "ane_sweep: cannot read %s\n", list); return 1; }
    NSMutableArray<NSString *> *paths = [NSMutableArray array];
    for (NSString *l in [text componentsSeparatedByString:@"\n"]) if (l.length && ![l hasPrefix:@"#"]) [paths addObject:l];
    int total[kVerdictCount] = {0};
    const double t0 = now_ms();
    Job *slot = calloc((size_t)jobs, sizeof *slot);
    NSUInteger next = 0, over = 0;
    while (over < paths.count) {
        for (int k = 0; k < jobs; k++) {
            Job *j = &slot[k];
            if (!j->pid) {
                if (next >= paths.count) continue;
                const char *subject = paths[next++].UTF8String;
                const char *args[] = {self_path, "child-net", subject, planes, NULL};
                if (job_start(j, args, seconds)) { fprintf(stderr, "ane_sweep: cannot start a child\n"); free(slot); return 1; }
                j->subject = strdup(subject);
            }
            if (!job_step(j, jobs > 1 ? 5 : 100)) continue;
            const int v = net_verdict(j);
            total[v]++; over++;
            NSString *end = bad_end(j);
            const char *e = val(j, "engine_error", NULL), *c = val(j, "cpu_error", NULL), *d = val(j, "client_error", NULL);
            printf("net %s verdict=%s end=%s engine=%s loads=%s evals=%s cpu=%s outputs=%s cos=%s max_diff=%s rel_diff=%s worst=%s flat=%s not_finite=%s ms_engine=%s ms_cpu=%s build_ms=%s/%s planes_in=%s planes_out=%s%s%s%s%s%s%s%s%s%s\n",
                   j->subject, kVerdicts[v], end.length ? end.UTF8String : "ok", val(j, "engine", "-"), val(j, "loads", "-"), val(j, "evals", "-"), val(j, "cpu", "-"), val(j, "outputs", "-"),
                   val(j, "cos", "-"), val(j, "max_diff", "-"), val(j, "rel_diff", "-"), val(j, "worst", "-"), val(j, "flat", "-"), val(j, "not_finite", "-"), val(j, "ms_engine", "-"),
                   val(j, "ms_cpu", "-"), val(j, "build_ms_engine", "-"), val(j, "build_ms_cpu", "-"), val(j, "planes_in", "-"), val(j, "planes_out", "-"), e ? " engine_error=\"" : "", e ? e : "", e ? "\"" : "", c ? " cpu_error=\"" : "", c ? c : "", c ? "\"" : "", d ? " client_error=\"" : "", d ? d : "", d ? "\"" : "");
            const char *odd = val(j, "compare", "done");
            if (planes[0] && strcmp(val(j, "planes", "written"), "written")) printf("note %s: outputs not written\n", j->subject);
            if (strcmp(odd, "done")) printf("note %s not compared: %s\n", j->subject, odd);
            fflush(stdout);
            free((void *)j->subject);
            job_free(j);
            j->pid = 0;
        }
    }
    free(slot);
    printf("summary nets=%lu", paths.count);
    for (int i = 0; i < kVerdictCount; i++) printf(" %s=%d", kVerdicts[i], total[i]);
    printf(" seconds=%.0f\n", (now_ms() - t0) / 1e3);
    return 0;
}
static int mode_vision(const char *only, int seconds)
{
    int ok = 0, error = 0, not_offered = 0, bad = 0;
    for (int i = 0; i < kVisionCases; i++) {
        const VisionCase *v = &kVision[i];
        if (only && !strstr(v->cls, only)) continue;
        char index[16], want[32];
        snprintf(index, sizeof index, "%d", i);
        snprintf(want, sizeof want, !v->revision ? "default" : v->revision > 0xffff ? "0x%lx" : "%lu", v->revision);
        const char *args[] = {self_path, "child-vision", index, NULL};
        Job j;
        if (job_start(&j, args, seconds)) return 1;
        while (!job_step(&j, 100)) {}
        NSString *end = bad_end(&j);
        const char *rc = end.length ? end.UTF8String : val(&j, "rc", "-"), *e = val(&j, "error", NULL), *refusal = on_refusal(v);
        if (end.length) bad++; else if (!strcmp(rc, "ok")) ok++; else if (!strcmp(rc, "error")) error++; else not_offered++;
        printf("vision %s revision=%s group=%s rc=%s result=\"%s\"%s%s%s%s%s%s compiles=%s loads=%s evals=%s networks=%s ms=%s\n", v->cls, val(&j, "revision", want), v->gated ? "engine-only" : "everyday", rc,
               val(&j, "result", ""), e ? " error=\"" : "", e ? e : "", e ? "\"" : "", refusal ? " on_refusal=\"" : "", refusal ? refusal : "", refusal ? "\"" : "", val(&j, "compiles", "-"), val(&j, "loads", "-"), val(&j, "evals", "-"), val(&j, "networks", "-"), val(&j, "ms", "-"));
        fflush(stdout);
        job_free(&j);
    }
    printf("summary vision ok=%d error=%d not-offered=%d crash-or-timeout=%d\n", ok, error, not_offered, bad);
    return 0;
}
static int mode_async(const char *path, int seconds)
{
    char limit[16];
    snprintf(limit, sizeof limit, "%d", seconds);
    const char *args[] = {self_path, "child-async", path, limit, NULL};
    Job j;
    if (job_start(&j, args, seconds + 15)) return 1;
    while (!job_step(&j, 100)) {}
    NSString *end = bad_end(&j);
    for (int i = 0; i < j.n; i++) if (strcmp(j.key[i], "stage")) printf("coreml-async %s=%s\n", j.key[i], j.val[i]);
    const int three = !strncmp(val(&j, "waited", ""), "ok", 2) && !strncmp(val(&j, "handler", ""), "ok", 2) && !strncmp(val(&j, "batch", ""), "ok", 2);
    printf("summary coreml-async end=%s all-complete=%s\n", end.length ? end.UTF8String : "ok", three ? "yes" : "NO");
    job_free(&j);
    return 0;
}
static int usage(void)
{
    fprintf(stderr, "usage: ane_sweep nets LISTFILE [--timeout S] [--jobs N] [--planes FOLDER] | vision [--timeout S] [--only TEXT] [--save-image FILE.png]\n"
                    "       ane_sweep coreml-async MODELC [--timeout S] | state        (all: [--log FILE])\n");
    return 2;
}
int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 2) return usage();
        const char *mode = argv[1];
        if (!strcmp(mode, "child-net") && argc == 4) return child_net(argv[2], argv[3]);
        if (!strcmp(mode, "child-vision") && argc == 3) return child_vision(atoi(argv[2]));
        if (!strcmp(mode, "child-async") && argc == 4) return child_async(argv[2], atoi(argv[3]));
        uint32_t size = sizeof self_path;
        if (_NSGetExecutablePath(self_path, &size)) return 1;
        const int has_subject = !strcmp(mode, "nets") || !strcmp(mode, "coreml-async");
        int seconds = 180, jobs = 1;
        const char *only = NULL, *save = NULL, *planes = "";
        if (has_subject && argc < 3) return usage();
        for (int i = has_subject ? 3 : 2; i < argc; i += 2) {
            if (i + 1 >= argc) return usage();
            if (!strcmp(argv[i], "--timeout")) seconds = atoi(argv[i + 1]);
            else if (!strcmp(argv[i], "--jobs")) jobs = atoi(argv[i + 1]);
            else if (!strcmp(argv[i], "--only")) only = argv[i + 1];
            else if (!strcmp(argv[i], "--planes")) planes = argv[i + 1];
            else if (!strcmp(argv[i], "--save-image")) save = argv[i + 1];
            else if (!strcmp(argv[i], "--log")) { if ((log_fd = open(argv[i + 1], O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644)) < 0) { perror(argv[i + 1]); return 1; } }
            else return usage();
        }
        if (seconds < 1 || jobs < 1 || jobs > 32) return usage();
        if (save) {
            CGImageDestinationRef d = CGImageDestinationCreateWithURL((__bridge CFURLRef)[NSURL fileURLWithPath:@(save)], CFSTR("public.png"), 1, NULL);
            if (!d) { fprintf(stderr, "ane_sweep: cannot write %s\n", save); return 1; }
            CGImageDestinationAddImage(d, draw_picture(), NULL);
            CGImageDestinationFinalize(d);
        }
        mode_state();
        if (!strcmp(mode, "nets")) return mode_nets(argv[2], seconds, jobs, planes);
        if (!strcmp(mode, "vision")) return mode_vision(only, seconds);
        if (!strcmp(mode, "coreml-async")) return mode_async(argv[2], seconds);
        return strcmp(mode, "state") ? usage() : 0;
    }
}
