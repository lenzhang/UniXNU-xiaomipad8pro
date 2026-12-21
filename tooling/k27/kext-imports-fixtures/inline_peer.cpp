// SPDX-License-Identifier: GPL-2.0-or-later
// Fake kext B: the same shared header, used by its own object; no import of A's symbols.
#include "shared.h"

int inline_peer()
{
  return shared_value() + 1;
}
