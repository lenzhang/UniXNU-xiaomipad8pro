// SPDX-License-Identifier: GPL-2.0-or-later
// The link side of the external display's sound: what the sink's EDID says it plays, and who may use the stream (DpSoundClient.h).
// The states and the wait for the sound client before the stream stops follow yzddmr6/onepluspad-2pro-macos ce665d9c
// (drivers/soc/dp/DpOutput.h). There a client that does not answer within its time gives the link up; here the claim stays.
#pragma once
#include "DpEdid.h"
#include "DpSoundClient.h"

namespace pianodp {

// Whether the sink plays what the graph sends: two channels of linear PCM at 48 kHz. CTA-861's basic audio is that by definition,
// with or without audio descriptors. A sink whose descriptors name only compressed formats is not one. The sample size is no
// condition: a DisplayPort audio sample always has 24 bits, and a 16-bit sink drops the low ones.
// blocks: the base block and the extensions whose checksums were verified.
inline bool dpSoundUsable(const uint8_t *edid, size_t blocks)
{
  if (!edid || blocks > kEdidMaxBlocks) return false;
  for (size_t b = 1; b < blocks; ++b) {
    const uint8_t *cta = edid + b * kEdidBlockBytes;
    if (cta[0] != 2 || cta[1] < 2 || !edid_detail::edidChecksumOk(cta)) continue;
    if (cta[3] & 0x40) return true;
    const size_t end = cta[2];
    if (cta[1] < 3 || end < 4 || end > kEdidBlockBytes - 1) continue;
    for (size_t at = 4; at < end;) {
      const unsigned tag = cta[at] >> 5;
      const size_t length = cta[at++] & 31;
      if (!length || length > end - at) break;
      if (tag == 1)
        for (size_t s = at; s + 3 <= at + length; s += 3)
          if ((cta[s] >> 3 & 15) == 1 && (cta[s] & 7) && (cta[s + 1] & 4)) return true;
      at += length;
    }
  }
  return false;
}

// One stream's sound. The link's thread announces, services, drains and retires; the client claims, runs and releases. Env has
// lock(), unlock() and sleep(ms); Link has soundOn() and soundOff(), called on the link's thread with the link clocks running.
template <class Env, class Link> class DpSoundPort {
 public:
  explicit DpSoundPort(Env &env) : env_(env) {}

  void attach(const DpSoundClient &client)
  {
    env_.lock();
    client_ = client;
    env_.unlock();
    changed();
  }

  // The stream runs. The previous one was drained.
  void announce(uint64_t generation, bool usable, const pianodpd::Sink &sink)
  {
    env_.lock();
    generation_ = generation;
    sink_ = sink;
    usable_ = open_ = usable;
    returning_ = false;
    env_.unlock();
    changed();
  }

  // The link's thread, while the stream runs.
  void service(Link &link)
  {
    env_.lock();
    apply(link);
    env_.unlock();
  }

  // Before the stream, the link or a clock of either stops: no new claim, then the claim's end and the link's sound off. False: the
  // graph is not known to be closed yet. Nothing may be stopped then; call again. returning: the display stays (a mode change, its
  // sleep, a link that trains again), and with it the device, silent until the next stream or gone().
  bool drain(Link &link, unsigned ms, bool returning = false)
  {
    env_.lock();
    const bool told = open_ || returning_;
    returning_ = returning && open_;
    open_ = false;
    env_.unlock();
    if (told) changed();
    for (unsigned waited = 0;; waited += kPollMs) {
      env_.lock();
      apply(link);
      const bool done = !claim_ && !on_;
      env_.unlock();
      if (done || waited >= ms) return done;
      env_.sleep(kPollMs);
    }
  }

  // After all the stream goes on (a mode change that was not possible now).
  void resume()
  {
    env_.lock();
    open_ = generation_ && usable_;
    returning_ = false;
    env_.unlock();
    changed();
  }

  // The display went away without another stream.
  void gone()
  {
    env_.lock();
    const bool told = returning_;
    returning_ = false;
    env_.unlock();
    if (told) changed();
  }

  void retire()
  {
    env_.lock();
    if (!claim_ && !on_) generation_ = 0;
    open_ = false;
    env_.unlock();
  }

  DpSoundOffer offer()
  {
    env_.lock();
    DpSoundOffer o;
    if (open_) o = {generation_, false, sink_};
    else if (returning_) o = {0, true, sink_};
    env_.unlock();
    return o;
  }

  bool claim(uint64_t generation)
  {
    env_.lock();
    const bool ok = open_ && generation && generation == generation_ && !claim_ && !on_;
    if (ok) {
      claim_ = generation;
      want_ = failed_ = false;
    }
    env_.unlock();
    return ok;
  }

  DpSoundRun run(uint64_t generation, bool on)
  {
    env_.lock();
    DpSoundRun r = DpSoundPending;
    if (!generation || generation != claim_ || (on && (!open_ || failed_))) r = DpSoundRefused;
    else want_ = on;
    if (r == DpSoundPending && on_ == on) r = DpSoundDone;
    env_.unlock();
    return r;
  }

  void release(uint64_t generation)
  {
    env_.lock();
    if (generation && generation == claim_) {
      claim_ = 0;
      want_ = false;
    }
    env_.unlock();
  }

 private:
  static constexpr unsigned kPollMs = 2;

  void apply(Link &link)
  {
    if (want_ && !on_ && open_ && !failed_) {
      on_ = true;   // even half on it is undone
      if (!link.soundOn()) {
        failed_ = true;
        want_ = false;
      }
    }
    if (!want_ && on_ && link.soundOff()) on_ = false;
  }

  void changed()
  {
    env_.lock();
    const DpSoundClient c = client_;
    env_.unlock();
    if (c.changed) c.changed(c.context);
  }

  Env &env_;
  DpSoundClient client_{};
  pianodpd::Sink sink_{};
  uint64_t generation_ = 0, claim_ = 0;
  bool usable_ = false, open_ = false, returning_ = false, want_ = false, on_ = false, failed_ = false;
};

}  // namespace pianodp
