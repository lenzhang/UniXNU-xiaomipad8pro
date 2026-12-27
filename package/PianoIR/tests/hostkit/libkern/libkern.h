// SPDX-License-Identifier: GPL-2.0-or-later
// Host-test mock of libkern.h: the libc layer the portable headers assume (vsnprintf via stdio, bzero/bcopy via strings.h).
#pragma once
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
