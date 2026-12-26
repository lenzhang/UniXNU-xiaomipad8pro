// SPDX-License-Identifier: BSD-2-Clause-Patent
// Piano's worker-owned stock UART endpoint. Protocol references and Origin in NOTICE.md.
// One complete client frame before the first UART write. Only events need buffering
// on RX. Data headers and payloads can pass under arbitrary tty backpressure.
#pragma once
#include "HciH4.h"
#include "BtH4Boundary.h"

namespace pianobt {

class StockH4 {
 public:
  // Keep this object next to the UART staging area, outside the kernel stack and OSObject.
  void reset()
  {
    have_ = sent_ = need_ = 0;
    header_ = buffered_ = delivered_ = payload_ = local_ = 0;
    scan_ = {};
    clearLinks();
  }
  bool outputPending() const { return local_ || (delivered_ < buffered_ && !header_); }
  bool ownsTx() const { return have_ || scan_.phase != Idle; }
  bool wireWork() const { return (need_ && have_ == need_) || (scan_.phase != Idle && !scan_.await); }
  bool wideVoice() const { return wideVoice_; }

  // The channel-6 filter observes every translated wire command and its real
  // reply. Never borrow a credit from its replay, or swallow a same-opcode
  // completion belonging to a previous standard command.
  template<class Take>
  uint32_t next(uint8_t *out, uint32_t capacity, const H4LeScanClamp &channel, Take take)
  {
    if (!capacity || local_ || (scan_.await && !sent_)) return 0;
    if (!have_ && scan_.phase != Idle) {
      if (!channel.commandReady()) return 0;
      makeScan();
    }
    if (!sent_ && scan_.phase == Idle) {
      if (!have_) {
        if (!take(frame_, 1)) return 0;
        have_ = 1;
        need_ = bt_h4_prefix(frame_[0]);
        if (!need_) {
          have_ = need_ = 0;
          return 0;
        }
      }
      if (!fill(take)) return 0;
      if (need_ == bt_h4_prefix(frame_[0])) {
        need_ += bt_h4_body(frame_);
        if (!fill(take)) return 0;
      }
      // An event is RX-only. Discard the entire misplaced frame, including
      // any command-like bytes in its payload.
      if (frame_[0] == kH4Event) {
        have_ = need_ = 0;
        return 0;
      }
      wideVoice_ = false;
      if (frame_[0] == kH4Command) {
        const uint16_t op = le16(frame_ + 1);
        if (op != 0x0c35 && !channel.credits()) return 0;
        // Type0 used to request Extended Advertising Reports. Subscribe
        // when the controller reports Extended Advertising support.
        if (op == 0x2001 && frame_[3] >= 8 && (frame_[4] & 1) && extended_) frame_[5] |= 0x10;
        if (op >= 0xfc00) {
          if (!channel.commandReady()) return 0;
          if (!vendor(op, channel.scanning(), channel.credits())) {
            have_ = need_ = 0;
            return 0;
          }
          makeScan();
        } else if (op == H4SyncEnhancer::kSetup || op == H4SyncEnhancer::kAccept) {
          Voice *v = voice(op);
          wideVoice_ = v && v->wide;
        }
      } else if (frame_[0] == kH4Acl && (frame_[2] & 0x30) == 0x20) {
        const uint16_t h = le16(frame_ + 1) & 0xfff;
        if (le_[h / 8] & (1u << (h % 8))) frame_[2] &= ~0x20u;
      }
    }
    const uint32_t n = need_ - sent_ < capacity ? need_ - sent_ : capacity;
    for (uint32_t i = 0; i < n; ++i) out[i] = frame_[sent_ + i];
    sent_ += n;
    if (sent_ == need_) have_ = need_ = sent_ = 0;
    return n;
  }

  // Called after the raw controller fault fence, voice mapper, coexistence
  // filter and SCO splitter. Retain exactly the bytes accepted from input.
  // A local error cannot splice itself into a real H4 packet, even across calls.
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
  template<class Take> bool fill(Take &take)
  {
    while (have_ < need_) {
      const uint32_t got = take(frame_ + have_, need_ - have_);
      if (!got) return false;
      have_ += got;
    }
    return true;
  }
  uint8_t frame_[5 + 65535] = {};
  uint32_t have_ = 0, sent_ = 0, need_ = 0;
  uint8_t rx_[3 + 255] = {}, reply_[9] = {};
  unsigned header_ = 0, buffered_ = 0, delivered_ = 0, payload_ = 0, local_ = 0;

  // The handle and peer address come from a real successful BR/EDR ACL
  // Connection Complete. If tracking fills up, refuse WBS for untracked links.
  struct Voice {
    bool valid, wide;
    uint16_t handle;
    uint8_t peer[6];
  };
  Voice links_[16] = {};
  uint8_t le_[4096 / 8] = {};
  bool msbc_ = false, wideVoice_ = false, extended_ = false;
  void clearLinks()
  {
    for (auto &v : links_) v = {};
    for (auto &b : le_) b = 0;
    msbc_ = wideVoice_ = extended_ = false;
  }
  Voice *findVoice(uint16_t handle)
  {
    for (auto &v : links_) if (v.valid && v.handle == handle) return &v;
    return nullptr;
  }
  Voice *voice(uint16_t op)
  {
    if (op == H4SyncEnhancer::kSetup)
      return frame_[3] >= 2 ? findVoice(le16(frame_ + 4)) : nullptr;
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
    if (rx_[1] == 0x3e && buffered_ >= 7 && !rx_[4] &&
        (rx_[3] == 1 || rx_[3] == 0x0a || rx_[3] == 0x29)) {
      const unsigned h = le16(rx_ + 5) & 0xfff;
      le_[h / 8] |= 1u << (h % 8);
    }
    if (buffered_ < 7 || rx_[3]) return;
    const uint16_t h = le16(rx_ + 4) & 0xfff;
    if (rx_[1] == 5) {
      if (auto *v = findVoice(h)) *v = {};
      le_[h / 8] &= ~(1u << (h % 8));
    } else if (rx_[1] == 3 && buffered_ >= 14 && rx_[12] == 1) {
      Voice *v = findVoice(h);
      if (!v) for (auto &slot : links_) if (!slot.valid) { v = &slot; break; }
      if (!v) return;
      *v = {true, false, h, {}};
      for (unsigned i = 0; i < 6; ++i) v->peer[i] = rx_[6 + i];
    }
  }
  enum Phase { Idle, Stop, Params, Enable };
  struct Scan {
    Phase phase;
    uint16_t await, host;
    uint8_t sub, enable, duplicates, params[8];
  } scan_ = {};

  static unsigned completion(uint8_t *dst, uint16_t op, uint8_t status, uint8_t credits,
                             bool echo, uint8_t first, uint8_t second)
  {
    const uint8_t params[] = {credits, uint8_t(op), uint8_t(op >> 8), status, first, second};
    dst[0] = kH4Event;
    dst[1] = kEvCommandComplete;
    dst[2] = echo ? 6 : 4;
    for (unsigned i = 0; i < dst[2]; ++i) dst[3 + i] = params[i];
    return 3 + dst[2];
  }
  bool vendor(uint16_t op, bool scanning, uint8_t credits)
  {
    const uint8_t *p = frame_ + 4;
    const unsigned n = frame_[3];
    const uint8_t a = n ? p[0] : 0, b = n >= 2 ? p[1] : 0;
    if (op == 0xfe29 && n >= 3) {
      scan_ = {Enable, 0, op, 0, uint8_t(a != 0), p[2], {}};
      return true;
    }
    const bool srs = op == 0xfdd0;
    const bool multi = b == 0x39;
    if (srs && a == 4 && ((b == 1 && n >= 11) || (multi && n >= 20))) {
      const bool start = multi ? p[9] && p[18] : p[2] != 0;
      if (!start || !multi || (n >= 25 && p[18] == 1)) {
        scan_ = {Enable, 0, op, b, uint8_t(start), uint8_t(start ? p[multi ? 13 : 3] : 0), {}};
        if (start) {
          scan_.phase = scanning ? Stop : Params;
          scan_.params[0] = p[multi ? 16 : 5];
          scan_.params[1] = p[multi ? 17 : 6];
          scan_.params[2] = 1;  // one 1M PHY block
          scan_.params[3] = p[multi ? 20 : 4];
          for (unsigned i = 0; i < 4; ++i) scan_.params[4 + i] = p[(multi ? 21 : 7) + i];
        }
        return true;
      }
    }
    // Local codec policy is the only vendor write implemented here. Do not
    // report a Broadcom revision, ACK a controller write or invent mSBC.
    uint8_t status = 1; // Unknown HCI Command
    if (n >= 5 && ((srs && a == 7 && b == 4) || op == 0xfd02)) {
      Voice *v = findVoice(le16(p + 3));
      const bool on = p[srs ? 2 : 0] != 0;
      if (v && (!on || (msbc_ && (srs || le16(p + 1) == 2)))) {
        v->wide = on;
        status = 0;
      } else status = v ? 0x11 : 0x02;
    }
    local_ = completion(reply_, op, status, credits, status || srs, a, b);
    return false;
  }
  void makeScan()
  {
    const bool params = scan_.phase == Params;
    const bool on = scan_.phase == Enable && scan_.enable;
    const uint8_t enable[6] = {uint8_t(on), uint8_t(on ? scan_.duplicates : 0)};
    scan_.await = params ? 0x2041 : 0x2042;
    have_ = need_ = uint32_t(h4Command(frame_, sizeof frame_, scan_.await,
                                       params ? scan_.params : enable, params ? 8 : 6));
  }
  void event()
  {
    observeLink();
    const bool complete = rx_[1] == kEvCommandComplete;
    if (buffered_ < 7 || (!complete && rx_[1] != kEvCommandStatus)) return;
    const uint16_t op = le16(rx_ + (complete ? 4 : 5));
    const uint8_t status = rx_[complete ? 6 : 3], credits = rx_[complete ? 3 : 4];
    if (complete && !status) {
      if (op == 0x0c03) {
        clearLinks();
        scan_ = {};
      }
      if (op == 0x2003 && buffered_ >= 15) {
        extended_ = (rx_[8] & 0x10) != 0;
        rx_[11] &= ~0x20u; // LE bit 37, subrating
      }
      if ((op == 0x100b || op == 0x100d) && buffered_ >= 8) {
        // Read Local Supported Codecs v2 lists ACL, SCO/eSCO, CIS, BIS
        // in bits 0..3 respectively. A CIS codec cannot establish HFP.
        constexpr uint8_t scoTransport = 1u << 1;
        const unsigned stride = op == 0x100b ? 1 : 2;
        msbc_ = false;
        if (8u + stride * rx_[7] <= buffered_)
          for (unsigned i = 0; i < rx_[7]; ++i) {
            const auto *entry = rx_ + 8 + stride * i;
            if (entry[0] == 5 && (stride == 1 || (entry[1] & scoTransport))) msbc_ = true;
          }
        if (!msbc_) for (auto &v : links_) v.wide = false;
      }
    }
    if (!scan_.await || op != scan_.await) return;
    scan_.await = 0;
    if (complete && !status && scan_.phase != Enable) {
      scan_.phase = scan_.phase == Stop ? Params : Enable;
      buffered_ = 0;
      return;
    }
    if (complete)
      buffered_ = completion(rx_, scan_.host, status, credits, scan_.host == 0xfdd0, 4, scan_.sub);
    else {
      rx_[5] = uint8_t(scan_.host);
      rx_[6] = uint8_t(scan_.host >> 8);
    }
    scan_ = {};
  }
};

} // namespace pianobt
