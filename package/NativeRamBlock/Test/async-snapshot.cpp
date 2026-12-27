// SPDX-License-Identifier: BSD-2-Clause-Patent
// STORAGE-002 regression for DirectAsync.h: a completed record keeps its callback/context and request fields until the
// completion callback has returned; the record returns to its direction's free pool only at reclaim(), after the callback.
// A submitter reserving another record during the callback cannot reuse or overwrite the completing record's fields.
#include "../DirectAsync.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {
struct Buffer { int id = 0; };
struct Completion {
  void (*action) (void *target, void *parameter, int status, uint64_t actual) = nullptr;
  void *target = nullptr;
  void *parameter = nullptr;
};
struct Callback {
  DirectAsync<Buffer, Completion> *queue = nullptr;
  DirectAsync<Buffer, Completion>::Record *record = nullptr;
  Buffer *buffer = nullptr;
  unsigned calls = 0;
  bool mismatch = false;
  void (*action) (void *, void *, int, uint64_t) = nullptr;
  static void run (void *target, void *parameter, int status, uint64_t actual)
  {
    auto &c = *static_cast<Callback *> (target);
    ++c.calls;
    // A reentrant submit (or another CPU's submit) during the callback reserves from the free list. Our record is still
    // on the completion queue, not in that list: the newly reserved record is a different one, and this one's fields are
    // still the completed request's (the bug pattern of STORAGE-002: fields read after the slot was freed).
    auto *other = c.queue->reserve (false);
    if (!other || other == c.record) c.mismatch = true;
    if (other) {
      other->buffer = nullptr;
      other->offset = 0xbad0;
      other->length = 0xbad1;
      other->actual = 0xbad2;
      other->status = 0xbad3;
      other->completion = {};
      c.queue->reclaim (*other);
    }
    if (c.record->buffer != c.buffer || c.record->offset != 0x100 || c.record->length != 0x2000 ||
        c.record->status != 0 || c.record->actual != 0x2000 || c.record->completion.target != static_cast<void *> (&c) ||
        c.record->completion.parameter != parameter || c.record->completion.action != c.action)
      c.mismatch = true;
    // The callback arguments themselves are the completed request's snapshot, independent of the record.
    if (status != 0 || actual != 0x2000) c.mismatch = true;
  }
};
void onDone (void *target, void *parameter, int status, uint64_t actual)
{
  Callback::run (target, parameter, status, actual);
}
}  // namespace

int main ()
{
  using Queue = DirectAsync<Buffer, Completion>;
  Queue queue;
  queue.initialize ();
  Buffer buffer{17};
  Callback callback{&queue, nullptr, &buffer, 0, false, onDone};
  void *const parameter = reinterpret_cast<void *> (0x12345678ULL);

  auto *record = queue.reserve (false);
  assert (record && record->write == false);
  callback.record = record;
  record->buffer = &buffer;
  record->completion = {onDone, &callback, parameter};
  record->offset = 0x100;
  record->length = 0x2000;
  record->accepted = 1;
  record->started = 2;
  record->finished = 3;
  record->status = 0;
  record->actual = 0x2000;
  queue.complete (*record);
  auto *done = queue.nextCompletion ();
  assert (done == record && !queue.nextCompletion ());
  // Mirror completionWorker: the callback runs before reclaim(); the record is not in the free list while it runs.
  done->completion.action (done->completion.target, done->completion.parameter, done->status, done->actual);
  assert (callback.calls == 1 && !callback.mismatch);
  assert (done->buffer == &buffer && done->offset == 0x100 && done->length == 0x2000);
  queue.reclaim (*done);
  // Only now can the record be reserved again; every field may be overwritten by the next request.
  auto *reused = queue.reserve (false);
  assert (reused == record);
  reused->buffer = nullptr;
  reused->offset = 0;
  reused->length = 0;
  reused->status = -1;
  reused->actual = 0;
  reused->completion = {};
  queue.reclaim (*reused);

  // The write direction is the same pool/fields, and complete() queues FIFO.
  auto *r1 = queue.reserve (true), *r2 = queue.reserve (true);
  assert (r1 && r2 && r1 != r2 && r1->write && r2->write);
  r1->actual = 11;
  r2->actual = 22;
  queue.complete (*r1);
  queue.complete (*r2);
  assert (queue.nextCompletion () == r1 && queue.nextCompletion () == r2 && !queue.nextCompletion ());
  queue.reclaim (*r1);
  queue.reclaim (*r2);

  // An empty pool reports exhaustion; a reclaimed record comes back at the head without touching queued records.
  std::vector<Queue::Record *> held;
  for (unsigned k = 0; k < Queue::kRecordsPerDirection; ++k) {
    auto *r = queue.reserve (false);
    assert (r);
    held.push_back (r);
  }
  assert (!queue.reserve (false));
  queue.reclaim (*held.back ());
  assert (queue.reserve (false) == held.back ());
  for (auto *r : held) queue.reclaim (*r);

  std::puts ("PASS async snapshot: the completion callback reads the completing record's buffer/offset/length/status/actual/ctx "
             "before reclaim; a reentrant reserve cannot reuse it; reclaim returns it to the pool last");
  return 0;
}
