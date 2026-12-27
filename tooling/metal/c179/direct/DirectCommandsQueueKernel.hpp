/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstddef>
#include <cstdint>

struct QueueJob {
    uint64_t fence, queue;
};
// Every job the kernel accepted, oldest first: copies up to capacity of them and returns their number.
extern "C" size_t queueKernelJobs(QueueJob* jobs, size_t capacity);
// The next job hangs the GPU: the wait that comes to its fence finds the recovery done.
extern "C" void queueKernelHang();
// While held no fence passes.
extern "C" void queueKernelHold(bool held);
extern "C" size_t queueKernelInFlight();
