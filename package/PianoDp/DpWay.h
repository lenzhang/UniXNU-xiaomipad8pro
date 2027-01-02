// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright (c) 2027 Leo Zhang. */
// The way of an external display from the plug to the picture (W-652): each step with its time, what the next one waits for, and why it
// ended. machdep.piano_dp_state shows it, and the log has one line per step, only when a step is new. Read by people, never by a decision.
// Portable, no I/O and no allocation (host tests in tests/dp_host.cpp). The owner serializes every call with its port lock.
//
// What the USB-C port's firmware tells is the notification of PMIC GLINK owner 0x800c: which mode (SVID), which pin assignment, HPD. The
// discovery and the entry of the mode are its own and are not told; its UCSI status says what the partner is (partner()).
// Of the display's EDID only the size and the number of modes: no name and no serial number.
#pragma once
#include <stdint.h>
#include "DpPort.h"
#include "DpAuxEngine.h"
#include "PianoObserve.h"
#include "Ucsi.h"

namespace pianodp {

class DpWay {
 public:
  static constexpr unsigned kSteps = unsigned(DpStep::Count);

  // ---- PianoPower's notification, as it arrives
  void notified(const PortEvent &e, uint64_t ms)
  {
    if (!e.valid) { ++invalid_; return; }
    if (e.port != 0) return;
    ++told_;
    const bool plugged = e.mux != kMuxNone, was = now_.mux != kMuxNone;
    const bool mode = e.dp && plugged, hadMode = now_.dp && was;
    if (plugged && !was) { begin(ms); reach(DpStep::Plug, ms); }
    if (mode && !hadMode) reach(DpStep::Mode, ms);
    if (!mode && hadMode) end(plugged ? "the firmware left DisplayPort mode" : "unplugged", ms, DpStep::Mode);
    else if (!plugged && was) end("unplugged", ms, DpStep::Plug);
    const bool hpd = mode && e.hpd, hadHpd = hadMode && now_.hpd;
    if (hpd && !hadHpd) reach(DpStep::Hpd, ms);
    if (!hpd && hadHpd && mode) end("the display took HPD back", ms, DpStep::Hpd);
    if (hpd && e.irq) ++irqs_;
    now_ = e;
    if (!plugged) gone_ = true;
  }

  // ---- PianoDp's worker. TURN is the way the work belongs to: what comes late for an older one is dropped.
  uint32_t turn() const { return turn_; }
  void policy(uint32_t turn, const char *why, uint64_t ms)   // null: nothing of ours keeps the display off
  {
    if (!here(turn)) return;
    policy_ = why;
    if (why) ended(turn, why, ms);
  }
  // The engine's progress inside one discovery.
  void step(uint32_t turn, DpStep s, uint64_t ms) { if (here(turn)) reach(s, ms); }
  void discovered(uint32_t turn, DpDiscoveryStatus status, const DpDiscovery &d, const char *routeFailure, uint64_t ms)
  {
    if (status == DpDiscoveryStatus::Ignored || !here(turn)) return;
    if (status == DpDiscoveryStatus::Disconnected) { ended(turn, "our side closed the link", ms); return; }
    ++tries_;
    revision_ = d.caps.revision; sinkLanes_ = d.caps.maxLanes; sinkRateKhz_ = d.caps.maxRateKhz; capsRetries_ = d.capsRetries;
    edidBytes_ = uint32_t(d.edidLength); modes_ = uint32_t(d.modes.count);
    nativeWidth_ = d.modes.nativeWidth; nativeHeight_ = d.modes.nativeHeight;
    lanes_ = d.training.link.lanes; rateKhz_ = d.training.link.rateKhz; attempts_ = d.training.attempts;
    auxStatus_ = d.training.auxStatus;
    switch (status) {
    case DpDiscoveryStatus::Trained: reach(DpStep::Link, ms); break;
    case DpDiscoveryStatus::Probed: hold(DpStep::Link, "only read (machdep.piano_usbc.dp=1)", ms); break;
    case DpDiscoveryStatus::RouteError: hold(DpStep::Route, routeFailure ? routeFailure : "the port's PHY or switch did not follow", ms); break;
    case DpDiscoveryStatus::CapsError: hold(DpStep::Aux, auxWhy(d.training.auxStatus), ms); break;
    case DpDiscoveryStatus::TopologyError: hold(DpStep::Edid, d.training.auxStatus == DpAuxStatus::Ack ? "an adapter or a dock that has no display" : auxWhy(d.training.auxStatus), ms); break;
    case DpDiscoveryStatus::EdidError: hold(DpStep::Edid, edidWhy(d), ms); break;
    case DpDiscoveryStatus::TrainError: hold(DpStep::Link, trainWhy(d.training.status), ms); break;
    case DpDiscoveryStatus::HpdLost: hold(DpStep::Aux, "the port changed meanwhile", ms); break;
    default: break;
    }
  }
  void refused(uint32_t turn, const char *why, uint64_t ms) { if (here(turn)) hold(DpStep::Mainlink, why, ms); }
  void running(uint32_t turn, unsigned width, unsigned height, unsigned hz, uint64_t ms)
  {
    if (!here(turn)) return;
    width_ = width; height_ = height; hz_ = hz;
    at_[unsigned(DpStep::Frames)] = 0;
    at_[unsigned(DpStep::Mainlink)] = 0;
    reach(DpStep::Mainlink, ms);
  }
  void frame(uint32_t turn, uint64_t ms) { if (here(turn) && reached(DpStep::Mainlink)) reach(DpStep::Frames, ms); }
  // A resolution macOS asked for, and RESULT: a display that is black after it, or stays when its cable is gone, begins here (W-658).
  void chose(unsigned width, unsigned height, unsigned hz, const char *result, uint64_t ms)
  {
    ++choices_;
    choiceWidth_ = width; choiceHeight_ = height; choiceHz_ = hz;
    choice_ = result; choiceMs_ = ms;
  }
  // The link, or the work towards it, ended from our side. WHY stays what it waits for until the work begins anew.
  void ended(uint32_t turn, const char *why, uint64_t ms)
  {
    if (!here(turn) || at() <= DpStep::Hpd) return;
    end(why, ms, DpStep::Route);
    why_ = why;
  }

  // ---- what is known
  bool reached(DpStep s) const { return at_[unsigned(s)] != 0; }
  DpStep at() const
  {
    unsigned s = kSteps;
    while (s-- > 1) if (at_[s]) return DpStep(s);
    return DpStep::Plug;
  }
  // What the next step waits for; "-" with frames.
  const char *waits() const
  {
    if (!told_) return "no word from the port's firmware since the start";
    if (gone_) return "nothing is plugged in";
    if (!now_.dp) return now_.mux == kMuxTunnel ? "the port is in USB4/Thunderbolt mode" : "the firmware has not entered DisplayPort mode";
    const PinInfo pin = pinInfo(now_.pin);
    if (!now_.pin) return "no pin assignment yet";
    if (!pin.supported) return "pin assignment A or B is not driven";
    if (now_.mux != (pin.usb3 ? kMuxUsb3Dp : kMuxDp4)) return "the pin assignment does not match the port's lanes";
    if (now_.orientation > 1) return "the plug's side is not known";
    if (!now_.hpd) return "HPD is low: the display does not ask for a picture";
    if (reached(DpStep::Frames)) return "-";
    return policy_ ? policy_ : why_ ? why_ : kOurs;
  }

  // One reading. STATUS: the connector status of the port's firmware (UCSI, 9 bytes), null when it is not known: what the partner is and
  // who feeds whom. The firmware sets the flag of the alternate mode only with a DisplayPort pin assignment configured.
  static constexpr size_t kText = 1280;   // on the reader's stack
  void text(pianoobserve::Text &t, const uint8_t *status, uint64_t ms) const
  {
    const PinInfo pin = pinInfo(now_.pin);
    t.add("display: at=%s waits=%s plug=%u", told_ && !gone_ ? dpStepName(at()) : "none", waits(), turn_);
    if (told_ && !gone_) t.add(" plugged_ms=%llu", (unsigned long long)(ms - begun_));
    const auto ucsi = pianoucsi::decodeStatus(status, status ? 9 : 0);
    if (!status) t.add("\npartner: not known");
    else if (!ucsi.connected) t.add("\npartner: none");
    else
      t.add("\npartner: %s usb=%u alt_mode=%u power=%s (%s)", pianoucsi::partnerTypeName(ucsi.partnerType), ucsi.partnerFlags & pianoucsi::kPartnerFlagUsb ? 1u : 0u,
            ucsi.partnerFlags & pianoucsi::kPartnerFlagAltMode ? 1u : 0u, ucsi.provider ? "from us" : "to us", pianoucsi::powerModeName(ucsi.powerMode));
    t.add("\npins: svid=%#06x mode=%s pin=%c lanes=%u side=%s hpd=%u irqs=%u told=%u unread=%u", now_.svid, muxName(now_.mux), pin.letter,
          now_.dp ? pin.lanes : 0u, orientationName(now_.orientation), now_.hpd ? 1u : 0u, irqs_, told_, invalid_);
    t.add("\nsteps_ms:");
    for (unsigned s = 0; s < kSteps; ++s)
      if (at_[s]) t.add(" %s=%llu", dpStepName(DpStep(s)), (unsigned long long)(at_[s] - begun_));
    if (tries_)
      t.add("\nsink: tries=%u dpcd=%x.%x aux=%s aux_retries=%u lanes=%u rate_khz=%u edid_bytes=%u modes=%u native=%ux%u", tries_, revision_ >> 4,
            revision_ & 15u, dpAuxStatusName(auxStatus_), capsRetries_, sinkLanes_, sinkRateKhz_, edidBytes_, modes_, nativeWidth_, nativeHeight_);
    if (attempts_) t.add("\nlink: trained=%u lanes=%u rate_khz=%u attempts=%u", reached(DpStep::Link) ? 1u : 0u, lanes_, rateKhz_, attempts_);
    if (reached(DpStep::Mainlink)) t.add("\nmode: %ux%u@%u", width_, height_, hz_);
    if (choices_)
      t.add("\nchanges=%u last: %ux%u@%u %s ago_ms=%llu", choices_, choiceWidth_, choiceHeight_, choiceHz_, choice_, (unsigned long long)(ms - choiceMs_));
    t.add("\nstops=%u", stops_);
    if (stops_) t.add(" last: after=%s why=%s ago_ms=%llu plug=%u", dpStepName(stopAt_), stopWhy_, (unsigned long long)(ms - stopMs_), stopTurn_);
    t.add("\n");
  }

  // One log line for what is new since the last call: a step, or what it waits for now. False: nothing. Called until it says so.
  bool news(char *line, size_t capacity)
  {
    pianoobserve::Text t{line, capacity};
    if (saidChoices_ != choices_) {
      saidChoices_ = choices_;
      t.add("macOS chose %ux%u@%u: %s", choiceWidth_, choiceHeight_, choiceHz_, choice_);
      return true;
    }
    if (saidStops_ != stops_) {
      saidStops_ = stops_;
      t.add("stopped after %s: %s", dpStepName(stopAt_), stopWhy_);
      saidWaits_ = stopWhy_;   // said with it
      return true;
    }
    for (unsigned s = 0; s < kSteps; ++s) {
      if (said_[s] == at_[s]) continue;
      said_[s] = at_[s];
      if (!at_[s]) continue;
      t.add("+%llu ms %s", (unsigned long long)(at_[s] - begun_), dpStepName(DpStep(s)));
      detail(t, DpStep(s));
      return true;
    }
    const char *const waiting = waits();
    if (waiting == saidWaits_ || waiting == kOurs) return false;
    saidWaits_ = waiting;
    if (!told_ || gone_ || reached(DpStep::Frames)) return false;
    t.add("after %s: %s", dpStepName(at()), waiting);
    return true;
  }

 private:
  static constexpr const char *kOurs = "our own next step";
  PortEvent now_{};
  uint64_t at_[kSteps]{}, said_[kSteps]{};   // ms since the start of the system; 0: not reached
  uint64_t begun_ = 0, stopMs_ = 0, choiceMs_ = 0;
  const char *why_ = nullptr, *policy_ = nullptr, *stopWhy_ = "", *choice_ = "", *saidWaits_ = nullptr;   // static texts only
  uint32_t turn_ = 0, stopTurn_ = 0, told_ = 0, invalid_ = 0, irqs_ = 0, tries_ = 0, stops_ = 0, saidStops_ = 0;
  uint32_t edidBytes_ = 0, modes_ = 0, nativeWidth_ = 0, nativeHeight_ = 0, sinkRateKhz_ = 0, rateKhz_ = 0;
  uint32_t width_ = 0, height_ = 0, hz_ = 0, sinkLanes_ = 0, lanes_ = 0, attempts_ = 0;
  uint32_t choices_ = 0, saidChoices_ = 0, choiceWidth_ = 0, choiceHeight_ = 0, choiceHz_ = 0;
  uint8_t revision_ = 0, capsRetries_ = 0;
  DpAuxStatus auxStatus_ = DpAuxStatus::Ack;
  DpStep stopAt_ = DpStep::Plug;
  bool gone_ = false;

  bool here(uint32_t turn) const { return turn == turn_ && !gone_ && reached(DpStep::Hpd); }
  void begin(uint64_t ms)
  {
    ++turn_;
    begun_ = ms ? ms : 1;
    for (auto &t : at_) t = 0;
    gone_ = false;
    why_ = policy_ = nullptr;
    irqs_ = tries_ = attempts_ = edidBytes_ = modes_ = nativeWidth_ = nativeHeight_ = 0;
  }
  void reach(DpStep s, uint64_t ms)
  {
    if (at_[unsigned(s)]) return;
    at_[unsigned(s)] = ms ? ms : 1;
    why_ = nullptr;
  }
  // It stays before S. The same reason again is no news; a try that failed later than the last one did moves the steps back.
  void hold(DpStep s, const char *why, uint64_t ms)
  {
    const bool had = reached(DpStep::Mainlink);
    if (had) { end(why, ms, s); return; }
    for (unsigned i = unsigned(s); i < kSteps; ++i) at_[i] = 0;
    if (why_ == why) return;
    why_ = why;
    stop(why, ms);
  }
  // What was reached ends, from S on.
  void end(const char *why, uint64_t ms, DpStep s)
  {
    stop(why, ms);
    for (unsigned i = unsigned(s); i < kSteps; ++i) at_[i] = 0;
    why_ = nullptr;
  }
  void stop(const char *why, uint64_t ms)
  {
    ++stops_;
    stopAt_ = at(); stopWhy_ = why; stopMs_ = ms; stopTurn_ = turn_;
  }
  void detail(pianoobserve::Text &t, DpStep s) const
  {
    switch (s) {
    case DpStep::Plug: t.add(" (%s, %s)", muxName(now_.mux), orientationName(now_.orientation)); break;
    case DpStep::Mode: t.add(" (pin %c, %s)", pinInfo(now_.pin).letter, muxName(now_.mux)); break;
    case DpStep::Link: t.add(" (%u lanes at %u kHz, %u modes)", lanes_, rateKhz_, modes_); break;
    case DpStep::Mainlink: t.add(" (%ux%u@%u)", width_, height_, hz_); break;
    default: break;
    }
  }
  static const char *auxWhy(DpAuxStatus s)
  {
    switch (s) {
    case DpAuxStatus::Ack: return "AUX: the display's answer makes no sense";
    case DpAuxStatus::Timeout: return "AUX: the display does not answer";
    case DpAuxStatus::Nack: case DpAuxStatus::Defer: return "AUX: the display refuses";
    default: return "AUX: the transfer failed";
    }
  }
  static const char *edidWhy(const DpDiscovery &d)
  {
    return d.edidRead == DpEdidRead::AuxError ? "the EDID cannot be read" : "the EDID is not valid";
  }
  static const char *trainWhy(DpTrainStatus s)
  {
    switch (s) {
    case DpTrainStatus::ClockRecoveryFailed: return "link training: no clock recovery";
    case DpTrainStatus::ChannelEqualizationFailed: return "link training: no equalization";
    case DpTrainStatus::AuxError: return "link training: AUX failed";
    case DpTrainStatus::PhyError: return "link training: our PHY failed";
    default: return "link training: no usable rate or lanes";
    }
  }
};

}  // namespace pianodp
