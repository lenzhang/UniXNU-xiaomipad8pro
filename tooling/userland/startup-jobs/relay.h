// SPDX-License-Identifier: GPL-2.0-or-later
// The Mach service of a RELAY task. launchd gives a declared service only to the job that declares it, which is this process; the
// server is a child. The child connects here as root and sends {op: "serve", endpoint}; every other message is passed to that endpoint
// with the sender's uid added ("peer-euid"), and its answer goes back. The connections live on their own dispatch queue: a child that
// hangs or dies delays its own clients only.
#include <dispatch/dispatch.h>
#include <xpc/xpc.h>

#define RELAY_SERVICE "com.unixnu.piano.power-settings"

static dispatch_queue_t relay_queue;
static xpc_connection_t relay_server;   // the child's endpoint; used on relay_queue only

static void relay_answer(xpc_connection_t peer, xpc_object_t message, xpc_object_t answer)
{
    xpc_object_t reply = xpc_dictionary_create_reply(message);
    if (!reply)
        return;
    if (answer && xpc_get_type(answer) == XPC_TYPE_DICTIONARY) {
        xpc_dictionary_apply(answer, ^bool(const char *key, xpc_object_t value) {
            xpc_dictionary_set_value(reply, key, value);
            return true;
        });
    } else {
        xpc_dictionary_set_bool(reply, "ok", false);
        xpc_dictionary_set_string(reply, "error", "the piano-power-settings daemon is not running");
    }
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
}

static void relay_serve(xpc_object_t endpoint)
{
    if (!endpoint || xpc_get_type(endpoint) != XPC_TYPE_ENDPOINT)
        return;
    xpc_connection_t server = xpc_connection_create_from_endpoint((xpc_endpoint_t)endpoint);
    xpc_connection_set_target_queue(server, relay_queue);
    xpc_connection_set_event_handler(server, ^(xpc_object_t event) {
        if (event == XPC_ERROR_CONNECTION_INVALID) {
            if (relay_server == server)
                relay_server = NULL;
            xpc_release(server);
        }
    });
    xpc_connection_resume(server);
    if (relay_server)
        xpc_connection_cancel(relay_server);
    relay_server = server;
}

static void relay_message(xpc_connection_t peer, xpc_object_t message)
{
    if (xpc_get_type(message) != XPC_TYPE_DICTIONARY)
        return;
    const uid_t euid = xpc_connection_get_euid(peer);
    const char *op = xpc_dictionary_get_string(message, "op");
    if (op && !strcmp(op, "serve")) {
        if (euid == geteuid())
            relay_serve(xpc_dictionary_get_value(message, "endpoint"));
        return;
    }
    if (!relay_server) {
        relay_answer(peer, message, NULL);
        return;
    }
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_apply(message, ^bool(const char *key, xpc_object_t value) {
        xpc_dictionary_set_value(request, key, value);
        return true;
    });
    xpc_dictionary_set_uint64(request, "peer-euid", euid);
    xpc_retain(peer);
    xpc_retain(message);
    xpc_connection_send_message_with_reply(relay_server, request, relay_queue, ^(xpc_object_t answer) {
        relay_answer(peer, message, answer);
        xpc_release(message);
        xpc_release(peer);
    });
    xpc_release(request);
}

static void relay_listen(xpc_connection_t listener)
{
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION)
            return;
        xpc_connection_set_target_queue((xpc_connection_t)peer, relay_queue);
        xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t message) {
            relay_message((xpc_connection_t)peer, message);
        });
        xpc_connection_resume((xpc_connection_t)peer);
    });
    xpc_connection_resume(listener);
}

static void relay_start(void)
{
    relay_queue = dispatch_queue_create("com.unixnu.piano-system.relay", DISPATCH_QUEUE_SERIAL);
    relay_listen(xpc_connection_create_mach_service(RELAY_SERVICE, relay_queue, XPC_CONNECTION_MACH_SERVICE_LISTENER));
}
