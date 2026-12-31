/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * fp-probe's whole run on Linux, with QTEE, the reset line and the supply module replaced here: the order of the steps, what is put
 * back after each failure, and that a call that does not come back is named. Seconds last 30 ms. build.sh runs it.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static int fake_ioctl(int fd, unsigned long request, void *data);
static long fake_syscall(long number, ...);
static FILE *fake_fopen(const char *path, const char *mode);
static DIR *fake_opendir(const char *path);
static struct dirent *fake_readdir(DIR *dir);
static int fake_openat(int dir, const char *name, int flags);

#define SECOND 30
#define main probe_main
#define ioctl fake_ioctl
#define syscall fake_syscall
#define fopen fake_fopen
#define opendir fake_opendir
#define readdir fake_readdir
#define openat fake_openat
#include "../fp-probe.c"
#undef main
#undef ioctl
#undef syscall
#undef fopen
#undef opendir
#undef readdir
#undef openat

static struct shared {
    char steps[512];
} *shared;
static const char *hang_at = "", *fail_at = "";
static int32_t fail_with;
static struct fp_message answer_message;

static void step(const char *name)
{
    strcat(shared->steps, name);
    strcat(shared->steps, " ");
}

static int32_t behave(const char *name)
{
    step(name);
    while (!strcmp(name, hang_at))
        pause();
    return strcmp(name, fail_at) ? 0 : fail_with;
}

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

/* The pin and the supply */
static const char *pin = "";

static FILE *fake_fopen(const char *path, const char *mode)
{
    static char text[256];
    (void)mode;
    if (strcmp(path, "/sys/kernel/debug/gpio"))
        return NULL;
    snprintf(text, sizeof text, "gpiochip1: GPIOs 0-9, c440000.spmi:\n gpio73  : out high func0 2mA\n"
                                "gpiochip0: GPIOs 512-727, " TLMM ":\n gpio7   : in low func0\n gpio73  : %s\n", pin);
    return fmemopen(text, strlen(text), "r");
}

static DIR *fake_opendir(const char *path)
{
    return opendir(path);
}

static struct dirent *fake_readdir(DIR *dir)
{
    static struct dirent entry = {.d_name = "gpiochip0"};
    (void)dir;
    return &entry;
}

static int fake_openat(int dir, const char *name, int flags)
{
    (void)dir, (void)name, (void)flags;
    return open("/dev/null", O_RDWR | O_CLOEXEC);
}

static int fake_ioctl(int fd, unsigned long request, void *data)
{
    (void)fd;
    if (request == GPIO_GET_CHIPINFO_IOCTL) {
        struct gpiochip_info *info = data;
        strcpy(info->label, TLMM);
        info->lines = 216;
    } else if (request == GPIO_V2_GET_LINE_IOCTL) {
        struct gpio_v2_line_request *r = data;
        if (r->offsets[0] != 73 || r->config.flags)
            return -1;
        r->fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    } else if (request == GPIO_V2_LINE_SET_CONFIG_IOCTL) {
        struct gpio_v2_line_config *c = data;
        const uint64_t stock = GPIO_V2_LINE_FLAG_OUTPUT | GPIO_V2_LINE_FLAG_BIAS_DISABLED;
        step(c->flags == stock ? (c->attrs[0].attr.values ? "high" : "low")
             : c->flags == (GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN) ? "pin-back"
             : c->flags == (GPIO_V2_LINE_FLAG_OUTPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP) && c->attrs[0].attr.values ? "pin-back-high"
                                                                                                                   : "pin-WRONG");
    }
    return 0;
}

static long fake_syscall(long number, ...)
{
    int32_t e = behave(number == SYS_finit_module ? "on" : "off");
    errno = e;
    return e ? -1 : 0;
}

/* ---- */

static int failures;

static void expect(const char *what, int status, const char *steps, const char *said)
{
    int out[2];
    char text[4096] = "";
    size_t used = 0;
    ssize_t n;
    memset(shared, 0, sizeof *shared);
    if (pipe(out))
        exit(1);
    fflush(NULL);
    pid_t pid = fork();
    if (!pid) {
        char *argv[] = {"fp-probe", "/etc/passwd", "supply.ko", NULL};   /* any small file stands for the image */
        dup2(out[1], 1);
        close(out[0]);
        close(out[1]);
        exit(probe_main(3, argv));
    }
    close(out[1]);
    while ((n = read(out[0], text + used, sizeof text - 1 - used)) > 0)
        used += n;
    close(out[0]);
    int got;
    waitpid(pid, &got, 0);
    got = WIFEXITED(got) ? WEXITSTATUS(got) : -1;
    bool ok = got == status && !strcmp(shared->steps, steps) && strstr(text, said);
    if (!ok) {
        failures++;
        printf("FAIL %s: exit %d (want %d)\n steps %s\n want  %s\n said:\n%s\n", what, got, status, shared->steps, steps, text);
    } else {
        printf("ok %s\n", what);
    }
    hang_at = fail_at = "";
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
