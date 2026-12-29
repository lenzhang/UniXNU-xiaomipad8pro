// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. LICENSE, UPSTREAM.
// The user client of PianoGunyah. One connection is one virtual machine; closing it, also by the death of the process, stops the
// machine and takes its memory back. Root only.
#pragma once
#include <stdint.h>

#define PIANO_GUNYAH_SERVICE "PianoGunyah"
#define PIANO_GUNYAH_CHUNK (2ull << 20)       // guest memory and the shared region are multiples of this
#define PIANO_GUNYAH_SHARED (4ull << 20)      // the size of the shared region that the driver keeps ready
#define PIANO_GUNYAH_SHARED_LABEL 0x53484d31u // its qcom,label in the guest's device tree: "SHM1", as UniXNU-Gunyah

enum {
  // in: guest memory bytes, shared region bytes
  kPianoGunyahCreate,
  // in: offset in guest memory; structure in: the bytes. Before start.
  kPianoGunyahLoad,
  // in: device tree offset, bytes it may grow to in place; out: vCPUs
  kPianoGunyahStart,
  // in: vCPU, the answer to the last event; out: event, address, width, value. Returns when the vCPU needs the caller.
  kPianoGunyahRun,
  // in: label of a doorbell in the guest's device tree
  kPianoGunyahRing,
  // Wakes every vCPU thread with kPianoGunyahEventExit, waits for them, and takes the machine down.
  kPianoGunyahStop,
  kPianoGunyahMethods,
};

enum {
  kPianoGunyahEventNone,   // run again, with the value of this one: an answer that the hypervisor has not taken yet
  kPianoGunyahEventRead,
  kPianoGunyahEventWrite,
  kPianoGunyahEventExit,   // the machine is down
};

enum { kPianoGunyahMemoryShared };
