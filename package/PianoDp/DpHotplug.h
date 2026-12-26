// SPDX-License-Identifier: GPL-2.0-or-later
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

// Io supplies the trainDpLink callbacks plus readEdid(offset, bytes, size),
// startStream(link, timing) and teardown(). readEdid maps a linear EDID offset
// to a complete I2C-over-AUX read; Ack promises the full chunk. teardown clears
// adapter state after any attempted plug, including failed AUX probes and partially started streams.
class DpHotplug {
 public:
  DpHotplug() = default;
  DpHotplug(const DpHotplug &) = delete;
  DpHotplug &operator=(const DpHotplug &) = delete;

  DpHotplugStatus status() const { return status_; }
  DpLink link() const { return link_; }
  const DpExternalModes &modes() const { return modes_; }
  // The service vector is diagnostic. This model handles topology and link status.
  const DpHpdIrq &lastIrq() const { return lastIrq_; }

  template <typename Io>
  DpHotplugStatus hpd(Io &io, bool high, bool irq, unsigned pinLanes)
  {
    if (!high) {
      disconnect(io);
      lastIrq_ = {};
      return status_;
    }
    if (pinLanes_ != pinLanes) lastIrq_ = {};
    if (status_ != DpHotplugStatus::Disconnected && pinLanes_ == pinLanes) {
      if (!irq) return status_;
      if (status_ == DpHotplugStatus::Active && readIrq(io)) {
        if (caps_.hasSinkCount() && !lastIrq_.sinkCount) {
          disconnect(io);
          pinLanes_ = pinLanes;
          return status_ = branchStatus(lastIrq_.sinkCount);
        }
        if (lastIrq_.linkHealthy && !(caps_.hasSinkCount() && lastIrq_.downstreamChanged)) return status_;
      }
    }

    disconnect(io);
    pinLanes_ = pinLanes;
    if (!validDpLaneCount(pinLanes)) return status_ = DpHotplugStatus::InvalidPinLanes;

    status_ = activate(io);
    if (status_ != DpHotplugStatus::Active) io.teardown();
    return status_;
  }

 private:
  DpHotplugStatus status_ = DpHotplugStatus::Disconnected;
  unsigned pinLanes_ = 0;
  DpLink link_{};
  DpExternalModes modes_{};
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
    caps_ = {};
    status_ = DpHotplugStatus::Disconnected;
    pinLanes_ = 0;
    if (wasActive) io.teardown();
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
  DpHotplugStatus activate(Io &io)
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

    EdidInfo edid;
    if (parseEdidPrefix(bytes, length, edid) != EdidStatus::Ok) return DpHotplugStatus::BadEdid;
    const DpTrainResult training = dp_train_detail::trainWithCaps(io, pinLanes_, caps);
    if (training.status != DpTrainStatus::Trained) return DpHotplugStatus::TrainFailed;

    const DpExternalModes modes = buildDpExternalModes(edid, training.link, DpPixelFormat::Rgb8);
    if (!modes.count) return DpHotplugStatus::NoMode;
    if (!io.startStream(training.link, modes.modes[0])) return DpHotplugStatus::StreamFailed;
    link_ = training.link;
    modes_ = modes;
    caps_ = caps;
    return DpHotplugStatus::Active;
  }
};

} // namespace pianodp
