// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included after Bench by portcharge_host.cpp. Same input burst as sister #618.
void batteryNotifications()
{
  gCase = "firmware notification cadence";
  for (unsigned latency : {1u, 20u}) {
    Bench b;
    gFw.readLatency = latency;
    b.settle();
    std::vector<uint8_t> note(16);
    put32(note.data(), PIANO_MCA_OWNER);
    put32(&note[4], PIANO_MCA_TYPE_NOTIFY);
    const unsigned before = b.p.fMca.notifications;
    std::vector<uint64_t> scheduled;
    for (unsigned i = 0; i < 40; ++i) {
      const auto started = b.p.fCycleStarted;
      b.deliver(note);
      b.run(25);
      if (b.p.fCycleStarted != started) scheduled.push_back(b.p.fCycleStarted);
    }
    CHECK(b.p.fMca.notifications == before + 40);
    unsigned sweeps = 0;
    for (const auto &s : gFw.sent)
      if (s.accepted && get32(s.data.data()) == PIANO_MCA_OWNER && get32(&s.data[8]) == PIANO_MCA_OP_READ &&
          get32(&s.data[12]) == PIANO_MCA_BUS_VOLTAGE) ++sweeps;
    std::printf("  40 notifications in 1 s, %u ms per answer, %zu scheduled, %u bus sweeps\n",
                latency, scheduled.size(), sweeps);
    CHECK(scheduled.size() == 4);
    for (size_t i = 1; i < scheduled.size(); ++i) CHECK(scheduled[i] - scheduled[i - 1] == 250);
    // Slow cycles can still be in flight when the next scheduled refresh is due.
    CHECK(sweeps > 0 && sweeps <= 4);
    if (latency == 1) CHECK(sweeps == 4);
  }
}
