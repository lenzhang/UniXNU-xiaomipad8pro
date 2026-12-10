// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <sys/resource.h>
#include <sys/sysctl.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "VideoHw.h"

namespace {
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr auto kProgressTimeout = 15s;
constexpr unsigned kCredits = 8;
constexpr unsigned kMaxStreams = 8;

struct Clip {
  std::vector<CMSampleBufferRef> samples;
  CMVideoFormatDescriptionRef format = nullptr;  // borrowed from the first sample
  CMTime period = kCMTimeInvalid;
  OSType pixels = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
  const char *codec = "AVC";
  Clip() = default;
  Clip(const Clip &) = delete;
  Clip &operator=(const Clip &) = delete;
  ~Clip() { for (auto sample : samples) CFRelease(sample); }
};

bool load(const char *path, Clip &clip)
{
  NSString *name = [NSString stringWithUTF8String:path];
  if (!name) return false;
  auto asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:name] options:nil];
  auto tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
  if (tracks.count != 1 || tracks[0].nominalFrameRate < 29.7 || tracks[0].nominalFrameRate > 30.3) return false;
  auto reader = [[AVAssetReader alloc] initWithAsset:asset error:nullptr];
  auto output = [[AVAssetReaderTrackOutput alloc] initWithTrack:tracks[0] outputSettings:nil];
  output.alwaysCopiesSampleData = NO;
  if (!reader || ![reader canAddOutput:output]) return false;
  [reader addOutput:output];
  if (![reader startReading]) return false;
  CMTime earliest = kCMTimePositiveInfinity, end = kCMTimeNegativeInfinity;
  while (auto sample = [output copyNextSampleBuffer]) {
    if (!CMSampleBufferGetDataBuffer(sample)) { CFRelease(sample); continue; }
    clip.samples.push_back(sample);
    const auto format = CMSampleBufferGetFormatDescription(sample);
    if (!clip.format) clip.format = format;
    const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample), duration = CMSampleBufferGetDuration(sample);
    if (!format || !CFEqual(format, clip.format) || CMSampleBufferGetNumSamples(sample) != 1 ||
        !CMTIME_IS_NUMERIC(pts) || !CMTIME_IS_NUMERIC(duration) || duration.value <= 0) return false;
    if (CMTimeCompare(pts, earliest) < 0) earliest = pts;
    const auto after = CMTimeAdd(pts, duration);
    if (CMTimeCompare(after, end) > 0) end = after;
  }
  if (reader.status != AVAssetReaderStatusCompleted || clip.samples.empty()) return false;
  const auto dims = CMVideoFormatDescriptionGetDimensions(clip.format);
  if (dims.width != 3840 || dims.height != 2160) return false;
  const auto attachments = CMSampleBufferGetSampleAttachmentsArray(clip.samples.front(), false);
  if (attachments && CFArrayGetCount(attachments)) {
    const auto first = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(attachments, 0));
    if (CFDictionaryGetValue(first, kCMSampleAttachmentKey_NotSync) == kCFBooleanTrue) return false;
  }
  clip.period = CMTimeSubtract(end, earliest);
  const auto fourcc = CMFormatDescriptionGetMediaSubType(clip.format);
  if (fourcc == kCMVideoCodecType_H264) return true;
  if (fourcc != kCMVideoCodecType_HEVC) return false;
  const auto extensions = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(clip.format);
  NSData *hvcc = extensions[(__bridge NSString *)kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms][@"hvcC"];
  if (![hvcc isKindOfClass:[NSData class]] || hvcc.length < 19) return false;
  // HEVCDecoderConfigurationRecord bitDepthLumaMinus8.
  const unsigned depth = 8 + (static_cast<const uint8_t *>(hvcc.bytes)[17] & 7);
  if (depth != 8 && depth != 10) return false;
  if (depth == 10) clip.pixels = kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
  clip.codec = depth == 10 ? "HEVC-Main10" : "HEVC-Main";
  return true;
}

CFStringRef vtKey(const char *name)
{
  const auto symbol = static_cast<const CFStringRef *>(dlsym(RTLD_DEFAULT, name));
  return symbol ? *symbol : nullptr;
}

NSDictionary *specification(bool tablet)
{
  NSMutableDictionary *spec = [@{(__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES} mutableCopy];
  if (tablet) {
    const auto require = vtKey("kVTVideoDecoderSpecification_RequireParavirtualizedDecoder");
    const auto allow = vtKey("kVTVideoDecoderSpecification_AllowParavirtualizedDecoder");
    if (!require || !allow) return nil;
    spec[(__bridge NSString *)require] = @YES;
    spec[(__bridge NSString *)allow] = @YES;
  }
  return spec;
}

enum class Phase { Create, Property, Ready, Decode, Finish, Drain, Drained, Invalidate, Closed };

const char *phaseName(Phase phase)
{
  constexpr const char *names[] = {"create", "hardware-property", "ready", "decode", "finish", "callbacks",
                                   "drained", "invalidate", "closed"};
  return names[unsigned(phase)];
}

struct Result {
  std::mutex lock;
  std::condition_variable changed;
  std::array<uintptr_t, kCredits> tokens{};
  unsigned pending = 0, submitted = 0, frames = 0, errors = 0;
  OSStatus firstError = 0;
  Phase phase = Phase::Create, errorPhase = Phase::Create, timeoutPhase = Phase::Create;
  Clock::time_point progress = Clock::now();
  bool hardware = false, timedOut = false;
  double elapsed = 0;

  // All mutable result fields, including the per-frame callback ledger, are
  // protected by lock. Never hold it across a VideoToolbox call.
  void fail(OSStatus status) {
    if (!errors) { firstError = status; errorPhase = phase; }
    ++errors;
  }
  void advance(Phase next) {
    phase = next;
    progress = Clock::now();
  }
  uintptr_t beginFrame() {
    const auto token = uintptr_t(++submitted);
    *std::find(tokens.begin(), tokens.end(), 0) = token;
    ++pending;
    progress = Clock::now();
    return token;
  }
  bool endFrame(uintptr_t token) {
    const auto entry = std::find(tokens.begin(), tokens.end(), token);
    if (!token || entry == tokens.end()) return false;
    *entry = 0;
    --pending;
    progress = Clock::now();
    return true;
  }
};

void output(void *ref, void *source, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image, CMTime, CMTime)
{
  auto &result = *static_cast<Result *>(ref);
  std::lock_guard guard(result.lock);
  const bool tracked = result.endFrame(reinterpret_cast<uintptr_t>(source));
  if (!tracked || status || !image || (flags & kVTDecodeInfo_FrameDropped))
    result.fail(status ? status : kVTVideoDecoderBadDataErr);
  else ++result.frames;
  result.changed.notify_one();
}

struct Run {
  std::mutex lock;
  std::condition_variable changed;
  bool start = false, close = false;
  Clock::time_point began;
};

// A worker can stall inside VT with no public cancellation or timeout. Its
// result remains readable even if it never reaches the next barrier.
bool allReached(std::array<Result, kMaxStreams> &results, unsigned streams, Phase target, Clock::time_point now,
                Clock::time_point since = {})
{
  bool reached = true;
  for (unsigned i = 0; i < streams; ++i) {
    auto &r = results[i];
    std::lock_guard guard(r.lock);
    if (r.phase >= target || r.timedOut) continue;
    if (now - std::max(r.progress, since) >= kProgressTimeout) {
      r.timedOut = true;
      r.timeoutPhase = r.phase;
      r.fail(kVTVideoDecoderMalfunctionErr);
      if (target == Phase::Drained) r.elapsed = std::chrono::duration<double>(now - since).count();
      r.changed.notify_one();
    } else reached = false;
  }
  return reached;
}

bool submit(VTDecompressionSessionRef session, CMSampleBufferRef sample, CMTime offset, Result &result)
{
  CMSampleTimingInfo timing;
  auto rc = CMSampleBufferGetSampleTimingInfo(sample, 0, &timing);
  CMSampleBufferRef timed = nullptr;
  if (!rc) {
    timing.presentationTimeStamp = CMTimeAdd(timing.presentationTimeStamp, offset);
    if (CMTIME_IS_NUMERIC(timing.decodeTimeStamp)) timing.decodeTimeStamp = CMTimeAdd(timing.decodeTimeStamp, offset);
    rc = CMSampleBufferCreateCopyWithNewTiming(kCFAllocatorDefault, sample, 1, &timing, &timed);
  }
  std::unique_lock lock(result.lock);
  if (rc || !timed) {
    if (timed) CFRelease(timed);
    result.fail(rc ? rc : kVTVideoDecoderBadDataErr);
    return false;
  }
  result.changed.wait(lock, [&] { return result.pending < kCredits || result.errors; });
  if (result.errors) { CFRelease(timed); return false; }
  const uintptr_t token = result.beginFrame();
  lock.unlock();
  rc = VTDecompressionSessionDecodeFrame(session, timed, kVTDecodeFrame_EnableAsynchronousDecompression,
                                         reinterpret_cast<void *>(token), nullptr);
  CFRelease(timed);
  lock.lock();
  result.progress = Clock::now();
  if (rc && result.endFrame(token)) result.fail(rc);
  return result.errors == 0;
}

void drain(VTDecompressionSessionRef session, Result &result)
{
  std::unique_lock lock(result.lock);
  if (!result.errors) {
    result.advance(Phase::Finish);
    lock.unlock();
    const auto finish = VTDecompressionSessionFinishDelayedFrames(session);
    lock.lock();
    if (finish) result.fail(finish);
  }
  if (result.timedOut) return;
  // Public WaitForAsynchronousFrames can wait forever after a failed Finish.
  // Join our own accepted callbacks, with the same progress bound as Decode.
  result.advance(Phase::Drain);
  result.changed.wait(lock, [&] { return !result.pending || result.timedOut; });
}

void decode(const Clip &clip, NSDictionary *spec, unsigned loops, Result &result, Run &run)
{
  @autoreleasepool {
    NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(clip.pixels),
                            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}};
    VTDecompressionOutputCallbackRecord callback{output, &result};
    VTDecompressionSessionRef session = nullptr;
    const auto create = VTDecompressionSessionCreate(kCFAllocatorDefault, clip.format, (__bridge CFDictionaryRef)spec,
                                                      (__bridge CFDictionaryRef)attrs, &callback, &session);
    std::unique_lock resultLock(result.lock);
    CFTypeRef hardware = nullptr;
    if (!create && session && !result.timedOut) {
      result.advance(Phase::Property);
      resultLock.unlock();
      const auto rc = VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                            kCFAllocatorDefault, &hardware);
      resultLock.lock();
      result.hardware = !rc && hardware && CFEqual(hardware, kCFBooleanTrue);
      if (hardware) CFRelease(hardware);
    }
    if (!result.hardware) result.fail(create ? create : kVTCouldNotFindVideoDecoderErr);
    result.advance(Phase::Ready);
    resultLock.unlock();
    {
      std::unique_lock lock(run.lock);
      run.changed.wait(lock, [&] { return run.start; });
    }
    resultLock.lock();
    const bool active = result.hardware && !result.errors;
    if (active) result.advance(Phase::Decode);
    resultLock.unlock();
    if (active) {
      bool ok = true;
      for (unsigned i = 0; i < loops && ok; ++i) {
        const CMTime offset = CMTimeMultiply(clip.period, int32_t(i));
        for (auto sample : clip.samples)
          if (!(ok = submit(session, sample, offset, result))) break;
      }
      drain(session, result);
    }
    resultLock.lock();
    if (!result.timedOut) result.elapsed = std::chrono::duration<double>(Clock::now() - run.began).count();
    result.advance(Phase::Drained);
    resultLock.unlock();
    {
      // Keep every session open through the last load sample.
      std::unique_lock lock(run.lock);
      run.changed.wait(lock, [&] { return run.close; });
    }
    resultLock.lock();
    if (result.timedOut) return; // Coordinator exits the process with these callbacks still live.
    if (session) {
      result.advance(Phase::Invalidate);
      resultLock.unlock();
      VTDecompressionSessionInvalidate(session);
      CFRelease(session);
      resultLock.lock();
    }
    result.advance(Phase::Closed);
  }
}

std::string readState(const char *name)
{
  char buffer[8192] = {};
  size_t bytes = sizeof buffer - 1;
  return sysctlbyname(name, buffer, &bytes, nullptr, 0) == 0 ? std::string(buffer) : std::string();
}

long long field(const std::string &state, const char *name)
{
  std::istringstream fields(state);
  std::string key;
  while (fields >> key) {
    if (key == name) {
      long long number = -1;
      return fields >> number ? number : -1;
    }
  }
  return -1;
}

constexpr const char *kCounters[] = {"errors", "refused-iova", "refused-load", "declined-envelope", "latch-failed", "corner-failed"};
constexpr const char *kLoad[] = {"native-live", "concurrent-high-water", "clock-opp", "iova-high-used-mib",
                               "iova-low-used-mib", "iova-pixel-used-mib", "arena-active-bytes"};
constexpr unsigned kVtLoadFields = 3;
constexpr const char *kVtState = "machdep.piano_video_vt_state";
constexpr const char *kDirectState = "machdep.piano_video_direct_state";

double cpuTime()
{
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage)) return -1;
  return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec + (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

host_cpu_load_info_data_t cpuLoad()
{
  host_cpu_load_info_data_t load{};
  mach_msg_type_number_t size = HOST_CPU_LOAD_INFO_COUNT;
  const auto host = mach_host_self();
  (void)host_statistics(host, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&load), &size);
  mach_port_deallocate(mach_task_self(), host);
  return load;
}

double systemCpu(const host_cpu_load_info_data_t &before, const host_cpu_load_info_data_t &after)
{
  unsigned total = 0;
  for (unsigned i = 0; i < CPU_STATE_MAX; ++i) total += after.cpu_ticks[i] - before.cpu_ticks[i];
  const unsigned idle = after.cpu_ticks[CPU_STATE_IDLE] - before.cpu_ticks[CPU_STATE_IDLE];
  return total ? 100.0 * (total - idle) / total : -1;
}

int runBenchmark(const std::vector<const char *> &paths, unsigned streams, unsigned loops, bool tablet)
{
  NSDictionary *spec = specification(tablet);
  if (!spec) { std::fprintf(stderr, "VideoToolbox paravirtual decoder keys unavailable\n"); return 1; }
  std::vector<Clip> clips(paths.size());
  for (unsigned i = 0; i < paths.size(); ++i) {
    if (!load(paths[i], clips[i])) {
      std::fprintf(stderr, "Need a 3840x2160 30 fps AVC or HEVC clip starting at a sync sample: %s\n", paths[i]);
      return 1;
    }
  }
  const auto baseline = tablet ? readState(kVtState) : std::string();
  if (tablet && (baseline.empty() || readState(kDirectState).empty())) {
    std::fprintf(stderr, "PianoVideo state sysctls unavailable on this machine\n");
    return 1;
  }
  Run run;
  std::array<Result, kMaxStreams> results;
  std::vector<std::thread> threads;
  for (unsigned i = 0; i < streams; ++i)
    threads.emplace_back([&, i] { decode(clips[i % clips.size()], spec, loops, results[i], run); });

  long long peak[std::size(kLoad)];
  std::fill(std::begin(peak), std::end(peak), -1);
  while (!allReached(results, streams, Phase::Ready, Clock::now())) std::this_thread::sleep_for(100ms);
  const double cpuBefore = cpuTime();
  const auto loadBefore = cpuLoad();
  {
    std::lock_guard lock(run.lock);
    run.began = Clock::now();
    run.start = true;
    run.changed.notify_all();
  }
  for (;;) {
    const bool done = allReached(results, streams, Phase::Drained, Clock::now(), run.began);
    if (tablet) {
      const auto vt = readState(kVtState), direct = readState(kDirectState);
      for (unsigned i = 0; i < std::size(kLoad); ++i)
        peak[i] = std::max(peak[i], field(i < kVtLoadFields ? vt : direct, kLoad[i]));
    }
    if (done) break;
    std::this_thread::sleep_for(100ms);
  }
  const double cpuAfter = cpuTime();
  const auto loadAfter = cpuLoad();
  const auto closeBegan = Clock::now();
  {
    std::lock_guard lock(run.lock);
    run.close = true;
    run.changed.notify_all();
  }
  while (!allReached(results, streams, Phase::Closed, Clock::now(), closeBegan)) std::this_thread::sleep_for(100ms);

  bool ok = true, timedOut = false;
  unsigned frames = 0, errors = 0;
  double elapsed = 0;
  for (unsigned i = 0; i < streams; ++i) {
    auto &r = results[i];
    std::lock_guard guard(r.lock);
    const auto &clip = clips[i % clips.size()];
    const double fps = r.elapsed > 0 ? r.frames / r.elapsed : 0;
    std::printf("stream %u %s hardware %u submitted %u frames %u errors %u first-status %d fps %.2f pending %u "
                "error-phase %s timeout-phase %s\n",
                i + 1, clip.codec, unsigned(r.hardware), r.submitted, r.frames, r.errors, int(r.firstError), fps, r.pending,
                r.errors ? phaseName(r.errorPhase) : "-", r.timedOut ? phaseName(r.timeoutPhase) : "-");
    ok = ok && r.hardware && !r.errors && r.frames == clip.samples.size() * loops && fps >= 29.7;
    timedOut |= r.timedOut;
    frames += r.frames;
    errors += r.errors;
    elapsed = std::max(elapsed, r.elapsed);
  }
  if (tablet) {
    for (unsigned i = 0; i < std::size(kLoad); ++i) std::printf("%s %lld\n", kLoad[i], peak[i]);
    constexpr unsigned min420 = 2, min533 = 4;
    const auto opp = peak[2];
    const unsigned minimum = streams == kMaxStreams ? min533 : min420;
    ok = ok && std::all_of(std::begin(peak), std::end(peak), [](long long value) { return value >= 0; }) &&
         peak[0] >= streams && peak[1] >= streams && opp >= minimum &&
         opp < pianovideo::kOppCount && peak[5] > 0;
    if (opp >= 0 && opp < pianovideo::kOppCount) std::printf("clock-mhz %u\n", pianovideo::kOppMHz[opp]);
    const auto after = readState(kVtState);
    for (auto counter : kCounters) {
      const auto beforeValue = field(baseline, counter), afterValue = field(after, counter);
      const auto delta = beforeValue < 0 || afterValue < beforeValue ? -1 : afterValue - beforeValue;
      std::printf("%s-delta %lld\n", counter, delta);
      ok = ok && delta == 0;
    }
  } else {
    std::puts("PianoVideo counters unavailable in host mode");
  }
  const double cpu = cpuBefore >= 0 && cpuAfter >= cpuBefore && elapsed > 0 ? 100.0 * (cpuAfter - cpuBefore) / elapsed : -1;
  const double aggregate = elapsed > 0 ? frames / elapsed : 0;
  ok = ok && aggregate >= 29.7 * streams;
  std::printf("streams %u aggregate-fps %.2f decode-errors %u client-cpu-pct %.2f system-cpu-pct %.2f elapsed %.3f %s\n",
              streams, aggregate, errors, cpu, systemCpu(loadBefore, loadAfter), elapsed,
              ok ? "PASS" : "FAIL");
  if (timedOut) {
    // A blocked VT call may still use the stack-owned inputs and callback
    // context. End the process after printing the results without unwinding it.
    std::fflush(stdout);
    std::_Exit(1);
  }
  for (auto &thread : threads) thread.join();
  return ok ? 0 : 1;
}
} // namespace

int main(int argc, char **argv)
{
  @autoreleasepool {
    bool tablet = false;
    unsigned streams = 6, loops = 10;
    std::vector<const char *> paths;
    for (int i = 1; i < argc; ++i) {
      if (!std::strcmp(argv[i], "--tablet")) tablet = true;
      else if ((!std::strcmp(argv[i], "--streams") || !std::strcmp(argv[i], "--loops")) && i + 1 < argc) {
        const bool count = !std::strcmp(argv[i++], "--streams");
        char *end = nullptr;
        const auto value = std::strtoul(argv[i], &end, 10);
        if (!value || *end || value > 100) return 2;
        (count ? streams : loops) = unsigned(value);
      } else if (argv[i][0] != '-') paths.push_back(argv[i]);
      else { paths.clear(); break; }
    }
    if (paths.empty() || paths.size() > streams || (streams != 6 && streams != kMaxStreams)) {
      std::fprintf(stderr, "usage: %s [--tablet] [--streams 6|8] [--loops N] 4K30.mov [4K30.mp4 ...]\n", argv[0]);
      return 2;
    }
    return runBenchmark(paths, streams, loops, tablet);
  }
}
