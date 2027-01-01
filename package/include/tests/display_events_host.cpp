// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoDisplayEvents.h: the one word Core Animation reads in NVRAM's boot-args is added once, and nothing else in that
// string changes.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. display_events_host.cpp -o /tmp/display_events_host && /tmp/display_events_host
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "PianoDisplayEvents.h"

using namespace pianodisplayevents;

static int failures, checks;
#define CHECK(cond)                                                    \
  do {                                                                 \
    ++checks;                                                          \
    if (!(cond)) {                                                     \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

// What QuartzCore makes of the string (CABootArgGetArray, CABootArgGetInt): words between spaces, name=value, the value a number.
static int reads(const std::string &line, const std::string &name, int fallback)
{
  std::istringstream words(line);
  for (std::string w; std::getline(words, w, ' ');)
    if (w.compare(0, name.size() + 1, name + "=") == 0) return std::atoi(w.c_str() + name.size() + 1);
  return fallback;
}

static Verdict made(const std::string &line, std::string &out, size_t capacity = kLineBytes)
{
  std::vector<char> room(capacity + 1, '#');
  const Verdict v = compose(line.c_str(), room.data(), capacity);
  CHECK(room[capacity] == '#');
  out = v == Verdict::kSet ? room.data() : line;
  return v;
}

int main()
{
  std::string out;
  // This platform: the string is empty.
  CHECK(reads("", kName, 0) == 0);
  CHECK(made("", out) == Verdict::kSet && out == kWord && reads(out, kName, 0) == 1);
  // A second start in the same boot writes nothing.
  CHECK(made(out, out) == Verdict::kPresent);
  // What someone put there stays, and comes first.
  for (const char *line : {"-v", "-v debug=0x8 ", "ca_debug=1  x=2"}) {
    CHECK(made(line, out) == Verdict::kSet);
    CHECK(out.compare(0, std::strlen(line), line) == 0 && reads(out, kName, 0) == 1);
  }
  CHECK(made("x=2", out) == Verdict::kSet && reads(out, "x", 0) == 2);
  // The word with a value of someone's own is theirs.
  for (const char *line : {"disable_ca_shared_event=0", "-v disable_ca_shared_event=1 x=2", "disable_ca_shared_event"})
    CHECK(made(line, out) == Verdict::kPresent && out == line);
  // Names that only look like it.
  for (const char *line : {"disable_ca_shared_events=0", "no_disable_ca_shared_event=1", "x=disable_ca_shared_event", "disable_ca"})
    CHECK(made(line, out) == Verdict::kSet && reads(out, kName, 0) == 1);
  // Room: the last byte is the NUL; one byte less and the string is left alone.
  for (size_t n : {size_t{0}, size_t{1}, size_t{40}}) {
    const std::string line(n, 'a');
    const size_t need = n + (n ? 1 : 0) + sizeof kWord;
    CHECK(made(line, out, need) == Verdict::kSet && out.size() + 1 == need);
    CHECK(made(line, out, need - 1) == Verdict::kNoRoom && out == line);
  }
  CHECK(!std::strcmp(verdictWord(Verdict::kSet), "set") && !std::strcmp(verdictWord(Verdict::kRefused), "refused"));
  std::printf("display_events_host: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
