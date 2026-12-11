/* SPDX-License-Identifier: MIT */
#pragma once

#include <IOKit/IOKitLib.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* A snapshot of the device owned by the ICD. The borrower never closes the
 * connection or releases the service. The ICD must outlive direct work. */
struct NativeAdrenoDirectSession {
    io_connect_t connection;
    io_service_t service;
    uint32_t open_type;
    uint64_t va_start;
    uint64_t va_size;
    uint64_t direct_base;
    uint64_t direct_bytes;
    uint32_t device_flags;
};

/* Gen8 image descriptors built from the ICD's actual layout and IOVA. */
enum { NativeAdrenoDirectDescriptorWords = 16 };
struct NativeAdrenoDirectImage {
    uint64_t address;
    uint64_t bytes;
    uint32_t width;
    uint32_t height;
    uint32_t row_bytes;
    uint32_t metal_format;
    bool writable;
    uint32_t sampled[NativeAdrenoDirectDescriptorWords];
    uint32_t storage[NativeAdrenoDirectDescriptorWords];
};

bool piano_gpu_direct_image(uint64_t image, struct NativeAdrenoDirectImage *out);
bool piano_gpu_direct_active(void);
bool piano_gpu_prepare_direct(io_service_t service);
void piano_gpu_cancel_direct_probe(void);
io_connect_t piano_gpu_connection(void);
bool piano_gpu_direct_session(struct NativeAdrenoDirectSession *out);
IOReturn darwin_direct_window_reserve(uint64_t base, uint64_t bytes);
io_connect_t piano_direct_connection(void);
bool native_bridge_metal_direct_session(struct NativeAdrenoDirectSession *out);

/* Leave the low end and replayable allocations to Turnip. Keeping the
 * reservation at the top makes there be one contiguous legacy range. */
static inline bool native_adreno_direct_partition(uint64_t start, uint64_t size,
                                                  uint64_t alignment,
                                                  uint64_t *base, uint64_t *bytes)
{
    const uint64_t gpu_page = 4096;
    if (!start || alignment < gpu_page || (alignment & (alignment - 1)) ||
        ((start | size) & (gpu_page - 1)) || size > UINT64_MAX - start)
        return false;

    const uint64_t cap = UINT64_C(8) << 30;
    uint64_t reserved = size / 8;
    if (reserved > cap)
        reserved = cap;
    if (reserved < alignment)
        reserved = alignment;
    if (reserved >= size)
        return false;

    const uint64_t end = start + size;
    const uint64_t boundary = (end - reserved) & ~(alignment - 1);
    if (boundary <= start || alignment > boundary - start)
        return false;
    *base = boundary;
    *bytes = end - boundary;
    return true;
}

#ifdef __cplusplus
}
#endif
