// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// PianoSensors.cpp's worker pass. Resolve service changes before dispatching
// queued data. A QRTR address may be reused when the DSP returns.
uint32_t PianoSensors::runStreams(uint64_t t, const pianosensors::Observation &health, const PianoAdspHealth &h)
{
  const int state = health.state;
  if (health.lost) pianosensors::disconnect(gClient, gSns, gEngine, gStreamServer);
  static uint32_t engineAsleep;
  static uint64_t sleepSince, reopenAt;
  const uint32_t asleep = __atomic_load_n(&gAsleep, __ATOMIC_ACQUIRE);
  PianoQrtrServer server;
  if (state != SG_WAIT && gPort >= 0 && !piano_qrtr_server(gPort, &server) &&
      (server.generation != gSns.generation || server.up != gSns.up)) {
    if (gSns.up) pianosensors::disconnect(gClient, gSns, gEngine, gStreamServer);
    gSns = server;
    note("SNS service %#x: %s node %u port %u instance %#x (generation %u)", PS_QMI_SNS,
         server.up ? "announced at" : "not announced,", server.node, server.port, server.instance, server.generation);
    if (gClient && server.up) sc_service(gClient, 1, server.generation);
    // No requests have gone to this session yet. Anything queued belongs to the old one.
    __atomic_store_n(&gRing->tail, __atomic_load_n(&gRing->head, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
  }
  if (!gClient) return 1000;
  bool moved[SS_STREAMS] = {};
  for (int i = 0; gEngine && i < SS_STREAMS; ++i) {
    if (!ss_enabled(gEngine, i)) continue;
    if (gStreamPort[i] < 0 && !asleep && t >= reopenAt) {
      openStreamPort(i);
      if (gStreamPort[i] < 0) reopenAt = t + 5000;
    }
    if (state != SG_WAIT && gStreamPort[i] >= 0 && !piano_qrtr_server(gStreamPort[i], &server))
      moved[i] = pianosensors::follow(gEngine, i, gSns, gStreamServer[i], server);
  }
  const uint32_t head = __atomic_load_n(&gRing->head, __ATOMIC_ACQUIRE);
  while (gRing->tail != head) {
    const Packet &p = gRing->slot[gRing->tail % kRingSlots];
    if (gSns.up && p.node == gSns.node && p.port == gSns.port) {
      if (!p.source) sc_receive(gClient, p.data, p.length);
      else if (gEngine && p.source <= SS_STREAMS && !moved[p.source - 1])
        ss_receive(gEngine, int(p.source) - 1, p.data, p.length);
    }
    __atomic_store_n(&gRing->tail, gRing->tail + 1, __ATOMIC_RELEASE);
  }
  if (state != SG_WAIT) sc_tick(gClient);
  if (gTypesDirty) {
    gTypesDirty = 0;
    publishTypes();
    if (sc_settled(gClient)) note("sensor list settled (piano-sensors-types)");
  }
  if (!gEngine) return pianosensors::waitMs(gClient, nullptr, t);
  ss_from_list(gEngine, gClient);
  const SsConditions c = readConditions();
  ss_conditions(gEngine, &c);
  if (asleep != engineAsleep) {
    engineAsleep = asleep;
    sleepSince = t;
    ss_sleep(gEngine, int(asleep));
    note("streams: %s", asleep ? "system sleep: disabling them" : "awake");
  }
  static uint64_t extraReopenAt[SS_TOTAL_STREAMS - SS_STREAMS];
  for (int i = SS_STREAMS; i < SS_TOTAL_STREAMS; ++i) {
    if (!ss_enabled(gEngine, i)) continue;
    uint64_t &retry = extraReopenAt[i - SS_STREAMS];
    if (gStreamPort[i] < 0 && !asleep && gStreamPort[SS_LIGHT] >= 0 && gStreamPort[SS_ACCEL] >= 0 &&
        gEngine->ch[i].found && t >= retry && ssMayExtra(nullptr)) {
      openStreamPort(i);
      if (gStreamPort[i] < 0) retry = t + 5000;
    }
    if (state != SG_WAIT && gStreamPort[i] >= 0 && !piano_qrtr_server(gStreamPort[i], &server) &&
        pianosensors::follow(gEngine, i, gSns, gStreamServer[i], server)) clearExtraQueue(i);
    if (ssMayExtra(nullptr)) drainExtraQueue(i);
    else clearExtraQueue(i);
  }
  ss_tick(gEngine);
  if (asleep && __atomic_load_n(&gAckDue, __ATOMIC_ACQUIRE)) {
    const bool idle = ss_idle(gEngine) != 0;
    if (!idle && t - sleepSince < kSleepWaitMs) return 20;
    // Not off in time: their ports are closed (the hub drops a gone client's requests), unless PianoPower asks for quiet (then they
    // stay on through the sleep: nothing is sent while it configures the charger).
    if (!idle && !h.quiet) ss_force_off(gEngine);
    if (gExtraRings && !h.quiet && state != SG_WAIT && !piano_adsp_quiet()) ss_force_extra_off(gEngine);
    note("streams: ready for the sleep after %llu ms%s", (unsigned long long)(t - sleepSince),
         idle ? "" : h.quiet ? " (not off: PianoPower asks for quiet)" : " (ports closed)");
    __atomic_store_n(&gAckDue, 0u, __ATOMIC_RELEASE);
    acknowledgeSetPowerState();
  }
  return pianosensors::waitMs(gClient, gEngine, t);
}
