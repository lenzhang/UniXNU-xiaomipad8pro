// SPDX-License-Identifier: BSD-2-Clause-Patent
// The token service: one kernel thread that opens a QTEE session (DevauthSession.h), loads the tablet's own devauth application from its
// firmware partition (DevauthImage.h) and then turns a cover's UID and challenge into a token. It starts only when asked, that is when a
// cover first wants to be authenticated, and its state is polled by the keyboard's worker, which it wakes.
//
// What it touches: secure calls 0x72000601/02 (QTEE) and, once, 0x42000c1c/1e (SHM bridges, PianoScmBridge.h), all under the kernel-wide
// secure-call lock; reads of modem_a or modem_b; reads of the RPMB unit that devauth asks for (package/NativeUfs/RootRpmb.h). It writes to
// no partition and not to the RPMB. The UID, the challenge and the token are wiped after use and never logged.
#ifndef PIANO_DEVAUTH_SERVICE_H
#define PIANO_DEVAUTH_SERVICE_H
#include <stdint.h>
#include "CoverAuth.h"

namespace pianodevauth {

// How far the service came, and what stopped it.
enum class Step : uint32_t { none, probe, image, memory, bridge, session, load, serving };
const char *stepName(Step s);

struct Status {
  pianokeyboard::AuthService state;
  Step step;                 // the last step begun
  int32_t rc;                // of the step that failed: DevauthImage.h's code, an errno, or DevauthSession.h's -5 / -22
  uint32_t failedStep;       // DevauthSession.h failed_step
  int32_t result, scm;       // QTEE's result and the secure call's error there
  int32_t bridges;           // 1 on, 0 the secure world has none, -1 refused or no answer, -2 not tried
  uint32_t imageBytes, callbacks, rpmbReads, rpmbWrites, rpmbErrors, tokens, failures, lastMs;   // rpmbWrites: asked for and refused
  uint32_t queues;           // the secure world's wait queues; 2 or more: a sleeping call gives the secure-call lock back
  uint32_t parked, abandoned;   // wait-queue sleeps, and calls that did not end in time (at most one: the service ends with it)
};

// Starts the thread if the service is off (never started, or it stopped before the secure world was involved). wake is called without
// a lock from the service's thread whenever the state changes or a token is there. False: it cannot be started.
bool start(void (*wake)(void *), void *context);
pianokeyboard::AuthService state();
Status status();
// One request at a time: a later one replaces one not taken yet. False unless the service is ready.
bool submit(uint32_t round, const uint8_t uid[16], const uint8_t challenge[16]);
// The answer to a request, once. ok false: refused.
bool take(uint32_t *round, bool *ok, uint8_t token[16]);

}  // namespace pianodevauth
#endif
