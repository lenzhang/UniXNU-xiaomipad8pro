// SPDX-License-Identifier: GPL-2.0-or-later
// The part of macOS's <mach/message.h> the drivers' host tests use: the header of a message, as a user program has it.
#pragma once
#include <stdint.h>
typedef uint32_t mach_port_t;
typedef struct {
    uint32_t msgh_bits, msgh_size;
    mach_port_t msgh_remote_port, msgh_local_port, msgh_voucher_port;
    int32_t msgh_id;
} mach_msg_header_t;
#define MACH_PORT_NULL 0
#define MACH_MSG_TYPE_COPY_SEND 19
#define MACH_MSGH_BITS(remote, local) ((remote) | ((local) << 8))
