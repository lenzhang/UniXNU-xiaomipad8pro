/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * piano-fp-probe.c
 * Minimal hardwarebring-up diagnostic for PianoFingerprint.kext:
 * verifies IOKit service, L9B RPMh address, GPIO 73/85 power+reset+IRQ,
 * QTEE SMCInvoke + SHM bridge probe, and UFS RPMB geometry.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "PianoFingerprintABI.h"

static void dump_status(io_connect_t conn, const char *label)
{
    struct PianoFpStatus st;
    memset(&st, 0, sizeof(st));
    size_t sz = sizeof(st);
    kern_return_t kr = IOConnectCallStructMethod(conn, kPianoFpSelSensorStatus,
                                                 NULL, 0, &st, &sz);
    if (kr != KERN_SUCCESS) {
        printf("[%s] status failed: 0x%x\n", label, kr);
        return;
    }
    printf("[%s] abi=%u l9b=0x%x powered=%u gpio73=%u gpio85=%u irq_count=%u masked=%u "
           "tee_ready=%u bridges=%d waitq=%u invokes=%u cbs=%u rpmb_sec=%u max_frames=%u\n",
           label, st.abi_version, st.l9b_rpmh_addr, st.sensor_powered,
           st.gpio73_level, st.gpio85_level, st.irq_count, st.irq_masked,
           st.tee_ready, st.tee_bridges, st.tee_waitq_count, st.tee_invokes, st.tee_callbacks,
           st.rpmb_sectors512, st.rpmb_max_frames);
}

int main(int argc, char **argv)
{
    int do_power = (argc > 1 && strcmp(argv[1], "--full") == 0);

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching(PIANO_FP_SERVICE_NAME));
    if (svc == IO_OBJECT_NULL) {
        fprintf(stderr, "PianoFingerprint service not found in IORegistry\n");
        return 1;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "IOServiceOpen failed: 0x%x (run as root with sudo)\n", kr);
        return 1;
    }

    dump_status(conn, "initial");

    /* Probe RPMB info (read-only) */
    uint64_t rpmb[2] = {0, 0};
    uint32_t rpmb_cnt = 2;
    kr = IOConnectCallScalarMethod(conn, kPianoFpSelRpmbInfo, NULL, 0, rpmb, &rpmb_cnt);
    printf("[rpmb-info] kr=0x%x sectors512=%llu max_frames=%llu\n", kr, rpmb[0], rpmb[1]);

    if (do_power) {
        /* Test L9B + GPIO 73/85 power on */
        uint64_t irq_cnt = 0;
        uint32_t out_cnt = 1;
        kr = IOConnectCallScalarMethod(conn, kPianoFpSelSensorOpen, NULL, 0, &irq_cnt, &out_cnt);
        printf("[sensor-open] kr=0x%x irq_count=%llu\n", kr, irq_cnt);
        dump_status(conn, "powered-on");

        /* Test QTEE SMCInvoke + SHM bridge init */
        uint64_t tee[2] = {0, 0};
        uint32_t tee_cnt = 2;
        kr = IOConnectCallScalarMethod(conn, kPianoFpSelTeeOpen, NULL, 0, tee, &tee_cnt);
        printf("[tee-open] kr=0x%x bridges=%lld waitq=%llu\n", kr, (long long)tee[0], tee[1]);
        dump_status(conn, "tee-ready");

        /* Power off cleanly */
        kr = IOConnectCallScalarMethod(conn, kPianoFpSelSensorClose, NULL, 0, NULL, NULL);
        printf("[sensor-close] kr=0x%x\n", kr);
        dump_status(conn, "after-close");
    }

    IOServiceClose(conn);
    return 0;
}
