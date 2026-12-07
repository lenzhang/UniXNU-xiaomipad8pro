// SPDX-License-Identifier: GPL-2.0-or-later
#include "../SensorsRpcArena.h"
#include "../../include/tests/PianoRamFixture.h"
#include <cassert>
#include <cstdio>

int main()
{
  using namespace piano_ram_fixture;
  constexpr uint64_t bytes = PIANO_DSP_MEMORY_SENSORS_BYTES;
  assert(!ps_rpc_arena_problem(PS_ARENA_DEFAULT, bytes, managedPage));
  for (uint64_t pa : managed) {
    assert(pianoram::bytesManaged(pa, 4097, managedPage));
    assert(ps_rpc_arena_problem(pa, bytes, managedPage));
  }
  for (uint64_t pa : firmware) {
    assert(!pianoram::bytesManaged(pa, 4097, managedPage));
    if (pa != PS_ARENA_DEFAULT) assert(ps_rpc_arena_problem(pa, bytes, managedPage));
  }
  assert(ps_rpc_arena_problem(PS_ARENA_DEFAULT, bytes, [](uint64_t page) {
    return page == pianoram::pageOf(PS_ARENA_DEFAULT + 4096);
  }));
  std::puts("PASS sensors addon backing pages and CDSP arena ownership");
}
