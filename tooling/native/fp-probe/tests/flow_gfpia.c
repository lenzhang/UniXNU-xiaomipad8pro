/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * fp-gfpia's whole run on Linux, with QTEE, gfpia, the finger, the pins and the modules replaced here: the order of the steps, what is
 * put back after each failure, that a call that does not come back is named, and that nothing private is printed. Then the listeners by
 * themselves. build.sh runs it: flow_gfpia FOLDER-IN-RAM.
 */
#define PROGRAM "../fp-gfpia.c"
#include "fake_board.h"

/* ---- the RPMB below the listener ---- */

static uint32_t rpmb_requests;

int rpmb_init(rpmb_init_info_t *info)
{
    *info = (rpmb_init_info_t){.size = 32768, .rel_wr_count = 64, .dev_type = UFS_RPMB};
    return 0;
}

int rpmb_read(uint32_t *request, uint32_t blocks, uint32_t *answer, uint32_t *length)
{
    rpmb_requests += request[0] == 0x1234 ? 1 : 100;
    memset(answer, 0x5a, blocks * 512);
    *length = blocks * 512;
    return 0;
}

int rpmb_write(uint32_t *request, uint32_t blocks, uint32_t *answer, uint32_t *length, uint32_t frames)
{
    (void)request, (void)blocks, (void)answer, (void)length, (void)frames;
    fprintf(stderr, "FAIL: rpmb_write was called\n");
    abort();
}

/* ---- QTEE and gfpia ---- */

struct memory {
    size_t size;
    uint8_t *data;
};
static struct memory pieces[8];
static dispatch_entry dispatch[3];
static uint8_t request_bytes[GPFS_BUFFER];

/* What the finger and the app do in this run. */
static enum { TOUCHES, NOBODY, FIRST_FAILS, ALWAYS_FAILS, WANTS_RESET, LINE_STAYS_HIGH } touch;
static bool late_sensor_answer, invalid_sensor, token_not_checked, writes_rpmb, old_version;
static int detect_failures;

static void edge(void)
{
    struct gpio_v2_line_event e = {.id = GPIO_V2_LINE_EVENT_RISING_EDGE};
    if (write(edge_fd, &e, sizeof e) != sizeof e)
        abort();
}

static int file_request(int listener, uint32_t command, const char *name, int32_t last)
{
    memset(request_bytes, 0, sizeof request_bytes);
    memcpy(request_bytes, &command, 4);
    snprintf((char *)request_bytes + 4, NAME, "%s", name);
    memcpy(request_bytes + 4 + NAME, &last, 4);
    if (dispatch[listener](request_bytes, listener == 0 ? FILE_BUFFER : listener == 1 ? GPFS_BUFFER : RPMB_BUFFER))
        abort();
    return (int)gf_get(request_bytes, 4);
}

static int32_t app(uint32_t target, uint32_t command, uint8_t *m)
{
    static int images;
    char name[16];
    const uint32_t key = target << 16 | command;
    int32_t r = 0;

    switch (key) {
    case GF_NORMAL << 16 | GF_DETECT:
        r = behave("detect");
        if (!r && detect_failures-- > 0)
            return 1041;
        gf_put(m, 0x70, 0x31);
        gf_put(m, 0x74, 5);
        m[0x70 + 0x60] = !token_not_checked;
        m[0x70 + 0x17c] = m[0x70 + 0x19d] = 1;
        m[0x70 + 0x19c] = 7;
        return r;
    case GF_NORMAL << 16 | GF_INIT:
        memcpy(m + 0x98, "OTP-UID-SECRET", 14);
        m[0x165] = old_version ? 1 : 2;
        file_request(0, FS_OPEN, FPDATA "/gf_otp_info.so", 0);
        file_request(0, FS_OPEN, "/data/system/0123456789abcdef", 0);
        if (writes_rpmb) {
            file_request(2, TZ_CM_CMD_RPMB_WRITE, "", 0);
            file_request(2, TZ_CM_CMD_RPMB_WRITE, "", 0);
        }
        return behave("init");
    case GF_NORMAL << 16 | GF_MODEL:
        snprintf(name, sizeof name, "m%u", m[0x7d008]);
        return behave(name);
    case GF_NORMAL << 16 | GF_INIT_FINISHED:
        return behave("finished");
    case GF_NORMAL << 16 | GF_UPDATE_CONFIG:
        return m[0x6c] == 7 ? behave("config") : 1003;
    case GF_TEST << 16 | GF_TEST_SENSOR:
        if (late_sensor_answer) {
            m[0] = 1;
            edge();
        }
        gf_put(m, 0x6c, !invalid_sensor);
        return behave("sensor");
    case GF_TEST << 16 | GF_TEST_PERFORMANCE:
        if (touch == LINE_STAYS_HIGH)
            shared->level = 1;
        else if (touch != NOBODY)
            edge();
        return behave("performance");
    case GF_NORMAL << 16 | GF_IRQ:
        if (late_sensor_answer) {
            late_sensor_answer = false;
            gf_put(m, 0x70, GF_OPERATION_SENSOR);
            gf_put(m, 0xced4, !invalid_sensor);
            return behave("irq");
        }
        r = behave("irq");
        gf_put(m, 0x70, GF_OPERATION_PERFORMANCE);
        if (images == 1000) {   /* the finger goes */
            gf_put(m, 0x6c, GF_IRQ_UP);
            gf_put(m, 0x98, 7);
        } else if (touch == WANTS_RESET && images++ == 0) {
            gf_put(m, 0x6c, 1u << 0x10);
            gf_put(m, 0x98, 7);
            edge();
        } else if (gf_get(m, 0x98) == 1) {   /* a fresh question: the finger is there, ask again for the image */
            gf_put(m, 0x6c, GF_IRQ_DOWN);
            gf_put(m, 0x98, 2);
        } else {
            images++;
            if (touch == ALWAYS_FAILS || (touch == FIRST_FAILS && images == 1)) {
                edge();
                return 1052;
            }
            gf_put(m, 0x6c, GF_IRQ_IMAGE);
            gf_put(m, 0x98, 7);
            gf_put(m, 0x2f4, 88);
            gf_put(m, 0x2f8, 97);
            gf_put(m, 0x2fc, 31415);
            memcpy(m + 0x400, "IMAGE-SECRET", 12);
            images = 1000;
            shared->level = 0;
            edge();
        }
        return r;
    case GF_NORMAL << 16 | GF_CANCEL:
        return behave("cancel");
    case GF_TEST << 16 | GF_TEST_CANCEL:
        return behave("test-cancel");
    case GF_NORMAL << 16 | GF_CLOSE:
        return behave("close");
    }
    step("UNKNOWN");
    return 1070;
}

static int32_t invoke(ObjectCxt context, ObjectOp op, ObjectArg *args, ObjectCounts counts)
{
    const char *who = context;
    (void)counts;
    if (op == Object_OP_release || op == Object_OP_retain)
        return 0;
    if (!strcmp(who, "client")) {
        uint32_t service;
        memcpy(&service, args[0].b.ptr, 4);
        args[1].o = (Object){invoke, service == CRegisterListenerCBO_UID ? (void *)"registrar" : (void *)"loader"};
        return service == CRegisterListenerCBO_UID ? 0 : service == 122 ? behave("open") : 99;
    }
    if (!strcmp(who, "registrar")) {
        uint32_t id;
        char name[16];
        memcpy(&id, args[0].b.ptr, 4);
        snprintf(name, sizeof name, "l%x", id);
        return behave(name);
    }
    if (!strcmp(who, "loader")) {
        const struct memory *image = args[1].o.context;
        if (op != IQSEEComCompatAppLoader_OP_loadFromRegion || args[0].bi.size != 5 || memcmp(args[0].bi.ptr, "gfpia", 5) ||
            memcmp(image->data, "made up", 7))
            return 99;
        args[2].o = (Object){invoke, (void *)"app"};
        return behave("load");
    }
    if (op == IQSEEComCompat_OP_unload)
        return behave("unload");
    uint32_t offset, is64;
    struct gf_request request;
    struct gf_response response = {0};
    static uint32_t count;
    memcpy(&offset, args[2].bi.ptr, 4);
    memcpy(&is64, args[3].b.ptr, 4);
    memcpy(&request, args[0].bi.ptr, sizeof request);
    if (op != IQSEEComCompat_OP_sendRequest || args[0].bi.size != 0x80 || args[1].bi.size != 0x40 || args[2].bi.size != 4 || offset ||
        is64 || request.buffer || request.token != ++count)
        return 99;
    uint8_t *m = ((struct memory *)args[6].o.context)->data;
    if (gf_get(m, 0x44) != count)
        return 98;
    response.result = app(request.target, request.command, m);
    memcpy(args[5].b.ptr, &response, sizeof response);
    return response.result == -90 ? -90 : 0;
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

int MinkCom_getMemoryObject(Object root, size_t size, Object *out)
{
    (void)root;
    for (size_t i = 0; i < sizeof pieces / sizeof *pieces; i++)
        if (!pieces[i].data) {
            pieces[i] = (struct memory){(size + 4095) & ~(size_t)4095, calloc(1, size + 4096)};
            *out = (Object){invoke, &pieces[i]};
            return 0;
        }
    return Object_ERROR_MEM;
}

int MinkCom_getMemoryObjectInfo(Object object, void **data, size_t *size)
{
    struct memory *piece = object.context;
    *data = piece->data;
    *size = piece->size;
    return 0;
}

int32_t CListenerCBO_new(Object *out, int id, dispatch_entry function, void *buffer, size_t length)
{
    (void)buffer, (void)length;
    dispatch[id == FILE_LISTENER ? 0 : id == GPFS_LISTENER ? 1 : 2] = function;
    *out = (Object){invoke, (void *)"listener"};
    return 0;
}

/* ---- */

static char folder[256], ram[300];

static void expect_not(const char *what, const char *mode, int status, const char *steps, const char *said, const char *not_said)
{
    char *argv[] = {"fp-gfpia", (char *)mode, folder, ram, NULL}, *plain[] = {"fp-gfpia", folder, ram, NULL}, command[400];
    expect_run(what, mode ? argv : plain, status, steps, said, not_said);
    snprintf(command, sizeof command, "rm -rf '%s'", ram);
    if (system(command))
        exit(1);
}

static void expect(const char *what, const char *mode, int status, const char *steps, const char *said)
{
    expect_not(what, mode, status, steps, said, "SECRET");
    touch = TOUCHES;
    late_sensor_answer = invalid_sensor = token_not_checked = writes_rpmb = old_version = false;
    detect_failures = 0;
}

static void put_file(const char *name, const char *text, size_t size)
{
    char path[400];
    snprintf(path, sizeof path, "%s/%s", folder, name);
    FILE *f = fopen(path, "w");
    if (!f || fputs(text, f) < 0 || fflush(f) || ftruncate(fileno(f), size) || fclose(f))
        exit(1);
}

/* ---- the listeners by themselves ---- */

#define CHECK(x) do { if (!(x)) { failures++; fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #x); } } while (0)

static int32_t write_file(int fd, const char *text)
{
    const uint32_t command = FS_WRITE, count = (uint32_t)strlen(text);
    memset(request_bytes, 0, FILE_BUFFER);
    memcpy(request_bytes, &command, 4);
    memcpy(request_bytes + 4, &fd, 4);
    memcpy(request_bytes + 8, text, count);
    memcpy(request_bytes + 8 + FILE_DATA, &count, 4);
    CHECK(!files_dispatch(request_bytes, FILE_BUFFER));
    return (int32_t)gf_get(request_bytes, 4);
}

static int32_t numbers(uint32_t command, int32_t a, int32_t b, int32_t c, size_t answer_at)
{
    memset(request_bytes, 0, FILE_BUFFER);
    memcpy(request_bytes, &command, 4);
    memcpy(request_bytes + 4, &a, 4);
    memcpy(request_bytes + 8, &b, 4);
    memcpy(request_bytes + 12, &c, 4);
    CHECK(!files_dispatch(request_bytes, FILE_BUFFER));
    return (int32_t)gf_get(request_bytes, answer_at);
}

static uint32_t rpmb_request(uint32_t command, uint32_t sectors, uint32_t offset)
{
    tz_rpmb_rw_req_t r = {.cmd_id = command, .num_sectors = sectors, .req_buff_offset = offset, .version = 2};
    memset(request_bytes, 0, RPMB_BUFFER);
    memcpy(request_bytes, &r, sizeof r);
    if (offset < RPMB_BUFFER - 4)
        gf_put(request_bytes, offset, 0x1234);
    CHECK(!rpmb_dispatch(request_bytes, RPMB_BUFFER));
    return gf_get(request_bytes, 4);
}

static void listeners_alone(void)
{
    static struct counted here;
    char path[400];
    uint32_t v;
    int output = dup(1), nowhere = open("/dev/null", O_WRONLY);
    counted = &here;
    fflush(stdout);
    dup2(nowhere, 1);   /* the names it notes */
    CHECK(make_store(ram));
    dispatch[0] = files_dispatch, dispatch[1] = gpfs_dispatch, dispatch[2] = rpmb_dispatch;

    /* One file: not there, written, read back, renamed, removed. */
    const char *const otp = FPDATA "/gf_otp_info.so";
    CHECK(file_request(0, FS_OPEN, otp, O_RDONLY) == -1 && numbers(FS_GET_ERRNO, 0, 0, 0, 4) == ENOENT);
    int fd = file_request(0, FS_OPEN, otp, O_RDWR | O_CREAT | O_TRUNC);
    CHECK(fd >= 0 && write_file(fd, "sealed") == 6 && numbers(FS_LSEEK, fd, 0, SEEK_SET, 4) == 0);
    CHECK(numbers(FS_READ, fd, 100, 0, 4 + FILE_DATA) == 6 && !memcmp(request_bytes + 4, "sealed", 6));
    CHECK(numbers(FS_FSTAT, fd, 0, 0, 100) == 0 && gf_get(request_bytes, 4 + 44) == 6);   /* st_size */
    CHECK(numbers(FS_SYNC, fd, 0, 0, 4) == 0 && numbers(FS_CLOSE, fd, 0, 0, 4) == 0 && numbers(FS_CLOSE, fd, 0, 0, 4) == -1);
    snprintf(path, sizeof path, "%s%s", ram, otp);
    CHECK(!access(path, F_OK));
    CHECK(file_request(0, FS_LSTAT, otp, 0) != -1 && gf_get(request_bytes, 100) == 0);

    /* Descriptors that are not QTEE's, and names that are not gfpia's. */
    CHECK(write_file(1, "x") == -1 && numbers(FS_READ, 0, 10, 0, 4 + FILE_DATA) == -1 && numbers(FS_CLOSE, 2, 0, 0, 4) == -1);
    CHECK(numbers(FS_READ, -1, 10, 0, 4 + FILE_DATA) == -1);
    static const char *const strangers[] = {
        "/persist/data/other", "/persist/data/fingerprint_version/../../x", "/data/vendor_de/0/fpdata/../../../system/x",
        "/data/vendor_de/0/fpdata/finger_0_1.so/x", "/etc/passwd", "etc/passwd", "", "/", "/data/vendor_de/0/fpdata/unknown.so",
        "/persist/data/../../etc/passwd", "/data/vendor_de/0/fpdata/finger_0 1", "/persist/mca/x"};
    for (size_t i = 0; i < sizeof strangers / sizeof *strangers; i++) {
        CHECK(file_request(0, FS_OPEN, strangers[i], O_RDWR | O_CREAT) == -1 && numbers(FS_GET_ERRNO, 0, 0, 0, 4) == ENOENT);
        CHECK(file_request(0, FS_REMOVE, strangers[i], 0) == -1);
        CHECK(file_request(1, 9, strangers[i], 0) == ENOENT);
    }
    CHECK(here.names_refused == 3 * sizeof strangers / sizeof *strangers);
    CHECK(file_request(0, FS_MKDIR, FPDATA, 0) == 0 && file_request(0, FS_TESTDIR, FPDATA "/", 0) == 0);
    CHECK(file_request(0, FS_MKDIR, "/data/system", 0) == -1 && file_request(0, FS_RMDIR, FPDATA, 0) == -1);
    static const char *const known[] = {FPDATA "/finger_0_12345.so", FPDATA "/finger_0_1_bak.so", FPDATA "/algo_data_0.so.bak",
                                        FPDATA "/backup_finger_0.so", PERSIST "/fingerprint_version", FPDATA "/gf_calibration.so"};
    for (size_t i = 0; i < sizeof known / sizeof *known; i++)
        CHECK(place(known[i], path, sizeof path) == FILE_OF_OURS && !strncmp(path, ram, strlen(ram)));

    /* Whole files: the version, a write with an offset, a read, a missing one. */
    v = 12;
    memset(request_bytes, 0, 16);
    memcpy(request_bytes, &v, 4);
    CHECK(!gpfs_dispatch(request_bytes, GPFS_BUFFER) && gf_get(request_bytes, 4) == 2 && gf_get(request_bytes, 8) == 0);
    memset(request_bytes, 0, 1024);
    v = 9;
    memcpy(request_bytes, &v, 4);
    strcpy((char *)request_bytes + 4, FPDATA "/finger_0_1.so");
    gf_put(request_bytes, 8 + NAME, 5);
    memcpy(request_bytes + 16 + NAME, "whole", 5);
    CHECK(!gpfs_dispatch(request_bytes, GPFS_BUFFER) && gf_get(request_bytes, 4) == 0 && gf_get(request_bytes, 8) == 5);
    memset(request_bytes, 0, 1024);
    v = 8;
    memcpy(request_bytes, &v, 4);
    strcpy((char *)request_bytes + 4, FPDATA "/finger_0_1.so");
    gf_put(request_bytes, 8 + NAME, 100);
    CHECK(!gpfs_dispatch(request_bytes, GPFS_BUFFER) && gf_get(request_bytes, 8) == 5 && !memcmp(request_bytes + 12, "whole", 5));
    CHECK(file_request(1, 8, FPDATA "/finger_0_2.so", 0) == ENOENT);

    /* The RPMB: reads pass with their bounds, writes never. */
    CHECK(rpmb_request(TZ_CM_CMD_RPMB_READ, 2, 24) == 0 && rpmb_requests == 1 && gf_get(request_bytes, 8) == 1024);
    CHECK(rpmb_request(TZ_CM_CMD_RPMB_READ, 40, 24) == ~0u && rpmb_request(TZ_CM_CMD_RPMB_READ, 0, 24) == ~0u);
    CHECK(rpmb_request(TZ_CM_CMD_RPMB_READ, 1, RPMB_BUFFER - 100) == ~0u && rpmb_request(TZ_CM_CMD_RPMB_READ, 1, 0xfffffffc) == ~0u);
    CHECK(rpmb_request(TZ_CM_CMD_RPMB_WRITE, 1, 24) == ~0u && here.rpmb_writes_refused == 1 && rpmb_requests == 1);
    CHECK(rpmb_request(TZ_CM_CMD_RPMB_INIT, 2, RPMB_BUFFER) != ~0u && here.rpmb_inits == 1);
    v = 0x105;
    memcpy(request_bytes, &v, 4);
    CHECK(rpmb_dispatch(request_bytes, RPMB_BUFFER) == -1 && files_dispatch(request_bytes, 100) == -1);
    CHECK(!strcmp(printable("/a/0123456789ab\n", path, sizeof path), "/a/01234567####?"));
    fflush(stdout);
    dup2(output, 1);
    printf("%s the listeners\n", failures ? "FAIL" : "ok");
}

int main(int argc, char **argv)
{
    shared = mmap(NULL, sizeof *shared, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pin = "in  low  func0 2mA pull down";
    if (argc != 2 || snprintf(folder, sizeof folder, "%s", argv[1]) < 1 || snprintf(ram, sizeof ram, "%s/store", folder) < 1)
        return 2;
    put_file("gfpia.mbn", "made up", 11681880);
    put_file("asp.bin", "asp", GF_ASP_SIZE);
    put_file("palm.bin", "palm", GF_PALM_SIZE);

#define LISTEN "la l7000 l2000 "
#define QTEE "mem root client open " LISTEN "load "
#define CHIP "on irq low high detect "
#define MODELS "m0 m1 m2 m0 m1 m2 "
#define APP CHIP "init " MODELS "finished config "
#define BACK "close unload low off pin-back irq-back mem-off "
#define CANCEL "cancel test-cancel "
    expect("the start", NULL, 0, QTEE APP "sensor " CANCEL BACK, "RESULT gfpia runs, the sensor is valid\n");
    expect_not("a stranger's name is printed without its number", NULL, 0, QTEE APP "sensor " CANCEL BACK,
               "/data/system/01234567########: not one of ours", "89abcdef");
    writes_rpmb = true;
    expect("RPMB writes are refused and counted", NULL, 0, QTEE APP "sensor " CANCEL BACK, "2 WRITES REFUSED");
    late_sensor_answer = true;
    expect("the sensor test answers later", NULL, 0, QTEE APP "sensor irq " CANCEL BACK, "RESULT gfpia runs, the sensor is valid\n");
    invalid_sensor = true;
    expect("the sensor is not valid", "--finger", 1, "grab " QTEE APP "sensor " CANCEL BACK, "the sensor is NOT valid");
    detect_failures = 2;
    expect("DETECT works the third time", NULL, 0, QTEE CHIP "low high detect low high detect init " MODELS "finished config sensor " CANCEL BACK,
           "RESULT gfpia runs, the sensor is valid\n");
    detect_failures = 9;
    expect("DETECT never works", NULL, 2, QTEE CHIP "low high detect low high detect low high detect low high " BACK, "1041 chip id not correct");
    old_version = true;
    expect("another interface", NULL, 2, QTEE CHIP "init " BACK, "interface is version 1");

#define TOUCH "grab " QTEE APP "sensor performance "
    expect("a finger", "--finger", 0, TOUCH "irq irq irq " CANCEL BACK, "质量 88，有效面积 97（");
    expect_not("only two numbers of the image", "--finger", 0, TOUCH "irq irq irq " CANCEL BACK, "手指已抬起", "31415");
    touch = NOBODY;
    expect("no finger", "--finger", 1, TOUCH CANCEL BACK, "no image in 30 s; 0 interrupts");
    touch = FIRST_FAILS;
    expect("the first touch fails", "--finger", 0, TOUCH "irq irq irq irq irq " CANCEL BACK, "再轻放一次");
    touch = ALWAYS_FAILS;
    expect("two touches fail", "--finger", 1, TOUCH "irq irq irq irq " CANCEL BACK, "1052 invalid finger press");
    touch = WANTS_RESET;
    expect("gfpia wants a reset", "--finger", 0, TOUCH "irq low high irq irq irq " CANCEL BACK, "asks to reset the reader");
    touch = LINE_STAYS_HIGH;
    expect("a line that stays high counts", "--finger", 0, TOUCH "irq irq irq " CANCEL BACK, "质量 88");
    expect("an enrolment stops at the token", "--enrol", 5, QTEE APP "sensor " CANCEL BACK, "hw_auth_token");
    token_not_checked = true;
    expect("a gfpia that checks no token", "--enrol", 5, QTEE APP "sensor " CANCEL BACK, "does not check a token");

    static const struct {
        const char *at, *steps, *said;
        int with, status;
    } fails[] = {
        {"mem", "mem ", "shared memory below 4 GB (piano_fp_mem): No such device", ENODEV, 2},
        {"l2000", "mem root client open " LISTEN "mem-off ", "listener 0x2000: 12 somebody else has it", 12, 2},
        {"l7000", QTEE APP "sensor " CANCEL BACK, "listener 0x7000: 13", 13, 0},
        {"load", QTEE "mem-off ", "load gfpia (loadFromRegion): 12", 12, 2},
        {"on", QTEE "on unload mem-off ", "FAIL  supply on", EIO, 2},
        {"init", QTEE CHIP "init " BACK, "gfpia INIT: 1035 secure file not written", 1035, 2},
        {"m1", QTEE CHIP "init m0 m1 " BACK, "gfpia model ASP 2/3: 1003", 1003, 2},
        {"sensor", QTEE APP "sensor " CANCEL BACK, "gfpia sensor test: 1062 sensor not available", 1062, 2},
        {"config", QTEE APP BACK, "the app is gone", -90, 2},
        {"off", QTEE APP "sensor " CANCEL BACK, "FAIL  supply back", EBUSY, 4},
        {"mem-off", QTEE APP "sensor " CANCEL BACK, "piano_fp_mem stays loaded", EBUSY, 4},
    };
    for (size_t i = 0; i < sizeof fails / sizeof *fails; i++) {
        char what[64];
        snprintf(what, sizeof what, "%s fails with %d", fails[i].at, fails[i].with);
        fail_at = fails[i].at, fail_with = fails[i].with;
        expect(what, NULL, fails[i].status, fails[i].steps, fails[i].said);
    }
    fail_at = "grab", fail_with = EBUSY;
    expect("the power key cannot be taken: nothing is done", "--finger", 2, "grab ", "would also reach the tablet's screen");

    static const char *const hangs[][3] = {
        {"root", "mem root mem-off ", "HUNG  QTEE root object"},
        {"l7000", "mem root client open la l7000 mem-off ", "HUNG  QTEE listeners"},
        {"load", QTEE "mem-off ", "HUNG  QTEE load gfpia"},
        {"detect", QTEE CHIP "low off pin-back irq-back mem-off ", "HUNG  DETECT"},
        {"sensor", QTEE APP "sensor low off pin-back irq-back mem-off ", "HUNG  sensor test"},
        {"close", QTEE APP "sensor " CANCEL "close low off pin-back irq-back mem-off ", "HUNG  close"},
        {"unload", QTEE APP "sensor " CANCEL BACK, "HUNG  QTEE unload gfpia"},
        {"on", QTEE "on unload low off pin-back irq-back mem-off ", "HUNG  supply on"},
    };
    for (size_t i = 0; i < sizeof hangs / sizeof *hangs; i++) {
        char what[64];
        snprintf(what, sizeof what, "%s does not come back", hangs[i][0]);
        hang_at = hangs[i][0];
        expect(what, NULL, 3, hangs[i][1], hangs[i][2]);
    }
    hang_at = "irq";
    expect("the interrupt question does not come back", "--finger", 3, TOUCH "irq low off pin-back irq-back mem-off ", "HUNG  gfpia IRQ");
    listeners_alone();
    return failures != 0;
}
