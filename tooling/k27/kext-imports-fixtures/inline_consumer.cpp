// SPDX-License-Identifier: GPL-2.0-or-later
// Fake kext A: calls the inline function from shared.h (its own object defines it).
#include "shared.h"

int inline_consumer()
{
  return shared_value();
}
