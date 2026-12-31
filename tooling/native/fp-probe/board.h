/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * What fp-probe and fp-gfpia both do to the board from Linux user space: kernel modules that act while they are loaded (the reader's
 * supply), and pins of the main controller, taken as they are and put back as they were. Everything has a time limit.
 */
#ifndef FP_BOARD_H
#define FP_BOARD_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define TLMM "f100000.pinctrl"
#define RESET_LINE 73
#define SUPPLY "piano_fp_l9"

#ifndef SECOND
#define SECOND 1000   /* the flow tests shorten it */
#endif

static volatile sig_atomic_t stopped;

static void stop(int number)
{
    (void)number;
    stopped = 1;
}

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void pause_ms(unsigned ms)
{
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000};
    while (nanosleep(&t, &t) && errno == EINTR)
        ;
}

static bool ended(pid_t pid, int limit_ms)
{
    for (int64_t end = now_ms() + limit_ms; now_ms() < end; pause_ms(10))
        if (waitpid(pid, NULL, WNOHANG) == pid)
            return true;
    return false;
}

/* ---- modules that act while they are loaded ---- */

/* Load the module at PATH, or with PATH NULL unload NAME. 0 or an errno. RPMh requests end by themselves after 10 s; the limit is
 * for a controller that takes none. */
static int module_call(const char *path, const char *name, const char *parameters)
{
    int pipe_ends[2], error = ETIMEDOUT;
    if (pipe2(pipe_ends, O_CLOEXEC))
        return errno;
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        error = errno;
        close(pipe_ends[0]);
        close(pipe_ends[1]);
        return error;
    }
    if (pid == 0) {
        int file = path ? open(path, O_RDONLY | O_CLOEXEC) : -1;
        long r = path ? syscall(SYS_finit_module, file, parameters, 0) : syscall(SYS_delete_module, name, O_NONBLOCK);
        int e = r ? errno : 0;
        _exit(write(pipe_ends[1], &e, sizeof e) != sizeof e);
    }
    close(pipe_ends[1]);
    struct pollfd p = {.fd = pipe_ends[0], .events = POLLIN};
    int64_t end = now_ms() + 12 * SECOND;
    int ready;
    do
        ready = poll(&p, 1, end > now_ms() ? (int)(end - now_ms()) : 0);
    while (ready < 0 && errno == EINTR);
    if (ready > 0 && read(pipe_ends[0], &error, sizeof error) != sizeof error)
        error = EIO;
    close(pipe_ends[0]);
    if (error == ETIMEDOUT)
        kill(pid, SIGKILL);
    ended(pid, 1000);
    return error;
}

static int supply_value(const char *name)
{
    char path[128], text[32] = "";
    snprintf(path, sizeof path, "/sys/module/" SUPPLY "/parameters/%s", name);
    FILE *f = fopen(path, "re");
    if (!f)
        return -1;
    int value = fgets(text, sizeof text, f) ? atoi(text) : -1;
    fclose(f);
    return value;
}

/* 0 on, else the errno; ETIMEDOUT: it may be on. */
static int supply_on(const char *module)
{
    int error = module_call(module, SUPPLY, "");
    if (error)
        printf("%s  supply on (RPMh ldob9): %s\n", error == ETIMEDOUT ? "HUNG" : "FAIL", strerror(error));
    else
        printf("ok    supply on (RPMh ldob9): on %d, %d mV, mode %d; before: on %d, %d mV, mode %d\n", supply_value("now_on"),
               supply_value("now_mv"), supply_value("now_mode"), supply_value("before_on"), supply_value("before_mv"),
               supply_value("before_mode"));
    return error;
}

static bool supply_back(void)
{
    int error = module_call(NULL, SUPPLY, "");
    if (error && error != ENOENT) {
        printf("FAIL  supply back: %s\n", strerror(error));
        return false;
    }
    printf("ok    supply back (the kernel log has what it reads)\n");
    return true;
}

/* ---- pins ---- */

struct pin {
    unsigned line;
    int fd;
    uint64_t flags_before;
    int level_before;
};

/* The pin as the controller has it. The character device tells neither the function nor the pull. */
static bool pin_state(unsigned number, char *text, size_t size)
{
    FILE *f = fopen("/sys/kernel/debug/gpio", "re");
    char line[256], name[16];
    bool inside = false, found = false;
    if (!f)
        return false;
    snprintf(name, sizeof name, "gpio%u ", number);
    while (!found && fgets(line, sizeof line, f)) {
        if (!strncmp(line, "gpiochip", 8))
            inside = strstr(line, TLMM) != NULL;
        char *at = inside ? strstr(line, name) : NULL;
        if (at) {
            at[strcspn(at, "\n")] = 0;
            snprintf(text, size, "%s", at);
            found = true;
        }
    }
    fclose(f);
    return found;
}

static int pin_config(const struct pin *pin, uint64_t flags, int level)
{
    struct gpio_v2_line_config c = {.flags = flags};
    if (flags & GPIO_V2_LINE_FLAG_OUTPUT) {
        c.num_attrs = 1;
        c.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        c.attrs[0].attr.values = level;
        c.attrs[0].mask = 1;
    }
    return ioctl(pin->fd, GPIO_V2_LINE_SET_CONFIG_IOCTL, &c);
}

static int reset_put(const struct pin *reset, int level)   /* stock: 2 mA, no pull, driven */
{
    return pin_config(reset, GPIO_V2_LINE_FLAG_OUTPUT | GPIO_V2_LINE_FLAG_BIAS_DISABLED, level);
}

static int pin_back(const struct pin *pin)
{
    return pin_config(pin, pin->flags_before, pin->level_before);
}

/* Take the line as it is, and remember how it was. */
static bool pin_take(struct pin *pin)
{
    char state[128];
    DIR *dev = opendir("/dev");
    struct dirent *entry;
    int chip = -1;

    pin->fd = -1;
    if (!pin_state(pin->line, state, sizeof state)) {
        printf("FAIL  gpio%u: /sys/kernel/debug/gpio does not show it\n", pin->line);
        if (dev)
            closedir(dev);
        return false;
    }
    printf("      gpio%u before: %s\n", pin->line, state);
    if (!strstr(state, " func0 ")) {
        printf("FAIL  gpio%u has another function here: not touched\n", pin->line);
        if (dev)
            closedir(dev);
        return false;
    }
    while (dev && chip < 0 && (entry = readdir(dev))) {
        struct gpiochip_info info = {0};
        if (strncmp(entry->d_name, "gpiochip", 8))
            continue;
        chip = openat(dirfd(dev), entry->d_name, O_RDWR | O_CLOEXEC);
        if (chip >= 0 && (ioctl(chip, GPIO_GET_CHIPINFO_IOCTL, &info) || strcmp(info.label, TLMM) || info.lines <= pin->line)) {
            close(chip);
            chip = -1;
        }
    }
    if (dev)
        closedir(dev);
    if (chip < 0) {
        printf("FAIL  gpio%u: no controller " TLMM "\n", pin->line);
        return false;
    }
    struct gpio_v2_line_info line = {.offset = pin->line};
    struct gpio_v2_line_request request = {.offsets = {pin->line}, .consumer = "fp-probe", .num_lines = 1};
    bool ok = !ioctl(chip, GPIO_V2_GET_LINEINFO_IOCTL, &line) && !(line.flags & GPIO_V2_LINE_FLAG_USED) &&
              !ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &request);
    if (ok)
        pin->fd = request.fd;
    else
        printf("FAIL  gpio%u: %s\n", pin->line, line.flags & GPIO_V2_LINE_FLAG_USED ? "in use" : strerror(errno));
    close(chip);
    pin->flags_before = strstr(state, ": out") ? GPIO_V2_LINE_FLAG_OUTPUT : GPIO_V2_LINE_FLAG_INPUT;
    pin->flags_before |= strstr(state, "pull down") ? GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN
                         : strstr(state, "pull up") ? GPIO_V2_LINE_FLAG_BIAS_PULL_UP
                                                    : GPIO_V2_LINE_FLAG_BIAS_DISABLED;
    pin->level_before = strstr(state, " high") != NULL;   /* of an output, its output bit */
    return ok;
}

/* ---- */

static void *read_file(const char *path, size_t *size, size_t limit)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    char *data = NULL;
    if (fd >= 0 && !fstat(fd, &st) && st.st_size > 0 && (size_t)st.st_size <= limit && (data = malloc(st.st_size)))
        for (*size = 0; *size < (size_t)st.st_size;) {
            ssize_t n = read(fd, data + *size, st.st_size - *size);
            if (n <= 0) {
                free(data);
                data = NULL;
                break;
            }
            *size += n;
        }
    if (fd >= 0)
        close(fd);
    return data;
}

#endif
