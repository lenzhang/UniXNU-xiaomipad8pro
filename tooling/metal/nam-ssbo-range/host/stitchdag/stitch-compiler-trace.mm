// SPDX-License-Identifier: GPL-2.0-or-later
#include "stitch-compiler-trace.h"
#import <xpc/xpc.h>

static Reply nextReply;
static NSData *lastRequest;

NSData *stitchHostLastRequest() { return lastRequest; }
void stitchHostSetReply(Reply reply) {
    nextReply = reply;
    lastRequest = nil;
}

// Record the production compiler-service request and, for two failure cases, supply a controlled reply.
XPC_RETURNS_RETAINED
static xpc_object_t observeCompilerRequest(xpc_connection_t connection, xpc_object_t message) {
    if (xpc_get_type(message) != XPC_TYPE_DICTIONARY || xpc_dictionary_get_uint64(message, "requestType") != 14) {
        return xpc_connection_send_message_with_reply_sync(connection, message);
    }
    size_t length = 0;
    const void *bytes = xpc_dictionary_get_data(message, "data", &length);
    lastRequest = [NSData dataWithBytes:bytes length:length];
    if (nextReply == Real) return xpc_connection_send_message_with_reply_sync(connection, message);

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
