// SPDX-License-Identifier: MIT
// Answers.h against the kernels' loops done one step at a time, and against answers with one wrong word.
#include "../Answers.h"

#include <cstdio>
#include <vector>

static int failures;
#define CHECK(x) do { if (!(x)) { std::printf("%s:%d: %s\n", __FILE__, __LINE__, #x); ++failures; } } while (0)

int main()
{
  for (uint32_t count : {0u, 1u, 2u, 7u, 4096u, 144399u}) {
    std::vector<uint32_t> words(130);
    for (uint32_t at = 0; at < words.size(); ++at) {
      words[at] = at;
      for (uint32_t i = 0; i < count; ++i) words[at] = words[at] * 1664525 + 1013904223;
    }
    CHECK(answers::firstWrongTurns(words.data(), words.size(), count) == words.size());
    words[129] ^= 1;
    CHECK(answers::firstWrongTurns(words.data(), words.size(), count) == 129);
    words[3] = 0;                                           // a thread that never ran
    CHECK(answers::firstWrongTurns(words.data(), words.size(), count) == 3);
  }
  std::vector<uint32_t> touched(4 * 64);
  for (unsigned d = 0; d < 11; ++d)
    for (unsigned i = 0; i < 64; ++i) ++touched[d % 4 * 64 + i];
  CHECK(answers::firstWrongTouch(touched.data(), 4, 11) == touched.size());
  CHECK(answers::firstWrongTouch(touched.data(), 4, 12) == 3 * 64);          // one dispatch was lost
  ++touched[70];                                                             // one ran twice
  CHECK(answers::firstWrongTouch(touched.data(), 4, 11) == 70);
  std::vector<uint32_t> mark(64);
  for (uint32_t i = 0; i < 64; ++i) mark[i] = 9001 ^ i;
  CHECK(answers::firstWrongMark(mark.data(), 64, 9001) == 64);
  CHECK(answers::firstWrongMark(mark.data(), 64, 9000) == 0);                // the pipeline of another seed
  return failures != 0;
}
