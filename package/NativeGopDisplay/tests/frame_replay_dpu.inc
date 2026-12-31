// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu's side of the driver's own flip calls in the replay: a frame waits for its latch, a pointer position is only flushed.
void pointer(PianoDpuCursorRequest &c)
{
  c.result = PianoDpuCursorResult::shown;
  const bool show = c.glyph.surface != nullptr;
  c.newSurface = show && c.glyph.surface != surface;
  c.newSeed = show && !c.newSurface && c.glyphSeed != seed;
  c.moved = show && visible && !c.newSurface && !c.newSeed && (c.x != x || c.y != y);
  visible = show;
  surface = c.glyph.surface;
  seed = c.glyphSeed;
  x = c.x;
  y = c.y;
}
int callPlatformFunction(const char *, bool, PianoDpuFlipRequest *request, void *, void *cursorVisible, void *)
{
  if (refuseFlips) {
    request->result = kPianoDpuFlipFormat;
    return kIOReturnSuccess;
  }
  scan(*request, {});
  if (cursorVisible) *static_cast<bool *>(cursorVisible) = visible;
  replayLatch(request->latchUs);
  request->result = kPianoDpuFlipShown;
  return kIOReturnSuccess;
}
int callPlatformFunction(const char *, bool, PianoDpuCursorRequest *cursor, void *selector, void *, void *)
{
  pointer(*cursor);
  if (reinterpret_cast<uintptr_t>(selector) == kPianoDpuFlipCursorMove)
    cursor->flushed = true;
  else
    replayLatch(cursor->frame.latchUs);
  return kIOReturnSuccess;
}
int callPlatformFunction(const char *, bool, PianoDpuDirectRequest *request, void *selector, void *cursor, void *info)
{
  if (!request->flip.surface && reinterpret_cast<uintptr_t>(info) == kPianoDpuFlipKeepFrame)
    return keepFrame(*request, selector, info);
  assert(reinterpret_cast<uintptr_t>(selector) == kPianoDpuFlipDirect);
  scan(request->flip, request->plane);
  if (request->flip.surface) {
    ++directFrames;
    if (cursor) pointer(*static_cast<PianoDpuCursorRequest *>(cursor));
  }
  OSSafeReleaseNULL(lease);
  lease = static_cast<OSObject *>(request->lease);
  if (lease) lease->retain();
  replayLatch(request->flip.latchUs);
  request->flip.result = kPianoDpuFlipShown;
  return kIOReturnSuccess;
}
bool refuseFlips = false;
