// SPDX-License-Identifier: GPL-2.0-or-later
// The external display's sound inside the kext (PianoAudioDisplay.cpp): what the DSP owner's loop in AudioDsp.cpp calls, and what
// PianoAudioDevice.cpp provides for the display's HAL device. Everything named display* below the rule runs on the owner's thread.
#pragma once
#include <stdint.h>
#include "../PianoDp/DpSoundClient.h"
#include "AudioPcm.h"

class IOService;

namespace pianoaudio {

// When the display's HAL device is there: while a stream carries sound, and through a mode change of the same sink, so what plays
// goes on. An unplug takes it away at once, and so does a graph the DSP refused: macOS then goes back to the Speaker.
class DisplayShown {
 public:
  enum Step { Nothing, Withdraw, Publish };
  static constexpr uint32_t kReturnMs = 3000;   // longer than PianoDp's own attempts to bring a changed mode up

  Step next(const pianodp::DpSoundOffer &o, uint64_t failed, uint32_t now)
  {
    const bool away = !o.generation && o.returning;
    if (away && !away_) since_ = now;
    away_ = away;
    const bool here = o.generation ? o.generation != failed : away && now - since_ < kReturnMs;
    if (shown_ && !(here && o.sink == sink_)) {
      shown_ = false;
      return Withdraw;
    }
    if (shown_ || !here || !o.generation) return Nothing;
    sink_ = o.sink;
    shown_ = true;
    return Publish;
  }
  void notPublished() { shown_ = false; }
  bool shown() const { return shown_; }
  bool away() const { return away_; }
  const pianodpd::Sink &sink() const { return sink_; }

 private:
  pianodpd::Sink sink_{};
  uint32_t since_ = 0;
  bool shown_ = false, away_ = false;
};

// wake: runs the owner's loop. send: one packet to the DSP, 0 when queued.
void displayStart(void (*wake)(), int (*send)(void *, const uint8_t *, uint32_t));
bool displayReceive(const uint8_t *packet, uint32_t bytes);   // true: it was the display's
bool displayWaiting();                                        // its command is out: no other plan may send one
// suspended: the system sleeps, nothing is started and what runs is closed. ready: the DSP takes commands. wire: no other command is
// out. Returns the microseconds until it needs another pass, UINT32_MAX: none before a wake.
uint32_t displayTick(uint32_t nowMs, bool suspended, bool ready, bool wire);
void displayDspDown(uint32_t nowMs);
bool displayIdle();                                           // no graph, no map and no claim on the link
void displayEnd();                                            // the owner's loop is over: nothing new; displayTick still closes

// PianoAudioDevice.cpp: the display as an IOAudio2Device beside the Speaker and the Mic, 48 kHz stereo, 24 bits at the top of 32.
// Null when it could not be published.
struct DisplayDevice {
  const PianoPcmTransport *transport;
  const char *uid, *name, *maker;
};
IOService *displayDevicePublish(const DisplayDevice &device);
// Its I/O has stopped on return.
void displayDeviceWithdraw(IOService *nub);

}  // namespace pianoaudio
