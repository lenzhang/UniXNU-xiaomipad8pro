// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpComboPhy.h"
#include "DpObserve.h"

namespace pianodp {

enum class DpEdidRead : uint8_t { Ok, InvalidBuffer, AuxError, InvalidEdid };

constexpr bool dpTrainingEnabled(unsigned level, unsigned flag) { return level > 1 && flag == 1; }
// The boot structure of the live PHY provider.
constexpr bool dpLiveProfile(unsigned level, unsigned train, unsigned live, bool fake)
{
  return dpTrainingEnabled(level, train) && live == 1 && !fake;
}

// Whatever went wrong, the same again, as Linux's drm_dp_dpcd_access does (32 tries, AUX_RETRY_INTERVAL): the controller has one bit for
// a sink's no and its not yet, and a dock that starts up answers late or garbled.
constexpr unsigned kAuxAttempts = 32, kAuxRetryUs = 500;
// The receiver-caps retry window after an alt-mode entry: a hub may re-attach its upstream link and leave AUX silent for a few
// hundred milliseconds while HPD stays high (the reverse orientation on piano). The caps read is retried this often, this far
// apart, while the route's witness holds; the AUX attempt bound of each read is unchanged.
constexpr uint8_t kSinkCapsRetries = 15;
constexpr unsigned kSinkCapsRetryUs = 150000;

enum class DpDiscoveryStatus : uint8_t {
  Ignored, Trained, HpdLost, RouteError, CapsError, EdidError, TrainError, Disconnected, TopologyError,
  Probed,     // machdep.piano_usbc.dp=1: DPCD + EDID read, no link training; the route is closed again
};

struct DpDiscovery {
  DpReceiverCaps caps{};
  EdidInfo edid{};
  DpEdidRead edidRead = DpEdidRead::AuxError;
  EdidStatus edidParse = EdidStatus::Ok;
  DpTrainResult training{.status = DpTrainStatus::InvalidCaps, .link = {}};
  DpExternalModes modes{};                       // offered modes, built for the best link the port and sink have
  size_t chosenMode = 0;                         // default among modes (uncompressed preferred unless the client chose otherwise)
  sm8750dp::DpDscSinkCaps dscSink{};             // read when a mode needs compression
  pianodpu::external::DscConfig dscConfig{};     // chosen mode's compression; slices 0 uncompressed
  uint8_t capsRetries = 0;    // receiver-caps retries spent in the post-entry window (0..15)
  bool restorePending = false;
  // Lane 2 observation (read only; failures never change the discovery outcome).
  uint32_t generation = 0;    // DP training ticket (route) generation
  uint8_t edidRaw[kEdidMaxBytes]{};
  size_t edidLength = 0;
  bool powerBeforeRead = false, powerAfterRead = false;
  DpAuxStatus powerBeforeStatus = DpAuxStatus::IoError, powerAfterStatus = DpAuxStatus::IoError;
  uint8_t powerBefore = 0, powerAfter = 0;
  // Sink power-up stage (DPCD 0x600 D0 before capabilities and training).
  bool powerWakeRead = false, powerWakeVerified = false;
  DpAuxStatus powerWakeStatus = DpAuxStatus::IoError;
  DpSinkStatusObs linkStatusAfter{};
};

// Call from one serialized port worker. There is one lease on the shared
// combo arbiter, covering the complete interval from acquisition to restoration.
// The provider reserves the DP interrupt status for polling during that lease.
class DpAuxEngine {
 public:
  DpAuxEngine(unsigned level, DpComboPhy &combo) : DpAuxEngine(level, &combo) {}
  DpAuxEngine(unsigned level, DpComboPhy *combo) : level_(level), combo_(combo) {}
  DpAuxEngine(const DpAuxEngine &) = delete;
  DpAuxEngine &operator=(const DpAuxEngine &) = delete;

  // Handle port 0 PAN, including HPD low, exit and route changes.
  bool hpd(const PortEvent &event);
  // Keep the engine alive and retry close if a shared restore fails.
  bool close();
  void beforeClose(bool (*drain)(void *), void *context)
  {
    drain_ = drain;
    drainContext_ = context;
  }
  bool restorePending() const { return closing_; }
  // The live dp level (machdep.piano_usbc.dp): 1 stops discovery after DPCD + EDID, 2 or more trains. Set between events.
  void setStage(unsigned stage) { stage_ = stage; }
  // The engine holds the shared route (from a route's acquisition to its verified restoration).
  bool active() const { return owns_; }
  bool trained() const { return trained_; }
  bool irqRetryPending() const { return irqRetry_ && trained_ && !closing_ && connected(); }
  // After a policy close: the next event of the same generation is discovered afresh, not taken as a repeat.
  void forget()
  {
    if (!owns_) attempted_ = trained_ = false;
  }
  DpAuxStatus auxRead(uint32_t address, uint8_t *bytes, size_t length);
  DpAuxStatus auxWrite(uint32_t address, const uint8_t *bytes, size_t length);
  DpEdidRead readEdid(uint8_t *bytes, size_t capacity, size_t &length);
  DpTrainResult train();
  // Service entry point. The gate precedes route acquisition and teardown.
  DpDiscoveryStatus trainingEvent(unsigned flag, const PortEvent &event, const DpTrainingTicket &ticket,
                                   DpDiscovery &result, uint64_t nowMs = 0);
  // The mode the next discovery trains for and starts, when it is offered; cleared after a new plug or unplug.
  void preferTiming(const DpExternalTiming &timing, bool on = true)
  {
    preferred_ = timing;
    hasPreferred_ = on;
  }
  // Retrain the standing link for another mode on the same sink: compressed when dsc.slices, uncompressed else. Stops the mainlink
  // first. The caller has stopped the stream; the AUX clocks and PHY stay held.
  bool retrainFor(const DpExternalTiming &mode, const pianodpu::external::DscConfig &dsc, DpLink &link,
                  DpTrainResult *result = nullptr);
  // Tell the sink to stop correcting errors and decoding (DPCD 0x160, 0x120); clears the compression state.
  bool disableCompression();
  bool sendVideo(bool compressed = false); // The caller has already configured stream timing and pixel clocks.
  bool pushIdle(const DpTrainingTicket *ticket = nullptr);
  bool quiesceVideo(); // DPU has acknowledged the external fetch halt.

  uint32_t lastAuxStatus() const { return lastAuxStatus_; }
  // Observation sink and monotonic clock for the IRQ log budget. Lines omit the "PianoDp: " prefix.
  void setObserver(void (*line)(void *context, const char *text), void *context, uint64_t (*nowMs)(void *context),
                   void (*step)(void *context, DpStep step) = nullptr)
  {
    obs_ = {line, context, nowMs, step};
  }
  // The stream session generation attached to subsequent IRQ/sink lines (0: none).
  void setSessionGeneration(uint64_t generation) { sessionGeneration_ = generation; }
  // State and video-ready bits sampled right after the last SEND_VIDEO command.
  const DpVideoStateObs &videoState() const { return videoObs_; }
  uint8_t sinkRevision() const { return caps_.revision; }
  // Bounded DPCD 0x200-0x203 and 0x205 reads for the +1 s observation.
  void readSinkStatus(DpSinkStatusObs &out);
  // For the log: the combo PHY checkpoint that refused the last route (RouteError) and the one that keeps a restore pending.
  const char *routeFailure() const { return combo_ ? combo_->failure() : nullptr; }
  const char *restoreFailure() const { return combo_ ? combo_->restoreFailure() : nullptr; }

 private:
  struct TrainingIo;
  struct LinkIrqService {
    DpIrqObs sample{};
    uint8_t testRequest = 0;
    uint8_t response = 0;
    bool responseWritten = false, checksumWritten = false;
    bool reprobe = false, retrain = false, retry = false, trainForTest = false;
    const char *reason = "";
  };
  const unsigned level_;
  DpComboPhy *const combo_;
  unsigned stage_ = 2;
  bool owns_ = false, auxOn_ = false, mainlinkOn_ = false, trained_ = false, videoOn_ = false;
  bool (*drain_)(void *) = nullptr;
  void *drainContext_ = nullptr;
  bool attempted_ = false, closing_ = false, irqRetry_ = false, testTrainingIssued_ = false;
  uint32_t generation_ = 0;
  const DpTrainingTicket *ticket_ = nullptr;
  DpTrainingTicket activeTicket_{};
  uint8_t pin_ = 0, orientation_ = 0;
  uint32_t savedAuxCtrl_ = 0, savedTimeout_ = 0, savedLimits_ = 0, savedAuxMasks_ = 0, lastAuxStatus_ = 0;
  DpLink link_{};
  DpReceiverCaps caps_{};
  uint8_t sinkRevision_ = 0;
  DpObsSink obs_;
  uint64_t irqLogWindowMs_ = 0, irqLogsSuppressed_ = 0;
  unsigned irqLinesInWindow_ = 0;
  uint64_t sessionGeneration_ = 0;
  bool edidLogged_ = false;
  uint32_t edidLoggedGeneration_ = 0;
  uint8_t edidChecksum_ = 0;
  uint8_t display_[kEdidMaxBytes]{};
  size_t displayLength_ = 0;
  DpExternalTiming preferred_{};
  bool hasPreferred_ = false;
  pianodpu::external::DscConfig dsc_{};
  bool dscActive_ = false;
  bool readDisplay(DpDiscovery &result);
  sm8750dp::DpDscSinkCaps readDsc();
  bool compress(const pianodpu::external::DscConfig &dsc);
  DpTrainResult trainFor(DpDiscovery &result, const DpReceiverCaps &caps);
  bool settling_ = false, downstreamPending_ = false;
  uint64_t settleStart_ = 0, nextSample_ = 0;
  bool settleIrq(LinkIrqService &svc, DpDiscovery &result, uint64_t nowMs);
  DpVideoStateObs videoObs_{};

  const DpMmioOps &io() const { return combo_->ops_.mmio; }
  bool connected() const { return ticket_ ? ticket_->current() : activeTicket_.current(); }
  bool linkUsable() const { return owns_ && combo_ && auxOn_ && !closing_ && connected(); }
  void serviceLinkIrq(LinkIrqService &out);
  void observeEdid(DpDiscovery &result, DpLink link, bool trained);
  void emitIrq(const DpObsContext &ctx, const DpIrqObs &obs, const char *action);
  DpDiscoveryStatus discover(const PortEvent &event, DpDiscovery &result);
  DpAuxStatus wakeSink(DpDiscovery &result);
  void sinkPowerDown();
  DpTrainResult train(const DpReceiverCaps &caps);
  void ackAux(uint32_t status);
  void clearPhyIrq();
  void resetAux();
  DpAuxStatus native(uint32_t address, const uint8_t *tx, uint8_t *rx, size_t length);
  DpAuxStatus transfer(uint32_t address, const uint8_t *tx, uint8_t *rx, size_t length, uint32_t flags,
                       bool checkConnected = true);
  DpAuxStatus readEdidBlock(unsigned block, uint8_t *bytes, size_t &received);
  bool configureLink(DpLink link, DpDrive drive, const DpReceiverCaps &caps);
  bool setPattern(DpTrainingPattern pattern);
  bool stopMainlink();
};

} // namespace pianodp
