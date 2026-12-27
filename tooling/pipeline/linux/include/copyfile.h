/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The one use XNU's installfile has for macOS's <copyfile.h>: copy the data of one open file into another. */
#ifndef PIANO_LINUX_COPYFILE_H
#define PIANO_LINUX_COPYFILE_H
#include <errno.h>
#include <sys/sendfile.h>
#include <sys/stat.h>

#define COPYFILE_DATA (1 << 3)

static inline int fcopyfile(int from, int to, void *state, int what) {
  struct stat info;
  (void)state;
  if (what != COPYFILE_DATA) {
    errno = ENOTSUP;
    return -1;
  }
  if (fstat(from, &info) != 0) return -1;
  while (info.st_size > 0) {
    ssize_t done = sendfile(to, from, 0, (size_t)info.st_size);
    if (done < 0 && errno == EINTR) continue;
    if (done <= 0) return -1;
    info.st_size -= done;
  }
  return 0;
}
#endif
