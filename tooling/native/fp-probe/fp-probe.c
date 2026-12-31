/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * fp-probe FPAPP.mbn SUPPLY.ko
 *
 * Which fingerprint reader answers in the power key? Runs as root in the installer environment (Linux). It loads the stock
 * trusted app fpapp, switches the reader on, sends fpapp's chip-id command and nothing else, and puts everything back. The order is
 * mfp-daemon's (startTA, CheckSensorID_GOODIX): load, supply on, 1 ms, reset low 10 ms, high 10 ms, command, reset low, supply off,
 * unload.
 *
 * The secure calls run in a second process. This one owns the supply and the reset line, gives every call a time limit, names a
 * call that does not come back, and puts reset and supply back whatever happened. No listener is registered, so fpapp could not
 * reach a file or the RPMB through this program even if it asked.
 *
 * Exit status: 0 the expected reader answered; 1 fpapp ran, but not that answer; 2 it did not get that far; 3 a call did not come back;
 * 4 reset or supply could not be put back (restart the tablet).
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/gpio.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "IClientEnv.h"
#include "IQSEEComCompat.h"
#include "IQSEEComCompatAppLoader.h"
#include "MinkCom.h"
#include "fp_message.h"

#define APP_LOADER_SERVICE 122   /* the QSEECom-compatible loader, as piano-keyboard-auth opens it */
#define APP_NAME "fpapp"         /* stock passes the name without its NUL */
#define TLMM "f100000.pinctrl"
#define RESET_LINE 73
#define SUPPLY "piano_fp_l9"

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

#ifndef SECOND
#define SECOND 1000   /* the flow test shortens it */
#endif

/* ---- the secure calls, in their own process ---- */

enum call { ROOT, CLIENT, LOADER, LOAD, SEND, UNLOAD, CALLS };

static const struct {
    const char *name;
    int limit_ms;
} calls[CALLS] = {
    [ROOT] = {"QTEE root object (MinkCom_getRootEnvObject)", 5 * SECOND},
    [CLIENT] = {"QTEE client object (MinkCom_getClientEnvObject)", 5 * SECOND},
    [LOADER] = {"QTEE app loader (IClientEnv_open 122)", 5 * SECOND},
    [LOAD] = {"QTEE load fpapp (loadFromBuffer)", 10 * SECOND},
    [SEND] = {"QTEE fpapp chip-id command (sendRequest)", 10 * SECOND},
    [UNLOAD] = {"QTEE unload fpapp (unload)", 5 * SECOND},
};

struct answer {
    int32_t result;
    uint32_t length;
    struct fp_message message;
    char app[64];   /* the name the app registered */
};

static void secure_calls(int in, int out, const void *image, size_t size)
{
    Object root = Object_NULL, client = Object_NULL, loader = Object_NULL, app = Object_NULL;
    unsigned char wanted;

    while (read(in, &wanted, 1) == 1) {
        struct answer a = {0};
        size_t length = 0;
        switch (wanted) {
        case ROOT:
            a.result = MinkCom_getRootEnvObject(&root);
            break;
        case CLIENT:
            a.result = MinkCom_getClientEnvObject(root, &client);
            break;
        case LOADER:
            a.result = IClientEnv_open(client, APP_LOADER_SERVICE, &loader);
            break;
        case LOAD: {
            char name[IQSEEComCompatAppLoader_MAX_DISTNAME_LEN] = "";
            a.result = IQSEEComCompatAppLoader_loadFromBuffer(loader, image, size, APP_NAME, strlen(APP_NAME), name, sizeof name,
                                                              &length, &app);
            name[sizeof name - 1] = 0;
            snprintf(a.app, sizeof a.app, "%.63s", name);
            break;
        }
        case SEND: {
            const struct fp_message request = fp_chip_id_request();
            struct fp_message request_after = request;
            size_t request_length = 0;
            a.message = request;
            a.result = IQSEEComCompat_sendRequest(app, &request, sizeof request, &request, sizeof request, &request_after,
                                                  sizeof request_after, &request_length, &a.message, sizeof a.message, &length,
                                                  NULL, 0, 1, Object_NULL, Object_NULL, Object_NULL, Object_NULL);
            break;
        }
        case UNLOAD:
            a.result = IQSEEComCompat_unload(app);
            break;
        }
        a.length = (uint32_t)length;
        if (write(out, &a, sizeof a) != sizeof a)
            break;
    }
    Object_RELEASE_IF(app);
    Object_RELEASE_IF(loader);
    Object_RELEASE_IF(client);
    Object_RELEASE_IF(root);
    _exit(0);
}

static const char *mink_error(enum call call, int32_t result)
{
    static const char *const generic[] = {"", "generic", "invalid", "size in", "size out", "memory"};   /* object.h */
    static const char *const load[] = {   /* IQSEEComCompatAppLoader.h, from 10 */
        "invalid buffer", "rollback protection", "signature", "metadata", "too many apps", "no name in metadata", "already loaded",
        "embedded image not found", "no TZ heap", "no app region", "client credentials", "untrusted client", "app blocked", "not loaded",
        "not a QSEECom app", "name too long", "architecture", "VM may not load apps", "ELF loading"};
    if (call == LOAD && result >= 10 && result < 10 + (int)(sizeof load / sizeof *load))
        return load[result - 10];
    if (call == SEND && result == IQSEEComCompat_ERROR_APP_UNAVAILABLE)
        return "app unavailable";
    if (result > 0 && result < (int)(sizeof generic / sizeof *generic))
        return generic[result];
    return result == Object_ERROR_DEFUNCT ? "the app is gone" : result < 0 ? "transport (object.h, Object_ERROR_*)" : "";
}

static pid_t secure;
static int to_secure = -1, from_secure = -1;
static bool hung;

/* One call with its time limit. 0: it returned 0. */
static int ask(enum call call, struct answer *a)
{
    unsigned char wanted = call;
    int64_t start = now_ms(), end = start + calls[call].limit_ms;

    memset(a, 0, sizeof *a);
    a->result = -1;
    if (hung || write(to_secure, &wanted, 1) != 1)
        return -1;
    for (;;) {
        struct pollfd p = {.fd = from_secure, .events = POLLIN};
        int64_t left = end - now_ms();
        int ready = left > 0 ? poll(&p, 1, (int)left) : 0;
        if (ready < 0 && errno == EINTR)
            continue;   /* a stop request waits for the call: its own limit is short */
        if (ready > 0)
            break;
        hung = true;
        printf("HUNG  %s: no answer in %d ms\n", calls[call].name, calls[call].limit_ms);
        return -1;
    }
    if (read(from_secure, a, sizeof *a) != sizeof *a) {
        hung = true;   /* the process is gone: nothing more to ask it */
        printf("DIED  %s: the calling process ended\n", calls[call].name);
        return -1;
    }
    if (a->result)
        printf("FAIL  %s: %d %s (%" PRId64 " ms)\n", calls[call].name, a->result, mink_error(call, a->result), now_ms() - start);
    else
        printf("ok    %s (%" PRId64 " ms)\n", calls[call].name, now_ms() - start);
    return a->result;
}

static bool start_secure(const void *image, size_t size)
{
    int down[2], up[2];
    if (pipe2(down, O_CLOEXEC) || pipe2(up, O_CLOEXEC))
        return false;
    fflush(stdout);
    secure = fork();
    if (secure == 0) {
        signal(SIGINT, SIG_IGN);   /* the first process decides when to stop */
        signal(SIGTERM, SIG_IGN);
        signal(SIGHUP, SIG_IGN);
        close(down[1]);
        close(up[0]);
        secure_calls(down[0], up[1], image, size);
    }
    close(down[0]);
    close(up[1]);
    to_secure = down[1];
    from_secure = up[0];
    return secure > 0;
}

static bool ended(pid_t pid, int limit_ms)
{
    for (int64_t end = now_ms() + limit_ms; now_ms() < end; pause_ms(10))
        if (waitpid(pid, NULL, WNOHANG) == pid)
            return true;
    return false;
}

static void end_secure(void)
{
    close(to_secure);
    if (secure <= 0 || (!hung && ended(secure, 3000)))
        return;
    kill(secure, SIGKILL);
    if (!ended(secure, 2000))
        printf("NOTE  that process is still inside the kernel: restart the tablet before anything else uses QTEE\n");
}

/* ---- the supply: a module that is on while loaded ---- */

/* RPMh requests end by themselves after 10 s; the limit is for a controller that takes none. */
static int module_call(const char *path)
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
        long r = path ? syscall(SYS_finit_module, file, "", 0) : syscall(SYS_delete_module, SUPPLY, O_NONBLOCK);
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

/* ---- the reset line ---- */

static int reset_fd = -1;
static uint64_t reset_flags_before;
static int reset_level_before;

/* The pin as the controller has it. The character device tells neither the function nor the pull. */
static bool pin_state(char *text, size_t size)
{
    FILE *f = fopen("/sys/kernel/debug/gpio", "re");
    char line[256];
    bool inside = false, found = false;
    if (!f)
        return false;
    while (!found && fgets(line, sizeof line, f)) {
        if (!strncmp(line, "gpiochip", 8))
            inside = strstr(line, TLMM) != NULL;
        char *at = inside ? strstr(line, "gpio73 ") : NULL;
        if (at) {
            at[strcspn(at, "\n")] = 0;
            snprintf(text, size, "%s", at);
            found = true;
        }
    }
    fclose(f);
    return found;
}

static int reset_config(uint64_t flags, int level)
{
    struct gpio_v2_line_config c = {.flags = flags};
    if (flags & GPIO_V2_LINE_FLAG_OUTPUT) {
        c.num_attrs = 1;
        c.attrs[0].attr.id = GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES;
        c.attrs[0].attr.values = level;
        c.attrs[0].mask = 1;
    }
    return ioctl(reset_fd, GPIO_V2_LINE_SET_CONFIG_IOCTL, &c);
}

static int reset_put(int level)   /* stock: 2 mA, no pull, driven */
{
    return reset_config(GPIO_V2_LINE_FLAG_OUTPUT | GPIO_V2_LINE_FLAG_BIAS_DISABLED, level);
}

/* Take the line as it is, and remember how it was. */
static bool reset_take(void)
{
    char state[128];
    DIR *dev = opendir("/dev");
    struct dirent *entry;
    int chip = -1;

    if (!pin_state(state, sizeof state)) {
        printf("FAIL  gpio73: /sys/kernel/debug/gpio does not show it\n");
        if (dev)
            closedir(dev);
        return false;
    }
    printf("      gpio73 before: %s\n", state);
    if (!strstr(state, " func0 ")) {
        printf("FAIL  gpio73 has another function here: not touched\n");
        if (dev)
            closedir(dev);
        return false;
    }
    while (dev && chip < 0 && (entry = readdir(dev))) {
        struct gpiochip_info info = {0};
        if (strncmp(entry->d_name, "gpiochip", 8))
            continue;
        chip = openat(dirfd(dev), entry->d_name, O_RDWR | O_CLOEXEC);
        if (chip >= 0 && (ioctl(chip, GPIO_GET_CHIPINFO_IOCTL, &info) || strcmp(info.label, TLMM) || info.lines <= RESET_LINE)) {
            close(chip);
            chip = -1;
        }
    }
    if (dev)
        closedir(dev);
    if (chip < 0) {
        printf("FAIL  gpio73: no controller " TLMM "\n");
        return false;
    }
    struct gpio_v2_line_info line = {.offset = RESET_LINE};
    struct gpio_v2_line_request request = {.offsets = {RESET_LINE}, .consumer = "fp-probe", .num_lines = 1};
    bool ok = !ioctl(chip, GPIO_V2_GET_LINEINFO_IOCTL, &line) && !(line.flags & GPIO_V2_LINE_FLAG_USED) &&
              !ioctl(chip, GPIO_V2_GET_LINE_IOCTL, &request);
    if (ok)
        reset_fd = request.fd;
    else
        printf("FAIL  gpio73: %s\n", line.flags & GPIO_V2_LINE_FLAG_USED ? "in use" : strerror(errno));
    close(chip);
    reset_flags_before = strstr(state, ": out") ? GPIO_V2_LINE_FLAG_OUTPUT : GPIO_V2_LINE_FLAG_INPUT;
    reset_flags_before |= strstr(state, "pull down") ? GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN
                          : strstr(state, "pull up") ? GPIO_V2_LINE_FLAG_BIAS_PULL_UP
                                                     : GPIO_V2_LINE_FLAG_BIAS_DISABLED;
    reset_level_before = strstr(state, " high") != NULL;   /* of an output, its output bit */
    return ok;
}

/* ---- */

static void *read_file(const char *path, size_t *size)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    char *data = NULL;
    if (fd >= 0 && !fstat(fd, &st) && st.st_size > 0 && st.st_size <= 1 << 20 && (data = malloc(st.st_size)))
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

int main(int argc, char **argv)
{
    struct sigaction action = {.sa_handler = stop};
    struct answer a;
    struct fp_message message = {0};
    size_t size = 0, length = 0;
    bool loaded = false, on = false, sent = false, back = true, late = false;
    int error;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc != 3) {
        fprintf(stderr, "usage: fp-probe FPAPP.mbn SUPPLY.ko\n");
        return 2;
    }
    void *image = read_file(argv[1], &size);
    if (!image) {
        printf("FAIL  %s: %s\n", argv[1], strerror(errno));
        return 2;
    }
    if (!access("/sys/module/" SUPPLY, F_OK)) {
        printf("FAIL  " SUPPLY " is loaded already, left by an earlier run: restart the tablet\n");
        return 2;
    }
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (!reset_take())
        return 2;
    if (!start_secure(image, size)) {
        printf("FAIL  second process: %s\n", strerror(errno));
        return 2;
    }
    if (!stopped && !ask(ROOT, &a) && !stopped && !ask(CLIENT, &a) && !stopped && !ask(LOADER, &a) && !stopped && !ask(LOAD, &a)) {
        loaded = true;
        printf("      it registered as \"%s\"\n", a.app);
    }
    if (loaded && !stopped) {
        error = module_call(argv[2]);
        late = error == ETIMEDOUT;
        on = !error || late;
        if (error) {
            printf("%s  supply on (RPMh ldob9): %s\n", late ? "HUNG" : "FAIL", strerror(error));
        } else {
            printf("ok    supply on (RPMh ldob9): on %d, %d mV, mode %d; before: on %d, %d mV, mode %d\n", supply_value("now_on"),
                   supply_value("now_mv"), supply_value("now_mode"), supply_value("before_on"), supply_value("before_mv"),
                   supply_value("before_mode"));
            if (reset_put(0)) {
                printf("FAIL  reset low: %s\n", strerror(errno));
            } else {
                pause_ms(10);
                if (reset_put(1)) {
                    printf("FAIL  reset high: %s\n", strerror(errno));
                } else {
                    pause_ms(10);
                    printf("ok    reset: low 10 ms, high 10 ms\n");
                    if (!stopped && !ask(SEND, &a)) {
                        sent = true;
                        message = a.message;
                        length = a.length;
                    }
                }
            }
        }
    }
    /* Back, in stock's order: reset low, supply, then the app. */
    if (on) {
        char state[128] = "?";
        if (reset_put(0))
            printf("FAIL  reset low: %s\n", strerror(errno));
        error = module_call(NULL);
        if (error && error != ENOENT) {
            back = false;
            printf("FAIL  supply back: %s\n", strerror(error));
        } else {
            printf("ok    supply back (the kernel log has what it reads)\n");
        }
        if (reset_config(reset_flags_before, reset_level_before)) {
            back = false;
            printf("FAIL  gpio73 back: %s\n", strerror(errno));
        }
        pin_state(state, sizeof state);
        printf("      gpio73 after:  %s\n", state);
    }
    close(reset_fd);
    if (loaded && !hung)
        ask(UNLOAD, &a);
    end_secure();
    free(image);

    enum fp_verdict verdict = sent ? fp_judge(&message, length) : FP_BAD_ANSWER;
    if (sent && verdict == FP_BAD_ANSWER)
        printf("RESULT malformed answer: %zu bytes, status %u\n", length, message.status);
    else if (sent)
        printf("RESULT chip id 0x%08" PRIx64 ", status %u: %s\n", message.chip_id, message.status,
               verdict == FP_GF3656   ? "the Goodix gf3656 of stock's table"
               : verdict == FP_NO_READ ? "fpapp ran but could not read over SPI"
                                       : "SPI ran, but this is not the expected reader");
    else
        printf("RESULT none: %s\n", hung || late ? "a call did not come back" : stopped ? "stopped" : "see the first FAIL");
    if (!back)
        return 4;
    if (hung || late)
        return 3;
    return !sent ? 2 : verdict == FP_GF3656 ? 0 : 1;
}
