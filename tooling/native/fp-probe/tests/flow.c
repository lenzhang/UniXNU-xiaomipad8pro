/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * fp-probe's whole run on Linux, with QTEE, the reset line and the supply module replaced here: the order of the steps, what is put
 * back after each failure, and that a call that does not come back is named. Seconds last 30 ms. build.sh runs it.
 */
#define PROGRAM "../fp-probe.c"
#include "fake_board.h"

static struct fp_message answer_message;

/* QTEE */
static int32_t invoke(ObjectCxt context, ObjectOp op, ObjectArg *args, ObjectCounts counts)
{
    const char *who = context;
    (void)counts;
    if (op == Object_OP_release)
        return 0;
    if (!strcmp(who, "client")) {
        args[1].o = (Object){invoke, (void *)"loader"};
        return behave("open");
    }
    if (!strcmp(who, "loader")) {
        if (op != IQSEEComCompatAppLoader_OP_loadFromBuffer || args[1].bi.size != 5 || memcmp(args[1].bi.ptr, "fpapp", 5))
            return 99;
        strcpy(args[2].b.ptr, "fingerprint");
        args[2].b.size = 12;
        args[3].o = (Object){invoke, (void *)"app"};
        return behave("load");
    }
    if (op == IQSEEComCompat_OP_unload)
        return behave("unload");
    const struct fp_message want = fp_chip_id_request();
    if (op != IQSEEComCompat_OP_sendRequest || args[0].bi.size != 56 || memcmp(args[0].bi.ptr, &want, 56))
        return 99;
    memcpy(args[5].b.ptr, &answer_message, 56);
    return behave("send");
}

int MinkCom_getRootEnvObject(Object *out)
{
    *out = (Object){invoke, (void *)"root"};
    return behave("root");
}

int MinkCom_getClientEnvObject(Object root, Object *out)
{
    (void)root;
    *out = (Object){invoke, (void *)"client"};
    return behave("client");
}

static void expect(const char *what, int status, const char *steps, const char *said)
{
    char *argv[] = {"fp-probe", "/etc/passwd", "supply.ko", NULL};   /* any small file stands for the image */
    expect_run(what, argv, status, steps, said, NULL);
}

int main(void)
{
    shared = mmap(NULL, sizeof *shared, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pin = "in  low  func0 2mA pull down";
    answer_message = fp_chip_id_request();
    answer_message.chip_id = FP_CHIP_GF3656;
    answer_message.status = 1;

#define START "root client open load "
#define BACK "low off pin-back "
    expect("the reader answers", 0, START "on low high send " BACK "unload ", "RESULT chip id 0x05050201, status 1");
    answer_message.chip_id = 0xffffffff;
    expect("another id", 1, START "on low high send " BACK "unload ", "not the expected reader");
    answer_message.chip_id = 0;
    answer_message.status = 0;
    expect("no SPI", 1, START "on low high send " BACK "unload ", "could not read over SPI");

    fail_at = "load", fail_with = 12;
    expect("load refused: nothing switched", 2, START, "loadFromBuffer): 12 signature");
    fail_at = "on", fail_with = EIO;
    expect("no supply: nothing sent", 2, START "on unload ", "FAIL  supply on");
    fail_at = "send", fail_with = -90;
    expect("command fails", 2, START "on low high send " BACK "unload ", "the app is gone");
    fail_at = "off", fail_with = EBUSY;
    expect("supply stays", 4, START "on low high send " BACK "unload ", "FAIL  supply back");

    static const char *const hangs[][3] = {
        {"root", "root ", "HUNG  QTEE root object"},
        {"client", "root client ", "HUNG  QTEE client object"},
        {"open", "root client open ", "HUNG  QTEE app loader"},
        {"load", START, "HUNG  QTEE load fpapp"},
        {"send", START "on low high send " BACK, "HUNG  QTEE fpapp chip-id command"},
        {"unload", START "on low high send " BACK "unload ", "HUNG  QTEE unload fpapp"},
    };
    for (size_t i = 0; i < sizeof hangs / sizeof *hangs; i++) {
        char what[64];
        snprintf(what, sizeof what, "%s does not come back", hangs[i][0]);
        hang_at = hangs[i][0];
        expect(what, 3, hangs[i][1], hangs[i][2]);
    }
    hang_at = "on";
    expect("the supply call does not come back", 3, START "on " BACK "unload ", "HUNG  supply on");

    pin = "out high func0 2mA pull up";
    expect("a pin that was driven high", 1, START "on low high send low off pin-back-high unload ", "RESULT");
    pin = "out high func2 2mA pull up";
    expect("gpio73 has another function", 2, "", "not touched");
    return failures != 0;
}
