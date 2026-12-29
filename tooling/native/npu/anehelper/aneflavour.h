// SPDX-License-Identifier: BSD-2-Clause-Patent
// What is compiled into the helper and no option, environment variable or boot argument changes.
//   as built for the installer (no definition): it offers the engine once the gate is passed (anegate.h, then the DSP child's
//     proof). Only the file PIANO_ANE_DISABLED keeps it from trying.
//   PIANO_ANE_TEST_OPTIONS (the host tests, a proof boot): the same, started by hand, with options. Never installed.
#ifndef PIANO_ANEFLAVOUR_H
#define PIANO_ANEFLAVOUR_H
enum { kAdvertise = 1 };
// Where converted programs are kept (anestore.h). The host tests build with another folder.
#ifndef PIANO_ANE_STORE
#define PIANO_ANE_STORE "/private/var/piano/ane-store"
#endif
#endif
