// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted portions (DpOutput.h, DpHotplug.h, see UPSTREAM)
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro, 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
#include "DpAuxEngine.h"
#include "DpHotplug.h"

namespace pianodp {
namespace {

constexpr size_t kAuxMaxBytes = 16;
constexpr unsigned kAuxPollUs = 100, kAuxTimeoutUs = 250000;
constexpr uint32_t kDpcdEnd = 1u << 20;
constexpr uint8_t kDdcSegment = 0x30, kDdcEdid = 0x50;
constexpr uint8_t kWireNativeReplyMask = 0x3, kWireNativeDefer = 0x2, kWireI2cDefer = 0x8;
constexpr uint64_t kAuxIrq = kDpAhb + kAhbIntrStatus, kLinkIrq = kDpAhb + kAhbIntrStatus2;
constexpr uint64_t kMainlink = kDpLink + kLinkMainlinkCtrl, kLinkState = kDpLink + kLinkStateCtrl;
// Sink power stage mirrored from drivers/gpu/drm/msm/dp/dp_link.c's msm_dp_aux_link_power_up()/_down() (dp_link.c:51-100,
// DPCD >= 0x11 gate, read-modify-write of DP_SET_POWER 0x600) and its call sites in dp_display.c:336-342 and 1557-1578.
constexpr uint8_t kDpDpcdRev = 0x000;
constexpr unsigned kSinkPowerRetries = 3, kSinkPowerSettleUs = 1000; // reference: 3 writes, usleep_range(1000, 2000)

uint8_t fifoByte(uint32_t word) { return uint8_t(word >> kAuxFifoByteShift); }

} // namespace

bool DpAuxEngine::hpd(const PortEvent &event)
{
  if (level_ <= 1 || !combo_ || !event.valid || event.port != 0) return false;
  if (!event.dp || !event.hpd || event.mux == kMuxNone) return close();

  const PinInfo pin = pinInfo(event.pin);
  if (!activeDpRoute(event)) {
    close();
    return false;
  }
  if (auxOn_ && !closing_ && pin_ == event.pin && orientation_ == event.orientation) return connected();
  if (!close() || !connected() || __atomic_test_and_set(&combo_->leased_, __ATOMIC_ACQUIRE)) return false;
  owns_ = true;
  if (!combo_->begin(level_, pin, event.orientation == 1, ticket_) || !connected()) {
    close();
    return false;
  }

  savedAuxCtrl_ = io().read(kDpAux + kAuxCtrl);
  savedTimeout_ = io().read(kDpAux + kAuxTimeoutCount);
  savedLimits_ = io().read(kDpAux + kAuxLimits);
  const uint32_t auxIrq = io().read(kAuxIrq);
  if (savedAuxCtrl_ == UINT32_MAX || auxIrq == UINT32_MAX ||
      savedTimeout_ == UINT32_MAX || savedLimits_ == UINT32_MAX || !connected()) {
    close();
    return false;
  }
  savedAuxMasks_ = auxIrq & (kAuxInterrupts << kDpIrqMaskShift);
  auxOn_ = true; // Close also owns rollback of a partially programmed AUX block.
  io().write(kDpAux + kAuxTimeoutCount, 0xffff);
  io().write(kDpAux + kAuxLimits, 0xffff);
  io().write(kDpAux + kAuxCtrl, savedAuxCtrl_ | kAuxEnable);
  // Poll local status while keeping the DP source off the panel's MDSS IRQ.
  io().write(kAuxIrq, (auxIrq & kDpIrqMaskBits & ~(kAuxInterrupts << kDpIrqMaskShift)) |
                       ((auxIrq & kAuxInterrupts) << kDpIrqAckShift));
  if (io().read(kDpAux + kAuxCtrl) != (savedAuxCtrl_ | kAuxEnable) ||
      io().read(kDpAux + kAuxTimeoutCount) != 0xffff || io().read(kDpAux + kAuxLimits) != 0xffff) {
    close();
    return false;
  }
  pin_ = event.pin;
  orientation_ = event.orientation;
  return true;
}

bool DpAuxEngine::close()
{
  irqRetry_ = testTrainingIssued_ = false;
  settling_ = downstreamPending_ = false;
  if (!owns_) return true;
  closing_ = true;
  if (drain_ && !drain_(drainContext_)) return false;
  // Reference order (msm_dp_display_atomic_disable -> _unprepare, dp_display.c:1534-1578): push idle, write D3, then
  // mainlink disable/reset and PHY power off. Best effort: the D3 write never holds the shared route restore.
  if (videoOn_ && connected()) pushIdle(ticket_ ? ticket_ : &activeTicket_);
  if (dscActive_ && auxOn_ && connected()) {
    const uint8_t off = 0;
    transfer(sm8750dp::kDpDscEnable, &off, nullptr, 1, 0);
    transfer(sm8750dp::kDpFecConfiguration, &off, nullptr, 1, 0);
  }
  dscActive_ = false;
  dsc_ = {};
  if (auxOn_ && trained_) sinkPowerDown();
  if (!stopMainlink()) return false;
  if (auxOn_) {
    if (!combo_->ops_.ready(io().context, DpResource::AuxClocks)) return false;
    io().write(kDpAux + kAuxTransCtrl, 0);
    const uint32_t irq = io().read(kAuxIrq);
    if (irq == UINT32_MAX) return false;
    io().write(kAuxIrq, (irq & kDpIrqMaskBits & ~(kAuxInterrupts << kDpIrqMaskShift)) | savedAuxMasks_ |
                        ((irq & kAuxInterrupts) << kDpIrqAckShift));
    io().write(kDpAux + kAuxCtrl, savedAuxCtrl_);
    io().write(kDpAux + kAuxTimeoutCount, savedTimeout_);
    io().write(kDpAux + kAuxLimits, savedLimits_);
    const uint32_t restoredIrq = io().read(kAuxIrq);
    if (io().read(kDpAux + kAuxTransCtrl) != 0 || io().read(kDpAux + kAuxCtrl) != savedAuxCtrl_ ||
        io().read(kDpAux + kAuxTimeoutCount) != savedTimeout_ || io().read(kDpAux + kAuxLimits) != savedLimits_ ||
        restoredIrq == UINT32_MAX || (restoredIrq & (kAuxInterrupts << kDpIrqMaskShift)) != savedAuxMasks_) return false;
    auxOn_ = false;
  }
  if (!combo_->end()) return false;
  owns_ = false;
  closing_ = false;
  activeTicket_ = {};
  sessionGeneration_ = 0;
  return true;
}

void DpAuxEngine::ackAux(uint32_t status)
{
  const uint32_t ack = (status & kAuxInterrupts) << kDpIrqAckShift;
  if (ack) io().write(kAuxIrq, (status & kDpIrqMaskBits) | ack);
}

void DpAuxEngine::clearPhyIrq()
{
  io().read(kDpAux + kAuxPhyIrqStatus);
  io().write(kDpAux + kAuxPhyIrqClear, 0x1f);
  io().write(kDpAux + kAuxPhyIrqClear, 0x9f);
  io().write(kDpAux + kAuxPhyIrqClear, 0);
}

void DpAuxEngine::resetAux()
{
  const uint32_t ctrl = io().read(kDpAux + kAuxCtrl);
  if (ctrl == UINT32_MAX) return;
  io().write(kDpAux + kAuxCtrl, ctrl | kAuxReset);
  io().delay(1000);
  io().write(kDpAux + kAuxCtrl, ctrl & ~kAuxReset);
}

DpAuxStatus DpAuxEngine::transfer(uint32_t address, const uint8_t *tx, uint8_t *rx, size_t length, uint32_t flags,
                                  bool checkConnected)
{
  if (checkConnected && !connected()) return DpAuxStatus::HpdLost;
  const bool i2c = flags & kAuxI2c;
  const uint8_t header[] = {uint8_t((address >> 16) | (rx ? 0x10 : 0)),
                           uint8_t(address >> 8), uint8_t(address), uint8_t(length - 1)};
  const uint32_t stale = io().read(kAuxIrq);
  if (stale == UINT32_MAX) return DpAuxStatus::IoError;
  ackAux(stale);
  for (unsigned i = 0; i < sizeof header; ++i)
    io().write(kDpAux + kAuxData, (uint32_t(header[i]) << kAuxFifoByteShift) | (i ? 0 : kAuxFifoIndexWrite));
  if (tx)
    for (size_t i = 0; i < length; ++i) io().write(kDpAux + kAuxData, uint32_t(tx[i]) << kAuxFifoByteShift);

  io().write(kDpAux + kAuxTransCtrl, 0);
  clearPhyIrq();
  if (checkConnected && !connected()) return DpAuxStatus::HpdLost;
  io().write(kDpAux + kAuxTransCtrl, flags | kAuxGo);

  uint32_t irq = 0;
  for (unsigned elapsed = 0;; elapsed += kAuxPollUs) {
    if (checkConnected && !connected()) break;
    irq = io().read(kAuxIrq);
    if ((irq & kAuxInterrupts) || elapsed == kAuxTimeoutUs) break;
    io().delay(kAuxPollUs);
  }
  // The local register reference gives AUX_STATUS's address without a field
  // layout. Keep it as a diagnostic sample; the AHB flags and RX FIFO carry
  // the documented completion and reply byte.
  lastAuxStatus_ = io().read(kDpAux + kAuxStatus);
  io().write(kDpAux + kAuxTransCtrl, flags); // Drop GO before consuming RX.

  DpAuxStatus reply;
  if (checkConnected && !connected()) reply = DpAuxStatus::HpdLost;
  else if (irq == UINT32_MAX || (irq & kAuxPhyError)) reply = DpAuxStatus::IoError;
  else if ((irq & kAuxWrongAddr) || (i2c && (irq & kAuxI2cNack))) reply = DpAuxStatus::Nack;
  else if (irq & kAuxWrongCount) reply = DpAuxStatus::ShortTransfer;
  else if ((irq & kAuxTimeout) || !(irq & kAuxInterrupts)) reply = DpAuxStatus::Timeout;
  else if (i2c && (irq & kAuxI2cDefer)) reply = (irq & kAuxDone) ? DpAuxStatus::Nack : DpAuxStatus::Defer;
  else if ((irq & kAuxNackDefer) || (rx && (irq & kAuxDone))) {
    io().write(kDpAux + kAuxData, kAuxFifoIndexWrite | kAuxFifoRead);
    const uint32_t first = io().read(kDpAux + kAuxData);
    if (first == UINT32_MAX) reply = DpAuxStatus::IoError;
    else if (irq & kAuxNackDefer) {
      // The controller combines these interrupts. Use the AUX reply command
      // nibble in RX's leading byte when the controller exposes a wire reply.
      const uint8_t code = fifoByte(first) >> 4;
      reply = (code & kWireNativeReplyMask) == kWireNativeDefer || (i2c && code == kWireI2cDefer)
                ? DpAuxStatus::Defer : DpAuxStatus::Nack;
    } else {
      uint8_t data[kAuxMaxBytes];
      size_t count = 0;
      for (; count < length; ++count) {
        const uint32_t word = io().read(kDpAux + kAuxData);
        if (((word >> kAuxFifoIndexShift) & 0xff) != count) break;
        data[count] = fifoByte(word);
      }
      if (checkConnected && !connected()) reply = DpAuxStatus::HpdLost;
      else if (count == length) {
        for (size_t i = 0; i < length; ++i) rx[i] = data[i];
        reply = DpAuxStatus::Ack;
      } else reply = DpAuxStatus::ShortTransfer;
    }
  } else reply = (irq & kAuxDone) ? DpAuxStatus::Ack : DpAuxStatus::IoError;

  if (irq != UINT32_MAX) {
    ackAux(irq);
    if (irq & kAuxPhyError) clearPhyIrq();
  }
  if (reply == DpAuxStatus::Timeout && (!checkConnected || connected())) resetAux();
  return reply;
}

DpAuxStatus DpAuxEngine::native(uint32_t address, const uint8_t *tx, uint8_t *rx, size_t length)
{
  if (!auxOn_ || closing_ || (!tx && !rx) || !length || length > kAuxMaxBytes ||
      address >= kDpcdEnd || length > kDpcdEnd - address) return DpAuxStatus::IoError;
  DpAuxStatus reply = DpAuxStatus::IoError;
  for (unsigned attempt = 0; attempt < kAuxAttempts; ++attempt) {
    if (attempt) io().delay(kAuxRetryUs);
    reply = transfer(address, tx, rx, length, 0);
    if (reply == DpAuxStatus::Ack || reply == DpAuxStatus::HpdLost) break;
  }
  return reply;
}

DpAuxStatus DpAuxEngine::auxRead(uint32_t address, uint8_t *bytes, size_t length)
{
  return native(address, nullptr, bytes, length);
}

DpAuxStatus DpAuxEngine::auxWrite(uint32_t address, const uint8_t *bytes, size_t length)
{
  return native(address, bytes, nullptr, length);
}

DpAuxStatus DpAuxEngine::readEdidBlock(unsigned block, uint8_t *bytes, size_t &received)
{
  const uint8_t segment = uint8_t(block / 2), start = uint8_t((block % 2) * kEdidBlockBytes);
  constexpr uint32_t mot = kAuxI2c | kAuxNoSendStop;
  DpAuxStatus reply = DpAuxStatus::Ack;
  for (unsigned attempt = 1; attempt <= kAuxAttempts; ++attempt) {
    received = 0;
    if (segment) reply = transfer(kDdcSegment, &segment, nullptr, 1, mot);
    if (reply == DpAuxStatus::Ack) reply = transfer(kDdcEdid, &start, nullptr, 1, mot);
    for (size_t off = 0; off < kEdidBlockBytes && reply == DpAuxStatus::Ack; off += kAuxMaxBytes) {
      const bool last = off + kAuxMaxBytes == kEdidBlockBytes;
      const uint32_t flags = kAuxI2c | (off ? kAuxNoSendAddr : 0) | (last ? 0 : kAuxNoSendStop);
      reply = transfer(kDdcEdid, nullptr, bytes + off, kAuxMaxBytes, flags);
      if (reply == DpAuxStatus::Ack) received += kAuxMaxBytes;
    }
    if (reply == DpAuxStatus::Ack) return reply;
    // End a possibly held DDC transaction. Replay its segment and offset on
    // retry, since a timed-out read may have advanced the sink's pointer.
    if (reply != DpAuxStatus::HpdLost) transfer(kDdcEdid, &start, nullptr, 1, kAuxI2c);
    if (!connected()) return DpAuxStatus::HpdLost;
    if (attempt == kAuxAttempts) return reply;
    io().delay(kAuxRetryUs);
    reply = DpAuxStatus::Ack;
  }
  return reply;
}

DpEdidRead DpAuxEngine::readEdid(uint8_t *bytes, size_t capacity, size_t &length)
{
  length = 0;
  if (!bytes || capacity < kEdidBlockBytes) return DpEdidRead::InvalidBuffer;
  if (!auxOn_ || closing_) return DpEdidRead::AuxError;
  unsigned blocks = 1;
  for (unsigned block = 0; block < blocks; ++block) {
    uint8_t *data = bytes + block * kEdidBlockBytes;
    size_t received;
    const auto reply = readEdidBlock(block, data, received);
    length += received;
    if (reply != DpAuxStatus::Ack)
      return block && connected() && reply != DpAuxStatus::HpdLost ? DpEdidRead::Ok : DpEdidRead::AuxError;
    if (!edid_detail::edidChecksumOk(data)) return block ? DpEdidRead::Ok : DpEdidRead::InvalidEdid;
    if (!block) {
      if (!edid_detail::edidHeaderOk(data)) return DpEdidRead::InvalidEdid;
      blocks = unsigned(data[126]) + 1;
      if (blocks > kEdidMaxBlocks) blocks = kEdidMaxBlocks;
      if (blocks > capacity / kEdidBlockBytes) blocks = unsigned(capacity / kEdidBlockBytes);
    }
  }
  return DpEdidRead::Ok;
}

bool DpAuxEngine::readDisplay(DpDiscovery &result)
{
  result.edidRead = readEdid(result.edidRaw, sizeof result.edidRaw, result.edidLength);
  if (result.edidRead != DpEdidRead::Ok) return false;
  result.edidParse = parseEdidPrefix(result.edidRaw, result.edidLength, result.edid);
  return result.edidParse == EdidStatus::Ok;
}

bool DpAuxEngine::configureLink(DpLink link, DpDrive drive, const DpReceiverCaps &caps)
{
  if (!connected()) return false;
  if ((link.rateKhz != link_.rateKhz || link.lanes != link_.lanes) && !stopMainlink()) return false;
  if (!combo_->setPhy(link, drive, ticket_) || !connected()) return false;
  if (mainlinkOn_) return true;

  const uint32_t config = kLinkConfigProgressiveStatic | kLinkConfigSymbolClockDiv4 | kLinkConfigRgb8 |
                          ((link.lanes - 1) << kLinkConfigLanesShift) |
                          (caps.enhancedFraming ? kLinkConfigEnhanced : 0) |
                          (caps.edpAlternateScrambler ? kLinkConfigAssr : 0);
  const uint32_t control = io().read(kMainlink);
  if (control == UINT32_MAX) return false;
  const uint32_t stopped = control & ~(kMainlinkEnable | kMainlinkReset);
  io().write(kLinkState, 0);
  io().write(kMainlink, stopped);
  io().write(kMainlink, stopped | kMainlinkReset);
  io().write(kMainlink, stopped);
  io().write(kDpLink + kLinkConfigCtrl, config);
  io().write(kDpLink + kLinkLaneMap, kLinkMap0123);
  io().write(kMainlink, stopped | kMainlinkEnable | kMainlinkFrameBoundary);
  link_ = link;
  mainlinkOn_ = true;
  const uint32_t mainlink = io().read(kMainlink), configured = io().read(kDpLink + kLinkConfigCtrl);
  constexpr uint32_t controlMask = kMainlinkEnable | kMainlinkReset | kMainlinkFrameBoundary;
  constexpr uint32_t configMask = 1u | kLinkConfigRgb8 | (3u << kLinkConfigLanesShift) | kLinkConfigEnhanced | kLinkConfigAssr;
  return mainlink != UINT32_MAX && configured != UINT32_MAX &&
         (mainlink & controlMask) == (kMainlinkEnable | kMainlinkFrameBoundary) && (configured & configMask) == (config & configMask);
}

bool DpAuxEngine::setPattern(DpTrainingPattern pattern)
{
  if (pattern != DpTrainingPattern::Disabled && !connected()) return false;
  constexpr uint32_t states[] = {0, kMainlinkTps1, kMainlinkTps2, kMainlinkTps3, kMainlinkTps4};
  const uint32_t state = states[unsigned(pattern)];
  io().write(kLinkState, 0);
  if (!state) return true;
  io().write(kLinkState, state);
  return io().waitSet(kDpLink + kLinkMainlinkReady, state << kMainlinkTrainingReadyShift, 1000, 10, ticket_);
}

struct DpAuxEngine::TrainingIo {
  DpAuxEngine &engine;
  const DpReceiverCaps &caps;

  DpAuxStatus auxRead(uint32_t addr, uint8_t *data, size_t size) { return engine.auxRead(addr, data, size); }
  DpAuxStatus auxWrite(uint32_t addr, const uint8_t *data, size_t size) { return engine.auxWrite(addr, data, size); }
  bool setPhy(uint32_t rate, unsigned lanes, unsigned swing, unsigned pre)
  {
    return engine.configureLink({rate, lanes}, {swing, pre}, caps);
  }
  bool setPattern(DpTrainingPattern pattern) { return engine.setPattern(pattern); }
  void delayUs(unsigned us) { engine.io().delay(us); }
  bool connected() const { return engine.connected(); }
};

DpAuxStatus DpAuxEngine::wakeSink(DpDiscovery &result)
{
  // DP_SET_POWER is defined starting at DPCD 1.1. A sleeping sink may answer SET_POWER before it answers the revision read.
  uint8_t revision = 0;
  const DpAuxStatus rev = auxRead(kDpDpcdRev, &revision, 1);
  if (rev == DpAuxStatus::Ack) sinkRevision_ = revision;
  if (rev == DpAuxStatus::Ack && revision < 0x11) {
    result.powerWakeVerified = true;
    result.powerWakeStatus = DpAuxStatus::Ack;
    return DpAuxStatus::Ack;
  }
  uint8_t value = 0;
  result.powerWakeRead = true;
  DpAuxStatus status = auxRead(kDpPowerState, &value, 1);
  result.powerBeforeStatus = status;
  result.powerBeforeRead = status == DpAuxStatus::Ack;
  result.powerBefore = value;
  if (status != DpAuxStatus::Ack) {
    result.powerWakeStatus = status;
    return status;
  }
  const uint8_t d0 = uint8_t((value & ~kDpSetPowerStateMask) | kDpSetPowerD0);
  for (unsigned attempt = 0; attempt < kSinkPowerRetries; ++attempt) {
    const DpAuxStatus wrote = auxWrite(kDpPowerState, &d0, 1);
    if (wrote == DpAuxStatus::HpdLost) {
      status = wrote;
      break;
    }
    io().delay(kSinkPowerSettleUs);
    uint8_t after = 0;
    status = auxRead(kDpPowerState, &after, 1);
    if (status == DpAuxStatus::HpdLost) break;
    if (status == DpAuxStatus::Ack && (after & kDpSetPowerStateMask) == kDpSetPowerD0) {
      result.powerWakeVerified = true;
      result.powerWakeStatus = DpAuxStatus::Ack;
      return DpAuxStatus::Ack;
    }
    if (status == DpAuxStatus::Ack) status = wrote == DpAuxStatus::Ack ? DpAuxStatus::IoError : wrote;
  }
  result.powerWakeStatus = status;
  return status;
}

void DpAuxEngine::sinkPowerDown()
{
  // Reference msm_dp_aux_link_power_down(): read-modify-write SET_POWER to D3, one write, no retry, no settle, no read-back;
  // the caller ignores errors. transfer() bypasses native()'s closing gate because close() is already in progress here.
  if (!auxOn_ || sinkRevision_ < 0x11) return;
  uint8_t value = 0;
  // Reference power_down does not consult HPD: the sink is put to D3 on the route still active during teardown.
  if (transfer(kDpPowerState, nullptr, &value, 1, 0, false) != DpAuxStatus::Ack) return;
  value = uint8_t((value & ~kDpSetPowerStateMask) | kDpSetPowerD3);
  transfer(kDpPowerState, &value, nullptr, 1, 0, false);
}

DpTrainResult DpAuxEngine::train()
{
  DpTrainResult result{.status = DpTrainStatus::AuxError, .auxStatus = DpAuxStatus::IoError, .link = {}};
  if (!auxOn_ || closing_ || !stopMainlink()) return result;
  DpReceiverCaps caps;
  if (dp_train_detail::readReceiverCaps(*this, caps, result.auxStatus)) result = train(caps);
  else if (result.auxStatus == DpAuxStatus::Ack) result.status = DpTrainStatus::InvalidCaps;
  trained_ = result.status == DpTrainStatus::Trained;
  if (!trained_) close();
  return result;
}

DpTrainResult DpAuxEngine::train(const DpReceiverCaps &caps)
{
  TrainingIo training{*this, caps};
  return dp_train_detail::trainWithCaps(training, pinInfo(pin_).lanes, caps);
}

sm8750dp::DpDscSinkCaps DpAuxEngine::readDsc()
{
  uint8_t fec = 0, dsc[sm8750dp::kDpDscCapBytes]{};
  if (auxRead(sm8750dp::kDpFecCapability, &fec, 1) != DpAuxStatus::Ack || !(fec & 1)) return {};
  return auxRead(sm8750dp::kDpDscSupport, dsc, sizeof dsc) == DpAuxStatus::Ack ? sm8750dp::dpDscSinkCaps(dsc)
                                                                              : sm8750dp::DpDscSinkCaps{};
}

bool DpAuxEngine::compress(const pianodpu::external::DscConfig &dsc)
{
  if (!linkUsable()) return false;
  dsc_ = dsc;
  const uint8_t ready = 1;
  return auxWrite(sm8750dp::kDpFecConfiguration, &ready, 1) == DpAuxStatus::Ack;
}

bool DpAuxEngine::disableCompression()
{
  dsc_ = {};
  if (!linkUsable()) {
    dscActive_ = false;
    return true;
  }
  const uint8_t off = 0;
  const bool dscOff = auxWrite(sm8750dp::kDpDscEnable, &off, 1) == DpAuxStatus::Ack;
  const bool fecOff = auxWrite(sm8750dp::kDpFecConfiguration, &off, 1) == DpAuxStatus::Ack;
  dscActive_ = false;
  return dscOff && fecOff;
}

bool DpAuxEngine::retrainFor(const DpExternalTiming &mode, const pianodpu::external::DscConfig &dsc, DpLink &link,
                             DpTrainResult *result)
{
  if (!linkUsable() || !mode.pixelHz) return false;
  if (!stopMainlink()) return false;
  const uint32_t khz = mode.pixelHz / 1000;
  const bool compressed = dsc.slices != 0;
  if (compressed) {
    if (!compress(dsc)) return false;
  } else if (dscActive_) {
    (void)disableCompression();
  }
  TrainingIo training{*this, caps_};
  DpTrainResult trained{};
  for (;;) {
    trained = dp_train_detail::trainWithCaps(training, pinInfo(pin_).lanes, caps_, khz, compressed);
    if (trained.status != DpTrainStatus::Trained) break;
    if (!dpCarries(trained.link, khz, compressed)) break;
    link = trained.link;
    link_ = trained.link;
    trained_ = true;
    dscActive_ = compressed;
    if (!compressed) dsc_ = {};
    if (result) *result = trained;
    return true;
  }
  if (result) *result = trained;
  if (compressed) {
    (void)disableCompression();
  } else {
    dsc_ = {};
  }
  return false;
}

DpTrainResult DpAuxEngine::trainFor(DpDiscovery &result, const DpReceiverCaps &caps)
{
  const unsigned pinLanes = pinInfo(pin_).lanes;
  const DpLink best = dp_train_detail::bestDpLink(pinLanes, caps, kPianoDpMaxRateKhz);
  sm8750dp::DpDscSinkCaps &sink = result.dscSink;
  sink = {};
  bool dscRead = false;
  DpExternalModes &modes = result.modes;
  const auto buildModes = [&](DpLink budget, bool allowDsc) {
    buildDpExternalModes(result.edid, budget, DpPixelFormat::Rgb8, modes);
    if (allowDsc && caps.revision >= 0x14 && !result.edid.tile.multiTile() && result.edid.modeCount <= EdidInfo::kMaxModes) {
      DpExternalTiming beyond;
      for (size_t i = 0; i < result.edid.modeCount; ++i) {
        if (!dpNeedsDsc(result.edid.modes[i], budget, beyond)) continue;
        if (!dscRead) {
          sink = readDsc();
          dscRead = true;
        }
        addCompressedModes(modes, result.edid, budget, sink);
        break;
      }
    }
    addFallback4k30Mode(modes, result.edid, budget);
  };
  const auto clearFec = [&]() {
    const uint8_t off = 0;
    (void)auxWrite(sm8750dp::kDpFecConfiguration, &off, 1);
    dsc_ = {};
    dscActive_ = false;
  };
  const auto pickDesired = [&](const DpExternalModes &table) {
    if (hasPreferred_)
      for (size_t i = 0; i < table.count; ++i)
        if (table.modes[i] == preferred_) return i;
    return table.preferred < table.count ? table.preferred : size_t(0);
  };

  TrainingIo training{*this, caps};
  buildModes(best, true);
  if (!modes.count) {
    dscActive_ = false;
    dsc_ = {};
    result.chosenMode = 0;
    result.dscConfig = {};
    return dp_train_detail::trainWithCaps(training, pinLanes, caps);
  }

  size_t chosen = pickDesired(modes);
  pianodpu::external::DscConfig cfg{};
  DpTrainResult trained{};
  bool allowDsc = true;
  DpLink budget = best;

  if (modes.modes[chosen].dsc) {
    const uint32_t khz = modes.modes[chosen].pixelHz / 1000;
    cfg = sm8750dp::dpDscConfig(modes.modes[chosen].horizontal.active, modes.modes[chosen].vertical.active, khz, sink);
    if (cfg.slices && compress(cfg)) {
      trained = dp_train_detail::trainWithCaps(training, pinLanes, caps, khz, true);
      if (trained.status != DpTrainStatus::Trained) {
        clearFec();
        cfg = {};
        result.chosenMode = chosen;
        result.dscConfig = {};
        return trained;
      }
      if (dpCarries(trained.link, khz, true)) {
        dscActive_ = true;
        result.chosenMode = chosen;
        result.dscConfig = cfg;
        return trained;
      }
      // Step-down (e.g. 4K@120Hz DSC on 2-lane HBR3 -> 2-lane HBR2): rebuild modes with DSC still enabled against trained.link.
      budget = trained.link;
      buildModes(budget, true);
      if (!modes.count) {
        clearFec();
        result.chosenMode = 0;
        result.dscConfig = {};
        return trained;
      }
      chosen = pickDesired(modes);
      if (modes.modes[chosen].dsc) {
        const uint32_t stepKhz = modes.modes[chosen].pixelHz / 1000;
        cfg = sm8750dp::dpDscConfig(modes.modes[chosen].horizontal.active, modes.modes[chosen].vertical.active, stepKhz, sink);
        if (cfg.slices) {
          dsc_ = cfg;
          dscActive_ = true;
          result.chosenMode = chosen;
          result.dscConfig = cfg;
          return trained;
        }
      }
      clearFec();
      cfg = {};
      allowDsc = false;
      buildModes(budget, false);
      if (!modes.count) {
        result.chosenMode = 0;
        result.dscConfig = {};
        return trained;
      }
      chosen = pickDesired(modes);
    } else {
      dsc_ = {};
      dscActive_ = false;
      cfg = {};
      allowDsc = false;
      buildModes(best, false);
      if (!modes.count) {
        result.chosenMode = 0;
        result.dscConfig = {};
        return dp_train_detail::trainWithCaps(training, pinLanes, caps);
      }
      chosen = pickDesired(modes);
    }
  } else {
    dscActive_ = false;
  }

  const uint32_t khz = modes.modes[chosen].pixelHz / 1000;
  trained = dp_train_detail::trainWithCaps(training, budget.lanes, caps, khz, false, budget.rateKhz);
  if (trained.status == DpTrainStatus::Trained && !dpCarries(trained.link, khz, false)) {
    buildModes(trained.link, allowDsc);
    if (!modes.count) {
      result.chosenMode = 0;
      result.dscConfig = {};
      return trained;
    }
    chosen = pickDesired(modes);
    if (modes.modes[chosen].dsc) {
      const uint32_t dscKhz = modes.modes[chosen].pixelHz / 1000;
      cfg = sm8750dp::dpDscConfig(modes.modes[chosen].horizontal.active, modes.modes[chosen].vertical.active, dscKhz, sink);
      bool stepDsc = false;
      if (cfg.slices && compress(cfg)) {
        const DpTrainResult dscTrained =
            dp_train_detail::trainWithCaps(training, trained.link.lanes, caps, dscKhz, true, trained.link.rateKhz);
        stepDsc = dscTrained.status == DpTrainStatus::Trained && dpCarries(dscTrained.link, dscKhz, true);
        if (stepDsc) {
          trained = dscTrained;
          dscActive_ = true;
        } else {
          clearFec();
          cfg = {};
        }
      } else {
        cfg = {};
      }
      if (!stepDsc) {
        dscActive_ = false;
        const DpLink fallbackLink = trained.link;
        buildModes(fallbackLink, false);
        chosen = modes.count ? pickDesired(modes) : 0;
        if (modes.count) {
          const uint32_t fbKhz = modes.modes[chosen].pixelHz / 1000;
          const DpTrainResult fb =
              dp_train_detail::trainWithCaps(training, fallbackLink.lanes, caps, fbKhz, false, fallbackLink.rateKhz);
          trained = fb;
          if (fb.status == DpTrainStatus::Trained && !dpCarries(fb.link, fbKhz, false)) {
            buildModes(fb.link, false);
            chosen = modes.count ? pickDesired(modes) : 0;
          }
        }
      }
    }
  }
  result.chosenMode = chosen;
  result.dscConfig = cfg;
  return trained;
}

void DpAuxEngine::readSinkStatus(DpSinkStatusObs &out)
{
  out = {};
  // Reading 0x204 clears LINK_STATUS_UPDATED. Leave it to training and link health checks.
  out.aux = auxRead(kDpSinkCount, out.bytes, sizeof out.bytes);
  out.sinkStatusAux = auxRead(0x205, &out.sinkStatus, 1);
}

void DpAuxEngine::observeEdid(DpDiscovery &result, DpLink link, bool trained)
{
  if (!obs_.line) return;
  if (edidLogged_ && edidLoggedGeneration_ == result.generation) return;
  edidLogged_ = true;
  edidLoggedGeneration_ = result.generation;
  const DpObsContext ctx{result.generation, sessionGeneration_};
  const unsigned blocks = unsigned(result.edidLength / kEdidBlockBytes);
  DpObsLine line;
  for (unsigned b = 0; b < blocks; ++b) {
    line.clear();
    formatEdidBlockLine(line, ctx, result.edidRaw + b * kEdidBlockBytes, b, blocks);
    obs_.emit(line.text);
  }
  const size_t count = result.edid.modeCount <= EdidInfo::kMaxModes ? result.edid.modeCount : EdidInfo::kMaxModes;
  // Beside the mode table that is built for them, the verdicts are too large for a kernel stack frame.
  DpModeVerdict *verdicts = new DpModeVerdict[EdidInfo::kMaxModes]{};
  DpExternalModes *scratch = new DpExternalModes{};
  size_t admitted = 0;
  if (trained && validDpLink(link)) {
    // Admitted means offered on the best link the port and sink have, which is what the mode list is built from.
    const DpLink offered = dp_train_detail::bestDpLink(pinInfo(pin_).lanes, result.caps, kPianoDpMaxRateKhz);
    buildDpExternalModes(result.edid, offered, DpPixelFormat::Rgb8, *scratch, kPianoDpMaxRateKhz, verdicts);
    for (size_t i = 0; i < count; ++i) {
      if (!verdicts[i].evaluated) {
        verdicts[i].evaluated = true;
        verdicts[i].refusal = DpModeRefusal::TableFull;
      }
      if (verdicts[i].admitted) ++admitted;
    }
  } else {
    for (size_t i = 0; i < count; ++i) {
      verdicts[i].evaluated = true;
      verdicts[i].refusal = DpModeRefusal::NoTrainedLink;
    }
  }
  delete scratch;
  int firstDtd = -1;
  for (size_t i = 0; i < count; ++i)
    if (firstDtd < 0 && result.edid.modes[i].vic == 0) firstDtd = int(i);
  const unsigned preferredBit = result.edidLength > 24 ? unsigned((result.edidRaw[24] >> 1) & 1) : 0;
  line.clear();
  formatEdidSummaryLine(line, ctx, blocks, preferredBit, firstDtd, admitted, count);
  obs_.emit(line.text);
  for (size_t i = 0; i < count; ++i) {
    line.clear();
    formatEdidModeLine(line, ctx, i, count, result.edid, result.edid.modes[i], int(i) == firstDtd, verdicts[i]);
    obs_.emit(line.text);
  }
  delete[] verdicts;
}

void DpAuxEngine::emitIrq(const DpObsContext &ctx, const DpIrqObs &obs, const char *action)
{
  if (!obs_.line || !obs_.nowMs) return;
  // Keep one budget across route and stream generations, including retraining during a storm.
  constexpr unsigned kBurst = 4, kWindowMs = 1000;
  const uint64_t now = obs_.nowMs(obs_.context);
  if (now - irqLogWindowMs_ >= kWindowMs) irqLinesInWindow_ = 0;
  if (irqLinesInWindow_ == kBurst) {
    ++irqLogsSuppressed_;
    return;
  }
  if (!irqLinesInWindow_) irqLogWindowMs_ = now;
  ++irqLinesInWindow_;
  DpObsLine line;
  if (irqLogsSuppressed_) {
    addObsPrefix(line, ctx, "D3");
    line.addf(" irq_hpd: %llu observation(s) suppressed", (unsigned long long)irqLogsSuppressed_);
    obs_.emit(line.text);
    irqLogsSuppressed_ = 0;
    line.clear();
  }
  formatIrqLine(line, ctx, obs, caps_.revision, action);
  obs_.emit(line.text);
}

DpDiscoveryStatus DpAuxEngine::discover(const PortEvent &event, DpDiscovery &result)
{
  if (!hpd(event)) return DpDiscoveryStatus::RouteError;
  obs_.reached(DpStep::Route);
  result.generation = ticket_ ? ticket_->generation : 0;
  // Attempt D0 before reading caps. Some responsive sinks cannot report SET_POWER, so only repeat
  // an unverified wake if receiver caps also need a retry within the post-entry window.
  for (;;) {
    if (!result.powerWakeVerified) wakeSink(result);
    if (!connected()) {
      result.training.status = DpTrainStatus::AuxError;
      result.training.auxStatus = DpAuxStatus::HpdLost;
      return DpDiscoveryStatus::HpdLost;
    }
    bool zeroRevision;
    if (dp_train_detail::readReceiverCaps(*this, result.caps, result.training.auxStatus, &zeroRevision)) break;
    const DpAuxStatus status = result.training.auxStatus;
    const bool wire = (status != DpAuxStatus::Ack || zeroRevision) && status != DpAuxStatus::HpdLost;
    if (result.capsRetries == kSinkCapsRetries || !wire || !connected()) {
      if (status != DpAuxStatus::Ack) result.training.status = DpTrainStatus::AuxError;
      if (!connected()) return DpDiscoveryStatus::HpdLost;
      return DpDiscoveryStatus::CapsError;
    }
    ++result.capsRetries;
    io().delay(kSinkCapsRetryUs);
  }
  if (!connected()) return DpDiscoveryStatus::HpdLost;
  sinkRevision_ = result.caps.revision;
  obs_.reached(DpStep::Aux);
  if (result.caps.hasSinkCount()) {
    uint8_t count = 0;
    result.training.auxStatus = auxRead(kDpSinkCount, &count, 1);
    if (result.training.auxStatus != DpAuxStatus::Ack ||
        !dpSinkCount(count, result.caps.revision)) return DpDiscoveryStatus::TopologyError;
  }

  const bool verified = readDisplay(result);
  if (obs_.line) {
    DpObsLine line;
    addObsPrefix(line, DpObsContext{result.generation, sessionGeneration_}, "D3");
    line.addf(" EDID received %u bytes, advertised %u blocks, verified %u", unsigned(result.edidLength),
              result.edidLength >= kEdidBlockBytes ? 1u + result.edidRaw[126] : 0,
              verified ? 1u + result.edid.extensionCount : 0);
    obs_.emit(line.text);
  }
  if (!connected()) return DpDiscoveryStatus::HpdLost;
  if (!verified) return DpDiscoveryStatus::EdidError;
  obs_.reached(DpStep::Edid);
  displayLength_ = (1u + result.edid.extensionCount) * kEdidBlockBytes;
  for (size_t i = 0; i < displayLength_; ++i) display_[i] = result.edidRaw[i];
  edidChecksum_ = display_[displayLength_ - 1];

  // Lane 2 observation only (active only with an observer installed): every read is bounded and a failure is
  // logged and ignored, leaving the discovery outcome unchanged. The pre-training sample is the value read by the power-up
  // stage before its D0 write (legacy DPCD < 1.1 skips that stage and reads 0x600 here).
  if (obs_.line) {
    if (!result.powerWakeRead) {
      uint8_t power = 0;
      result.powerBeforeStatus = auxRead(kDpPowerState, &power, 1);
      result.powerBeforeRead = result.powerBeforeStatus == DpAuxStatus::Ack;
      result.powerBefore = power;
    }
    DpObsLine line;
    formatSinkPowerLine(line, DpObsContext{result.generation, sessionGeneration_}, true, result.powerBeforeRead,
                        result.powerBeforeStatus, result.powerBefore);
    obs_.emit(line.text);
    if (result.powerWakeRead && !result.powerWakeVerified) {
      line.clear();
      addObsPrefix(line, DpObsContext{result.generation, sessionGeneration_}, "D3");
      line.addf(" D0 wake unverified (aux %s); receiver caps readable", dpAuxStatusName(result.powerWakeStatus));
      obs_.emit(line.text);
    }
  }
  if (stage_ < 2) {
    observeEdid(result, DpLink{}, false);
    return DpDiscoveryStatus::Probed;
  }

  result.training = trainFor(result, result.caps);
  observeEdid(result, result.training.link, result.training.status == DpTrainStatus::Trained);
  if (obs_.line) {
    uint8_t power = 0;
    result.powerAfterStatus = auxRead(kDpPowerState, &power, 1);
    result.powerAfterRead = result.powerAfterStatus == DpAuxStatus::Ack;
    result.powerAfter = power;
    readSinkStatus(result.linkStatusAfter);
    const DpObsContext ctx{result.generation, sessionGeneration_};
    DpObsLine line;
    formatSinkPowerLine(line, ctx, false, result.powerAfterRead, result.powerAfterStatus, result.powerAfter);
    obs_.emit(line.text);
    line.clear();
    formatSinkStatusLine(line, ctx, "after training", result.linkStatusAfter, result.caps.revision);
    obs_.emit(line.text);
  }
  return result.training.status == DpTrainStatus::Trained ? DpDiscoveryStatus::Trained : DpDiscoveryStatus::TrainError;
}

// The single link-maintenance status read and IRQ service: read DPCD 0x200-0x207 once, service the 0x201 automated test
// request vector (0x218 request; 0x261 EDID checksum and 0x260 response acknowledge as msm_dp_link_parse_request /
// msm_dp_link_send_test_response / msm_dp_link_send_edid_checksum do), then classify the reference action:
// downstream change -> re-probe (EDID remeasure/re-plan), training request or lost CR/EQ/alignment -> retrain.
void DpAuxEngine::serviceLinkIrq(LinkIrqService &out)
{
  out = {};
  DpIrqObs &o = out.sample;
  o.readAttempted = true;
  o.length = sizeof o.bytes;
  o.aux = auxRead(kDpSinkCount, o.bytes, sizeof o.bytes);
  o.readOk = o.aux == DpAuxStatus::Ack;
  o.parsed = o.readOk && parseDpHpdIrq(o.bytes, o.length, caps_.revision, link_.lanes, o.irq);
  out.retry = !o.parsed;
  if (!o.parsed) return;
  bool &trainForTest = out.trainForTest;
  if (o.irq.serviceVector & kDpAutomatedTestRequest) {
    out.retry = true;
    uint8_t request = 0;
    if (auxRead(kDpTestRequest, &request, 1) == DpAuxStatus::Ack) {
      out.testRequest = request;
      if (request != kDpTestLinkTraining) testTrainingIssued_ = false;
      trainForTest = request == kDpTestLinkTraining && !testTrainingIssued_;
      uint8_t response = kDpTestAck;
      if (request == kDpTestLinkEdidRead) {
        const uint8_t checksum = edidChecksum_;
        if (auxWrite(kDpTestEdidChecksum, &checksum, 1) == DpAuxStatus::Ack) out.checksumWritten = true;
        response = kDpTestEdidChecksumWrite;
      }
      if (auxWrite(kDpTestResponse, &response, 1) == DpAuxStatus::Ack) {
        out.responseWritten = true;
        out.response = response;
        out.retry = false;
        testTrainingIssued_ = false;
      } else if (trainForTest) {
        // A NACK leaves the same request latched. Its retry may answer it but must not retire the stream again.
        testTrainingIssued_ = true;
      }
    }
  } else {
    testTrainingIssued_ = false;
  }
  if (caps_.hasSinkCount() && !o.irq.sinkCount) {
    out.reprobe = true;
    out.reason = "sink count changed";
  } else if (trainForTest) {
    out.retrain = true;
    out.reason = "link training requested";
  } else if (!o.irq.clockRecoveryOk) {
    out.retrain = true;
    out.reason = "clock recovery lost";
  } else if (!o.irq.channelEqualizationOk || !o.irq.symbolLocked) {
    out.retrain = true;
    out.reason = "channel equalization lost";
  } else if (!o.irq.alignOk) {
    out.retrain = true;
    out.reason = "interlane alignment lost";
  }
}

// One sample on the existing worker timer. Additional HPD pulses cannot
// postpone the deadline. A physical route change always bypasses this path.
bool DpAuxEngine::settleIrq(LinkIrqService &svc, DpDiscovery &result, uint64_t nowMs)
{
  const auto &sample = svc.sample;
  const bool present = sample.parsed && (!caps_.hasSinkCount() || sample.irq.sinkCount);
  downstreamPending_ |= sample.parsed && (!present || sample.irq.downstreamChanged);
  if (svc.trainForTest) return false;
  const uint64_t elapsed = settling_ ? nowMs - settleStart_ : 0;
  if (present && sample.irq.linkHealthy) {
    if (!downstreamPending_) {
      settling_ = false;
      return false;
    }
    // A dock can clear DOWNSTREAM_PORT_STATUS_CHANGED on read while
    // DDC is still unavailable. Do not retire a locked stream on that evidence.
    if (readDisplay(result)) {
      const size_t used = (1u + result.edid.extensionCount) * kEdidBlockBytes;
      const size_t common = used < displayLength_ ? used : displayLength_;
      bool changed = used > displayLength_, unread = false;
      for (size_t at = 0; at < common; at += kEdidBlockBytes) {
        bool other = false;
        for (size_t i = at; i < at + kEdidBlockBytes; ++i) other |= result.edidRaw[i] != display_[i];
        // A block that came through damaged says nothing of another display.
        (edid_detail::edidChecksumOk(result.edidRaw + at) ? changed : unread) |= other;
      }
      if (changed || (!unread && used == displayLength_)) {
        svc.reprobe = changed;
        downstreamPending_ = settling_ = false;
        if (changed) edidLogged_ = false;
        return false;
      }
    }
    if (elapsed >= 1500) {
      downstreamPending_ = settling_ = false;
      return false;
    }
  } else if (elapsed >= (present ? 200u : 1500u)) {
    if (!sample.parsed) {
      svc.reprobe = true;
      svc.retry = false;
    }
    return false;
  }
  if (!settling_) settleStart_ = nowMs;
  settling_ = true;
  nextSample_ = nowMs + 100;
  return true;
}

DpDiscoveryStatus DpAuxEngine::trainingEvent(unsigned flag, const PortEvent &event, const DpTrainingTicket &ticket,
                                             DpDiscovery &result, uint64_t nowMs)
{
  if (!dpTrainingEnabled(level_, flag) || !combo_ || !event.valid || event.port != 0) return DpDiscoveryStatus::Ignored;
  static constexpr DpDiscovery empty{};
  result = empty;
  const bool irqEvent = event.irq;
  const DpObsContext irqCtx{ticket.generation, sessionGeneration_};
  if (!ticket.current()) {
    if (irqEvent && obs_.line) emitIrq(irqCtx, DpIrqObs{}, "ignored (stale ticket; no AUX read)");
    return DpDiscoveryStatus::Ignored;
  }
  if (!activeDpRoute(event)) {
    if (irqEvent && obs_.line) emitIrq(irqCtx, DpIrqObs{}, "close (route left; no AUX read)");
    const bool hadRoute = owns_;
    result.restorePending = !close();
    if (result.restorePending) return DpDiscoveryStatus::RouteError;
    return hadRoute ? DpDiscoveryStatus::Disconnected : DpDiscoveryStatus::Ignored;
  }
  const bool repeat = attempted_ && generation_ == ticket.generation;
  if (repeat && !event.irq && trained_ && !closing_) return DpDiscoveryStatus::Ignored;
  ticket_ = &ticket;
  bool irqLogged = false;
  bool retryAfterTraining = false, testIssuedAfterTraining = false;
  // The worker thread is sleepable: the IRQ status/service AUX transactions run here, never in an interrupt callback.
  if (repeat && trained_ && !closing_) {
    if (settling_ && nowMs < nextSample_ && connected()) {
      ticket_ = nullptr;
      return DpDiscoveryStatus::Ignored;
    }
    LinkIrqService svc;
    serviceLinkIrq(svc);
    DpIrqObs &sample = svc.sample;
    const bool waiting = connected() && settleIrq(svc, result, nowMs);
    const bool conn = connected();
    irqRetry_ = conn && (waiting || svc.retry);
    if (conn && (waiting || (!svc.reprobe && !svc.retrain))) {
      if (irqEvent && obs_.line) {
        DpObsLine action;
        if (!sample.parsed)
          action.add("retry (link status unavailable)");
        else if (waiting)
          action.add(sample.irq.linkHealthy && downstreamPending_ ? "retry (downstream EDID unavailable)" :
                                                                 "retry (settling link)");
        else if (svc.retry)
          action.add("retry (automated test response pending)");
        else if (svc.responseWritten)
          action.addf("none (link healthy; request 0x218 0x%02x answered 0x260 0x%02x; ignored)", svc.testRequest,
                      svc.response);
        else
          action.add("none (link healthy; ignored)");
        emitIrq(irqCtx, sample, action.text);
        irqLogged = true;
      }
      activeTicket_ = ticket.route();
      ticket_ = nullptr;
      return DpDiscoveryStatus::Ignored;
    }
    if (irqEvent && obs_.line) {
      DpObsLine action;
      if (!conn) action.add("close (route lost during IRQ service)");
      else if (svc.reprobe && !sample.parsed) action.add("close+reprobe (status unavailable)");
      else if (svc.reprobe && caps_.hasSinkCount() && !sample.irq.sinkCount)
        action.add("close+reprobe (sink count changed)");
      else if (svc.reprobe) action.add("close+reprobe (downstream changed)");
      else if (svc.retrain) action.addf("close+retrain (%s)", svc.reason);
      if (svc.responseWritten)
        action.addf("; request 0x218 0x%02x answered 0x260 0x%02x", svc.testRequest, svc.response);
      emitIrq(irqCtx, sample, action.text);
      irqLogged = true;
    }
    // Carry the pending transaction across this same-route restart only.
    retryAfterTraining = irqRetry_;
    testIssuedAfterTraining = testTrainingIssued_;
  }
  const bool observePendingIrq = irqEvent && obs_.line && !irqLogged;
  if (!close()) {
    ticket_ = nullptr;
    result.restorePending = true;
    if (observePendingIrq) emitIrq(irqCtx, DpIrqObs{}, "close failed; restore pending (same as before)");
    return DpDiscoveryStatus::RouteError;
  }
  auto status = DpDiscoveryStatus::Ignored;
  if (connected() && (!repeat || event.irq)) {
    attempted_ = true;
    generation_ = ticket.generation;
    status = discover(event, result);
  }
  if (!connected()) status = DpDiscoveryStatus::HpdLost;
  ticket_ = nullptr;
  trained_ = status == DpDiscoveryStatus::Trained;
  if (trained_) {
    caps_ = result.caps;
    activeTicket_ = ticket.route();
    irqRetry_ = retryAfterTraining;
    testTrainingIssued_ = testIssuedAfterTraining;
  }
  else result.restorePending = closing_ || !close();
  if (observePendingIrq) {
    const char *action = status == DpDiscoveryStatus::Trained ? "close+retrain (Trained)" :
                         status == DpDiscoveryStatus::Probed ? "probe only (no training)" :
                         status == DpDiscoveryStatus::HpdLost ? "close+retrain failed (route lost)" :
                         "close+retrain failed (discovery error, see D3 line)";
    emitIrq(irqCtx, DpIrqObs{}, action);
  }
  return status;
}

bool DpAuxEngine::sendVideo(bool compressed)
{
  if (!trained_ || closing_ || !connected()) return false;
  io().write(kLinkState, kMainlinkSendVideo);
  // WAIT_FOR_VIDEO_READY_TIMEOUT_JIFFIES
  videoOn_ = io().waitSet(kDpLink + kLinkMainlinkReady, kMainlinkVideoReady, 1000, 500, &activeTicket_);
  // Observation only: the controller's state and video-ready bits right after the command (before any failure reset).
  videoObs_ = {};
  videoObs_.attempted = true;
  videoObs_.ready = videoOn_;
  videoObs_.stateCtrl = io().read(kLinkState);
  videoObs_.mainlinkReady = io().read(kDpLink + kLinkMainlinkReady);
  videoObs_.intrStatus2 = io().read(kDpAhb + kAhbIntrStatus2);
  videoObs_.mainlinkCtrl = io().read(kMainlink);
  videoObs_.configCtrl = io().read(kDpLink + kLinkConfigCtrl);
  bool fec = true;
  if (videoOn_ && compressed) {
    // Qualcomm asks three times, as a request can collide with a blanking start (dp_ctrl.c dp_ctrl_fec_setup); the sink has
    // i915's 200 ms to say that it corrects (intel_ddi.c wait_for_fec_detected). Then it may decompress.
    uint8_t status = 0;
    DpAuxStatus aux = DpAuxStatus::Ack;
    for (unsigned ms = 0; ms < 200 && aux == DpAuxStatus::Ack && !(status & 1); ++ms) {
      if (ms < 3 && combo_ && combo_->ops_.fec && !combo_->ops_.fec(io().context, true)) {
        aux = DpAuxStatus::IoError;
        break;
      }
      io().delay(1000);
      aux = auxRead(sm8750dp::kDpFecStatus, &status, 1);
    }
    const uint8_t on = 1;
    fec = aux == DpAuxStatus::Ack && (status & 1) && auxWrite(sm8750dp::kDpDscEnable, &on, 1) == DpAuxStatus::Ack;
  }
  if (!videoOn_ || !fec) {
    io().write(kLinkState, 0);
    videoOn_ = false;
  }
  return videoOn_;
}

bool DpAuxEngine::pushIdle(const DpTrainingTicket *ticket)
{
  if (!mainlinkOn_ || !combo_->ops_.ready(io().context, DpResource::LinkClocks)) return false;
  const uint32_t irq = io().read(kLinkIrq);
  if (irq == UINT32_MAX) return false;
  const uint32_t ack = kMainlinkIdleSent << kDpIrqAckShift;
  const uint32_t masks = irq & kDpIrqMaskBits;
  io().write(kLinkIrq, (masks & ~(kMainlinkIdleSent << kDpIrqMaskShift)) | ack);
  // A stale interrupt must not acknowledge retirement of this stream.
  const uint32_t armed = io().read(kLinkIrq);
  if (armed == UINT32_MAX || (armed & kMainlinkIdleSent)) {
    io().write(kLinkIrq, masks | ack);
    return false;
  }
  io().write(kLinkState, kMainlinkPushIdle);
  const bool idle = io().waitSet(kLinkIrq, kMainlinkIdleSent, 1000, 30, ticket);   // IDLE_PATTERN_COMPLETION_TIMEOUT_JIFFIES
  io().write(kLinkIrq, masks | ack);
  if (idle) videoOn_ = false;
  return idle;
}

bool DpAuxEngine::quiesceVideo()
{
  if (!mainlinkOn_) return true;
  if (connected() && pushIdle(&activeTicket_)) return true;
  // With fetch halted, the local enable readback can retire an unplugged or
  // nonresponsive sink even when it cannot complete a graceful idle.
  return stopMainlink();
}

bool DpAuxEngine::stopMainlink()
{
  if (mainlinkOn_) {
    if (!combo_->ops_.ready(io().context, DpResource::LinkClocks)) return false;
    if (videoOn_ && connected()) pushIdle(&activeTicket_);
    io().write(kLinkState, 0);
    io().update(kMainlink, kMainlinkEnable, 0);
    const uint32_t control = io().read(kMainlink);
    if (control == UINT32_MAX || (control & kMainlinkEnable)) return false;
  }
  mainlinkOn_ = trained_ = videoOn_ = false;
  link_ = {};
  return true;
}

} // namespace pianodp
