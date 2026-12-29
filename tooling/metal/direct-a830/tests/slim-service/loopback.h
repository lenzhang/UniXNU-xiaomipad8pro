/* SPDX-License-Identifier: MIT */
#pragma once

#include "../../service/DirectTarget.h"

#ifdef __cplusplus
#include <vector>
extern "C" {
/* Sees each request before the cache and the compiler: it may change it, or fail as a service that stops does. */
typedef bool (*piano_loopback_intercept)(std::vector<uint8_t>* request, char* error, size_t capacity);
struct piano_loopback_counts {
    uint64_t requests, builds, request_bytes, reply_bytes;
};
piano_loopback_counts piano_loopback_stats();
/* Empties the framework cache. */
void piano_loopback_forget();
void piano_loopback_set_intercept(piano_loopback_intercept intercept);
}
#endif
