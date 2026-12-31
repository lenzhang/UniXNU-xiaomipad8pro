/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * The board for the flow tests: the pins, the input device and the modules are replaced here, and every step is written down in the
 * order it happens. PROGRAM is the source under test; its seconds last 30 ms. Needs Linux.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <stdarg.h>
#include <stdint.h>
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
#define ioctl(fd, request, data) fake_ioctl(fd, request, (void *)(uintptr_t)(data))
#define syscall fake_syscall
#define fopen fake_fopen
#define opendir fake_opendir
#define readdir fake_readdir
#define openat fake_openat
#include PROGRAM
#undef main
#undef ioctl
#undef syscall
#undef fopen
#undef opendir
#undef readdir
#undef openat

static struct shared {
    char steps[1024];
    int level;            /* of gpio85 */
    char parameters[64];  /* of the last module that got some */
} *shared;
static const char *hang_at = "", *fail_at = "";
static int32_t fail_with;
static int edge_fd = -1;  /* the other end of gpio85's event file */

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

/* gpio73 as the test says, gpio85 always an input with pull-down. */
static const char *pin = "";

static FILE *fake_fopen(const char *path, const char *mode)
{
    static char text[512];
    (void)mode;
    if (strcmp(path, "/sys/kernel/debug/gpio"))
        return NULL;
    snprintf(text, sizeof text, "gpiochip1: GPIOs 0-9, c440000.spmi:\n gpio73  : out high func0 2mA\n"
                                "gpiochip0: GPIOs 512-727, " TLMM ":\n gpio7   : in low func0\n gpio73  : %s\n"
                                " gpio85  : in  low  func0 2mA pull down\n", pin);
    return fmemopen(text, strlen(text), "r");
}

static const char *entries[4];
static size_t next_entry;

static DIR *fake_opendir(const char *path)
{
    const bool input = !strcmp(path, "/dev/input");
    entries[0] = input ? "event0" : "null";
    entries[1] = input ? "event1" : "gpiochip0";
    next_entry = 0;
    return opendir("/");
}

static struct dirent *fake_readdir(DIR *dir)
{
    static struct dirent entry;
    (void)dir;
    if (!entries[next_entry])
        return NULL;
    strcpy(entry.d_name, entries[next_entry++]);
    return &entry;
}

static int fake_openat(int dir, const char *name, int flags)
{
    (void)dir, (void)flags;
    int fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    return !strcmp(name, "event1") ? dup3(fd, 200, O_CLOEXEC) : fd;   /* 200: the power key */
}

static int fake_ioctl(int fd, unsigned long request, void *data)
{
    static int line_of[256];
    if (request == GPIO_GET_CHIPINFO_IOCTL) {
        struct gpiochip_info *info = data;
        strcpy(info->label, TLMM);
        info->lines = 216;
    } else if (request == GPIO_V2_GET_LINE_IOCTL) {
        struct gpio_v2_line_request *r = data;
        int ends[2];
        if ((r->offsets[0] != 73 && r->offsets[0] != 85) || r->config.flags || pipe2(ends, O_CLOEXEC))
            return -1;
        r->fd = ends[0];
        line_of[ends[0]] = r->offsets[0];
        if (r->offsets[0] == 85)
            edge_fd = ends[1];
        else
            close(ends[1]);
    } else if (request == GPIO_V2_LINE_GET_VALUES_IOCTL) {
        ((struct gpio_v2_line_values *)data)->bits = shared->level;
    } else if (request == GPIO_V2_LINE_SET_CONFIG_IOCTL) {
        struct gpio_v2_line_config *c = data;
        const uint64_t stock = GPIO_V2_LINE_FLAG_OUTPUT | GPIO_V2_LINE_FLAG_BIAS_DISABLED;
        const uint64_t before = GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN;
        if (line_of[fd] == 85)
            step(c->flags == before ? "irq-back" : c->flags == (before | GPIO_V2_LINE_FLAG_EDGE_RISING) ? "irq" : "irq-WRONG");
        else
            step(c->flags == stock ? (c->attrs[0].attr.values ? "high" : "low")
                 : c->flags == before ? "pin-back"
                 : c->flags == (GPIO_V2_LINE_FLAG_OUTPUT | GPIO_V2_LINE_FLAG_BIAS_PULL_UP) && c->attrs[0].attr.values ? "pin-back-high"
                                                                                                                       : "pin-WRONG");
    } else if (request == EVIOCGRAB) {
        return behave("grab") ? -1 : 0;
    } else if (_IOC_TYPE(request) == 'E') {
        strcpy(data, fd == 200 ? "pm8941_pwrkey" : "gpio-keys");
    }
    return 0;
}

/* finit_module and delete_module: "on" and "off" are the supply, "mem" and "mem-off" the memory helper. */
static long fake_syscall(long number, ...)
{
    va_list list;
    va_start(list, number);
    const char *name = number == SYS_finit_module ? (va_arg(list, int), va_arg(list, const char *)) : va_arg(list, const char *);
    va_end(list);
    const bool load = number == SYS_finit_module, memory = load ? *name != 0 : !strcmp(name, "piano_fp_mem");
    if (load && memory)
        snprintf(shared->parameters, sizeof shared->parameters, "%s", name);
    int32_t e = behave(load ? (memory ? "mem" : "on") : memory ? "mem-off" : "off");
    errno = e;
    return e ? -1 : 0;
}

/* ---- */

static int failures;

/* One run: its exit status, its steps, and what it must (SAID) and must not (NOT_SAID) say. */
static void expect_run(const char *what, char **argv, int status, const char *steps, const char *said, const char *not_said)
{
    int out[2], count = 0;
    static char text[16384];
    size_t used = 0;
    ssize_t n;
    memset(shared, 0, sizeof *shared);
    while (argv[count])
        count++;
    if (pipe(out))
        exit(1);
    fflush(NULL);
    pid_t pid = fork();
    if (!pid) {
        dup2(out[1], 1);
        close(out[0]);
        close(out[1]);
        exit(probe_main(count, argv));
    }
    close(out[1]);
    while ((n = read(out[0], text + used, sizeof text - 1 - used)) > 0)
        used += n;
    text[used] = 0;
    close(out[0]);
    int got;
    waitpid(pid, &got, 0);
    got = WIFEXITED(got) ? WEXITSTATUS(got) : -1;
    if (got != status || strcmp(shared->steps, steps) || !strstr(text, said) || (not_said && strstr(text, not_said))) {
        failures++;
        printf("FAIL %s: exit %d (want %d)\n steps %s\n want  %s\n wanted: %s; not: %s\n said:\n%s\n", what, got, status, shared->steps,
               steps, said, not_said ? not_said : "-", text);
    } else {
        printf("ok %s\n", what);
    }
    hang_at = fail_at = "";
}
