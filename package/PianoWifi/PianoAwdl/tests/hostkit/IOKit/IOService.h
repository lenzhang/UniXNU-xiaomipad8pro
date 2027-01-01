// SPDX-License-Identifier: BSD-2-Clause-Patent
// The little of IOKit that PianoAwdlQueues.cpp uses, for host tests: one thread, references counted, event sources run by the test.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnNoMemory = int(0xe00002bd);
constexpr IOReturn kIOReturnBadArgument = int(0xe00002c2);
constexpr IOReturn kIOReturnBusy = int(0xe00002d5);

inline int gHostObjects;   // alive: every one of them has to be gone after a teardown

class OSObject {
  int references_ = 1;

public:
  OSObject() { ++gHostObjects; }
  virtual ~OSObject() { --gHostObjects; }
  virtual const OSObject *metaCast(const char *) const { return this; }
  void retain() { ++references_; }
  void release()
  {
    if (--references_ == 0) delete this;
  }
};
class IOService : public OSObject {};

#define OSDeclareDefaultStructors(name) \
public:                                 \
  name();                               \
  ~name() override;                     \
                                        \
private:
#define OSDefineMetaClassAndStructors(name, super) \
  name::name() {}                                  \
  name::~name() {}

class IOEventSource : public OSObject {
public:
  bool enabled = true, signalled = false;
  bool init(OSObject *) { return true; }
  virtual bool checkForWork() { return false; }
  virtual void enable() { enabled = true; }
  virtual void disable() { enabled = false; }
  void signalWorkAvailable() { signalled = true; }
};

class IOWorkLoop : public OSObject {
public:
  std::vector<IOEventSource *> sources;
  IOReturn addEventSource(IOEventSource *s)
  {
    sources.push_back(s);
    return kIOReturnSuccess;
  }
  void removeEventSource(IOEventSource *s) { std::erase(sources, s); }
  IOReturn runAction(IOReturn (*action)(OSObject *, void *, void *, void *, void *), OSObject *target)
  {
    return action(target, nullptr, nullptr, nullptr, nullptr);
  }
  void pass()   // what the thread does once woken: every signalled source until it has no more work
  {
    for (size_t i = 0; i < sources.size(); ++i) {
      if (!sources[i]->signalled) continue;
      sources[i]->signalled = false;
      while (sources[i]->checkForWork()) {}
    }
  }
};

struct IOLock {
  bool held = false;
};
inline IOLock *IOLockAlloc() { return new IOLock; }
inline void IOLockFree(IOLock *l)
{
  if (l->held) abort();
  delete l;
}
inline void IOLockLock(IOLock *l)
{
  if (l->held) abort();
  l->held = true;
}
inline void IOLockUnlock(IOLock *l) { l->held = false; }
inline void *IOMallocZeroData(size_t n) { return calloc(1, n); }
inline void IOFreeData(void *p, size_t) { free(p); }
