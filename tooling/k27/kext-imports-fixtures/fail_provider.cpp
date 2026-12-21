// SPDX-License-Identifier: GPL-2.0-or-later
// Fake kext B: defines provider(), which fake kext A calls without declaring B as a library.
int provider()
{
  return 3;
}
