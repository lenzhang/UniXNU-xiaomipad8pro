// SPDX-License-Identifier: GPL-2.0-or-later
#include "../../include/tests/PianoRamFixture.h"
#include <cassert>
#include <cstdio>

int main()
{
  using namespace piano_ram_fixture;
  for (uint64_t pa : managed)
    assert(pianoram::bytesManaged(pa + 128, 4097, managedPage));
  for (uint64_t pa : firmware)
    assert(!pianoram::bytesManaged(pa + 128, 4097, managedPage));
  assert(!pianoram::bytesManaged(0x9edfffffull, 2, managedPage));
  std::puts("PASS firmware addon backing pages: low and high DRAM accepted, firmware and overflow refused");
}
