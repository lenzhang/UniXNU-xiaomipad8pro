// SPDX-License-Identifier: GPL-2.0-or-later
// Fake kext B: a weak default of the kernel export weak_export(), the way PianoA830
// defaults armcpu_spi_* and boot_progress_* before --externalize.
extern "C" __attribute__((weak)) int weak_export()
{
  return 3;
}