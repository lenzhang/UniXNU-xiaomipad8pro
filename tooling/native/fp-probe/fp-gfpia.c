/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * fp-gfpia [--finger | --enrol] DIR STORE
 *
 * Does the fingerprint reader's own trusted app, gfpia, run outside Android? Runs as root in the installer environment (Linux), after
 * fp-probe has shown that the reader answers. DIR has gfpia.mbn, asp.bin, palm.bin and the two modules (gfpia_on_tablet.py puts them
 * there); STORE is the private folder in RAM that stands for Android's files.
 *
 *   (nothing)   the HAL's start: load, supply, reset, DETECT, INIT, the two models, INIT_FINISHED, UPDATE_CONFIG, then the factory
 *               test's "is the sensor valid", and everything back
 *   --finger    then one image in the HAL's factory performance test, which needs no key and no token: at most 30 s for a finger
 *   --enrol     then says what stands between this and an enrolment, and stops there
 *
 * The secure calls and the listeners (listeners.h) are in a second process. This one owns the supply, the pins and the messages, gives
 * every call a time limit, names one that does not come back, and puts everything back whatever happened. Of an answer it prints result
 * codes, the sensor's state and the two quality numbers; never an image, a template, a key, a token, a UID or the OTP.
 *
 * Exit status: 0 done; 1 gfpia ran, but the sensor is not valid or no image came; 2 it did not get that far; 3 a call did not come back;
 * 4 something could not be put back (restart the tablet); 5 --enrol stopped where a token is needed.
 */
#define _GNU_SOURCE
#include <inttypes.h>
#include <linux/input.h>
#include <linux/magic.h>
#include <sys/mman.h>
#include <sys/vfs.h>

#include "CListenerCBO.h"
#include "CRegisterListenerCBO.h"
#include "IClientEnv.h"
#include "IQSEEComCompat.h"
#include "IQSEEComCompatAppLoader.h"
#include "IRegisterListenerCBO.h"
#include "MinkCom.h"
#include "board.h"
#include "gf_message.h"
#include "listeners.h"

#define APP_LOADER_SERVICE 122
#define APP_NAME "gfpia"
#define IRQ_LINE 85
#define MEMORY "piano_fp_mem"
#define POWER_KEY "pm8941_pwrkey"

/* ---- the secure calls and the listeners, in their own process ---- */

enum call { ROOT, CLIENT, LOADER, LISTENERS, SHARED, LOAD, SEND, UNLOAD, CALLS };

static const struct {
    const char *name;
    int limit_ms;
} calls[CALLS] = {
    [ROOT] = {"QTEE root object", 5 * SECOND},
    [CLIENT] = {"QTEE client object", 5 * SECOND},
    [LOADER] = {"QTEE app loader", 5 * SECOND},
    [LISTENERS] = {"QTEE listeners: files 0xa and 0x7000, RPMB 0x2000", 10 * SECOND},
    [SHARED] = {"shared memory for the messages", 5 * SECOND},
    [LOAD] = {"QTEE load gfpia (loadFromRegion)", 20 * SECOND},
    [SEND] = {"", 15 * SECOND},
    [UNLOAD] = {"QTEE unload gfpia", 10 * SECOND},
};

static struct exchange {   /* between the two processes */
    uint32_t target, command, length;
    int32_t app_result;
    struct counted counted;
    uint8_t message[GF_LARGEST];
} *exchange;

struct listener {
    uint32_t id;
    size_t size;
    int (*dispatch)(void *, size_t);
    Object registrar, object, memory;
};

static int32_t listen_for(Object root, Object client, struct listener *l)
{
    void *buffer = NULL;
    size_t length = 0;
    int32_t r = IClientEnv_open(client, CRegisterListenerCBO_UID, &l->registrar);
    if (!r)
        r = MinkCom_getMemoryObject(root, l->size, &l->memory);
    if (!r)
        r = MinkCom_getMemoryObjectInfo(l->memory, &buffer, &length);
    if (!r)
        r = CListenerCBO_new(&l->object, (int)l->id, l->dispatch, buffer, length);
    if (!r)
        r = IRegisterListenerCBO_register(l->registrar, l->id, l->object, l->memory);
    if (r)
        printf("      listener 0x%x: %d%s\n", l->id, r, r == IRegisterListenerCBO_ERROR_ID_IN_USE ? " somebody else has it" : "");
    return r;
}

/* gfpia.mbn straight into shared memory, and the app out of it. */
static int32_t load(Object root, Object loader, const char *path, Object *app)
{
    struct stat st;
    Object region = Object_NULL;
    void *buffer = NULL;
    size_t length = 0, used = 0;
    ssize_t n = 0;
    int file = open(path, O_RDONLY | O_CLOEXEC);
    int32_t r = file < 0 || fstat(file, &st) ? Object_ERROR : MinkCom_getMemoryObject(root, st.st_size, &region);
    if (!r)
        r = MinkCom_getMemoryObjectInfo(region, &buffer, &length);
    while (!r && used < (size_t)st.st_size && (n = read(file, (char *)buffer + used, st.st_size - used)) > 0)
        used += n;
    if (file >= 0)
        close(file);
    if (!r && used != (size_t)st.st_size)
        r = Object_ERROR;
    if (!r)
        r = IQSEEComCompatAppLoader_loadFromRegion(loader, region, APP_NAME, strlen(APP_NAME), app);
    Object_RELEASE_IF(region);
    return r;
}

static int32_t send_message(Object app, Object memory, uint8_t *shared)
{
    static uint32_t count;
    const uint32_t offsets[] = {0};
    struct gf_request request = gf_frame(exchange->message, exchange->target, exchange->command, exchange->length, ++count, now_ms());
    struct gf_request request_after = request;
    struct gf_response response = {0}, before = {0};
    size_t request_length = 0, response_length = 0;

    memset(shared, 0, GF_ROOM(GF_LARGEST));
    memcpy(shared, exchange->message, exchange->length);
    int32_t r = IQSEEComCompat_sendRequest(app, &request, sizeof request, &before, sizeof before, &request_after, sizeof request_after,
                                           &request_length, &response, sizeof response, &response_length, offsets, 1, 0, memory,
                                           Object_NULL, Object_NULL, Object_NULL);
    memcpy(exchange->message, shared, exchange->length);
    memset(shared, 0, GF_ROOM(GF_LARGEST));
    exchange->app_result = response.result ? response.result : (int32_t)response.transport;
    return r ? r : response_length < 8 ? Object_ERROR_SIZE_OUT : 0;
}

static void secure_calls(int in, int out, const char *app_path)
{
    static struct listener listeners[] = {{.id = FILE_LISTENER, .size = FILE_BUFFER, .dispatch = files_dispatch},
                                          {.id = GPFS_LISTENER, .size = GPFS_BUFFER, .dispatch = gpfs_dispatch},
                                          {.id = RPMB_SERVICE_ID, .size = RPMB_BUFFER, .dispatch = rpmb_dispatch}};
    const size_t kinds = sizeof listeners / sizeof *listeners;
    Object root = Object_NULL, client = Object_NULL, loader = Object_NULL, app = Object_NULL, memory = Object_NULL;
    void *shared = NULL;
    size_t length = 0;
    unsigned char wanted;

    while (read(in, &wanted, 1) == 1) {
        int32_t result = Object_ERROR;
        switch (wanted) {
        case ROOT:
            result = MinkCom_getRootEnvObject(&root);
            break;
        case CLIENT:
            result = MinkCom_getClientEnvObject(root, &client);
            break;
        case LOADER:
            result = IClientEnv_open(client, APP_LOADER_SERVICE, &loader);
            break;
        case LISTENERS:
            /* QTEE may read without asking for the size first, as it did that with the daemon that had this listener before. */
            if (rpmb_init(&(rpmb_init_info_t){0}))
                printf("NOTE  the RPMB's size could not be read: its reads will fail\n");
            result = 0;
            for (size_t i = 0; i < kinds && !result; i++) {
                result = listen_for(root, client, &listeners[i]);
                if (listeners[i].id == GPFS_LISTENER)
                    result = 0;   /* gfpia itself never names it; without it such a request fails, and that shows */
            }
            break;
        case SHARED:
            result = MinkCom_getMemoryObject(root, GF_ROOM(GF_LARGEST), &memory);
            if (!result)
                result = MinkCom_getMemoryObjectInfo(memory, &shared, &length);
            if (!result && length < GF_ROOM(GF_LARGEST))
                result = Object_ERROR_SIZE_OUT;
            break;
        case LOAD:
            result = load(root, loader, app_path, &app);
            break;
        case SEND:
            result = send_message(app, memory, shared);
            break;
        case UNLOAD:
            result = IQSEEComCompat_unload(app);
            break;
        }
        if (write(out, &result, sizeof result) != sizeof result)
            break;
    }
    Object_RELEASE_IF(app);
    Object_RELEASE_IF(memory);
    for (size_t i = 0; i < kinds; i++) {
        Object_RELEASE_IF(listeners[i].registrar);
        Object_RELEASE_IF(listeners[i].object);
        Object_RELEASE_IF(listeners[i].memory);
    }
    Object_RELEASE_IF(loader);
    Object_RELEASE_IF(client);
    Object_RELEASE_IF(root);
    fflush(stdout);
    _exit(0);
}

static pid_t secure;
static int to_secure = -1, from_secure = -1;
static bool hung;

/* One call with its time limit; NAME for the output, or NULL to print only a failure. 0: it returned 0. */
static int32_t ask(enum call call, const char *name)
{
    unsigned char wanted = call;
    const char *what = name ? name : calls[call].name;
    int64_t start = now_ms(), end = start + calls[call].limit_ms;
    int32_t result = -1;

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
        printf("HUNG  %s: no answer in %d ms\n", what, calls[call].limit_ms);
        return -1;
    }
    if (read(from_secure, &result, sizeof result) != sizeof result) {
        hung = true;   /* the process is gone: nothing more to ask it */
        printf("DIED  %s: the calling process ended\n", what);
        return -1;
    }
    if (result)
        printf("FAIL  %s: %d (%s) (%" PRId64 " ms)\n", what, result,
               result == Object_ERROR_DEFUNCT ? "the app is gone" : result < 0 ? "object.h" : call == LOAD ? "IQSEEComCompatAppLoader.h" : "QTEE",
               now_ms() - start);
    else if (name && call != SEND)
        printf("ok    %s (%" PRId64 " ms)\n", what, now_ms() - start);
    return result;
}

static bool ask_plain(enum call call)
{
    return !stopped && !ask(call, calls[call].name);
}

static bool start_secure(const char *app_path)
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
        secure_calls(down[0], up[1], app_path);
    }
    close(down[0]);
    close(up[1]);
    to_secure = down[1];
    from_secure = up[0];
    return secure > 0;
}

/* False: that process is still inside the kernel. */
static bool end_secure(void)
{
    close(to_secure);
    if (secure <= 0 || (!hung && ended(secure, 5000)))
        return true;
    kill(secure, SIGKILL);
    if (ended(secure, 2000))
        return true;
    printf("NOTE  that process is still inside the kernel: restart the tablet before anything else uses QTEE\n");
    return false;
}

/* ---- messages: exchange->message is filled in before and has the answer after ---- */

#define M (exchange->message)

#define CALL_FAILED INT32_MIN

/* The app's result, or CALL_FAILED. */
static int32_t send_quiet(enum gf_target target, enum gf_command command, uint32_t length, const char *name)
{
    exchange->target = target;
    exchange->command = command;
    exchange->length = length;
    return ask(SEND, name) ? CALL_FAILED : exchange->app_result;
}

static int32_t send_named(enum gf_target target, enum gf_command command, uint32_t length, const char *name)
{
    int64_t start = now_ms();
    int32_t r = send_quiet(target, command, length, name);
    if (!r)
        printf("ok    gfpia %s (%" PRId64 " ms)\n", name, now_ms() - start);
    else if (r != CALL_FAILED)
        printf("FAIL  gfpia %s: %d %s\n", name, r, gf_error(r));
    return r;
}

/* ---- the interrupt line ---- */

static struct pin reset = {.line = RESET_LINE, .fd = -1}, irq = {.line = IRQ_LINE, .fd = -1};
static unsigned edges;

static int irq_level(void)
{
    struct gpio_v2_line_values v = {.mask = 1};
    return ioctl(irq.fd, GPIO_V2_LINE_GET_VALUES_IOCTL, &v) ? -1 : (int)(v.bits & 1);
}

static bool irq_edge(int wait_ms)
{
    struct pollfd p = {.fd = irq.fd, .events = POLLIN};
    struct gpio_v2_line_event e;
    if (poll(&p, 1, wait_ms) <= 0 || read(irq.fd, &e, sizeof e) != sizeof e)
        return false;
    edges++;
    return true;
}

/* An edge until END, or a line that stays high without a new one. */
static bool irq_wait(int64_t end)
{
    while (!stopped && now_ms() < end)
        if (irq_edge(end - now_ms() < 200 ? (int)(end - now_ms()) : 200) || irq_level() == 1)
            return true;
    return false;
}

static bool reset_chip(void)
{
    if (reset_put(&reset, 0)) {
        printf("FAIL  reset low: %s\n", strerror(errno));
        return false;
    }
    pause_ms(10);
    if (reset_put(&reset, 1)) {
        printf("FAIL  reset high: %s\n", strerror(errno));
        return false;
    }
    pause_ms(10);
    return true;
}

/* What the HAL does with one interrupt: ask gfpia, and ask again with the same message while it says so. */
static int32_t interrupt(struct gf_irq_answer *all)
{
    int32_t r = 0;
    memset(all, 0, sizeof *all);
    gf_irq(M);
    for (int i = 0; i < 8; i++) {
        r = send_quiet(GF_NORMAL, GF_IRQ, GF_IRQ_LENGTH, "gfpia IRQ");
        if (r == GF_ERROR_IRQ_AGAIN) {
            gf_put(M, 0x98, 2);
            gf_put(M, 0x9c, 0);
            continue;
        }
        if (r == CALL_FAILED)
            return r;
        struct gf_irq_answer a = gf_irq_answer(M);
        uint32_t bits = all->bits | a.bits;
        *all = a;
        all->bits = bits;
        if (r || (a.bits & GF_IRQ_IMAGE))
            break;
        if (!a.bits || !(a.step == GF_STEP_RETRY || a.step == GF_STEP_AGAIN || (a.step == GF_STEP_IMAGE && (a.bits & GF_IRQ_DOWN))))
            break;
    }
    return r;
}

/* ---- the HAL's start ---- */

static bool models(const struct gf_config *config, const uint8_t *asp, const uint8_t *palm)
{
    static const char *const names[][GF_MODEL_PARTS] = {{"model ASP 1/3", "model ASP 2/3", "model ASP 3/3"},
                                                        {"model palm 1/3", "model palm 2/3", "model palm 3/3"}};
    if (config->asp && config->asp_kind) {
        printf("FAIL  this reader wants another ASP model (%u) than the one prepared\n", config->asp_kind);
        return false;
    }
    for (int kind = GF_ASP; kind <= GF_PALM; kind++)
        for (unsigned part = 0; (kind == GF_ASP ? config->asp : config->palm) && part < GF_MODEL_PARTS; part++) {
            gf_model_part(M, kind, kind == GF_ASP ? asp : palm, part);
            if (stopped || send_named(GF_NORMAL, GF_MODEL, GF_MODEL_LENGTH, names[kind][part]))
                return false;
        }
    return true;
}

static bool start_app(int level, const uint8_t *asp, const uint8_t *palm, struct gf_config *config)
{
    int32_t r = CALL_FAILED;
    for (unsigned left = 4; left && r && !hung && !stopped; left--) {
        gf_detect(M, left);
        r = send_named(GF_NORMAL, GF_DETECT, GF_DETECT_LENGTH, "DETECT");
        if (r && !hung) {
            if (!reset_chip())
                return false;
            pause_ms(5);
        }
    }
    if (r || stopped)
        return false;
    *config = gf_config(M);
    printf("      chip type 0x%x, series %u; enrolment needs a token: %s; wants models: ASP %s, palm %s\n", config->chip, config->series,
           config->token_checked ? "yes" : "no", config->asp ? "yes" : "no", config->palm ? "yes" : "no");
    if (config->chip != GF_CHIP_3656ZS1) {
        printf("FAIL  gfpia took the reader for another chip than the gf3656\n");
        return false;
    }
    gf_init(M, level == 1);
    if (send_named(GF_NORMAL, GF_INIT, GF_INIT_LENGTH, "INIT") || stopped)
        return false;
    int version = M[GF_INIT_VERSION_AT];
    memset(M, 0, GF_INIT_LENGTH);   /* it has the OTP */
    if (version != GF_VERSION) {
        printf("FAIL  gfpia's interface is version %d, the HAL wants %d\n", version, GF_VERSION);
        return false;
    }
    if (!models(config, asp, palm) || stopped)
        return false;
    gf_plain(M, GF_INIT_FINISHED_LENGTH);
    if (send_named(GF_NORMAL, GF_INIT_FINISHED, GF_INIT_FINISHED_LENGTH, "INIT_FINISHED") || stopped)
        return false;
    gf_update_config(M, config->update);
    return !send_named(GF_NORMAL, GF_UPDATE_CONFIG, GF_UPDATE_CONFIG_LENGTH, "UPDATE_CONFIG");
}

/* The factory test's first question. 1 valid, 0 not, -1 no answer. */
static int sensor_valid(void)
{
    struct gf_irq_answer a;
    gf_plain(M, GF_TEST_SENSOR_LENGTH);
    if (send_named(GF_TEST, GF_TEST_SENSOR, GF_TEST_SENSOR_LENGTH, "sensor test"))
        return -1;
    if (!M[0])
        return gf_get(M, GF_HEADER) == 1;
    for (int64_t end = now_ms() + 3 * SECOND; irq_wait(end);) {   /* it answers with an interrupt */
        if (interrupt(&a))
            return -1;
        if (a.operation == GF_OPERATION_SENSOR)
            return a.sensor_valid == 1;
    }
    printf("FAIL  the sensor test's answer did not come in 3 s\n");
    return -1;
}

/* ---- one image ---- */

/* The power key is the reader: while it is ours, touching or pressing it does nothing on the tablet's screen. */
static int take_power_key(void)
{
    DIR *dir = opendir("/dev/input");
    struct dirent *entry;
    int found = -1;
    while (dir && found < 0 && (entry = readdir(dir))) {
        char name[64] = "";
        if (strncmp(entry->d_name, "event", 5))
            continue;
        found = openat(dirfd(dir), entry->d_name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (found >= 0 && (ioctl(found, EVIOCGNAME(sizeof name - 1), name) < 0 || strcmp(name, POWER_KEY))) {
            close(found);
            found = -1;
        }
    }
    if (dir)
        closedir(dir);
    if (found >= 0 && ioctl(found, EVIOCGRAB, 1)) {
        close(found);
        found = -1;
    }
    return found;
}

static int finger(void)
{
    struct gf_irq_answer a;
    unsigned failures = 0, resets = 0;
    bool image = false;

    gf_plain(M, GF_HEADER);
    if (send_named(GF_TEST, GF_TEST_PERFORMANCE, GF_HEADER, "performance test"))
        return -1;
    printf(">>>>  请把手指轻轻放在电源键上，不要按下去。最多等 30 秒。\n");
    int64_t end = now_ms() + 30 * SECOND;
    while (!image && irq_wait(end)) {
        int32_t r = interrupt(&a);
        if (r == CALL_FAILED)
            return -1;
        if (a.bits & GF_IRQ_WANTS_POWER_OFF) {
            printf("FAIL  gfpia asks to switch the reader off (interrupt bits 0x%x)\n", a.bits);
            return -1;
        }
        if (a.bits & GF_IRQ_WANTS_RESET) {
            printf("NOTE  gfpia asks to reset the reader (interrupt bits 0x%x)\n", a.bits);
            if (++resets > 3 || !reset_chip())
                return -1;
            continue;
        }
        if (r) {
            printf("NOTE  this touch gave no image: %d %s\n", r, gf_error(r));
            if (++failures > 1)   /* the HAL forgives the first, and reports the second */
                return 0;
            printf(">>>>  这次没有取到图像。请抬起手指，再轻放一次。\n");
            continue;
        }
        image = (a.bits & GF_IRQ_IMAGE) && a.operation == GF_OPERATION_PERFORMANCE;
    }
    if (!image) {
        printf("NOTE  %s; %u interrupts in all\n", stopped ? "stopped" : "no image in 30 s", edges);
        return 0;
    }
    printf("ok    图像已取到：质量 %d，有效面积 %d（只有这两个数字，图像不保存）\n", a.quality, a.area);
    printf(">>>>  好了，请抬起手指。\n");
    for (end = now_ms() + 5 * SECOND; irq_wait(end);) {
        if (interrupt(&a) == CALL_FAILED)
            break;
        if (a.bits & GF_IRQ_UP) {
            printf("ok    手指已抬起\n");
            break;
        }
    }
    return 1;
}

static void cancel(void)
{
    gf_plain(M, GF_CANCEL_LENGTH);
    send_named(GF_NORMAL, GF_CANCEL, GF_CANCEL_LENGTH, "cancel");
    gf_plain(M, GF_CANCEL_LENGTH);
    send_named(GF_TEST, GF_TEST_CANCEL, GF_CANCEL_LENGTH, "test cancel");
}

static void enrolment(const struct gf_config *config)
{
    if (!config->token_checked) {
        printf("NOTE  this gfpia says it does not check a token: other than the binary says, look at it before enrolling\n");
        return;
    }
    printf(">>>>  不需要手指。录入到这里停止，原因如下：\n"
           "      1. 原厂 HAL 先向 keymaster 要一把密钥（命令 0x205），加密后交给 gfpia；没有这一步，录入返回 1002。\n"
           "      2. 录入命令 0x3ef 带一张 69 字节的 hw_auth_token。gfpia 检查三项：版本（错误 1055）、\n"
           "         challenge 要等于它在 pre_enroll 给出的数（1056）、用那把密钥算的 HMAC-SHA256（1057）。\n"
           "      3. 这张 token 只有在锁屏密码验证通过后，才由安全世界的 gatekeeper 签发。\n"
           "      本程序没有联系 keymaster，也没有伪造或读取任何密钥。\n");
}

/* ---- */

static bool make_store(const char *folder)
{
    static const char *const folders[] = {"", "/data", "/data/vendor_de", "/data/vendor_de/0", FPDATA, "/persist", PERSIST};
    struct statfs fs;
    char path[NAME];
    snprintf(store, sizeof store, "%s", folder);
    for (size_t i = 0; i < sizeof folders / sizeof *folders; i++) {
        snprintf(path, sizeof path, "%s%s", store, folders[i]);
        if (mkdir(path, 0700)) {
            printf("FAIL  %s: %s\n", path, strerror(errno));
            return false;
        }
    }
    if (statfs(store, &fs) || (fs.f_type != TMPFS_MAGIC && fs.f_type != RAMFS_MAGIC)) {
        printf("FAIL  %s is not in RAM\n", store);
        return false;
    }
    return true;
}

static uint8_t *model(const char *folder, const char *name, size_t size)
{
    char path[512];
    size_t length = 0;
    snprintf(path, sizeof path, "%s/%s", folder, name);
    uint8_t *data = read_file(path, &length, size);
    if (!data || length != size) {
        printf("FAIL  %s: not %zu bytes\n", path, size);
        free(data);
        return NULL;
    }
    return data;
}

int main(int argc, char **argv)
{
    struct sigaction action = {.sa_handler = stop};
    const char *mode = argc == 4 ? argv[1] : "", *folder = argc >= 3 ? argv[argc - 2] : "";
    const bool with_finger = !strcmp(mode, "--finger"), with_enrol = !strcmp(mode, "--enrol");
    bool memory = false, loaded = false, on = false, asked = false, started = false, back = true, late = false, alive;
    int valid = -1, image = -1, key = -1, error;
    struct gf_config config = {0};
    char path[512], app_path[512], parameters[32], state[128] = "?";

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 3 || argc > 4 || (argc == 4 && !with_finger && !with_enrol)) {
        fprintf(stderr, "usage: fp-gfpia [--finger | --enrol] DIR STORE\n");
        return 2;
    }
    exchange = mmap(NULL, sizeof *exchange, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (exchange == MAP_FAILED)
        return 2;
    counted = &exchange->counted;
    uint8_t *asp = model(folder, "asp.bin", GF_ASP_SIZE), *palm = model(folder, "palm.bin", GF_PALM_SIZE);
    if (!asp || !palm)
        return 2;
    if (!access("/sys/module/" SUPPLY, F_OK) || !access("/sys/module/" MEMORY, F_OK)) {
        printf("FAIL  a module of an earlier run is still loaded: restart the tablet\n");
        return 2;
    }
    if (!make_store(argv[argc - 1]))
        return 2;
    if (with_finger && (key = take_power_key()) < 0) {
        printf("FAIL  the power key (" POWER_KEY ") could not be taken: a touch would also reach the tablet's screen\n");
        return 2;
    }
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    if (!pin_take(&reset) || !pin_take(&irq))
        return 2;
    snprintf(app_path, sizeof app_path, "%s/gfpia.mbn", folder);
    if (!start_secure(app_path)) {
        printf("FAIL  second process: %s\n", strerror(errno));
        return 2;
    }
    snprintf(path, sizeof path, "%s/" MEMORY ".ko", folder);
    snprintf(parameters, sizeof parameters, "owner=%d", (int)secure);
    error = module_call(path, MEMORY, parameters);
    late = error == ETIMEDOUT;
    memory = !error || late;
    printf("%s  shared memory below 4 GB (" MEMORY ")%s%s\n", late ? "HUNG" : error ? "FAIL" : "ok  ", error ? ": " : "",
           error ? strerror(error) : "");

    if (!error && ask_plain(ROOT) && ask_plain(CLIENT) && ask_plain(LOADER) && ask_plain(LISTENERS) && ask_plain(SHARED))
        loaded = ask_plain(LOAD);
    if (loaded && !stopped) {
        snprintf(path, sizeof path, "%s/" SUPPLY ".ko", folder);
        error = supply_on(path);
        late = error == ETIMEDOUT;
        on = !error || late;
        /* mi_fp.ko: rising edge, pull-down. */
        if (!error && pin_config(&irq, GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN, 0))
            printf("FAIL  gpio85 as interrupt: %s\n", strerror(errno));
        else if (!error) {
            int level = irq_level();
            if (reset_chip()) {
                printf("ok    reset: low 10 ms, high 10 ms; interrupt line was %d, is %d\n", level, irq_level());
                asked = true;
                started = start_app(level, asp, palm, &config);
            }
        }
    }
    if (started && !stopped) {
        while (irq_edge(0))
            ;
        printf("      interrupt line: %u edges since the supply, now %d\n", edges, irq_level());
        valid = sensor_valid();
        if (valid >= 0)
            printf("%s    gfpia says the sensor is %s\n", valid ? "ok" : "NO", valid ? "valid" : "NOT valid");
        if (with_enrol)
            enrolment(&config);
        else if (with_finger && valid == 1 && !stopped)
            image = finger();
        if (!hung)
            cancel();
    }

    /* Back, in the HAL's order: close, unload, then reset low and supply off. */
    if (loaded && !hung) {
        gf_plain(M, GF_HEADER);
        if (asked)
            send_named(GF_NORMAL, GF_CLOSE, GF_HEADER, "close");
        if (!hung)
            ask(UNLOAD, calls[UNLOAD].name);
    }
    if (on) {
        if (reset_put(&reset, 0))
            printf("FAIL  reset low: %s\n", strerror(errno));
        back = supply_back();
        if (pin_back(&reset) || pin_back(&irq)) {
            back = false;
            printf("FAIL  pins back: %s\n", strerror(errno));
        }
        pin_state(RESET_LINE, state, sizeof state);
        printf("      gpio73 after:  %s\n", state);
        pin_state(IRQ_LINE, state, sizeof state);
        printf("      gpio85 after:  %s\n", state);
    }
    close(reset.fd);
    close(irq.fd);
    if (key >= 0)
        close(key);
    alive = !end_secure();
    if (memory && !alive) {
        for (int i = 0; i < 20 && (error = module_call(NULL, MEMORY, "")) == EWOULDBLOCK; i++)
            pause_ms(100);   /* QTEE gives its last references back a little later */
        if (error && error != ENOENT) {
            back = false;
            printf("FAIL  " MEMORY " stays loaded: %s\n", strerror(error));
        } else {
            printf("ok    " MEMORY " unloaded\n");
        }
    }
    printf("      files: %u requests, %u writes into RAM, %u names refused; RPMB: %u inits, %u reads (%u failed), %u WRITES REFUSED\n",
           counted->file_calls, counted->files_written, counted->names_refused, counted->rpmb_inits, counted->rpmb_reads,
           counted->rpmb_read_errors, counted->rpmb_writes_refused);

    if (valid < 0 || (with_finger && valid == 1 && image < 0))
        printf("RESULT none: %s\n", hung || late ? "a call did not come back" : stopped ? "stopped" : "see the first FAIL");
    else if (with_enrol)
        printf("RESULT gfpia runs, the sensor is %svalid; enrolment stops at the token (above)\n", valid ? "" : "NOT ");
    else if (with_finger && valid)
        printf("RESULT gfpia runs, the sensor is valid, %s\n", image == 1 ? "and it took an image of a finger" : "but no image was taken");
    else
        printf("RESULT gfpia runs, the sensor is %svalid\n", valid ? "" : "NOT ");
    if (!back || alive)
        return 4;
    if (hung || late)
        return 3;
    if (valid < 0 || (with_finger && valid == 1 && image < 0))
        return 2;
    return with_enrol ? 5 : !valid || (with_finger && image != 1);
}
