// SPDX-License-Identifier: GPL-2.0-or-later
// The external display's sound, the kext side: PianoDp's stream (../PianoDp/DpSoundClient.h) to a HAL device and to the DSP graph of
// AudioDisplay.h. Two threads: the DSP's owner (AudioDsp.cpp) runs the graph; one of its own publishes and withdraws the HAL device,
// because a withdrawal waits for the device's I/O. The device's engine writes the frames, the owner reads them.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <PianoDspMemory.h>
#include <PianoRam.h>
#include "AudioDisplay.h"
#include "AudioDisplayHost.h"
#include "AudioLog.h"
#include "AudioSession.h"

namespace pianoaudio {
namespace {

// The display's periods: a window of its own in PianoAudio's slice, past the built-in devices' buffers and before the audio PD's heap.
constexpr uint64_t kWindow = PIANO_DSP_MEMORY_AUDIO + 0x80000;
static_assert(kWindow >= PIANO_DSP_MEMORY_AUDIO + AUDIO_DMA_LPI_BYTES && kWindow >= PIANO_DSP_MEMORY_AUDIO + AUDIO_DMA_BYTES,
              "apart from the Speaker's and the Mic's buffers");
static_assert(kWindow + AUDIO_DP_DMA_BYTES <= PIANO_AUDIO_PD_HEAP && kWindow % 4096 == 0, "before the audio PD's heap");
static_assert(AUDIO_DP_SLOTS * AUDIO_DP_PERIOD_BYTES <= AUDIO_DP_DMA_BYTES);

AudioDisplay *gDisplay;       // both live for the boot
AudioDisplayFifo *gFifo;
void (*gWake)();
pianodp::DpSoundOps gLinkOps;
bool gLinkThere;              // gLinkOps is filled
uint32_t gWant, gEnded, gChanged, gStreaming;
uint64_t gFailed;             // the generation whose graph the DSP refused

pianodp::DpSoundOffer offer()
{
  return __atomic_load_n(&gLinkThere, __ATOMIC_ACQUIRE) ? gLinkOps.offer(gLinkOps.context) : pianodp::DpSoundOffer{};
}

void deviceChanged()
{
  __atomic_store_n(&gChanged, 1u, __ATOMIC_RELEASE);
  thread_wakeup((event_t)&gChanged);
}

// PianoDp's thread, or the one that found PianoDp.
void linkChanged(void *)
{
  deviceChanged();
  gWake();
}

// ------------------------------------------------------------------------------------------------------- the HAL device's transport
void running(void *, int output, int)
{
  if (output) audio_display_fifo_restart(gFifo);
  __atomic_store_n(&gWant, output ? 1u : 0u, __ATOMIC_RELEASE);
  gWake();
}
// The display's periods are int32 pairs; the transport's type is the built-in devices'.
uint32_t play(void *, const int16_t *stereo, uint32_t frames)
{
  return audio_display_fifo_write(gFifo, reinterpret_cast<const int32_t *>(stereo), frames);
}
const PianoPcmTransport kTransport = {"displayport", nullptr, AUDIO_DP_OUTPUT_LATENCY, 0, running, play, nullptr, nullptr, nullptr, nullptr};

IOService *publishDevice(const pianodpd::Sink &sink)
{
  char maker[4], uid[24];
  for (unsigned i = 0; i < 3; ++i) {
    const unsigned letter = sink.manufacturer >> (10 - 5 * i) & 31;
    maker[i] = letter >= 1 && letter <= 26 ? char('@' + letter) : '-';
  }
  maker[3] = 0;
  // The same for each plug of one display, so macOS finds what was chosen for it.
  snprintf(uid, sizeof uid, "%s-%04x-%08x", maker, sink.product, sink.serial);
  return displayDevicePublish({&kTransport, uid, *sink.name.text ? sink.name.text : "DisplayPort", maker});
}

void deviceThread(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-audio-display");
  DisplayShown shown;
  IOService *nub = nullptr;
  const char *said = "";
  for (;;) {
    pianodp::DpSoundOffer o = offer();
    if (__atomic_load_n(&gEnded, __ATOMIC_ACQUIRE)) o = {};
    // The family's classes are linked once macOS is up (PianoAudioDevice.cpp).
    const bool possible = piano_audio_devices_stage() >= 4;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    DisplayShown::Step step = DisplayShown::Nothing;
    if (possible) step = shown.next(o, __atomic_load_n(&gFailed, __ATOMIC_ACQUIRE), uint32_t(ns / 1000000));
    if (step == DisplayShown::Withdraw) {
      displayDeviceWithdraw(nub);
      nub = nullptr;
      piano_audio_log("display: the sound device is withdrawn");
      continue;
    }
    bool again = !possible && o.generation;
    if (step == DisplayShown::Publish) {
      nub = publishDevice(shown.sink());
      if (nub) {
        piano_audio_log("display: a sound device for stream %llu (%s)", (unsigned long long)o.generation,
                        *shown.sink().name.text ? shown.sink().name.text : "no name");
      } else {
        shown.notPublished();
        again = true;
      }
    }
    const char *say = !nub ? "no display with sound" : __atomic_load_n(&gStreaming, __ATOMIC_ACQUIRE) ? "playing" : "ready";
    if (say != said) piano_audio_set_property("piano-audio-display", said = say);
    if (again || shown.away()) assert_wait_timeout((event_t)&gChanged, THREAD_UNINT, 500, kMillisecondScale);
    else assert_wait((event_t)&gChanged, THREAD_UNINT);
    if (__atomic_exchange_n(&gChanged, 0u, __ATOMIC_ACQ_REL)) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
  }
}

// ------------------------------------------------------------------------------------------------------------- the graph's hardware
int link(void *, uint64_t generation, int on)
{
  switch (gLinkOps.run(gLinkOps.context, generation, on != 0)) {
    case pianodp::DpSoundPending: return ArLocalPending;
    case pianodp::DpSoundRefused: return -1;
    case pianodp::DpSoundDone: break;
  }
  if (on) audio_display_fifo_restart(gFifo);   // what was queued while the graph came up is late
  return 0;
}

void release(void *, uint64_t generation)
{
  piano_audio_log("display: stream %llu let go: periods sent %u returned %u short %u, frames dropped %u repeated %u refused %u",
                  (unsigned long long)generation, gDisplay->sent, gDisplay->returned, gDisplay->short_periods, gFifo->dropped,
                  gFifo->repeated, gFifo->refused);
  gLinkOps.release(gLinkOps.context, generation);
}

uint8_t *mapWindow()
{
  const char *why = "it does not map";
  if (pianoram::firmwareReserved(kWindow, AUDIO_DP_DMA_BYTES, pianoram::managedPageNumber, nullptr, &why)) {
    IODeviceMemory *memory = IODeviceMemory::withRange(kWindow, AUDIO_DP_DMA_BYTES);
    IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
    OSSafeReleaseNULL(memory);
    if (map) {   // for the boot
      auto *at = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
      for (uint32_t i = 0; i < AUDIO_DP_DMA_BYTES / 8; ++i) reinterpret_cast<volatile uint64_t *>(at)[i] = 0;
      __asm__ volatile("dsb sy" ::: "memory");
      return at;
    }
  }
  piano_audio_log("display: no sound: the period buffer at %#llx: %s", (unsigned long long)kWindow, why);
  return nullptr;
}

bool linkFound(void *, void *, IOService *service, IONotifier *)
{
  if (gLinkThere) return true;
  pianodp::DpSoundClient client;
  client.changed = linkChanged;
  if (service->callPlatformFunction(pianodp::kSoundFunction, false, &client, &gLinkOps, nullptr, nullptr) != kIOReturnSuccess)
    return true;
  service->retain();   // for the boot
  __atomic_store_n(&gLinkThere, true, __ATOMIC_RELEASE);
  linkChanged(nullptr);
  return true;
}

}  // namespace

void displayStart(void (*wake)(), int (*send)(void *, const uint8_t *, uint32_t))
{
  if (gDisplay) return;
  AudioDisplayOps ops = {};
  ops.dma = mapWindow();
  if (!ops.dma) return;
  ops.dma_phys = kWindow;
  ops.send = send;
  ops.offer = [](void *) { return offer().generation; };
  ops.claim = [](void *, uint64_t generation) { return gLinkOps.claim(gLinkOps.context, generation) ? 1 : 0; };
  ops.link = link;
  ops.release = release;
  ops.pull = [](void *, int32_t *stereo, uint32_t frames) { return audio_display_fifo_read(gFifo, stereo, frames); };
  ops.publish = [](void *) { __asm__ volatile("dsb sy" ::: "memory"); };
  ops.log = [](void *, const char *line) { piano_audio_log("%s", line); };
  gWake = wake;
  gFifo = static_cast<AudioDisplayFifo *>(IOMallocData(sizeof *gFifo));
  AudioDisplay *display = gFifo ? IOMallocType(AudioDisplay) : nullptr;
  thread_t thread = nullptr;
  if (!display || kernel_thread_start(deviceThread, nullptr, &thread) != KERN_SUCCESS) {
    piano_audio_log("display: no sound: no memory or thread");
    if (display) IOFreeType(display, AudioDisplay);
    if (gFifo) IOFreeData(gFifo, sizeof *gFifo);
    gFifo = nullptr;
    return;
  }
  thread_deallocate(thread);
  bzero(gFifo, sizeof *gFifo);
  audio_display_init(display, &ops);
  gDisplay = display;
  OSDictionary *match = IOService::serviceMatching(pianodp::kSoundServiceClass);
  if (!match || !IOService::addMatchingNotification(gIOFirstPublishNotification, match, linkFound, nullptr))
    piano_audio_log("display: no sound: PianoDp cannot be looked for");
  OSSafeReleaseNULL(match);
}

bool displayReceive(const uint8_t *packet, uint32_t bytes) { return gDisplay && audio_display_receive(gDisplay, packet, bytes); }
bool displayWaiting() { return gDisplay && audio_display_waiting(gDisplay); }
bool displayIdle() { return !gDisplay || (audio_display_idle(gDisplay) && !gDisplay->handle); }

uint32_t displayTick(uint32_t nowMs, bool suspended, bool ready, bool wire)
{
  if (!gDisplay) return UINT32_MAX;
  const bool want = __atomic_load_n(&gWant, __ATOMIC_ACQUIRE) && !suspended && !__atomic_load_n(&gEnded, __ATOMIC_ACQUIRE);
  const uint32_t ms = audio_display_tick(gDisplay, nowMs, want, ready, wire);
  const uint64_t failed = gDisplay->failed_generation;
  const uint32_t streaming = gDisplay->streaming ? 1u : 0u;
  if ((failed && failed != gFailed) || streaming != gStreaming) {
    if (failed) __atomic_store_n(&gFailed, failed, __ATOMIC_RELEASE);
    __atomic_store_n(&gStreaming, streaming, __ATOMIC_RELEASE);
    deviceChanged();
  }
  if (displayIdle()) {
    const uint64_t offered = want ? offer().generation : 0;
    if (!offered || offered == failed) return UINT32_MAX;   // the device, the link and a wake each call for the next pass
  }
  return ms * 1000u;
}

void displayDspDown(uint32_t nowMs)
{
  if (gDisplay) audio_display_dsp_down(gDisplay, nowMs);
}

void displayEnd()
{
  if (!gDisplay) return;
  __atomic_store_n(&gEnded, 1u, __ATOMIC_RELEASE);
  deviceChanged();
}

}  // namespace pianoaudio
