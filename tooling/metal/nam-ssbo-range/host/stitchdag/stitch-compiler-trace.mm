// SPDX-License-Identifier: GPL-2.0-or-later
#include "stitch-compiler-trace.h"
#import <xpc/xpc.h>
#include <cstring>

static Reply nextReply;
static NSData *lastRequest;

NSData *stitchHostLastRequest() { return lastRequest; }
void stitchHostSetReply(Reply reply) {
    nextReply = reply;
    lastRequest = nil;
}

// Keep compiler-produced offsets and bytes while simulating a library that omits the optional size tags.
XPC_RETURNS_RETAINED
static xpc_object_t omitSourceBitcodeSizes(xpc_connection_t connection, xpc_object_t message) {
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(connection, message);
    if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) return reply;
    size_t length = 0;
    const void *data = xpc_dictionary_get_data(reply, "reply", &length);
    if (length < 16) return reply;
    NSMutableData *edited = [NSMutableData dataWithBytes:data length:length];
    auto *bytes = static_cast<uint8_t *>(edited.mutableBytes);
    uint32_t header, warnings;
    memcpy(&header, bytes+8, 4);
    memcpy(&warnings, bytes+12, 4);
    const size_t base = size_t(header)+warnings;
    if (base > length || length-base < 88 || memcmp(bytes+base, "MTLB", 4)) return reply;
    uint64_t list, size;
    memcpy(&list, bytes+base+24, 8);
    memcpy(&size, bytes+base+32, 8);
    if (list > length-base-4 || size > length-base-list-4) return reply;
    size_t at = base+list+4, end = at+size;
    while (end-at >= 8) {
        uint32_t entry;
        memcpy(&entry, bytes+at, 4);
        if (entry < 8 || entry > end-at) return reply;
        for (size_t tag=at+4; at+entry-tag >= 6 && memcmp(bytes+tag, "ENDT", 4);) {
            uint16_t n;
            memcpy(&n, bytes+tag+4, 2);
            if (n > at+entry-tag-6) return reply;
            if (!memcmp(bytes+tag, "MDSZ", 4)) memcpy(bytes+tag, "TEST", 4);
            tag += 6+n;
        }
        at += entry;
    }
    xpc_dictionary_set_data(reply, "reply", bytes, length);
    return reply;
}

// Observe real stitching requests and supply controlled compiler replies for the negative cases.
XPC_RETURNS_RETAINED
static xpc_object_t observeCompilerRequest(xpc_connection_t connection, xpc_object_t message) {
    if (nextReply == OmitSourceBitcodeSizes && xpc_get_type(message) == XPC_TYPE_DICTIONARY &&
        xpc_dictionary_get_uint64(message, "requestType") == 13) {
        return omitSourceBitcodeSizes(connection, message);
    }
    if (xpc_get_type(message) != XPC_TYPE_DICTIONARY || xpc_dictionary_get_uint64(message, "requestType") != 14) {
        return xpc_connection_send_message_with_reply_sync(connection, message);
    }
    size_t length = 0;
    const void *bytes = xpc_dictionary_get_data(message, "data", &length);
    lastRequest = [NSData dataWithBytes:bytes length:length];
    if (nextReply == Real || nextReply == OmitSourceBitcodeSizes) {
        return xpc_connection_send_message_with_reply_sync(connection, message);
    }

    xpc_object_t reply = xpc_dictionary_create(nullptr, nullptr, 0);
    if (nextReply == CompileFailure) {
        xpc_dictionary_set_uint64(reply, "error", 1);
        xpc_dictionary_set_string(reply, "errorMessage", "stitch DAG host test compiler refusal");
    } else {
        // Sixteen bytes of reply header and a deliberately invalid metallib payload.
        const uint32_t badMetallib[] = {0, 0, 16, 0, 0};
        xpc_dictionary_set_data(reply, "reply", badMetallib, sizeof badMetallib);
    }
    return reply;
}

__attribute__((used, section("__DATA,__interpose")))
static const struct {
    __typeof__(&observeCompilerRequest) replacement;
    __typeof__(&xpc_connection_send_message_with_reply_sync) original;
} compilerInterpose = {observeCompilerRequest, xpc_connection_send_message_with_reply_sync};
