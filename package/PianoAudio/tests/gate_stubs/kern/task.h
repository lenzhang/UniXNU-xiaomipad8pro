// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// Host stand-in for kern/task.h's task_get_platform_binary (tests/client_gate_host.cpp; the task model is in IOKit/IOUserClient.h).
#ifndef PIANO_AUDIO_TEST_KERN_TASK_H
#define PIANO_AUDIO_TEST_KERN_TASK_H
#include <IOKit/IOUserClient.h>

inline int task_get_platform_binary(task_t task) { return task->platform; }

#endif
