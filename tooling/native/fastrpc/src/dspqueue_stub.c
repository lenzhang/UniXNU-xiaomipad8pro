// Copyright (c) 2026, Leo Zhang. All rights reserved.
// SPDX-License-Identifier: BSD-2-Clause-Patent
// dspqueue_stub.c: the dspqueue API's answer on this port (the NPU lane's S4; see UPSTREAM). ggml-hexagon's
// driver glue resolves these symbols from libcdsprpc and requires every one of them, so the dylib exports
// them; the kernel driver has no dspqueue service yet, so every call answers AEE_EUNSUPPORTED — the
// backend's session init fails cleanly and llama.cpp falls back to the CPU (the documented S4 state; a
// kernel dspqueue would be its own stage).
#include <dspqueue.h>
#include <AEEStdErr.h>

AEEResult dspqueue_create(int domain, uint32_t flags, uint32_t req_queue_size, uint32_t resp_queue_size,
                          dspqueue_callback_t packet_callback, dspqueue_callback_t error_callback,
                          void *callback_context, dspqueue_t *queue) {
    (void)domain; (void)flags; (void)req_queue_size; (void)resp_queue_size;
    (void)packet_callback; (void)error_callback; (void)callback_context; (void)queue;
    return AEE_EUNSUPPORTED;
}
AEEResult dspqueue_close(dspqueue_t queue) {(void)queue; return AEE_EUNSUPPORTED;}
AEEResult dspqueue_export(dspqueue_t queue, uint64_t *queue_id) {(void)queue; (void)queue_id; return AEE_EUNSUPPORTED;}
AEEResult dspqueue_write(dspqueue_t queue, uint32_t flags, uint32_t num_buffers,
                         struct dspqueue_buffer *buffers, uint32_t message_length, const uint8_t *message,
                         uint32_t timeout_us) {
    (void)queue; (void)flags; (void)num_buffers; (void)buffers; (void)message_length; (void)message; (void)timeout_us;
    return AEE_EUNSUPPORTED;
}
AEEResult dspqueue_read(dspqueue_t queue, uint32_t *flags, uint32_t max_buffers, uint32_t *num_buffers,
                        struct dspqueue_buffer *buffers, uint32_t max_message_length, uint32_t *message_length,
                        uint8_t *message, uint32_t timeout_us) {
    (void)queue; (void)flags; (void)max_buffers; (void)num_buffers; (void)buffers;
    (void)max_message_length; (void)message_length; (void)message; (void)timeout_us;
    return AEE_EUNSUPPORTED;
}
AEEResult dspqueue_read_noblock(dspqueue_t queue, uint32_t *flags, uint32_t max_buffers, uint32_t *num_buffers,
                                struct dspqueue_buffer *buffers, uint32_t max_message_length,
                                uint32_t *message_length, uint8_t *message) {
    (void)queue; (void)flags; (void)max_buffers; (void)num_buffers; (void)buffers;
    (void)max_message_length; (void)message_length; (void)message;
    return AEE_EUNSUPPORTED;
}
