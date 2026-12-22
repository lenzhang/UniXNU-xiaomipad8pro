// SPDX-License-Identifier: GPL-2.0-or-later
// Fake kext A: calls the kernel export weak_export(). Without a kernel table the weak
// default in fake kext B is not a cross-kext import; with one that lacks the symbol it is.
extern "C" int weak_export();

int consumer()
{
  return weak_export();
}