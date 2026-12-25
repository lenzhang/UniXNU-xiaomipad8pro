// SPDX-License-Identifier: GPL-2.0-or-later
// relay.h between a client and a server over anonymous connections (no launchd job): the answers go back with the sender's uid added,
// a missing or dead server is an error answer, a new server takes over, and a silent server holds up its own caller only.
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "relay.h"

static xpc_connection_t connect_to(xpc_connection_t listener)
{
    xpc_endpoint_t endpoint = xpc_endpoint_create(listener);
    xpc_connection_t c = xpc_connection_create_from_endpoint(endpoint);
    xpc_connection_set_event_handler(c, ^(xpc_object_t e) { (void)e; });
    xpc_connection_resume(c);
    return c;
}

static xpc_object_t ask(xpc_connection_t c, const char *op)
{
    xpc_object_t m = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(m, "op", op);
    return xpc_connection_send_message_with_reply_sync(c, m);
}

static xpc_connection_t accepted;   // the relay's connection at the newest server

static xpc_connection_t serve(xpc_connection_t relay, const char *name)
{
    dispatch_queue_t q = dispatch_queue_create("server", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = xpc_connection_create(NULL, q);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION)
            return;
        accepted = (xpc_connection_t)xpc_retain(peer);
        xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t m) {
            if (xpc_get_type(m) != XPC_TYPE_DICTIONARY || !strcmp(xpc_dictionary_get_string(m, "op"), "hang"))
                return;
            xpc_object_t r = xpc_dictionary_create_reply(m);
            xpc_dictionary_set_bool(r, "ok", true);
            xpc_dictionary_set_string(r, "server", name);
            xpc_dictionary_set_uint64(r, "peer", xpc_dictionary_get_uint64(m, "peer-euid"));
            xpc_connection_send_message((xpc_connection_t)peer, r);
        });
        xpc_connection_resume((xpc_connection_t)peer);
    });
    xpc_connection_resume(listener);
    xpc_object_t hello = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(hello, "op", "serve");
    xpc_dictionary_set_value(hello, "endpoint", (xpc_object_t)xpc_endpoint_create(listener));
    xpc_connection_send_message(relay, hello);
    return listener;
}

int main(void)
{
    relay_queue = dispatch_queue_create("relay", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = xpc_connection_create(NULL, relay_queue);
    relay_listen(listener);
    xpc_connection_t client = connect_to(listener), child = connect_to(listener);
    xpc_object_t r = ask(client, "get");
    assert(!xpc_dictionary_get_bool(r, "ok") && strstr(xpc_dictionary_get_string(r, "error"), "not running"));
    xpc_connection_t one = serve(child, "one");
    r = ask(child, "get");   // the same connection as the registration, so it is after it
    assert(xpc_dictionary_get_bool(r, "ok") && !strcmp(xpc_dictionary_get_string(r, "server"), "one"));
    assert(xpc_dictionary_get_uint64(r, "peer") == geteuid());
    dispatch_semaphore_t late = dispatch_semaphore_create(0);
    xpc_object_t hang = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(hang, "op", "hang");
    __block bool failed = false;
    xpc_connection_send_message_with_reply(connect_to(listener), hang, NULL, ^(xpc_object_t answer) {
        failed = xpc_get_type(answer) == XPC_TYPE_DICTIONARY && !xpc_dictionary_get_bool(answer, "ok");
        dispatch_semaphore_signal(late);
    });
    r = ask(client, "get");
    assert(!strcmp(xpc_dictionary_get_string(r, "server"), "one"));
    xpc_connection_cancel(one);
    xpc_connection_cancel(accepted);   // the server dies: the waiting caller gets the error answer
    assert(dispatch_semaphore_wait(late, dispatch_time(DISPATCH_TIME_NOW, 5 * (int64_t)NSEC_PER_SEC)) == 0 && failed);
    usleep(100000);
    r = ask(client, "get");
    assert(!xpc_dictionary_get_bool(r, "ok"));
    serve(child, "two");
    ask(child, "get");
    r = ask(client, "get");
    assert(!strcmp(xpc_dictionary_get_string(r, "server"), "two"));
    puts("relay: ok");
    return 0;
}
