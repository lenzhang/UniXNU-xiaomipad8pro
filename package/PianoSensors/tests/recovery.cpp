// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real worker, open/close callbacks, provider subscriptions, discovery, SSC,
// classifier and rotation policy. Only hardware and kernel services are fixtures.
#include "check.h"
#include "SensorsService.h"
#include "SensorsHealth.h"
#include "SensorsWatch.h"
#include "SensorsRotationClient.h"
#include "AutoRotate.h"
extern "C" {
void replay_init(ScClient **, SsEngine **);
void replay_discover(void);
void replay_lost(void);
uint64_t replay_now(void);
void replay_step(unsigned);
unsigned replay_sent(void);
}

static int wakes, acks, gTypesDirty;
static pianosensors::ConditionWatch gWatch;
void PianoRotationClient::demandChanged() { ++wakes; }
static void note(const char *, ...) {}
static void selectLightCurve(IOService *) { CHECK(false); }
static struct {
  unsigned als = 1, backlight = 2, backlightAuto = 1, rotate = 1, rotateAgent = 3, rotateTest = 0, rotateCover = 2;
  bool backlightAndroid = false, accelCover = false, conditionTrace = false;
} gArgs;
#include "SensorsConditions.h"

static ScClient *gClient;
static SsEngine *gEngine;
static int gPort = 0, gStreamPort[SS_TOTAL_STREAMS] = {1, 2};
static PianoQrtrServer gSns, gStreamServer[SS_TOTAL_STREAMS], service;
static bool different;
int piano_qrtr_server(int port, PianoQrtrServer *s)
{
  *s = service;
  if (different && port == 2) ++s->port;
  return 0;
}
uint32_t piano_adsp_quiet() { return 0; }
static uint32_t gAsleep, gAckDue;
static constexpr unsigned kSleepWaitMs = 800, kRingSlots = 32;
struct Packet { uint32_t length, source, node, port; uint8_t data[8]; };
static struct { uint32_t head, tail; Packet slot[kRingSlots]; } ring, *gRing = &ring;
static bool gExtraRings;
static void openStreamPort(int) { CHECK(false); }
static void clearExtraQueue(int) { CHECK(false); }
static void drainExtraQueue(int) { CHECK(false); }
static bool ssMayExtra(void *) { return false; }
struct PianoSensors {
  void acknowledgeSetPowerState() { ++acks; }
  void publishTypes() {}
  uint32_t runStreams(uint64_t, const pianosensors::Observation &, const PianoAdspHealth &);
};
#include "SensorsWorker.h"

int main()
{
  host_iokit::reset();
  PianoSensors worker;
  PianoAdspHealth health{};
  health.version = PIANO_ADSP_HEALTH_VERSION;
  health.dsp_up = 1;
  health.charger_pd = SG_CHARGER_UP;
  SgGuard guard;
  sg_init(&guard, nullptr);
  auto step = [&](unsigned ms = 0) {
    replay_step(ms);
    const SgDsp dsp = sensors_dsp_of(&health);
    return worker.runStreams(replay_now(), pianosensors::observe(guard, dsp, replay_now()), health);
  };
  auto settle = [&] {
    for (int i = 0; i < 10; ++i) step(80); // simulated hub quantizes 10 Hz to 12.5 Hz
    CHECK(gEngine->out.edge == PS_EDGE_LEFT && step() == 1000);
  };
  replay_init(&gClient, &gEngine);
  gWatch.start([](void *) { ++wakes; }, [](void *, const char *, bool ok) { CHECK(ok); }, nullptr, true);
  CHECK(step() == 1000 && !replay_sent());
  IOService *panel = new IOService("NativeGopDisplay"), *kb = new IOService("PianoKeyboard");
  IOService *light = new IOService("AppleARMBacklight");
  panel->setProp(pianodisplay::kPowerKey, new OSBoolean(false));
  host_iokit::publishService(panel);
  host_iokit::publishService(kb);
  host_iokit::publishService(light);
  CHECK(wakes && !gWatch.displayState());
  service = {1, 3, 4, 1, 1};
  CHECK(step() == 250);
  replay_discover();
  CHECK(step() == 1000 && !gEngine->accel.want);
  panel->setProp(pianodisplay::kPowerKey, new OSBoolean(true));
  panel->messagePropertyChange(pianodisplay::kPowerKey);
  CHECK(step() == 1000 && !gEngine->accel.want);
  PianoRotationClient login, aqua;
  wakes = 0;
  CHECK(login.start(nullptr) && aqua.start(nullptr) && wakes == 1);
  step();
  settle();
  CHECK(login.clientClose() == kIOReturnSuccess && wakes == 1 && PianoRotationClient::subscribed());

  ParAgent agent;
  ParConfig config;
  par_defaults(&config);
  par_init(&agent, &config);
  par_observed(&agent, 0, replay_now());
  for (unsigned round = 0; round < 12; ++round) {
    // Interleave explicit QRTR loss, reused endpoint after DSP loss and coalesced down/up.
    replay_lost();
    if (round % 4 == 0) {
      service.up = 0;
      ++service.generation;
      step();
    } else if (round % 4 == 1) {
      health.dsp_up = 0;
      ++health.link_generation;
      ++health.fatal_reports;
      health.crash[0] = 'x';
      step();
    } else {
      if (round % 4 == 2) ++health.charger_generation;
      else ++service.generation;
      step();
    }
    CHECK(!gEngine->ch[SS_ACCEL].found && !gEngine->ch[SS_ACCEL].has_client);
    CHECK(gEngine->out.edge == PS_EDGE_NONE && !ss_deadline(gEngine));
    par_edge(&agent, gEngine->out.edge, replay_now());
    const unsigned sent = replay_sent();
    if (round % 4 < 2) {
      CHECK(step(1000) == 1000 && replay_sent() == sent);
      health.dsp_up = 1;
      if (!service.up) { service.up = 1; ++service.generation; }
      step();
    }
    different = true;
    replay_discover();
    step();
    CHECK(!gEngine->ch[SS_ACCEL].up && gEngine->accel.state == PAS_OFF);
    different = false;
    step();
    settle();
    par_edge(&agent, gEngine->out.edge, replay_now());
    CHECK(par_step(&agent, replay_now(), 1).apply == -1);
    CHECK(par_step(&agent, replay_now() + config.rot.settle_ms, 1).apply == 90);
    replay_step(config.rot.settle_ms);
  }
  // PianoPower's quiet period alone is not a loss. Keep the current session.
  const unsigned sessions = gEngine->accel.sessions;
  health.quiet = 1;
  step();
  CHECK(guard.state == SG_WAIT && gEngine->out.edge == PS_EDGE_LEFT);
  health.quiet = 0;
  step();
  CHECK(guard.state == SG_RUN && gEngine->accel.sessions == sessions);
  gAsleep = gAckDue = 1;
  CHECK(step() == 20);
  step(20);
  CHECK(acks == 1 && ss_idle(gEngine));
  kb->setProp("piano-keyboard-attached", new OSNumber(1));
  kb->messagePropertyChange("piano-keyboard-attached");
  step();
  gAsleep = 0;
  CHECK(step() == 1000 && !gEngine->accel.want);
  kb->setProp("piano-keyboard-hall", new OSNumber(0));
  kb->messagePropertyChange("piano-keyboard-hall");
  kb->setProp("piano-keyboard-attached", new OSNumber(0));
  kb->messagePropertyChange("piano-keyboard-attached");
  CHECK(step() == 1000 && !gEngine->accel.want);
  kb->setProp("piano-keyboard-hall", new OSNumber(1));
  kb->messagePropertyChange("piano-keyboard-hall");
  step();
  settle();
  light->setProp("piano-backlight-auto-requested", new OSNumber(1));
  light->setProp("piano-backlight-control", new OSNumber(1));
  light->messagePropertyChange(nullptr);
  step();
  step(20);
  CHECK(gEngine->light.stream.state == PAS_ON);
  wakes = 0;
  CHECK(aqua.clientClose() == kIOReturnSuccess && wakes == 1 && !PianoRotationClient::subscribed());
  step();
  step(20);
  CHECK(!gEngine->accel.want && gEngine->out.edge == PS_EDGE_NONE && gEngine->light.stream.want);
  light->setProp("piano-backlight-auto-requested", new OSNumber(0));
  light->messagePropertyChange(nullptr);
  step();
  step(20);
  CHECK(ss_idle(gEngine) && !ss_deadline(gEngine));
  const unsigned sent = replay_sent(), seq = gEngine->out.seq;
  for (int i = 0; i < 60; ++i) CHECK(step(1000) == 1000);
  CHECK(sent == replay_sent() && seq == gEngine->out.seq && !ss_deadline(gEngine));
  gWatch.stop();
  panel->release();
  kb->release();
  light->release();
  CHECK(!host_iokit::liveNotifiers && !host_iokit::liveLocks && !host_iokit::liveObjects);
  printf("PASS recovery %u checks, 12 returns, 60 idle health intervals without requests or publications\n", checks);
}
