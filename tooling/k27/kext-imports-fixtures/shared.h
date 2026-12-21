// SPDX-License-Identifier: GPL-2.0-or-later
// Shared header for the kext import regression fixture: the inline function is
// emitted in each translation unit that calls it, so no cross-kext symbol is left.
#pragma once

inline int shared_value()
{
  return 7;
}
