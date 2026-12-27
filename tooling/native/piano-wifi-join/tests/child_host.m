// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// run_child with real processes: the exit status, the alarm, the file on standard input and the early end.
#define main production_main
#include "tooling/native/piano-wifi-join/piano-wifi-join.m"
#undef main
#include <assert.h>

static int looks;
static int obsolete(void *context) { return ++looks > *(int *)context; }

int main(int argc, char **argv)
{
  assert(argc == 2);
  int limit = 1000;
  assert(run_child((char *[]){ "/bin/sh", "-c", "exit 7", NULL }, -1, NULL, NULL) == 7);
  assert(run_child((char *[]){ "/bin/sh", "-c", "exit 0", NULL }, -1, obsolete, &limit) == 0);
  assert(run_child((char *[]){ "/bin/sh", "-c", "kill -ALRM $$", NULL }, -1, NULL, NULL) == -1);
  assert(run_child((char *[]){ "/nonexistent/helper", NULL }, -1, NULL, NULL) == -1);
  const int fd = open(argv[1], O_RDONLY | O_CLOEXEC);
  assert(fd >= 0 && run_child((char *[]){ "/usr/bin/grep", "-q", "^ssid=", NULL }, fd, NULL, NULL) == 0);
  close(fd);
  looks = 0;
  limit = 1;
  const uint64_t before = awake_seconds();
  assert(run_child((char *[]){ "/bin/sleep", "30", NULL }, -1, obsolete, &limit) == -1);
  assert(awake_seconds() - before < 10 && waitpid(-1, NULL, WNOHANG) < 0 && errno == ECHILD);
  puts("child_host: passed");
}
