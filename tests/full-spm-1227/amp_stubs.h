/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <stdlib.h>
#define __AMP__ 1
#define ARM64_BOARD_CONFIG_BCM2837 1
#define CONFIG_THREAD_GROUPS 1
#define MAX_CPU_CLUSTERS 2
#define XNU_TARGET_OS_OSX 1
#define __container_of(p,t,f) ((t *)((char *)(p) - offsetof(t,f)))
#define __QUEUE_ELT_VALIDATE(e) assert((e)->prev->next == (e) && (e)->next->prev == (e))
#define __DEQUEUE_ELT_CLEANUP(e) ((e)->prev = (e)->next = NULL)
#define __queue_element_linkage_invalid(e) abort()
typedef struct link { struct link *next, *prev; } *queue_entry_t;
