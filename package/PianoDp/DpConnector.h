// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpPort.h"
#include "PianoUsbcPort.h"

namespace pianodp {

// Whether NOW is the plug that BEFORE was, with its display still there (the reference's DpOutput::reconcile).
inline bool samePlug(const PianoPortDisplay &now, const PianoPortDisplay &before)
{
  return now.hpd && before.hpd && now.plugs == before.plugs && now.lanes == before.lanes && now.orientation == before.orientation;
}

// The port as its owner's pass shows it (PianoUsbcPort.h), as the routes and tickets of the training. The port lock serializes both.
class DpConnector {
 public:
  void pass(const PianoPortDisplay &port)
  {
    PortEvent event{.valid = true};
    const bool on = port.awake && port.hpd && port.lanes;
    if (on) {
      const bool four = port.lanes == 4;
      event.svid = event.svidPayload = kSvidDp;
      event.dp = event.hpd = true;
      event.pin = four ? 3 : 4;   // C and E, D and F differ in the cable's wiring only
      event.mux = four ? kMuxDp4 : kMuxUsb3Dp;
      event.orientation = port.orientation;
      // A replug between two passes is another display on the same route.
      if (route_ && port.plugs != plugs_) events_.submit(PortEvent{.valid = true});
      event.irq = route_ && port.plugs == plugs_ && port.irqs != irqs_;
    }
    plugs_ = port.plugs;
    irqs_ = port.irqs;
    route_ = activeDpRoute(event);
    events_.submit(event);
  }

  bool take(PortEvent &event, DpTrainingTicket &ticket)
  {
    uint32_t generation;
    if (!events_.take(event, generation)) return false;
    ticket = events_.ticket(generation, activeDpRoute(event) ? piano_port_stale : nullptr);
    return true;
  }

 private:
  DpTrainingEvents events_;
  unsigned route_ = 0;
  uint32_t plugs_ = 0, irqs_ = 0;
};

} // namespace pianodp
