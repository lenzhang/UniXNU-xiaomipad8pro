// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted portions (yzddmr6/onepluspad-2pro-macos drivers/soc/dp/DpHotplug.h, commits 8c5a3517, b564a441, db5285e3, eb17a7c0, 94d3ce3d)
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Offline hotplug model for one routed SST sink. Events are serialized.
#pragma once
#include "DpExternalModes.h"

namespace pianodp {

enum class DpHotplugStatus : uint8_t {
  Disconnected, Active, InvalidPinLanes, EdidAuxError, BadEdid, TrainFailed, NoMode, StreamFailed,
  NoSink, UnsupportedTopology,
};

constexpr uint32_t kDpSinkCount = 0x200;
constexpr uint32_t kDpPowerState = 0x600; // DPCD SET_POWER (bits 2:0: 0x01 D0, 0x02 D3, 0x05 D3 with AUX on)
constexpr uint8_t kDpSetPowerD0 = 0x01, kDpSetPowerD3 = 0x02, kDpSetPowerStateMask = 0x07;
constexpr size_t kDpHpdIrqBytes = 8; // DPCD 0x200–0x207
constexpr size_t kDpEdidAuxChunk = 16;
static_assert(kEdidBlockBytes % kDpEdidAuxChunk == 0);
constexpr unsigned kDpEdidAuxAttempts = 4, kDpEdidAuxRetryDelayUs = 400;
// DPCD 0x201 DEVICE_SERVICE_IRQ_VECTOR bit 1 and 0x218 DP_TEST_REQUEST / 0x260 DP_TEST_RESPONSE bits (drm_dp.h).
constexpr uint32_t kDpServiceVector = 0x201, kDpTestRequest = 0x218, kDpTestResponse = 0x260, kDpTestEdidChecksum = 0x261;
constexpr uint8_t kDpAutomatedTestRequest = 1u << 1;
constexpr uint8_t kDpTestLinkTraining = 1u << 0, kDpTestLinkEdidRead = 1u << 2;
constexpr uint8_t kDpTestAck = 1u << 0, kDpTestNak = 1u << 1, kDpTestEdidChecksumWrite = 1u << 2;

constexpr unsigned dpSinkCount(uint8_t byte, uint8_t revision)
{
  return (byte & 0x3f) | (revision >= 0x12 ? (byte & 0x80) >> 1 : 0);
}

struct DpHpdIrq {
  unsigned sinkCount = 0;
  uint8_t serviceVector = 0;
  bool contentProtectionReady = false, downstreamChanged = false, linkStatusUpdated = false, linkHealthy = false;
  // Per-phase link status (0x202-0x204): all active lanes / interlane alignment.
  bool clockRecoveryOk = false, channelEqualizationOk = false, symbolLocked = false, alignOk = false;
};

inline bool parseDpHpdIrq(const uint8_t *bytes, size_t length, uint8_t revision, unsigned lanes, DpHpdIrq &irq)
{
  irq = {};
  if (!bytes || length < kDpHpdIrqBytes || !validDpLaneCount(lanes)) return false;
  irq.sinkCount = dpSinkCount(bytes[0], revision);
  irq.serviceVector = bytes[1] & (revision >= 0x12 ? 0x7f : 0x4f);
  irq.contentProtectionReady = bytes[0] & 0x40;
  irq.downstreamChanged = bytes[4] & 0x40;
  irq.linkStatusUpdated = bytes[4] & 0x80;
  const uint8_t *status = bytes + 2;
  irq.clockRecoveryOk = dp_train_detail::allLanesHaveStatus(status, lanes, dp_train_detail::kCrDone);
  irq.channelEqualizationOk = dp_train_detail::allLanesHaveStatus(status, lanes, 1u << 1);
  irq.symbolLocked = dp_train_detail::allLanesHaveStatus(status, lanes, 1u << 2);
  irq.alignOk = (status[2] & dp_train_detail::kAlignDone) != 0;
  irq.linkHealthy = irq.alignOk && irq.clockRecoveryOk && irq.channelEqualizationOk && irq.symbolLocked;
  return true;
}

// Io supplies the trainDpLink callbacks plus readEdid(offset, bytes, size), compress(config), before the link is trained for a
// compressed stream, startStream(link, timing) and teardown(). readEdid maps a linear EDID offset to a complete I2C-over-AUX read;
// Ack promises the full chunk. teardown clears adapter state after any attempted plug, including failed AUX probes and
// partially started streams.
class DpHotplug {
 public:
  DpHotplug() = default;
  DpHotplug(const DpHotplug &) = delete;
  DpHotplug &operator=(const DpHotplug &) = delete;

  DpHotplugStatus status() const { return status_; }
  DpLink link() const { return link_; }
  const DpExternalModes &modes() const { return modes_; }
  size_t mode() const { return mode_; }   // the one streaming, an index of modes()
  const EdidInfo &edid() const { return edid_; }
  // The service vector is diagnostic. This model handles topology and link status.
  const DpHpdIrq &lastIrq() const { return lastIrq_; }
  // The mode the next hpd() streams, and later ones for as long as the sink stays and offers it.
  void choose(const DpExternalTiming &timing) { chosen_ = timing; }

  template <typename Io>
  DpHotplugStatus hpd(Io &io, bool high, bool irq, unsigned pinLanes)
  {
    if (!high) {
      disconnect(io);
      lastIrq_ = {};
      chosen_ = {};
      return status_;
    }
    if (pinLanes_ != pinLanes) lastIrq_ = {};
    const bool active = status_ == DpHotplugStatus::Active;
    const bool stands = status_ != DpHotplugStatus::Disconnected && pinLanes_ == pinLanes && (!irq || (active && readIrq(io)));
    if (stands && active) {
      if (!irq) {
        if (pick(modes_) == mode_) return status_;
      } else {
        if (caps_.hasSinkCount() && !lastIrq_.sinkCount) {
          disconnect(io);
          pinLanes_ = pinLanes;
          return status_ = branchStatus(lastIrq_.sinkCount);
        }
        if (lastIrq_.linkHealthy && !(caps_.hasSinkCount() && lastIrq_.downstreamChanged) && pick(modes_) == mode_)
          return status_;
      }
    } else if (stands && !irq) {
      return status_;
    }
    // Same plug and standing link: only the mode changes or the dock pulsed; its EDID is still good.
    const bool sameSink = active && stands && !(irq && (!lastIrq_.linkHealthy || lastIrq_.downstreamChanged));
    return restart(io, pinLanes, sameSink);
  }

 private:
  DpHotplugStatus status_ = DpHotplugStatus::Disconnected;
  unsigned pinLanes_ = 0;
  DpLink link_{};
  DpExternalModes modes_{};
  size_t mode_ = 0;
  DpExternalTiming chosen_{};
  EdidInfo edid_{};
  DpReceiverCaps caps_{};
  DpHpdIrq lastIrq_{};

  static constexpr DpHotplugStatus branchStatus(unsigned sinks)
  {
    if (!sinks) return DpHotplugStatus::NoSink;
    return DpHotplugStatus::Active;
  }

  template <typename Io>
  void disconnect(Io &io)
  {
    const bool wasActive = status_ == DpHotplugStatus::Active;
    link_ = {};
    modes_ = {};
    mode_ = 0;
    edid_ = {};
    caps_ = {};
    status_ = DpHotplugStatus::Disconnected;
    pinLanes_ = 0;
    if (wasActive) io.teardown();
  }

  size_t pick(const DpExternalModes &modes) const
  {
    for (size_t i = 0; i < modes.count; ++i)
      if (modes.modes[i] == chosen_) return i;
    return modes.preferred < modes.count ? modes.preferred : 0;
  }

  template <typename Io>
  DpHotplugStatus restart(Io &io, unsigned pinLanes, bool sameSink)
  {
    EdidInfo edid;
    if (sameSink) edid = edid_;   // only the mode changes: a dock that is busy with its output may not answer for it now
    disconnect(io);
    pinLanes_ = pinLanes;
    if (!validDpLaneCount(pinLanes)) return status_ = DpHotplugStatus::InvalidPinLanes;
    status_ = activate(io, edid);
    if (status_ != DpHotplugStatus::Active) io.teardown();
    return status_;
  }

  template <typename Io>
  bool readIrq(Io &io)
  {
    lastIrq_ = {};
    uint8_t bytes[kDpHpdIrqBytes]{};
    return io.auxRead(kDpSinkCount, bytes, sizeof bytes) == DpAuxStatus::Ack &&
           parseDpHpdIrq(bytes, sizeof bytes, caps_.revision, link_.lanes, lastIrq_);
  }

  template <typename Io>
  DpHotplugStatus readDisplay(Io &io, EdidInfo &edid)
  {
    uint8_t bytes[kEdidMaxBytes]{};
    size_t length = kEdidBlockBytes;
    for (size_t offset = 0; offset < length; offset += kDpEdidAuxChunk) {
      for (unsigned attempt = 1;; ++attempt) {
        const DpAuxStatus reply = io.readEdid(offset, bytes + offset, kDpEdidAuxChunk);
        if (reply == DpAuxStatus::Ack) break;
        if (reply == DpAuxStatus::HpdLost || reply == DpAuxStatus::IoError)
          return DpHotplugStatus::EdidAuxError;
        if (attempt == kDpEdidAuxAttempts) {
          if (offset < kEdidBlockBytes) return DpHotplugStatus::EdidAuxError;
          length = offset;
          break;
        }
        io.delayUs(kDpEdidAuxRetryDelayUs);
      }
      if (offset + kDpEdidAuxChunk == kEdidBlockBytes) {
        if (!edid_detail::edidHeaderOk(bytes) || !edid_detail::edidChecksumOk(bytes))
          return DpHotplugStatus::BadEdid;
        length = (size_t(bytes[126]) + 1) * kEdidBlockBytes;
        if (length > sizeof bytes) length = sizeof bytes;
      }
    }
    if (parseEdidPrefix(bytes, length, edid) != EdidStatus::Ok) return DpHotplugStatus::BadEdid;
    return DpHotplugStatus::Active;
  }

  template <typename Io>
  sm8750dp::DpDscSinkCaps readDsc(Io &io)
  {
    uint8_t fec = 0, dsc[sm8750dp::kDpDscCapBytes]{};
    if (io.auxRead(sm8750dp::kDpFecCapability, &fec, 1) != DpAuxStatus::Ack || !(fec & 1)) return {};
    return io.auxRead(sm8750dp::kDpDscSupport, dsc, sizeof dsc) == DpAuxStatus::Ack ? sm8750dp::dpDscSinkCaps(dsc)
                                                                                    : sm8750dp::DpDscSinkCaps{};
  }

  template <typename Io>
  DpHotplugStatus activate(Io &io, EdidInfo &edid, bool compressed = true)
  {
    DpReceiverCaps caps;
    DpAuxStatus aux;
    if (!dp_train_detail::readReceiverCaps(io, caps, aux)) return DpHotplugStatus::TrainFailed;
    if (caps.hasSinkCount()) {
      uint8_t count = 0;
      if (io.auxRead(kDpSinkCount, &count, 1) != DpAuxStatus::Ack) return DpHotplugStatus::TrainFailed;
      const DpHotplugStatus topology = branchStatus(dpSinkCount(count, caps.revision));
      if (topology != DpHotplugStatus::Active) return topology;
    }

    if (!edid.modeCount) {
      const DpHotplugStatus read = readDisplay(io, edid);
      if (read != DpHotplugStatus::Active) return read;
    }
    sm8750dp::DpDscSinkCaps sink{};
    bool dscRead = false;
    const auto buildModes = [&](DpLink budget) {
      DpExternalModes table = buildDpExternalModes(edid, budget, DpPixelFormat::Rgb8);
      if (compressed && caps.revision >= 0x14 && !edid.tile.multiTile() && edid.modeCount <= EdidInfo::kMaxModes) {
        DpExternalTiming beyond;
        for (size_t i = 0; i < edid.modeCount; ++i) {
          if (!dpNeedsDsc(edid.modes[i], budget, beyond)) continue;
          if (!dscRead) {
            sink = readDsc(io);
            dscRead = true;
          }
          addCompressedModes(table, edid, budget, sink);
          break;
        }
      }
      addFallback4k30Mode(table, edid, budget);
      return table;
    };

    // Offered is what the best link carries; the link runs as fast as the mode needs.
    const DpLink best = dp_train_detail::bestDpLink(pinLanes_, caps);
    DpExternalModes modes = buildModes(best);
    if (!modes.count) return DpHotplugStatus::NoMode;
    size_t mode = pick(modes);
    DpLink link{};
    if (modes.modes[mode].dsc) {
      sm8750dp::DpDscConfig dsc = sm8750dp::dpDscConfig(modes.modes[mode].horizontal.active, modes.modes[mode].vertical.active,
                                                        modes.modes[mode].pixelHz / 1000, sink);
      const uint32_t khz = modes.modes[mode].pixelHz / 1000;
      if (!dsc.slices || !io.compress(dsc)) {
        io.teardown();
        return activate(io, edid, false);
      }
      const DpTrainResult training = dp_train_detail::trainWithCaps(io, pinLanes_, caps, khz, true);
      if (training.status != DpTrainStatus::Trained) return DpHotplugStatus::TrainFailed;
      link = training.link;
      if (!dpCarries(link, khz, true)) {
        modes = buildModes(link);
        if (!modes.count) return DpHotplugStatus::NoMode;
        mode = pick(modes);
        if (!modes.modes[mode].dsc) {
          io.teardown();
          return activate(io, edid, false);
        }
        dsc = sm8750dp::dpDscConfig(modes.modes[mode].horizontal.active, modes.modes[mode].vertical.active,
                                    modes.modes[mode].pixelHz / 1000, sink);
        if (!dsc.slices || !io.compress(dsc)) {
          io.teardown();
          return activate(io, edid, false);
        }
      }
      if (!io.startStream(link, modes.modes[mode])) {
        io.teardown();
        return activate(io, edid, false);
      }
    } else {
      const DpTrainResult training = dp_train_detail::trainWithCaps(io, pinLanes_, caps, modes.modes[mode].pixelHz / 1000);
      if (training.status != DpTrainStatus::Trained) return DpHotplugStatus::TrainFailed;
      link = training.link;
      if (!dpCarries(link, modes.modes[mode].pixelHz / 1000)) {
        modes = buildModes(link);
        if (!modes.count) return DpHotplugStatus::NoMode;
        mode = pick(modes);
        if (modes.modes[mode].dsc) {
          const uint32_t dscKhz = modes.modes[mode].pixelHz / 1000;
          const sm8750dp::DpDscConfig dsc = sm8750dp::dpDscConfig(modes.modes[mode].horizontal.active,
                                                                  modes.modes[mode].vertical.active, dscKhz, sink);
          bool ok = dsc.slices && io.compress(dsc);
          if (ok) {
            const DpTrainResult dscTraining = dp_train_detail::trainWithCaps(io, link.lanes, caps, dscKhz, true, link.rateKhz);
            link = dscTraining.link;
            ok = dscTraining.status == DpTrainStatus::Trained && dpCarries(link, dscKhz, true) &&
                 io.startStream(link, modes.modes[mode]);
          }
          if (!ok) {
            io.teardown();
            return activate(io, edid, false);
          }
          link_ = link;
          modes_ = modes;
          mode_ = mode;
          edid_ = edid;
          caps_ = caps;
          return DpHotplugStatus::Active;
        }
      }
      if (!io.startStream(link, modes.modes[mode])) return DpHotplugStatus::StreamFailed;
    }
    link_ = link;
    modes_ = modes;
    mode_ = mode;
    edid_ = edid;
    caps_ = caps;
    return DpHotplugStatus::Active;
  }
};

} // namespace pianodp
