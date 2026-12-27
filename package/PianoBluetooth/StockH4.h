// SPDX-License-Identifier: BSD-2-Clause-Patent
// The link-ready events, the LE link tracking and the counters are adapted from yzddmr6/onepluspad-2pro-macos
// 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/bluetooth/ErhaiBtHciShim.h, Copyright (c) 2026 breezeczz and yzddmr6;
// Origin: breezeczz/UniXNU-caihong 53670d214535f8a69907c4aef3f140197b7024f6 package/PadBluetoothHciShim.inc.
// Piano's worker-owned stock UART endpoint: what the installed bluetoothd and BlueTool expect of the UART controller of a Mac, over
// a WCN7860. Protocol references, the values taken from them and their Origin are in NOTICE.md.
//
//   host -> controller: one complete client frame before the first UART write. A vendor command never reaches the controller, whose
//     vendor commands are different ones: it is answered here (the version, the settings that are already so, Unknown HCI Command
//     with the first two parameters) or becomes standard commands (scanning, wide-band speech), whose real status is the answer.
//   controller -> host: only events need buffering. Data headers and payloads can pass under arbitrary tty backpressure.
//   LE link ready: bluetoothd holds a new LE link back from GATT until it has seen a data length change and a PHY update, when both
//     sides can do them. The controller reports neither for a peer that starts neither, so the missing ones follow the peer's
//     features, with the link's real values (27 octets, 328 us, 1M).
//   Own commands go out between two host frames, and the host's next frame waits for their answer. The host never sees that answer.
#pragma once
#include "HciH4.h"
#include "BtH4Boundary.h"

namespace pianobt {

class StockH4 {
 public:
  // A cold controller. What it said about itself (LE features, codecs) and the host's random address stay: over a system sleep the
  // host keeps its file and does not ask or set them again (BtHostConfig.h).
  // Keep this object next to the UART staging area, outside the kernel stack and OSObject.
  void reset()
  {
    have_ = sent_ = need_ = ownHave_ = 0;
    header_ = buffered_ = delivered_ = payload_ = local_ = 0;
    restart();
  }
  // Six random bytes for the address of a scan that starts before the host has set one.
  void seed(const uint8_t *bytes)
  {
    for (unsigned i = 0; i < 6; ++i) spare_[i] = bytes[i];
    spare_[5] &= 0x3f;   // non-resolvable private (Core Specification Vol 6 Part B 1.3.2.2)
  }
  bool outputPending() const { return local_ || (delivered_ < buffered_ && !header_); }
  bool ownsTx() const { return have_ || ownHave_ || step_ != Idle; }
  bool wireWork() const { return ownHave_ || (!await_ && !watch_ && (step_ != Idle || (need_ && have_ == need_))); }
  bool wideVoice() const { return wideVoice_; }
  // LE links the controller holds now.
  unsigned leLinks() const { return leLinks_; }
  // Since the driver started; a reset of the controller does not clear them.
  struct Stats {
    uint64_t masks, masksPatched, maskFrom, maskTo;   // LE Set Event Mask: seen, changed, the last one as sent by the host and here
    uint64_t readySynth;                              // link-ready events the controller did not send
    uint64_t pbFixed, vendor, addressReplays;         // LE data starts corrected, vendor commands, advertising addresses set again
  };
  const Stats &stats() const { return stats_; }

  // The channel-6 filter observes every translated wire command and its real
  // reply. Never borrow a credit from its replay, or swallow a same-opcode
  // completion belonging to a previous standard command.
  template<class Take>
  uint32_t next(uint8_t *out, uint32_t capacity, const H4LeScanClamp &channel, Take take)
  {
    if (!capacity || local_) return 0;
    if (!sent_) {
      if (await_ || watch_) return 0;
      if (step_ != Idle) {
        if (!channel.commandReady()) return 0;
        own();
      } else {
        wideVoice_ = false;
        if (!gather(take) || !admit(channel)) return 0;
        if (step_ != Idle) {   // this frame waits for, or became, commands of our own
          if (!channel.commandReady()) return 0;
          own();
        }
      }
    }
    const uint8_t *from = ownHave_ ? own_ : frame_;
    const uint32_t size = ownHave_ ? ownHave_ : need_;
    const uint32_t n = size - sent_ < capacity ? size - sent_ : capacity;
    for (uint32_t i = 0; i < n; ++i) out[i] = from[sent_ + i];
    sent_ += n;
    if (sent_ == size) {
      if (ownHave_) ownHave_ = 0;
      else drop();
      sent_ = 0;
    }
    return n;
  }

  // Called after the raw controller fault fence, voice mapper, coexistence
  // filter and SCO splitter. Retain exactly the bytes accepted from input.
  // A local reply cannot splice itself into a real H4 packet, even across calls.
  template<class Deliver>
  size_t receive(const uint8_t *data, size_t n, Deliver deliver)
  {
    size_t i = 0;
    for (;;) {
      if (!header_ && buffered_) {
        const size_t done = deliver(rx_ + delivered_, buffered_ - delivered_);
        delivered_ += done;
        if (delivered_ != buffered_) break;
        delivered_ = buffered_ = 0;
      }
      if (payload_) {
        if (i == n) break;
        const size_t part = payload_ < n - i ? payload_ : n - i;
        const size_t done = deliver(data + i, part);
        i += done;
        payload_ -= done;
        if (done != part) break;
        continue;
      }
      if (!header_ && local_) {
        for (unsigned j = 0; j < local_; ++j) rx_[j] = reply_[j];
        buffered_ = local_;
        local_ = 0;
        continue;
      }
      if (i == n) break;
      if (!header_) {
        header_ = bt_h4_prefix(data[i]);
        if (!header_) header_ = 1;  // IBS or an unrecognized indicator, never a length
      }
      while (i < n && buffered_ < header_) rx_[buffered_++] = data[i++];
      if (buffered_ < header_) break;
      if (rx_[0] == kH4Event) {
        header_ = 3u + rx_[2];
        if (buffered_ < header_) continue;
        event();
      } else if (header_ != 1) {
        payload_ = bt_h4_body(rx_);
      }
      header_ = 0;
    }
    return i;
  }

 private:
  // ---- The host's frame.
  template<class Take> bool fill(Take &take)
  {
    while (have_ < need_) {
      const uint32_t got = take(frame_ + have_, need_ - have_);
      if (!got) return false;
      have_ += got;
    }
    return true;
  }
  template<class Take> bool gather(Take &take)
  {
    if (!have_) {
      if (!take(frame_, 1)) return false;
      have_ = 1;
      need_ = bt_h4_prefix(frame_[0]);
      if (!need_) {
        drop();
        return false;
      }
    }
    if (!fill(take)) return false;
    if (need_ == bt_h4_prefix(frame_[0])) {
      need_ += bt_h4_body(frame_);
      if (!fill(take)) return false;
    }
    return true;
  }
  void drop()
  {
    have_ = need_ = 0;
    addressTried_ = false;
  }

  // True when the frame, or a command of our own, may go out now.
  bool admit(const H4LeScanClamp &channel)
  {
    // An event is RX-only. Discard the entire misplaced frame, including
    // any command-like bytes in its payload.
    if (frame_[0] == kH4Event) {
      drop();
      return false;
    }
    if (frame_[0] == kH4Acl && (frame_[2] & 0x30) == 0x20) {
      // The start of an LE frame is 00; 10 is BR/EDR's (Vol 4 Part E 5.4.2).
      if (le_.has(le16(frame_ + 1))) {
        frame_[2] &= ~0x20u;
        ++stats_.pbFixed;
      }
    }
    if (frame_[0] != kH4Command) return true;
    const uint16_t op = le16(frame_ + 1);
    uint8_t *p = frame_ + 4;
    const unsigned n = frame_[3];
    if (op >= 0xfc00 || op == kReadErroneous || op == kWriteErroneous) {
      ++stats_.vendor;
      if (!vendor(op, p, n, channel)) return false;
      drop();
      return true;
    }
    if (op != 0x0c35 && !channel.credits()) return false;
    if (needsAddress(op, p, n)) {
      step_ = Address;
      then_ = Idle;
      return true;
    }
    switch (op) {
    case kOpLeSetEventMask:
      if (n != 8) break;
      stats_.maskFrom = uint64_t(le32(p + 4)) << 32 | le32(p);
      leEventMask(p, featuresKnown_ ? features_ : nullptr);
      stats_.maskTo = uint64_t(le32(p + 4)) << 32 | le32(p);
      ++stats_.masks;
      stats_.masksPatched += stats_.maskTo != stats_.maskFrom;
      break;
    case kRandomAddress:
      if (n >= 6) copy(sentAddress_, p);
      break;
    case kSetAddress:
      if (n >= 7) {
        watch_ = op;
        watchHandle_ = p[0];
        copy(sentAddress_, p + 1);
      }
      break;
    case 0x2036: case 0x207f:
      if (n && early(p[0])) {
        watch_ = op;
        watchHandle_ = p[0];
      }
      break;
    case 0x203c:
      if (n) if (Early *e = early(p[0])) *e = {};
      break;
    case 0x203d:
      for (auto &e : early_) e = {};
      break;
    case H4SyncEnhancer::kSetup: case H4SyncEnhancer::kAccept: {
      const Voice *v = voice(op);
      wideVoice_ = v && v->wide;
      break;
    }
    default: break;
    }
    return true;
  }

  // ---- Addresses. The daemon turns on a scan before it has set the random address the scan is to use, and it sets an advertising
  // set's address before it creates the set. Its Broadcom controllers take both; this one keeps to the specification and refuses
  // (Vol 4 Part E 7.8.4, 7.8.52). So the address goes out first, or again once the set exists.
  static constexpr uint16_t kRandomAddress = 0x2005, kSetAddress = 0x2035;
  struct Early {
    bool valid;
    uint8_t handle, address[6];
  };
  static void copy(uint8_t *to, const uint8_t *from) { for (unsigned i = 0; i < 6; ++i) to[i] = from[i]; }
  Early *early(uint8_t handle)
  {
    for (auto &e : early_) if (e.valid && e.handle == handle) return &e;
    return nullptr;
  }
  bool keepEarly(uint8_t handle, const uint8_t *address)
  {
    Early *e = early(handle);
    if (!e) for (auto &slot : early_) if (!slot.valid) { e = &slot; break; }
    if (!e) return false;
    e->valid = true;
    e->handle = handle;
    copy(e->address, address);
    return true;
  }
  bool needsAddress(uint16_t op, const uint8_t *p, unsigned n) const
  {
    if (addressSet_ || addressTried_) return false;
    unsigned at;   // Own_Address_Type: 1 random, 3 resolvable or else random
    switch (op) {
    case 0x2006: at = 5; break;    // LE Set Advertising Parameters
    case 0x200b: at = 5; break;    // LE Set Scan Parameters
    case 0x200d: at = 12; break;   // LE Create Connection
    case 0x2041: at = 0; break;    // LE Set Extended Scan Parameters
    case 0x2043: at = 1; break;    // LE Extended Create Connection
    default: return false;
    }
    return at < n && (p[at] & 1);
  }

  // ---- Voice. The handle and peer address come from a real successful BR/EDR ACL
  // Connection Complete. If tracking fills up, refuse WBS for untracked links.
  struct Voice {
    bool valid, wide;
    uint16_t handle;
    uint8_t peer[6];
  };
  Voice *findVoice(uint16_t handle)
  {
    for (auto &v : links_) if (v.valid && v.handle == handle) return &v;
    return nullptr;
  }
  Voice *voice(uint16_t op)
  {
    if (op == H4SyncEnhancer::kSetup)
      return frame_[3] >= 2 ? findVoice(le16(frame_ + 4) & 0xfff) : nullptr;
    if (frame_[3] < 6) return nullptr;
    for (auto &v : links_) {
      if (!v.valid) continue;
      unsigned i = 0;
      while (i < 6 && v.peer[i] == frame_[4 + i]) ++i;
      if (i == 6) return &v;
    }
    return nullptr;
  }
  void observeLink()
  {
    if (rx_[1] == 0x3e) return leEvent();
    if (buffered_ < 7 || rx_[3]) return;
    const uint16_t h = le16(rx_ + 4) & 0xfff;
    // A handle that is gone, or that a BR/EDR or synchronous link has now, is no LE link.
    if ((rx_[1] == 5 || rx_[1] == 3 || rx_[1] == 0x2c) && le_.clear(h)) --leLinks_;
    if (rx_[1] == 5) {
      if (auto *v = findVoice(h)) *v = {};
    } else if (rx_[1] == 3 && buffered_ >= 14 && rx_[12] == 1) {
      Voice *v = findVoice(h);
      if (!v) for (auto &slot : links_) if (!slot.valid) { v = &slot; break; }
      if (!v) return;
      *v = {true, false, h, {}};
      copy(v->peer, rx_ + 6);
    }
  }
  // One bit for each of the 4096 connection handles.
  struct Handles {
    uint8_t bits[4096 / 8];
    bool has(uint16_t h) const { return bits[(h & 0xfff) / 8] & 1u << (h % 8); }
    bool set(uint16_t h)     // true when it was not set
    {
      const bool had = has(h);
      bits[(h & 0xfff) / 8] |= 1u << (h % 8);
      return !had;
    }
    bool clear(uint16_t h)   // true when it was set
    {
      const bool had = has(h);
      bits[(h & 0xfff) / 8] &= ~(1u << (h % 8));
      return had;
    }
  };
  // An LE Meta event: the links there are, and which of them have had their data length change and PHY update.
  void leEvent()
  {
    const uint8_t sub = rx_[3];
    if ((sub == 0x01 || sub == 0x0a || sub == 0x29) && buffered_ >= 7 && !rx_[4]) {   // LE (Enhanced) Connection Complete
      const uint16_t h = le16(rx_ + 5);
      leLinks_ += le_.set(h);
      length_.clear(h);
      phy_.clear(h);
    } else if (sub == 0x04 && buffered_ == 15 && !rx_[4] && le_.has(le16(rx_ + 5))) {   // LE Read Remote Features Complete
      const uint8_t lo = rx_[5], hi = rx_[6] & 0x0f;
      const uint16_t h = le16(rx_ + 5);
      const bool length = (rx_[7] & 0x20) && (!featuresKnown_ || (features_[0] & 0x20));
      const bool phy = (rx_[8] & 0x01) && (!featuresKnown_ || (features_[1] & 0x09));
      if (length && length_.set(h)) {
        const uint8_t e[] = {kH4Event, 0x3e, 0x0b, 0x07, lo, hi, 0x1b, 0, 0x48, 0x01, 0x1b, 0, 0x48, 0x01};   // 27 octets, 328 us
        synthesize(e, sizeof e);
      }
      if (phy && phy_.set(h)) {
        const uint8_t e[] = {kH4Event, 0x3e, 0x06, 0x0c, 0, lo, hi, 0x01, 0x01};   // 1M both ways
        synthesize(e, sizeof e);
      }
    } else if (sub == 0x07 && buffered_ == 14) {             // LE Data Length Change
      length_.set(le16(rx_ + 4));
    } else if (sub == 0x0c && buffered_ == 9 && !rx_[4]) {   // LE PHY Update Complete
      phy_.set(le16(rx_ + 5));
    }
  }
  // Behind the event in rx_, so that nothing of the controller's can come between the two.
  void synthesize(const uint8_t *event, unsigned n)
  {
    for (unsigned i = 0; i < n; ++i) rx_[buffered_++] = event[i];
    ++stats_.readySynth;
  }
  // Does the controller itself code mSBC for a synchronous link? Read Local Supported Codecs [v1] lists codecs, [v2] adds the
  // transports: ACL, SCO/eSCO, CIS, BIS in bits 0..3. A CIS codec cannot establish HFP.
  void codecs(uint16_t op)
  {
    constexpr uint8_t scoTransport = 1u << 1;
    const unsigned stride = op == 0x100b ? 1 : 2;
    codec_ = NoMsbc;
    if (8u + stride * rx_[7] <= buffered_)
      for (unsigned i = 0; i < rx_[7]; ++i) {
        const auto *entry = rx_ + 8 + stride * i;
        if (entry[0] == 5 && (stride == 1 || (entry[1] & scoTransport))) codec_ = Msbc;
      }
    if (codec_ != Msbc) for (auto &v : links_) v.wide = false;
  }
  uint8_t selectWide()
  {
    Voice *v = findVoice(wide_.handle);
    if (!v) return 0x02;                             // Unknown Connection Identifier
    if (wide_.on && codec_ != Msbc) return 0x11;     // Unsupported Feature: the daemon opens a narrow-band link then
    v->wide = wide_.on;
    return 0;
  }

  // ---- Our own commands.
  enum Step : uint8_t { Idle, Address, Stop, Params, Enable, Codecs2, Codecs1, SetAddress };
  void own()
  {
    static constexpr uint8_t none[6] = {};
    const bool on = step_ == Enable && scan_.enable;
    const uint8_t enable[6] = {uint8_t(on), uint8_t(!on ? 0 : scan_.duplicates > 2 ? 1 : scan_.duplicates)};
    uint8_t set[7] = {watchHandle_};
    const uint8_t *p = none;
    uint8_t n = 0;
    switch (step_) {
    case Address: await_ = kRandomAddress; p = addressKnown_ ? address_ : spare_; n = 6; break;
    case Params: await_ = 0x2041; p = scan_.params; n = 8; break;
    case Codecs2: await_ = 0x100d; break;
    case Codecs1: await_ = 0x100b; break;
    case SetAddress:
      await_ = kSetAddress;
      copy(set + 1, sentAddress_);
      p = set;
      n = 7;
      break;
    default: await_ = 0x2042; p = enable; n = 6; break;
    }
    ownHave_ = uint32_t(h4Command(own_, sizeof own_, await_, p, n));
  }
  // The answer to our own command is in rx_. What the host gets instead, if anything, takes its place.
  void ownAnswer(bool complete, uint8_t status, uint8_t credits)
  {
    await_ = 0;
    const bool ok = complete && !status;
    if (!ok && !status) status = 0x1f;   // a Command Status without an error is no answer to these commands
    buffered_ = 0;
    switch (step_) {
    case Address:
      addressTried_ = then_ == Idle;     // the frame in frame_ is not held up twice
      if (ok) addressSet_ = true;
      step_ = then_;                     // refused: the command it was for gets the real error
      return;
    case Stop:
      if (!ok) break;
      if (!addressSet_ && (scan_.params[0] & 1)) {
        step_ = Address;
        then_ = Params;
      } else step_ = Params;
      return;
    case Params:
      if (!ok) break;
      step_ = Enable;
      return;
    case Codecs2:
      if (!ok) {
        step_ = Codecs1;
        return;
      }
      [[fallthrough]];
    case Codecs1:
      step_ = Idle;
      if (!ok) codec_ = NoMsbc;
      status = selectWide();
      buffered_ = completion(rx_, wide_.host, status, credits, status || wide_.host == kSrs, wide_.first, wide_.second);
      return;
    case SetAddress:
      step_ = Idle;
      for (unsigned i = 0; i < heldHave_; ++i) rx_[i] = held_[i];
      buffered_ = heldHave_;
      heldHave_ = 0;
      rx_[3] = credits;
      if (!ok) rx_[6] = status;
      else if (Early *e = early(watchHandle_)) *e = {};
      return;
    default: break;
    }
    step_ = Idle;
    buffered_ = completion(rx_, scan_.host, ok ? 0 : status, credits, scan_.host == kSrs, 4, scan_.sub);
  }

  // ---- Vendor commands: Broadcom's and Apple's SRS (0xfdd0, two sub-opcodes first).
  static constexpr uint16_t kSrs = 0xfdd0, kReadErroneous = 0x0c5a, kWriteErroneous = 0x0c5b;
  static constexpr uint8_t kChip = 0xb8;   // BCM4388C2, as the daemon reads it
  // A Command Complete with up to two bytes after the status. The daemon's parser drops an error without them and then waits
  // 15 s for its time-out.
  static unsigned completion(uint8_t *dst, uint16_t op, uint8_t status, uint8_t credits, bool echo, uint8_t first, uint8_t second)
  {
    const uint8_t params[] = {credits, uint8_t(op), uint8_t(op >> 8), status, first, second};
    dst[0] = kH4Event;
    dst[1] = kEvCommandComplete;
    dst[2] = echo ? 6 : 4;
    for (unsigned i = 0; i < dst[2]; ++i) dst[3 + i] = params[i];
    return 3 + dst[2];
  }
  void answer(uint16_t op, uint8_t credits, const uint8_t *ret, unsigned n)
  {
    reply_[0] = kH4Event;
    reply_[1] = kEvCommandComplete;
    reply_[2] = uint8_t(3 + n);
    reply_[3] = credits;
    reply_[4] = uint8_t(op);
    reply_[5] = uint8_t(op >> 8);
    for (unsigned i = 0; i < n; ++i) reply_[6 + i] = ret[i];
    local_ = 6 + n;
  }
  // False when the answer is local: it goes to the host, nothing to the controller.
  bool vendor(uint16_t op, const uint8_t *p, unsigned n, const H4LeScanClamp &channel)
  {
    const uint8_t a = n ? p[0] : 0, b = n >= 2 ? p[1] : 0, credits = channel.credits();
    const bool srs = op == kSrs;
    if ((op == 0xfe29 && n >= 3) || (srs && a == 4 && ((b == 1 && n >= 11) || (b == 0x39 && n >= 20)))) {
      if (startScan(op, p, n, channel.scanning())) return true;
    }
    if (n >= 5 && ((srs && a == 7 && b == 4) || op == 0xfd02)) {
      const bool on = p[srs ? 2 : 0] != 0;
      // 0xfd02 names HFP's codec: 3 is LC3-SWB, which the controller cannot be asked for here.
      const bool lc3 = !srs && le16(p + 1) == 3;
      wide_ = {op, uint16_t(le16(p + 3) & 0xfff), on && !lc3, a, b};
      if (wide_.on && codec_ == Unasked && findVoice(wide_.handle)) {
        step_ = Codecs2;
        return true;
      }
      const uint8_t status = lc3 && on ? 0x11 : selectWide();
      local_ = completion(reply_, op, status, credits, status || srs, a, b);
      drop();
      return false;
    }
    static constexpr uint8_t version[] = {0, kChip, 1, 0, 1, 1, 0}, loader[] = {0, kChip, 1, 0, 0, 0, 0, 0, 0},
                             config[] = {0, 1, 0x17, kChip, 0x79, 1}, off[] = {0, 0};
    switch (op) {
    case 0xfc79: answer(op, credits, version, sizeof version); break;
    case 0xfc5a: answer(op, credits, loader, sizeof loader); break;
    // Already so: the driver has set the address it publishes, and voice goes over HCI.
    case 0xfc01: case 0xfc1a: case 0xfc1c: case 0xfc1e: case 0xfc7e: answer(op, credits, off, 1); break;
    // Erroneous data reporting is off, and this controller has no command for it.
    case kReadErroneous: answer(op, credits, off, 2); break;
    case kWriteErroneous: answer(op, credits, off, 1); break;
    default:
      if (srs && a == 1 && b == 0x17) answer(op, credits, config, sizeof config);
      else local_ = completion(reply_, op, 1, credits, true, a, b);   // Unknown HCI Command
    }
    drop();
    return false;
  }
  bool startScan(uint16_t op, const uint8_t *p, unsigned n, bool scanning)
  {
    if (op == 0xfe29) {   // the parameters were set with 0x2041 before
      scan_ = {op, 0, uint8_t(p[0] != 0), p[2], {}};
      step_ = Enable;
      return true;
    }
    const bool multi = p[1] == 0x39;
    const bool start = multi ? p[9] && p[18] : p[2] != 0;
    if (start && multi && n < 25) return false;
    scan_ = {op, p[1], uint8_t(start), uint8_t(start ? p[multi ? 13 : 3] : 0), {}};
    step_ = Enable;
    if (!start) return true;
    // Below the shortest scan interval or window (2.5 ms) the daemon leaves the choice to the controller.
    uint16_t interval = le16(p + (multi ? 21 : 7)), window = le16(p + (multi ? 23 : 9));
    if (interval < 4) interval = 0x10;
    if (window < 4) window = 0x10;
    if (window > interval) window = interval;
    uint8_t *q = scan_.params;
    q[0] = p[multi ? 16 : 5];
    q[1] = p[multi ? 17 : 6];
    q[2] = 1;  // one 1M PHY block
    q[3] = p[multi ? 20 : 4];
    q[4] = uint8_t(interval);
    q[5] = uint8_t(interval >> 8);
    q[6] = uint8_t(window);
    q[7] = uint8_t(window >> 8);
    step_ = scanning ? Stop : Params;
    if (step_ == Params && !addressSet_ && (q[0] & 1)) {
      step_ = Address;
      then_ = Params;
    }
    return true;
  }

  // ---- Whole events.
  void restart()
  {
    for (auto &v : links_) v = {};
    le_ = length_ = phy_ = {};
    leLinks_ = 0;
    for (auto &e : early_) e = {};
    step_ = then_ = Idle;
    await_ = watch_ = 0;
    heldHave_ = 0;
    addressSet_ = addressTried_ = wideVoice_ = false;
  }
  void event()
  {
    observeLink();
    const bool complete = rx_[1] == kEvCommandComplete;
    if (buffered_ < 7 || (!complete && rx_[1] != kEvCommandStatus)) return;
    const uint16_t op = le16(rx_ + (complete ? 4 : 5));
    const uint8_t status = rx_[complete ? 6 : 3], credits = rx_[complete ? 3 : 4];
    if (complete && !status) {
      switch (op) {
      case 0x0c03:
        restart();
        addressKnown_ = false;
        return;
      case 0x1002:
        // The daemon's start needs both commands for erroneous data reporting. They are answered here.
        if (buffered_ > 25) rx_[25] |= 0x0c;
        break;
      case 0x2003:
        if (buffered_ < 15) break;
        rx_[11] &= ~0x20u; // LE bit 37, subrating
        for (unsigned i = 0; i < 8; ++i) features_[i] = rx_[7 + i];
        featuresKnown_ = true;
        break;
      case 0x100b: case 0x100d:
        if (buffered_ >= 8) codecs(op);
        break;
      default: break;
      }
    }
    if (await_ && op == await_) return ownAnswer(complete, status, credits);
    if (op == kRandomAddress && complete && !status) {
      copy(address_, sentAddress_);
      addressKnown_ = addressSet_ = true;
    }
    if (!watch_ || op != watch_) return;
    watch_ = 0;
    if (!complete) return;
    if (op == kSetAddress) {
      if (!status) {
        if (Early *e = early(watchHandle_)) *e = {};
      } else if (status == 0x42 && keepEarly(watchHandle_, sentAddress_)) {
        rx_[6] = 0;   // Unknown Advertising Identifier: kept for the set's creation, whose answer then has the real status
      }
    } else if (!status && buffered_ <= sizeof held_) {
      copy(sentAddress_, early(watchHandle_)->address);
      for (unsigned i = 0; i < buffered_; ++i) held_[i] = rx_[i];
      heldHave_ = buffered_;
      buffered_ = 0;
      step_ = SetAddress;
      ++stats_.addressReplays;
    }
  }

  uint8_t frame_[5 + 65535] = {}, own_[4 + 8] = {};
  uint32_t have_ = 0, sent_ = 0, need_ = 0, ownHave_ = 0;
  uint8_t rx_[3 + 255] = {}, reply_[6 + 9] = {}, held_[16] = {};
  unsigned header_ = 0, buffered_ = 0, delivered_ = 0, payload_ = 0, local_ = 0, heldHave_ = 0;

  Voice links_[16] = {};
  Handles le_ = {}, length_ = {}, phy_ = {};
  unsigned leLinks_ = 0;
  Stats stats_ = {};
  bool wideVoice_ = false;
  enum Codec : uint8_t { Unasked, NoMsbc, Msbc } codec_ = Unasked;
  struct Wide {
    uint16_t host, handle;
    bool on;
    uint8_t first, second;
  } wide_ = {};

  uint8_t features_[8] = {};
  bool featuresKnown_ = false;
  uint8_t address_[6] = {}, sentAddress_[6] = {}, spare_[6] = {};   // all zero, as the rest: 64 KiB of zero fill, not of the file
  bool addressKnown_ = false, addressSet_ = false, addressTried_ = false;
  Early early_[16] = {};

  Step step_ = Idle, then_ = Idle;
  uint16_t await_ = 0, watch_ = 0;   // the opcode of our own command, and of a host command, whose answer comes first
  uint8_t watchHandle_ = 0;
  struct Scan {
    uint16_t host;
    uint8_t sub, enable, duplicates, params[8];
  } scan_ = {};
};

} // namespace pianobt
