/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * piano-goodix-controller-macos.c
 * Provides a Linux UIO-compatible file descriptor (poll/read/write/close)
 * backed by PianoFingerprintUserClient's L9B + GPIO 73 + GPIO 85 IRQ selectors.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "PianoFingerprintABI.h"

struct macos_controller {
    io_connect_t conn;
    int peer_fd;
};

static void *irq_bridge_thread(void *arg)
{
    struct macos_controller *c = arg;
    for (;;) {
        /* Wait for GPIO 85 edge (250 ms slice so client close is noticed quickly) */
        uint64_t timeout_ms = 250;
        uint64_t out[2] = {0, 0};
        uint32_t out_cnt = 2;
        kern_return_t kr = IOConnectCallScalarMethod(c->conn, kPianoFpSelSensorWaitIrq,
                                                     &timeout_ms, 1, out, &out_cnt);
        if (kr != KERN_SUCCESS)
            break;

        /* Check if client closed its end of the socketpair */
        struct pollfd pfd = { .fd = c->peer_fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 0);
        if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)))
            break;

        if (out[0]) {
            uint32_t count = (uint32_t)out[1];
            ssize_t w = write(c->peer_fd, &count, sizeof(count));
            if (w != (ssize_t)sizeof(count))
                break;

            /* Wait for client's 4-byte ACK write (enable=1) or close */
            uint32_t ack = 0;
            ssize_t r = read(c->peer_fd, &ack, sizeof(ack));
            if (r != (ssize_t)sizeof(ack))
                break;
            if (ack) {
                kr = IOConnectCallScalarMethod(c->conn, kPianoFpSelSensorAckIrq,
                                               NULL, 0, NULL, NULL);
                if (kr != KERN_SUCCESS)
                    break;
            }
        }
    }

    IOConnectCallScalarMethod(c->conn, kPianoFpSelSensorClose, NULL, 0, NULL, NULL);
    IOServiceClose(c->conn);
    close(c->peer_fd);
    free(c);
    return NULL;
}

int piano_macos_open_controller(void)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching(PIANO_FP_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL)
        return -ENODEV;

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS)
        return -EACCES;

    uint64_t irq_cnt = 0;
    uint32_t out_cnt = 1;
    kr = IOConnectCallScalarMethod(conn, kPianoFpSelSensorOpen, NULL, 0, &irq_cnt, &out_cnt);
    if (kr != KERN_SUCCESS) {
        IOServiceClose(conn);
        return -EIO;
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        int err = -errno;
        IOConnectCallScalarMethod(conn, kPianoFpSelSensorClose, NULL, 0, NULL, NULL);
        IOServiceClose(conn);
        return err;
    }
    fcntl(sv[0], F_SETFD, FD_CLOEXEC);
    fcntl(sv[1], F_SETFD, FD_CLOEXEC);

    struct macos_controller *c = calloc(1, sizeof(*c));
    if (!c) {
        close(sv[0]);
        close(sv[1]);
        IOConnectCallScalarMethod(conn, kPianoFpSelSensorClose, NULL, 0, NULL, NULL);
        IOServiceClose(conn);
        return -ENOMEM;
    }
    c->conn = conn;
    c->peer_fd = sv[1];

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&th, &attr, irq_bridge_thread, c);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        close(sv[0]);
        close(sv[1]);
        free(c);
        IOConnectCallScalarMethod(conn, kPianoFpSelSensorClose, NULL, 0, NULL, NULL);
        IOServiceClose(conn);
        return -rc;
    }
    return sv[0];
}
