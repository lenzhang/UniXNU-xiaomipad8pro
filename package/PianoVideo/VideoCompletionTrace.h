// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include <stdint.h>
#include "VideoStreamState.h"

namespace pianovideo::session {
enum class CompletionVerdict : uint8_t { Returned, Requeued, Delivered, Error };

struct CompletionEvent {
  uint64_t sequence = 0, timestamp = 0, token = 0;
  uint32_t session = 0, header = 0, packet = 0, port = 0, type = 0, index = 0;
  uint32_t flags = 0, bufferFlags = 0, picture = 0, bytes = 0, dataOffset = 0;
  uint32_t corrupt = 0;
  stream::Phase before = stream::Phase::Free, after = stream::Phase::Free;
  uint8_t ownedBefore = 0, ownedAfter = 0;
  bool noOutput = false, picturePresent = false;
  CompletionVerdict verdict = CompletionVerdict::Returned;
  int error = 0;
  const char *reason = nullptr;

  static CompletionEvent from(uint32_t sid, uint32_t header, const uint32_t *p, uint32_t picture, uint32_t corrupt, bool noOutput)
  {
    CompletionEvent event;
    const uint32_t *v = p + 8;
    event.session = sid; event.header = header; event.packet = p[5]; event.port = p[4];
    event.type = v[0]; event.index = v[1]; event.bytes = v[7];
    event.dataOffset = v[6];
    event.flags = p[2]; event.bufferFlags = v[10]; event.picture = picture; event.corrupt = corrupt;
    event.noOutput = noOutput; event.reason = "buffer-returned";
    event.token = event.timestamp = uint64_t(v[8]) | (uint64_t(v[9]) << 32);
    return event;
  }
};

// All calls, including the snapshot copy, run under the native core-operation lock.
// Keep the newest AV1 session's opening window even after the recent ring wraps.
struct CompletionTrace {
  static constexpr unsigned Recent = 128, Opening = 32;
  CompletionEvent recent[Recent], opening[Opening];
  uint64_t next = 0;
  uint32_t openingSession = 0;
  unsigned openingCount = 0;

  void add(CompletionEvent event, bool av1)
  {
    event.sequence = ++next;
    recent[(next - 1) % Recent] = event;
    if (av1 && event.session > openingSession) {
      openingSession = event.session;
      openingCount = 0;
    }
    if (event.session == openingSession && openingCount < Opening)
      opening[openingCount++] = event;
  }
};
} // namespace pianovideo::session
