// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
//
// vtenc-probe: a small public-API VTCompressionSession check for the PianoVideo
// E2 encoder. It lists the registered encoders, creates one session the way an
// application does, applies an application-style property set, encodes
// IOSurface-backed synthetic frames, and decodes the output back through
// VTDecompressionSession. Every result is one "VTENC key=value" line.
//
//   vtenc-probe --list
//   vtenc-probe [--codec avc|hevc] [--size WxH] [--fps N] [--frames N]
//               [--format 420v|420f|BGRA|p010] [--require-hw] [--no-hw] [--encoder ID]
//               [--props none|app] [--force-idr N] [--supported] [--out FILE]
//   vtenc-probe --asks    every way a Mac app asks for an encoder, against the answers of a Mac (docs/drivers/video.md section 21)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>

static void line(const char *key, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void line(const char *key, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  printf("VTENC %s ", key);
  vprintf(fmt, ap);
  printf("\n");
  fflush(stdout);
  va_end(ap);
}

static void text(CFTypeRef v, char *out, size_t n)
{
  out[0] = 0;
  if (!v) { snprintf(out, n, "(null)"); return; }
  CFStringRef s = CFGetTypeID(v) == CFStringGetTypeID() ? CFRetain(v) : CFCopyDescription(v);
  if (!s || !CFStringGetCString(s, out, (CFIndex)n, kCFStringEncodingUTF8)) snprintf(out, n, "(unprintable)");
  if (s) CFRelease(s);
  for (char *p = out; *p; ++p) if (*p == '\n' || *p == '\r') *p = ' ';
}

static CFMutableArrayRef gSamples;

static double now_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static int list_encoders(void)
{
  CFArrayRef list = NULL;
  OSStatus st = VTCopyVideoEncoderList(NULL, &list);
  line("list", "status=%d count=%ld", (int)st, list ? (long)CFArrayGetCount(list) : -1L);
  for (CFIndex i = 0; list && i < CFArrayGetCount(list); ++i) {
    CFDictionaryRef d = CFArrayGetValueAtIndex(list, i);
    char id[160], name[160], hw[16];
    text(CFDictionaryGetValue(d, kVTVideoEncoderList_EncoderID), id, sizeof id);
    text(CFDictionaryGetValue(d, kVTVideoEncoderList_DisplayName), name, sizeof name);
    CFTypeRef h = CFDictionaryGetValue(d, CFSTR("IsHardwareAccelerated"));
    snprintf(hw, sizeof hw, "%s", h == kCFBooleanTrue ? "1" : "0");
    CFNumberRef ct = CFDictionaryGetValue(d, kVTVideoEncoderList_CodecType);
    int32_t c = 0;
    if (ct) CFNumberGetValue(ct, kCFNumberSInt32Type, &c);
    line("encoder", "codec=%c%c%c%c hw=%s id=%s name=\"%s\"", (c >> 24) & 255, (c >> 16) & 255, (c >> 8) & 255, c & 255, hw, id, name);
  }
  if (list) CFRelease(list);
  return st ? 1 : 0;
}

typedef struct {
  atomic_int out, sync, errors, bytes, keyMiss;
  CMFormatDescriptionRef format;
  FILE *file;
  int forceIdr;
  int decoded, decodeErrors;
  double firstMs, lastMs, startMs;
} Probe;

static void write_annexb(Probe *p, CMSampleBufferRef sb)
{
  if (!p->file) return;
  CMFormatDescriptionRef f = CMSampleBufferGetFormatDescription(sb);
  const bool hevc = CMFormatDescriptionGetMediaSubType(f) == kCMVideoCodecType_HEVC;
  CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
  bool sync = true;
  if (att && CFArrayGetCount(att)) sync = CFDictionaryGetValue(CFArrayGetValueAtIndex(att, 0), kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue;
  static const uint8_t sc[4] = {0, 0, 0, 1};
  if (sync) {
    size_t count = 0;
    int nal = 0;
    if (hevc) CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(f, 0, NULL, NULL, &count, &nal);
    else CMVideoFormatDescriptionGetH264ParameterSetAtIndex(f, 0, NULL, NULL, &count, &nal);
    for (size_t i = 0; i < count; ++i) {
      const uint8_t *ps = NULL;
      size_t n = 0;
      if (hevc) CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(f, i, &ps, &n, NULL, NULL);
      else CMVideoFormatDescriptionGetH264ParameterSetAtIndex(f, i, &ps, &n, NULL, NULL);
      fwrite(sc, 1, 4, p->file);
      fwrite(ps, 1, n, p->file);
    }
  }
  CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sb);
  size_t len = 0;
  char *data = NULL;
  if (!bb || CMBlockBufferGetDataPointer(bb, 0, NULL, &len, &data)) return;
  for (size_t at = 0; at + 4 <= len;) {
    uint32_t n = ((uint8_t)data[at] << 24) | ((uint8_t)data[at + 1] << 16) | ((uint8_t)data[at + 2] << 8) | (uint8_t)data[at + 3];
    if (n > len - at - 4) break;
    fwrite(sc, 1, 4, p->file);
    fwrite(data + at + 4, 1, n, p->file);
    at += 4 + n;
  }
}

static void decoded(void *ref, void *src, OSStatus st, VTDecodeInfoFlags flags, CVImageBufferRef img, CMTime pts, CMTime dur)
{
  (void)src; (void)flags; (void)pts; (void)dur;
  Probe *p = ref;
  if (st || !img) p->decodeErrors++;
  else p->decoded++;
}

static void encoded(void *ref, void *frame, OSStatus st, VTEncodeInfoFlags flags, CMSampleBufferRef sb)
{
  Probe *p = ref;
  const long index = (long)frame;
  if (st || !sb) {
    atomic_fetch_add(&p->errors, 1);
    line("frame-error", "index=%ld status=%d flags=0x%x", index, (int)st, (unsigned)flags);
    return;
  }
  const double t = now_ms();
  if (!atomic_load(&p->out)) p->firstMs = t - p->startMs;
  p->lastMs = t - p->startMs;
  atomic_fetch_add(&p->out, 1);
  atomic_fetch_add(&p->bytes, (int)CMSampleBufferGetTotalSampleSize(sb));
  CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
  bool sync = true;
  if (att && CFArrayGetCount(att)) sync = CFDictionaryGetValue(CFArrayGetValueAtIndex(att, 0), kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue;
  if (sync) atomic_fetch_add(&p->sync, 1);
  if ((index == 0 || (p->forceIdr && index == p->forceIdr)) && !sync) atomic_fetch_add(&p->keyMiss, 1);
  if (!p->format) {
    p->format = CMSampleBufferGetFormatDescription(sb);
    CFRetain(p->format);
  }
  write_annexb(p, sb);
  CFArrayAppendValue(gSamples, sb); // retained for the decode-back pass
}

static CVPixelBufferRef make_frame(int w, int h, OSType fmt, int index)
{
  const void *k[] = {kCVPixelBufferIOSurfacePropertiesKey};
  CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  const void *v[] = {empty};
  CFDictionaryRef attrs = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  CVPixelBufferRef pb = NULL;
  CVPixelBufferCreate(NULL, (size_t)w, (size_t)h, fmt, attrs, &pb);
  CFRelease(attrs);
  CFRelease(empty);
  if (!pb) return NULL;
  CVPixelBufferLockBaseAddress(pb, 0);
  if (fmt == kCVPixelFormatType_32BGRA) {
    uint8_t *b = CVPixelBufferGetBaseAddress(pb);
    size_t stride = CVPixelBufferGetBytesPerRow(pb);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x) {
        uint8_t *px = b + (size_t)y * stride + (size_t)x * 4;
        px[0] = (uint8_t)(x + index * 4); px[1] = (uint8_t)(y + index * 2); px[2] = (uint8_t)((x ^ y) + index); px[3] = 255;
      }
  } else {
    uint8_t *yp = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), us = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (int y = 0; y < h; ++y)
      for (int x = 0; x < w; ++x) yp[(size_t)y * ys + x] = (uint8_t)(16 + ((x + y + index * 8) % 220));
    for (int y = 0; y < h / 2; ++y)
      for (int x = 0; x < w / 2; ++x) {
        uv[(size_t)y * us + 2 * x] = (uint8_t)(64 + (x + index) % 128);
        uv[(size_t)y * us + 2 * x + 1] = (uint8_t)(64 + (y + index) % 128);
      }
  }
  CVPixelBufferUnlockBaseAddress(pb, 0);
  return pb;
}

static bool gMain10 = false;   // --main10: HEVC Main10 profile (use with --format p010)

static OSStatus set_num(VTCompressionSessionRef s, CFStringRef key, double value, bool integer)
{
  CFNumberRef n = integer ? CFNumberCreate(NULL, kCFNumberSInt32Type, &(int32_t){(int32_t)value})
                          : CFNumberCreate(NULL, kCFNumberDoubleType, &value);
  OSStatus st = VTSessionSetProperty(s, key, n);
  CFRelease(n);
  return st;
}

static void report(const char *name, OSStatus st, int *failures, bool required)
{
  line("setprop", "key=%s status=%d%s", name, (int)st, required ? " required=1" : "");
  if (st && required) (*failures)++;
}

// The property set mirrors what AVAssetWriter / screen capture style clients
// configure for a real-time or export H.264/HEVC session. Required keys must
// succeed; optional keys may answer kVTPropertyNotSupportedErr.
static int app_properties(VTCompressionSessionRef s, bool hevc, int fps, int w, int h)
{
  int failures = 0;
  report("RealTime", VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue), &failures, true);
  report("ProfileLevel", VTSessionSetProperty(s, kVTCompressionPropertyKey_ProfileLevel,
         hevc ? (gMain10 ? kVTProfileLevel_HEVC_Main10_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel) : kVTProfileLevel_H264_High_AutoLevel), &failures, true);
  report("AllowFrameReordering", VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse), &failures, true);
  report("AverageBitRate", set_num(s, kVTCompressionPropertyKey_AverageBitRate, (double)w * h * fps / 8 * 0.6, true), &failures, true);
  report("ExpectedFrameRate", set_num(s, kVTCompressionPropertyKey_ExpectedFrameRate, fps, false), &failures, true);
  report("MaxKeyFrameInterval", set_num(s, kVTCompressionPropertyKey_MaxKeyFrameInterval, fps * 2, true), &failures, true);
  report("MaxKeyFrameIntervalDuration", set_num(s, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, 2.0, false), &failures, true);
  report("ColorPrimaries", VTSessionSetProperty(s, kVTCompressionPropertyKey_ColorPrimaries, kCVImageBufferColorPrimaries_ITU_R_709_2), &failures, true);
  report("TransferFunction", VTSessionSetProperty(s, kVTCompressionPropertyKey_TransferFunction, kCVImageBufferTransferFunction_ITU_R_709_2), &failures, true);
  report("YCbCrMatrix", VTSessionSetProperty(s, kVTCompressionPropertyKey_YCbCrMatrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2), &failures, true);
  report("AllowTemporalCompression", VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowTemporalCompression, kCFBooleanTrue), &failures, false);
  report("Quality", set_num(s, kVTCompressionPropertyKey_Quality, 0.75, false), &failures, false);
  report("ExpectedDuration", set_num(s, kVTCompressionPropertyKey_ExpectedDuration, 10.0, false), &failures, false);
  if (!hevc) report("H264EntropyMode", VTSessionSetProperty(s, kVTCompressionPropertyKey_H264EntropyMode, kVTH264EntropyMode_CABAC), &failures, false);
  return failures;
}

static int encode(int argc, char **argv)
{
  bool hevc = false, requireHw = false, noHw = false, supported = false;
  int w = 1920, h = 1080, fps = 30, frames = 60, forceIdr = 0;
  OSType fmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  const char *encoderId = NULL, *props = "app", *out = NULL;
  for (int i = 1; i < argc; ++i) {
    const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : "";
    if (!strcmp(a, "--codec")) { hevc = !strcmp(v, "hevc"); ++i; }
    else if (!strcmp(a, "--size")) { sscanf(v, "%dx%d", &w, &h); ++i; }
    else if (!strcmp(a, "--fps")) { fps = atoi(v); ++i; }
    else if (!strcmp(a, "--frames")) { frames = atoi(v); ++i; }
    else if (!strcmp(a, "--format")) {
      if (!strcmp(v, "420v")) fmt = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
      else if (!strcmp(v, "420f")) fmt = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
      else if (!strcmp(v, "BGRA")) fmt = kCVPixelFormatType_32BGRA;
      else if (!strcmp(v, "p010")) fmt = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
      else { fprintf(stderr, "unknown format %s\n", v); return 2; }
      ++i;
    }
    else if (!strcmp(a, "--encoder")) { encoderId = v; ++i; }
    else if (!strcmp(a, "--props")) { props = v; ++i; }
    else if (!strcmp(a, "--force-idr")) { forceIdr = atoi(v); ++i; }
    else if (!strcmp(a, "--out")) { out = v; ++i; }
    else if (!strcmp(a, "--require-hw")) requireHw = true;
    else if (!strcmp(a, "--main10")) gMain10 = true;
    else if (!strcmp(a, "--no-hw")) noHw = true;
    else if (!strcmp(a, "--supported")) supported = true;
    else { fprintf(stderr, "unknown argument %s\n", a); return 2; }
  }
  if (w <= 0 || h <= 0 || fps <= 0 || frames <= 0 || frames > 100000) return 2;
  CFMutableDictionaryRef spec = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (requireHw) CFDictionarySetValue(spec, kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder, kCFBooleanTrue);
  if (noHw) CFDictionarySetValue(spec, kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder, kCFBooleanFalse);
  if (encoderId) {
    CFStringRef id = CFStringCreateWithCString(NULL, encoderId, kCFStringEncodingUTF8);
    CFDictionarySetValue(spec, kVTVideoEncoderSpecification_EncoderID, id);
    CFRelease(id);
  }
  Probe p;
  memset(&p, 0, sizeof p);
  p.forceIdr = forceIdr;
  gSamples = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
  if (out) p.file = fopen(out, "wb");
  VTCompressionSessionRef s = NULL;
  const double t0 = now_ms();
  OSStatus st = VTCompressionSessionCreate(NULL, w, h, hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, spec, NULL, NULL, encoded, &p, &s);
  line("create", "status=%d codec=%s size=%dx%d fps=%d format=%c%c%c%c ms=%.1f", (int)st, hevc ? "hvc1" : "avc1", w, h, fps,
       (fmt >> 24) & 255, (fmt >> 16) & 255, (fmt >> 8) & 255, fmt & 255, now_ms() - t0);
  CFRelease(spec);
  if (st || !s) { line("result", "FAIL stage=create"); return 1; }
  char id[200], hw[32];
  CFTypeRef v = NULL;
  VTSessionCopyProperty(s, CFSTR("EncoderID"), NULL, &v);
  text(v, id, sizeof id);
  if (v) CFRelease(v), v = NULL;
  VTSessionCopyProperty(s, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &v);
  snprintf(hw, sizeof hw, "%s", v == kCFBooleanTrue ? "1" : v == kCFBooleanFalse ? "0" : "unset");
  if (v) CFRelease(v), v = NULL;
  line("selected", "encoder=%s hw=%s", id, hw);
  if (supported) {
    CFDictionaryRef sup = NULL;
    st = VTSessionCopySupportedPropertyDictionary(s, &sup);
    line("supported", "status=%d count=%ld", (int)st, sup ? (long)CFDictionaryGetCount(sup) : -1L);
    if (sup) {
      CFIndex n = CFDictionaryGetCount(sup);
      const void **keys = calloc((size_t)n, sizeof *keys), **vals = calloc((size_t)n, sizeof *vals);
      CFDictionaryGetKeysAndValues(sup, keys, vals);
      for (CFIndex i = 0; i < n; ++i) {
        char k[120], d[600];
        text(keys[i], k, sizeof k);
        text(vals[i], d, sizeof d);
        line("supported-key", "%s %s", k, d);
      }
      free(keys); free(vals);
      CFRelease(sup);
    }
  }
  int propFailures = strcmp(props, "app") ? 0 : app_properties(s, hevc, fps, w, h);
  st = VTCompressionSessionPrepareToEncodeFrames(s);
  line("prepare", "status=%d prop-failures=%d", (int)st, propFailures);
  p.startMs = now_ms();
  int submitErrors = 0;
  for (int i = 0; i < frames; ++i) {
    CVPixelBufferRef pb = make_frame(w, h, fmt, i);
    if (!pb) { submitErrors++; break; }
    CFDictionaryRef opts = NULL;
    if (forceIdr && i == forceIdr) {
      const void *k[] = {kVTEncodeFrameOptionKey_ForceKeyFrame}, *vv[] = {kCFBooleanTrue};
      opts = CFDictionaryCreate(NULL, k, vv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    }
    VTEncodeInfoFlags flags = 0;
    st = VTCompressionSessionEncodeFrame(s, pb, CMTimeMake(i, fps), CMTimeMake(1, fps), opts, (void *)(long)i, &flags);
    if (opts) CFRelease(opts);
    CVPixelBufferRelease(pb);
    if (st) { submitErrors++; line("submit-error", "index=%d status=%d", i, (int)st); break; }
  }
  st = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
  const double total = now_ms() - p.startMs;
  line("complete", "status=%d ms=%.1f", (int)st, total);
  VTCompressionSessionInvalidate(s);
  CFRelease(s);
  if (p.file) fclose(p.file);
  const int outN = atomic_load(&p.out);
  line("frames", "in=%d out=%d sync=%d bytes=%d errors=%d submit-errors=%d keymiss=%d first-ms=%.1f fps=%.1f",
       frames, outN, atomic_load(&p.sync), atomic_load(&p.bytes), atomic_load(&p.errors), submitErrors,
       atomic_load(&p.keyMiss), p.firstMs, outN && p.lastMs > 0 ? outN * 1000.0 / p.lastMs : 0.0);
  if (p.format) {
    CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(p.format);
    FourCharCode c = CMFormatDescriptionGetMediaSubType(p.format);
    line("format", "codec=%c%c%c%c dims=%dx%d", (c >> 24) & 255, (c >> 16) & 255, (c >> 8) & 255, c & 255, d.width, d.height);
    VTDecompressionSessionRef ds = NULL;
    VTDecompressionOutputCallbackRecord cb = {decoded, &p};
    OSStatus dst = VTDecompressionSessionCreate(NULL, p.format, NULL, NULL, &cb, &ds);
    for (CFIndex i = 0; !dst && i < CFArrayGetCount(gSamples); ++i) {
      VTDecodeInfoFlags f = 0;
      if (VTDecompressionSessionDecodeFrame(ds, (CMSampleBufferRef)CFArrayGetValueAtIndex(gSamples, i), 0, NULL, &f)) p.decodeErrors++;
    }
    if (ds) { VTDecompressionSessionWaitForAsynchronousFrames(ds); VTDecompressionSessionInvalidate(ds); CFRelease(ds); }
    line("decode", "status=%d ok=%d errors=%d", (int)dst, p.decoded, p.decodeErrors);
  }
  const bool pass = outN == frames && !atomic_load(&p.errors) && !submitErrors && !propFailures && !atomic_load(&p.keyMiss) &&
                    p.decoded == outN && !p.decodeErrors;
  line("result", "%s encoder=%s", pass ? "PASS" : "FAIL", id);
  return pass ? 0 : 1;
}

// --asks: one session of four frames, the third asked for as a key frame, for every way an application asks (GitHub #65). Only the
// first and the third may be key frames: low latency's others name the pictures they predict from. Each row names the encoder a Mac answers with
// (measured on an M5 Pro, macOS 27.2.1). Ours may carry VideoToolbox's "paravirtualized:" in front, and must be a hardware encoder
// where the Mac's is one; a Mac calls its low latency encoder no hardware one, so that is only printed.
typedef struct { int frames, keys, error; CMVideoDimensions size; } Answer;   // keys: one bit for each frame
enum { AskFrames = 4, AskKeys = 1 << 0 | 1 << 2 };
static void answered(void *ref, void *frame, OSStatus st, VTEncodeInfoFlags flags, CMSampleBufferRef sb)
{
  (void)flags;
  Answer *a = ref;
  if (st || !sb) { a->error = st ? st : -1; return; }
  a->frames++;
  CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, false);
  if (!att || !CFArrayGetCount(att) || CFDictionaryGetValue(CFArrayGetValueAtIndex(att, 0), kCMSampleAttachmentKey_NotSync) != kCFBooleanTrue)
    a->keys |= 1 << (long)frame;
  a->size = CMVideoFormatDescriptionGetDimensions(CMSampleBufferGetFormatDescription(sb));
}

static bool ask(const char *question, bool hevc, int w, int h, OSType fmt, CFStringRef key1, CFTypeRef value1, CFStringRef key2,
                const char *macId, bool macHardware)
{
  const void *keys[] = {key1, key2}, *values[] = {value1, kCFBooleanTrue};
  CFDictionaryRef spec = CFDictionaryCreate(NULL, keys, values, key2 ? 2 : 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  VTCompressionSessionRef s = NULL;
  Answer a = {0};
  char id[256] = "-";
  OSStatus submit = 0;
  bool hardware = false;
  const OSStatus created = VTCompressionSessionCreate(NULL, w, h, hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, spec, NULL, NULL,
                                                      answered, &a, &s);
  CFRelease(spec);
  if (!created) {
    CFTypeRef v = NULL;
    VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    set_num(s, kVTCompressionPropertyKey_AverageBitRate, 40e6, true);   // with too little, low latency leaves pictures out
    if (!VTSessionCopyProperty(s, kVTCompressionPropertyKey_EncoderID, NULL, &v)) text(v, id, sizeof id);
    if (v) CFRelease(v);
    v = NULL;
    VTSessionCopyProperty(s, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &v);
    hardware = v == kCFBooleanTrue;
    if (v) CFRelease(v);
    const void *force[] = {kVTEncodeFrameOptionKey_ForceKeyFrame}, *yes[] = {kCFBooleanTrue};
    CFDictionaryRef key = CFDictionaryCreate(NULL, force, yes, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (long i = 0; !submit && i < AskFrames; ++i) {
      CVPixelBufferRef frame = make_frame(w, h, fmt, (int)i);
      submit = frame ? VTCompressionSessionEncodeFrame(s, frame, CMTimeMake(i, 60), kCMTimeInvalid, i == 2 ? key : NULL, (void *)i, NULL) : -1;
      if (frame) CVPixelBufferRelease(frame);
    }
    CFRelease(key);
    if (!submit) submit = VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
    VTCompressionSessionInvalidate(s);   // no callback after this: the answer is this function's
    CFRelease(s);
  }
  const char *prefix = "paravirtualized:", *bare = strncmp(id, prefix, strlen(prefix)) ? id : id + strlen(prefix);
  const bool good = !created && !submit && !a.error && a.frames == AskFrames && a.keys == AskKeys && a.size.width == (w & ~1) && a.size.height == (h & ~1) &&
                    !strcmp(bare, macId) && (hardware || !macHardware);
  line("ask", "%s codec=%s %s: create=%d submit=%d frames=%d keys=0x%x error=%d size=%dx%d hw=%d encoder=%s", good ? "ok  " : "FAIL", hevc ? "hevc" : "avc",
       question, (int)created, (int)submit, a.frames, a.keys, a.error, a.size.width, a.size.height, hardware, id);
  return good;
}

// What the kernel's side says it refused, a line for each (machdep.piano_video_vt_state; a Mac has none).
static void refusals(void)
{
  size_t size = 0;
  if (sysctlbyname("machdep.piano_video_vt_state", NULL, &size, NULL, 0)) return;
  char *text = calloc(1, size + 1);
  if (text && !sysctlbyname("machdep.piano_video_vt_state", text, &size, NULL, 0))
    for (char *at = strtok(text, "\n"); at; at = strtok(NULL, "\n"))
      if (!strncmp(at, "encoder-refused ", 16)) line("kernel", "%s", at);
  free(text);
}

static int asks(void)
{
  const CFStringRef need = kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder,
                    want = kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder,
                    low = kVTVideoEncoderSpecification_EnableLowLatencyRateControl, name = kVTVideoEncoderSpecification_EncoderID;
  const OSType nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, full = kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
               p010 = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, bgra = kCVPixelFormatType_32BGRA;
  int good = 0, all = 0;
  for (int hevc = 0; hevc < 2; ++hevc) {
    const char *hw = hevc ? "com.apple.videotoolbox.videoencoder.ave.hevc" : "com.apple.videotoolbox.videoencoder.ave.avc";
    const char *rt = hevc ? "com.apple.videotoolbox.videoencoder.hevc.rtvc" : "com.apple.videotoolbox.videoencoder.h264.rtvc";
    CFStringRef hwName = CFStringCreateWithCString(NULL, hw, kCFStringEncodingASCII);
    const struct { const char *question; int w, h; OSType fmt; CFStringRef key1; CFTypeRef value1; CFStringRef key2; const char *id; bool hardware; } rows[] = {
      {"hardware required", 1920, 1080, nv12, need, kCFBooleanTrue, NULL, hw, true},
      {"hardware required, full range", 1920, 1080, full, need, kCFBooleanTrue, NULL, hw, true},
      {"hardware required, 10 bit", 1920, 1080, p010, need, kCFBooleanTrue, NULL, hw, true},
      {"hardware required, 3200x2136 BGRA", 3200, 2136, bgra, need, kCFBooleanTrue, NULL, hw, true},
      {"hardware required, 2800x1868", 2800, 1868, nv12, need, kCFBooleanTrue, NULL, hw, true},
      {"hardware required, 2560x1708", 2560, 1708, nv12, need, kCFBooleanTrue, NULL, hw, true},
      {"hardware required, 1400x934", 1400, 934, nv12, need, kCFBooleanTrue, NULL, hw, true},
      {"hardware required, 1401x935", 1401, 935, bgra, need, kCFBooleanTrue, NULL, hw, true},
      {"Apple's name of the encoder", 1920, 1080, nv12, name, hwName, NULL, hw, true},
      {"Apple's name, hardware required", 1920, 1080, nv12, name, hwName, need, hw, true},
      {"low latency", 1920, 1080, nv12, low, kCFBooleanTrue, NULL, rt, false},
      {"low latency, hardware required", 1920, 1080, nv12, low, kCFBooleanTrue, need, rt, false},
      {"low latency, hardware wanted, BGRA", 1920, 1080, bgra, low, kCFBooleanTrue, want, rt, false},
      {"low latency, 1400x934", 1400, 934, nv12, low, kCFBooleanTrue, NULL, rt, false},
    };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; ++i, ++all)
      good += ask(rows[i].question, hevc, rows[i].w, rows[i].h, rows[i].fmt, rows[i].key1, rows[i].value1, rows[i].key2, rows[i].id, rows[i].hardware);
    CFRelease(hwName);
  }
  if (good != all) refusals();
  line("result", "%s %d of %d asks answered as a Mac answers them", good == all ? "PASS" : "FAIL", good, all);
  return good == all ? 0 : 1;
}

int main(int argc, char **argv)
{
  if (argc == 2 && !strcmp(argv[1], "--asks")) return asks();
  if (argc > 1 && !strcmp(argv[1], "--list")) return list_encoders();
  return encode(argc, argv);
}
