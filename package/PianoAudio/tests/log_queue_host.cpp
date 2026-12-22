// SPDX-License-Identifier: GPL-2.0-or-later
// The live owner's log queue (AudioLogQueue.h): order, truncation, a full queue that drops and counts without waiting, positions that
// wrap, and four producers against the printing thread: every line whole, each producer's in order, none lost uncounted.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#include "../AudioLogQueue.h"

namespace {
unsigned checks;
#define CHECK(x) do {if (!(x)) {std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1);} ++checks;} while (0)

void single(uint32_t start)
{
  auto q = std::make_unique<AudioLogQueue>();
  audio_log_init(q.get());
  q->head = q->tail = start;   // a queue that has run for long: positions near the wrap
  for (uint32_t i = 0; i < AUDIO_LOG_SLOTS; ++i) q->slot[(start + i) % AUDIO_LOG_SLOTS].turn = start + i;
  CHECK(!audio_log_peek(q.get()));
  CHECK(audio_log_put(q.get(), "one") && audio_log_put(q.get(), std::string(1000, 'x').c_str()) && audio_log_put(q.get(), ""));
  CHECK(!std::strcmp(audio_log_peek(q.get()), "one") && !std::strcmp(audio_log_peek(q.get()), "one"));
  audio_log_done(q.get());
  CHECK(std::strlen(audio_log_peek(q.get())) == AUDIO_LOG_BYTES - 1);
  audio_log_done(q.get());
  CHECK(!*audio_log_peek(q.get()));
  audio_log_done(q.get());
  CHECK(!audio_log_peek(q.get()) && !audio_log_lost(q.get()));
  for (uint32_t i = 0; i < AUDIO_LOG_SLOTS + 10; ++i)
    CHECK(audio_log_put(q.get(), std::to_string(i).c_str()) == (i < AUDIO_LOG_SLOTS));
  CHECK(audio_log_lost(q.get()) == 10 && !audio_log_lost(q.get()) && q->dropped == 10);
  for (uint32_t i = 0; i < AUDIO_LOG_SLOTS; ++i) {
    CHECK(std::to_string(i) == audio_log_peek(q.get()));
    audio_log_done(q.get());
  }
  CHECK(!audio_log_peek(q.get()) && audio_log_put(q.get(), "again") && !std::strcmp(audio_log_peek(q.get()), "again"));
}

void threads()
{
  constexpr unsigned kProducers = 4, kLines = 20000;
  auto q = std::make_unique<AudioLogQueue>();
  audio_log_init(q.get());
  std::atomic<unsigned> running{kProducers}, accepted{0};
  std::vector<std::thread> producers;
  for (unsigned p = 0; p < kProducers; ++p)
    producers.emplace_back([&, p] {
      char line[128];
      for (unsigned i = 0; i < kLines; ++i) {
        std::snprintf(line, sizeof line, "%u %u %0*u", p, i, int(20 + i % 60), i);
        if (audio_log_put(q.get(), line)) ++accepted;
        else std::this_thread::yield();
      }
      --running;
    });
  unsigned got = 0;
  long last[kProducers] = {-1, -1, -1, -1};
  for (;;) {
    const bool over = !running;
    const char *line = audio_log_peek(q.get());
    if (!line) {
      if (over) break;
      std::this_thread::yield();
      continue;
    }
    unsigned p, i, again;
    CHECK(std::sscanf(line, "%u %u %u", &p, &i, &again) == 3 && p < kProducers && i == again && long(i) > last[p]);
    CHECK(std::strlen(line) == 2 + std::to_string(i).size() + 1 + 20 + i % 60);
    last[p] = i;
    ++got;
    audio_log_done(q.get());
  }
  for (std::thread &t : producers) t.join();
  CHECK(got == accepted && got + q->dropped == kProducers * kLines);
}
}  // namespace

int main()
{
  single(0);
  single(0xffffff80u);
  threads();
  std::printf("PASS log queue: %u checks\n", checks);
  return 0;
}
