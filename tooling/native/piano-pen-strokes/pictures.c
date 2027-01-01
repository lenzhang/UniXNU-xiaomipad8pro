// SPDX-License-Identifier: GPL-2.0-or-later
// pictures X Y OUT: on the tablet, as root. Writes two strokes with a made-up pen into the 1500 x 520 panel pixels at X,Y and says
// whether the first one is in every picture taken while the second is written. Two sources, each judged by itself: what the
// display scans out (machdep.native_gop_display_shot) and what WindowServer composes. PNGs of the area go to the folder OUT.
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>
#include <sys/sysctl.h>
#include <unistd.h>

#include "../../../package/NativeGopDisplay/GopShot.h"
#include "strokes.h"

enum { MOST = 400, AREA_BYTES = AREA_W * AREA_H * 4 };
typedef struct Source {
    const char *name;
    bool (*grab)(struct Source *, uint8_t *);
    int pause_ms, count, error;
    Picture all[MOST], before, after;
    uint8_t *pixels, *worst;
    int worst_ink;
    GopShotHeader *frame;
} Source;

static int left, top;
static double began;
static volatile bool over;

static double now_ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }

static bool grab_scanout(Source *s, uint8_t *out)
{
    size_t size = GOP_SHOT_BYTES;
    if (sysctlbyname(GOP_SHOT_SYSCTL, s->frame, &size, NULL, 0)) {
        s->error = errno;
        return false;
    }
    if (size != GOP_SHOT_BYTES || s->frame->version != GOP_SHOT_VERSION || (s->frame->format != GOP_SHOT_BGRA8 && s->frame->format != GOP_SHOT_BGA)) {
        s->error = EPROTO;
        return false;
    }
    const uint8_t *all = (const uint8_t *)(s->frame + 1);
    for (int y = 0; y < AREA_H; ++y)
        for (int x = 0; x < AREA_W; ++x) {
            const uint8_t *q = all + ((size_t)(top + y) * GOP_SHOT_WIDTH + (size_t)(left + x)) * 4;
            uint8_t *p = out + (y * AREA_W + x) * 4;
            p[0] = q[2], p[1] = q[1], p[2] = q[0], p[3] = 255;
        }
    return true;
}

static bool grab_windowserver(Source *s, uint8_t *out)
{
    typedef CGImageRef (*Capture)(CGRect, uint32_t, uint32_t, uint32_t);
    static Capture capture;
    if (!capture) capture = (Capture)dlsym(RTLD_DEFAULT, "CGWindowListCreateImage");   // gone from the SDK's headers, not from the system
    CGImageRef image = capture ? capture(CGRectInfinite, 1 /* on screen */, 0, 0) : NULL;
    if (!image) {
        s->error = ENOTSUP;
        return false;
    }
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(out, AREA_W, AREA_H, 8, AREA_W * 4, color, kCGBitmapByteOrder32Big | (uint32_t)kCGImageAlphaNoneSkipLast);
    CGContextDrawImage(context, CGRectMake(-left, top + AREA_H - (int)GOP_SHOT_HEIGHT, GOP_SHOT_WIDTH, GOP_SHOT_HEIGHT), image);
    CGContextRelease(context);
    CGColorSpaceRelease(color);
    CGImageRelease(image);
    return true;
}

static Picture once(Source *s, int tries)
{
    for (int i = 0; i < tries; ++i) {
        const double from = now_ms();
        if (s->grab(s, s->pixels)) {
            Picture p = look_at(s->pixels);
            p.from = from - began, p.to = now_ms() - began;
            return p;
        }
        if (s->error != EBUSY) break;
        usleep(3000);
    }
    return (Picture){0};
}

static void *watch(void *argument)
{
    Source *s = argument;
    while (!over && s->count < MOST) {
        const double from = now_ms() - began;
        if (!s->grab(s, s->pixels)) {
            if (s->error != EBUSY) break;
            usleep(2000);
            continue;
        }
        const double to = now_ms() - began;
        Picture p = look_at(s->pixels);
        p.from = from, p.to = to;
        s->all[s->count++] = p;
        if (from > B_DOWN_MS + 150 && to < B_UP_MS - 30 && p.ink_a < s->worst_ink) {
            s->worst_ink = p.ink_a;
            memcpy(s->worst, s->pixels, AREA_BYTES);
        }
        usleep((useconds_t)s->pause_ms * 1000);
    }
    return NULL;
}

static void save(const char *folder, const char *source, const char *when, uint8_t *pixels)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s-%s.png", folder, source, when);
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(pixels, AREA_W, AREA_H, 8, AREA_W * 4, color, kCGBitmapByteOrder32Big | (uint32_t)kCGImageAlphaNoneSkipLast);
    CGImageRef image = CGBitmapContextCreateImage(context);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const uint8_t *)path, (CFIndex)strlen(path), false);
    CGImageDestinationRef file = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
    if (file) {
        CGImageDestinationAddImage(file, image, NULL);
        CGImageDestinationFinalize(file);
        CFRelease(file);
    }
    CFRelease(url);
    CGImageRelease(image);
    CGContextRelease(context);
    CGColorSpaceRelease(color);
}

int main(int argc, char **argv)
{
    if (argc != 4 || (left = atoi(argv[1])) < 0 || (top = atoi(argv[2])) < 0 || left + AREA_W > (int)GOP_SHOT_WIDTH || top + AREA_H > (int)GOP_SHOT_HEIGHT) {
        fprintf(stderr, "usage: pictures X Y OUT    (the area at X,Y is %d x %d panel pixels)\n", AREA_W, AREA_H);
        return NO_WORD;
    }
    char script[2048];
    const int length = strokes_script(script, sizeof script, left, top);
    static Source sources[2] = {{.name = "scanout", .grab = grab_scanout, .pause_ms = 25}, {.name = "windowserver", .grab = grab_windowserver, .pause_ms = 120}};
    began = now_ms();
    for (int i = 0; i < 2; ++i) {
        Source *s = &sources[i];
        s->pixels = malloc(AREA_BYTES), s->worst = malloc(AREA_BYTES), s->frame = malloc(GOP_SHOT_BYTES), s->worst_ink = INT32_MAX;
        if (length < 0 || !s->pixels || !s->worst || !s->frame) return NO_WORD;
        s->before = once(s, 300);
        if (s->before.taken) save(argv[3], s->name, "before", s->pixels);
    }
    if (sysctlbyname("machdep.piano_touch_inject", NULL, NULL, script, (size_t)length + 1)) {
        perror("the touch driver does not take the made-up pen");
        return NO_WORD;
    }
    began = now_ms();
    pthread_t threads[2];
    for (int i = 0; i < 2; ++i) pthread_create(&threads[i], NULL, watch, &sources[i]);
    usleep((SCRIPT_MS + 100) * 1000);
    over = true;
    for (int i = 0; i < 2; ++i) pthread_join(threads[i], NULL);
    usleep(3000 * 1000);   // the pen has stopped: what the report calls "come back"
    int fails = 0, passes = 0;
    for (int i = 0; i < 2; ++i) {
        Source *s = &sources[i];
        s->after = once(s, 300);
        if (s->after.taken) save(argv[3], s->name, "after", s->pixels);
        if (s->worst_ink != INT32_MAX) save(argv[3], s->name, "while-b", s->worst);
        for (int k = 0; k < s->count; ++k)
            printf("  %s %4.0f to %4.0f ms: A %5d  B %5d  paper %3d\n", s->name, s->all[k].from, s->all[k].to, s->all[k].ink_a, s->all[k].ink_b, s->all[k].paper);
        if (s->error && !s->count) printf("  %s: %s\n", s->name, strerror(s->error));
    }
    printf("  (A down at %d, B down from %d to %d ms)\n", HOVER_MS, B_DOWN_MS, B_UP_MS);
    for (int i = 0; i < 2; ++i) {
        const int word = judge(sources[i].name, sources[i].before, sources[i].all, sources[i].count, sources[i].after);
        fails += word == A_VANISHES, passes += word == A_STAYS;
    }
    return fails ? A_VANISHES : passes ? A_STAYS : NO_WORD;
}
