// SPDX-License-Identifier: GPL-2.0-or-later
// Fake kext A: calls provider(), compiled only into fake kext B (fail_provider.cpp).
int provider();

int consumer()
{
  return provider();
}
