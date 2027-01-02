// SPDX-License-Identifier: BSD-2-Clause-Patent
// How often each Bluetooth LE link may talk, and what changed it (W-660, GitHub #60). It only looks: no byte of either direction
// depends on it, and no address is kept.
//
// A pen's reports wait for its link's next connection event. Three numbers say when that is (Core Specification Vol 6 Part B 4.5.1): the
// interval, how many events the pen may leave out, and the silence after which the link counts as lost. They come with the
// connection and with LE Connection Update Complete. Beside them stands what may have been the cause: who asked for others, a
// voice link of a headset with the time it takes, and the daemon's word for a link's priority.
#ifndef PIANO_BT_LINK_WATCH_H
#define PIANO_BT_LINK_WATCH_H

#include "HciH4.h"
// The kernel has its snprintf from libkern, which the driver includes first.
#ifndef KERNEL
#include <stdio.h>
#endif

namespace pianobt {

// The three numbers as the controller has them: 1.25 ms, events, 10 ms.
struct LeTiming {
  uint16_t interval, latency, timeout;
};

// An LE Meta event that gives a link its timing: a (enhanced) connection complete or a connection update complete. EV: [3e][len]...
struct LeTimingEvent {
  bool connected;      // a new link; else a change of one
  uint8_t status;
  uint16_t handle;
  LeTiming timing;
};
inline bool leTimingEvent(const uint8_t *ev, size_t n, LeTimingEvent &out)
{
  if (n < 3 || ev[0] != 0x3e || size_t(ev[1]) + 2 != n) return false;
  // Vol 4 Part E 7.7.65.1, .10 and .41 (two addresses more before the numbers), .3.
  const size_t at = ev[2] == 0x01 ? 14 : ev[2] == 0x0a || ev[2] == 0x29 ? 26 : ev[2] == 0x03 ? 6 : 0;
  if (!at || n < at + 6) return false;
  out = {ev[2] != 0x03, ev[3], uint16_t(le16(ev + 4) & 0x0fff), {le16(ev + at), le16(ev + at + 2), le16(ev + at + 4)}};
  return true;
}

class BtLinkWatch {
 public:
  static constexpr unsigned kLinks = 8, kChanges = 16;

  // A packet to the controller: [header][payload], without the H4 indicator.
  void onHost(uint8_t type, const uint8_t *p, size_t n, uint64_t now)
  {
    // LE Connection Update: handle, interval from and to, latency, timeout, two event lengths (7.8.18).
    if (type == kH4Command && n == 17 && le16(p) == 0x2013 && p[2] == 14)
      note({now, Kind::macAsks, uint16_t(le16(p + 3) & 0x0fff), 0, le16(p + 5), {le16(p + 7), le16(p + 9), le16(p + 11)}});
  }
  // A packet from the controller, the same way.
  void onController(uint8_t type, const uint8_t *p, size_t n, uint64_t now)
  {
    if (type == kH4Acl) return data(p, n, now);
    if (type != kH4Event || n < 3 || size_t(p[1]) + 2 != n) return;
    if (LeTimingEvent e; leTimingEvent(p, n, e)) {
      if (e.status) {
        if (!e.connected) note({now, Kind::refused, e.handle, e.status, 0, {}});   // a connect that failed is no link's
        return;
      }
      Link *l = find(e.handle);
      if (e.connected) {
        if (!l) l = find(kFree);
        if (l) *l = {e.handle, e.timing, now, 0};
      } else if (l) {
        l->timing = e.timing;
        l->since = now;
      }
      note({now, e.connected ? Kind::connected : Kind::changed, e.handle, 0, 0, e.timing});
    } else if (p[0] == 0x3e && p[2] == 0x06 && n == 13) {   // LE Remote Connection Parameter Request
      note({now, Kind::peerAsks, uint16_t(le16(p + 3) & 0x0fff), 0, le16(p + 5), {le16(p + 7), le16(p + 9), le16(p + 11)}});
    } else if (p[0] == 0x2c && n == 19 && !p[2]) {   // Synchronous Connection Complete: interval and retransmission window in slots
      const uint16_t h = le16(p + 3) & 0x0fff;
      for (uint16_t &v : voice_) if (v == h) v = kFree;
      for (uint16_t &v : voice_) if (v == kFree) { v = h; break; }
      note({now, Kind::voiceOn, h, 0, 0, {p[12], p[13], 0}});
    } else if (p[0] == 0x05 && n == 6 && !p[2]) {   // Disconnection Complete
      const uint16_t h = le16(p + 3) & 0x0fff;
      if (Link *l = find(h)) {
        *l = Link{};
        note({now, Kind::gone, h, p[5], 0, {}});
      }
      for (uint16_t &v : voice_) if (v == h) {
        v = kFree;
        note({now, Kind::voiceOff, h, p[5], 0, {}});
      }
    } else if (p[0] == kEvCommandComplete && n >= 6 && le16(p + 3) == 0x0c03 && !p[5]) {
      reset();
    }
  }
  // The daemon raises or lowers a link's priority (StockH4.h linkPriority): is it the pen's?
  void priority(uint16_t handle, bool high, uint64_t now)
  {
    handle &= 0x0fff;
    if (handle == priorityOf_ && high == raised_) return;   // it says it again
    priorityOf_ = handle;
    raised_ = high;
    note({now, high ? Kind::raised : Kind::lowered, handle, 0, 0, {}});
  }
  // A vendor command of the daemon that this controller does not have. True the first time.
  bool refusedCommand(uint16_t opcode, uint8_t a, uint8_t b)
  {
    for (unsigned i = 0; i < refusedCount_; ++i)
      if (refused_[i].opcode == opcode && refused_[i].a == a && refused_[i].b == b) return false;
    if (refusedCount_ == kRefused) return false;
    refused_[refusedCount_++] = {opcode, a, b};
    return dirty_ = true;
  }
  // The controller holds no link any more.
  void reset()
  {
    for (Link &l : links_) l = Link{};
    for (uint16_t &v : voice_) v = kFree;
    priorityOf_ = kFree;
    dirty_ = true;
  }

  // True when the line has news: at once for a change, each second while a link's reports come.
  bool publish(uint64_t now)
  {
    if (!dirty_ && !(counted_ && now - published_ >= 1000)) return false;
    dirty_ = counted_ = false;
    published_ = now;
    return true;
  }

  // "le=LINKS voice=LINKS", then "HANDLE INTERVAL/LATENCY/TIMEOUT@WHEN rx=REPORTS" for each LE link, the last changes, oldest first, and
  // the refused commands: times in ms, WHEN the uptime (docs/drivers/bluetooth.md, "The pen's link").
  static constexpr size_t kLine = 1800;
  size_t format(char *out, size_t cap) const
  {
    size_t at = 0;
    const auto put = [&](const char *fmt, auto... args) {
      const int n = snprintf(out + at, cap - at, fmt, args...);
      if (n > 0) at = at + size_t(n) < cap ? at + size_t(n) : cap - 1;
    };
    const auto ms = [&](uint16_t interval) { put("%u.%02u", interval * 125u / 100, interval * 125u % 100); };
    const auto timing = [&](const LeTiming &t) {
      ms(t.interval);
      put("/%u/%u", unsigned(t.latency), t.timeout * 10u);
    };
    unsigned links = 0, voice = 0;
    for (const Link &l : links_) links += l.handle != kFree;
    for (const uint16_t v : voice_) voice += v != kFree;
    put("le=%u voice=%u changes=%u", links, voice, changes_);
    for (const Link &l : links_) {
      if (l.handle == kFree) continue;
      put(" | %03x ", unsigned(l.handle));
      timing(l.timing);
      put("@%llu rx=%llu", (unsigned long long)l.since, (unsigned long long)l.rx);
    }
    put("%s", " | refused:");
    for (unsigned i = 0; i < refusedCount_; ++i) {
      const Refused &r = refused_[i];
      put(r.opcode == kSrs ? " %04x.%02x.%02x" : " %04x", unsigned(r.opcode), unsigned(r.a), unsigned(r.b));
    }
    if (!refusedCount_) put("%s", " none");
    if (refusedCount_ == kRefused) put("%s", " ...");
    for (unsigned i = changes_ > kChanges ? changes_ - kChanges : 0; i < changes_; ++i) {
      const Change &c = change_[i % kChanges];
      put(" | %llu %03x ", (unsigned long long)c.at, unsigned(c.handle));
      switch (c.kind) {
      case Kind::connected: put("%s", "new "); timing(c.timing); break;
      case Kind::changed: put("%s", "now "); timing(c.timing); break;
      case Kind::macAsks: case Kind::peerAsks:
        put("%s", c.kind == Kind::macAsks ? "mac asks " : "peer asks ");
        ms(c.least);
        put("%s", "-");
        timing(c.timing);
        break;
      case Kind::refused: put("kept, status %02x", unsigned(c.code)); break;
      case Kind::gone: put("gone %02x", unsigned(c.code)); break;
      case Kind::voiceOn: put("voice %u+%u", unsigned(c.timing.interval), unsigned(c.timing.latency)); break;
      case Kind::voiceOff: put("voice off %02x", unsigned(c.code)); break;
      case Kind::raised: put("%s", "priority up"); break;
      case Kind::lowered: put("%s", "priority down"); break;
      }
    }
    return at;
  }

  static constexpr uint16_t kSrs = 0xfdd0;   // two sub-opcodes first (StockH4.h)
  static constexpr unsigned kRefused = 40;

 private:
  static constexpr uint16_t kFree = 0xffff;
  enum class Kind : uint8_t { connected, changed, refused, macAsks, peerAsks, gone, voiceOn, voiceOff, raised, lowered };
  struct Link {
    uint16_t handle = kFree;
    LeTiming timing = {};
    uint64_t since = 0, rx = 0;
  };
  struct Change {
    uint64_t at;
    Kind kind;
    uint16_t handle;
    uint8_t code;        // a status or a reason
    uint16_t least;      // the shortest interval asked for; timing has the longest
    LeTiming timing;     // of a voice link: its interval and retransmission window, in slots of 0.625 ms
  };
  struct Refused {
    uint16_t opcode;
    uint8_t a, b;
  };
  Link *find(uint16_t handle)
  {
    for (Link &l : links_) if (l.handle == handle) return &l;
    return nullptr;
  }
  void note(const Change &c)
  {
    change_[changes_++ % kChanges] = c;
    dirty_ = true;
  }
  void data(const uint8_t *p, size_t n, uint64_t now)
  {
    if (n < 4) return;
    Link *l = find(le16(p) & 0x0fff);
    if (!l || (p[1] & 0x30) == 0x10) return;   // the rest of a packet that has been counted
    ++l->rx;
    counted_ = true;
    // The other way for a peer to ask, and the only one for an older one: L2CAP's Connection Parameter Update Request on the LE
    // signalling channel (Vol 3 Part A 4.20).
    if (n == 20 && le16(p + 4) == 12 && le16(p + 6) == 0x0005 && p[8] == 0x12)
      note({now, Kind::peerAsks, l->handle, 0, le16(p + 12), {le16(p + 14), le16(p + 16), le16(p + 18)}});
  }

  Link links_[kLinks];
  uint16_t voice_[3] = {kFree, kFree, kFree};
  Change change_[kChanges] = {};
  Refused refused_[kRefused] = {};
  unsigned changes_ = 0, refusedCount_ = 0;
  uint16_t priorityOf_ = kFree;
  bool raised_ = false;
  uint64_t published_ = 0;
  bool dirty_ = false, counted_ = false;
};

} // namespace pianobt
#endif
