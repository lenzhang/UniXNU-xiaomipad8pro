// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

namespace pianoknobctl {

class Lock {
 public:
  explicit Lock(IOLock *lock) : lock_(lock) { IOLockLock(lock_); }
  ~Lock() { IOLockUnlock(lock_); }
  Lock(const Lock &) = delete;
  Lock &operator=(const Lock &) = delete;

 private:
  IOLock *lock_;
};

template <typename Table>
bool readBootRow(Table &table, unsigned i, const char *name)
{
  char text[128] = {};
  return !PE_parse_boot_arg_str(name, text, sizeof text) ||
         (strnlen(text, sizeof text) < sizeof text - 1 && table.setRow(i, text));
}

// The input may include a terminal NUL. Reject embedded NULs so a valid
// prefix can't commit a partial write.
inline int readTableWrite(struct sysctl_req *req, char *text, size_t capacity)
{
  const size_t length = req->newlen;
  if (!length || length >= capacity) return EINVAL;
  const int error = SYSCTL_IN(req, text, length);
  if (error) return error;
  text[length] = 0;
  return strlen(text) < length - 1 ? EINVAL : 0;
}

}  // namespace pianoknobctl
