/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Compile the production Linux caller on Darwin. No exec or reboot. */
#include <unistd.h>
#include <fcntl.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/wait.h>
#undef __APPLE__
#ifndef __linux__
#define __linux__ 1
#endif
#ifndef O_DIRECT
#define O_DIRECT 0
#endif
#define sync() abort()
#define execv(a,b) ((void)(a), (void)(b), abort())
#define execvp(a,b) ((void)(a), (void)(b), abort())
#include "../boot-switch.c"
