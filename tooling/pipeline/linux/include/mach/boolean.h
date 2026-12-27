// SPDX-License-Identifier: GPL-2.0-or-later
// Mach's truth value, for the drivers' host tests: an int, as on arm64.
#pragma once
typedef int boolean_t;
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
