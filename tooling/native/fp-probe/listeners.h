/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (c) 2026 Leo Zhang. */
/*
 * The three services QTEE asks its client for while gfpia runs: files (listener 0xa), whole files (0x7000) and the RPMB (0x2000).
 *
 * Files: gfpia names them as Android has them. Only the names it is known to use exist here, and they exist in a private folder in RAM
 * (STORE), empty at first: neither /persist nor Android's /data is ever opened. Any other name gets "does not exist" and is printed.
 * What is in the files is never printed.
 * RPMB: reads are passed on; a write is counted and refused, and nothing here calls rpmb_write. The port's rpmb_ufs.c refuses to send
 * a write frame as well.
 *
 * The message layouts and the meaning of each answer are those of qualcomm/minkipc ff9eaf9 (listeners/libfsservice/fs_msg.h, fs.c,
 * libgpfsservice/gpfs_msg.h, librpmbservice/rpmb_service.c: Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries,
 * BSD-3-Clause-Clear), written anew; its rule that /persist must be mounted is left out on purpose.
 */
#ifndef FP_LISTENERS_H
#define FP_LISTENERS_H

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rpmb.h"
#include "rpmb_service.h"

#define FILE_LISTENER 0xa
#define FILE_BUFFER (20 * 1024)
#define GPFS_LISTENER 0x7000
#define GPFS_BUFFER (504 * 1024)
#define RPMB_BUFFER TZ_MAX_BUF_LEN
#define NAME 256             /* TZ_CM_MAX_NAME_LEN */
#define FILE_DATA 20000      /* TZ_CM_MAX_DATA_LEN */
#define GPFS_DATA (500 * 1024)
#define FILE_LIMIT (4 << 20)

struct counted {   /* shared with the first process, which prints it */
    uint32_t file_calls, files_written, names_refused;
    uint32_t rpmb_inits, rpmb_reads, rpmb_read_errors, rpmb_writes_refused;
};
static struct counted *counted;
static char store[128];      /* the folder in RAM, without a slash at the end */
static pthread_mutex_t file_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- names ---- */

/* A name as it may be printed: no control characters, and no long number, which could be somebody's. */
static const char *printable(const char *name, char *out, size_t size)
{
    size_t used = 0, digits = 0;
    for (; *name && used + 1 < size; name++) {
        digits = isxdigit((unsigned char)*name) ? digits + 1 : 0;
        out[used++] = digits > 8 ? '#' : isprint((unsigned char)*name) ? *name : '?';
    }
    out[used] = 0;
    return out;
}

static void note(const char *what, const char *name, const char *answer)
{
    static struct {
        char what[16], name[NAME];
    } seen[48];
    char text[NAME];
    size_t i;
    printable(name, text, sizeof text);
    for (i = 0; i < sizeof seen / sizeof *seen && seen[i].what[0]; i++)
        if (!strcmp(seen[i].what, what) && !strcmp(seen[i].name, text))
            return;   /* once is enough */
    if (i == sizeof seen / sizeof *seen)
        return;
    snprintf(seen[i].what, sizeof seen[i].what, "%s", what);
    snprintf(seen[i].name, sizeof seen[i].name, "%s", text);
    printf("      file  %-6s %s: %s\n", what, text, answer);
}

#define FPDATA "/data/vendor_de/0/fpdata"
#define PERSIST "/persist/data"

enum place { NOWHERE, FOLDER, FILE_OF_OURS };

/* Where NAME of gfpia's lives in STORE. The strings are those of gfpia (OS3.0.303.0); the storage library may add an ending. */
static enum place place(const char *name, char *out, size_t size)
{
    static const char *const folders[] = {"/data", "/data/vendor_de", "/data/vendor_de/0", FPDATA, "/persist", PERSIST};
    static const char *const files[] = {
        FPDATA "/gf_otp_info", FPDATA "/gf_calibration", FPDATA "/gf_fdt_base", FPDATA "/gf_nav_base", FPDATA "/gf_module_info_",
        FPDATA "/gf_data_process_info", FPDATA "/gf_extra_template_bak", FPDATA "/algo_data_", FPDATA "/finger_",
        FPDATA "/backup_finger_", FPDATA "/auth_token", FPDATA "/cail", PERSIST "/fingerprint_version", PERSIST "/ifaa_fplist"};
    size_t length = strnlen(name, NAME), i;
    int written = snprintf(out, size, "%s%.255s", store, name);

    if (!length || length == NAME || written < 0 || (size_t)written >= size)
        return NOWHERE;
    if (length > 1 && name[length - 1] == '/')
        length--;
    for (i = 0; i < sizeof folders / sizeof *folders; i++)
        if (strlen(folders[i]) == length && !memcmp(name, folders[i], length))
            return FOLDER;
    for (i = 0; i < sizeof files / sizeof *files; i++) {
        size_t known = strlen(files[i]), at;
        if (strncmp(name, files[i], known))
            continue;
        for (at = known; name[at]; at++)
            if (!isalnum((unsigned char)name[at]) && !strchr("._-", name[at]))
                return NOWHERE;
        return FILE_OF_OURS;
    }
    return NOWHERE;
}

/* ---- listener 0xa: one file operation per request ---- */

enum {
    FS_START = 0x201, FS_OPEN = 0x202, FS_CREAT = 0x206, FS_READ, FS_WRITE, FS_CLOSE, FS_LSEEK, FS_UNLINK = 0x20c, FS_RMDIR, FS_FSTAT,
    FS_LSTAT, FS_MKDIR, FS_TESTDIR, FS_REMOVE = 0x213, FS_SYNC = 0x216, FS_RENAME, FS_FREE_SIZE, FS_DIR_OPEN, FS_DIR_READ,
    FS_DIR_CLOSE, FS_GET_ERRNO, FS_END
};

struct fs_stat {
    uint64_t dev;
    uint8_t zero1[4];
    uint32_t ino32, mode, nlink, uid, gid;
    uint64_t rdev;
    uint8_t zero2[4];
    int64_t size;
    uint32_t blksize;
    uint64_t blocks;
    uint32_t atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    uint64_t ino;
} __attribute__((packed));
_Static_assert(sizeof(struct fs_stat) == 96, "tz_stat");

static int fs_errno;
static int fs_open[32];   /* descriptor + 1, so that QTEE can name no other one of this process */

static int32_t fs_result(int64_t value)
{
    if (value < 0)
        fs_errno = errno;
    return (int32_t)value;
}

static int32_t fs_fail(int error)
{
    fs_errno = error;
    return -1;
}

static int *fs_slot(int fd)
{
    for (size_t i = 0; i < sizeof fs_open / sizeof *fs_open; i++)
        if (fs_open[i] == fd + 1)
            return &fs_open[i];
    return NULL;
}

static int32_t fs_opened(const char *name, int flags)
{
    char path[NAME + sizeof store], known = 0;
    struct stat st;
    int *slot = fs_slot(-1);
    if (place(name, path, sizeof path) != FILE_OF_OURS) {
        counted->names_refused++;
        note("open", name, "not one of ours, \"does not exist\"");
        return fs_fail(ENOENT);
    }
    if (!slot)
        return fs_fail(EMFILE);
    known = !lstat(path, &st);
    int fd = open(path, (flags & (O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND)) | O_NOFOLLOW | O_CLOEXEC, 0600);
    note(flags & O_ACCMODE ? "write" : "read", name, fd >= 0 ? (known ? "from RAM" : "new, in RAM") : known ? "refused" : "none yet");
    if (fd >= 0)
        *slot = fd + 1;
    return fs_result(fd);
}

static int files_dispatch_locked(uint8_t *m)
{
    char path[NAME + sizeof store], path2[NAME + sizeof store];
    const char *name = (const char *)m + 4;
    uint32_t command;
    int32_t first, second, third, answer = -1;
    int *slot;
    struct stat st;

    memcpy(&command, m, 4);
    memcpy(&first, m + 4, 4);
    memcpy(&second, m + 8, 4);
    memcpy(&third, m + 12, 4);
    counted->file_calls++;
    switch (command) {
    case FS_START:
    case FS_END:
        answer = 0;
        break;
    case FS_OPEN:
        memcpy(&second, m + 4 + NAME, 4);
        m[4 + NAME - 1] = 0;
        answer = fs_opened(name, second);
        break;
    case FS_CREAT:
        m[4 + NAME - 1] = 0;
        answer = fs_opened(name, O_CREAT | O_WRONLY | O_TRUNC);
        break;
    case FS_READ: {
        ssize_t n = -1;
        slot = first >= 0 ? fs_slot(first) : NULL;
        if (slot)
            n = read(first, m + 4, (uint32_t)second < FILE_DATA ? (uint32_t)second : FILE_DATA);
        answer = slot ? fs_result(n) : fs_fail(EBADF);
        memcpy(m + 4 + FILE_DATA, &answer, 4);
        return 0;
    }
    case FS_WRITE: {
        uint32_t count;
        memcpy(&count, m + 8 + FILE_DATA, 4);
        slot = first >= 0 ? fs_slot(first) : NULL;
        if (!slot)
            answer = fs_fail(EBADF);
        else if (!fstat(first, &st) && st.st_size > FILE_LIMIT)
            answer = fs_fail(ENOSPC);
        else
            answer = fs_result(write(first, m + 8, count < FILE_DATA ? count : FILE_DATA));
        counted->files_written += answer > 0;
        break;
    }
    case FS_CLOSE:
        slot = first >= 0 ? fs_slot(first) : NULL;
        if (slot)
            *slot = 0;
        answer = slot ? fs_result(close(first)) : fs_fail(EBADF);
        break;
    case FS_SYNC:
        answer = first >= 0 && fs_slot(first) ? 0 : fs_fail(EBADF);
        break;
    case FS_LSEEK:
        answer = first >= 0 && fs_slot(first) ? (second > FILE_LIMIT ? fs_fail(EINVAL) : fs_result(lseek(first, second, third)))
                                              : fs_fail(EBADF);
        break;
    case FS_FSTAT:
    case FS_LSTAT: {
        struct fs_stat s = {0};
        if (command == FS_LSTAT) {
            m[4 + NAME - 1] = 0;
            if (place(name, path, sizeof path) == NOWHERE) {
                counted->names_refused++;
                note("stat", name, "not one of ours, \"does not exist\"");
                answer = fs_fail(ENOENT);
            } else {
                answer = fs_result(lstat(path, &st));
            }
        } else {
            answer = first >= 0 && fs_slot(first) ? fs_result(fstat(first, &st)) : fs_fail(EBADF);
        }
        if (!answer) {
            s = (struct fs_stat){.dev = st.st_dev, .mode = st.st_mode, .nlink = st.st_nlink, .rdev = st.st_rdev, .size = st.st_size,
                                 .blksize = st.st_blksize, .blocks = st.st_blocks, .atime = st.st_atime, .mtime = st.st_mtime,
                                 .ctime = st.st_ctime, .ino = st.st_ino};
        }
        memcpy(m + 4, &s, sizeof s);
        memcpy(m + 4 + sizeof s, &answer, 4);
        return 0;
    }
    case FS_MKDIR:
    case FS_TESTDIR:
        m[4 + NAME - 1] = 0;
        answer = place(name, path, sizeof path) == FOLDER ? 0 : fs_fail(ENOENT);
        if (answer) {
            counted->names_refused++;
            note(command == FS_MKDIR ? "mkdir" : "folder", name, "not one of ours, refused");
        }
        break;
    case FS_UNLINK:
    case FS_REMOVE:
        m[4 + NAME - 1] = 0;
        if (place(name, path, sizeof path) == FILE_OF_OURS) {
            answer = fs_result(unlink(path));
            note("remove", name, answer ? "there was none" : "removed from RAM");
        } else {
            counted->names_refused++;
            note("remove", name, "not one of ours, \"does not exist\"");
            answer = fs_fail(ENOENT);
        }
        break;
    case FS_RENAME: {
        const char *to = (const char *)m + 4 + NAME;
        m[4 + NAME - 1] = m[4 + 2 * NAME - 1] = 0;
        if (place(name, path, sizeof path) == FILE_OF_OURS && place(to, path2, sizeof path2) == FILE_OF_OURS) {
            answer = fs_result(rename(path, path2));
            note("rename", to, answer ? "there was none" : "renamed in RAM");
        } else {
            counted->names_refused++;
            note("rename", name, "not one of ours, \"does not exist\"");
            answer = fs_fail(ENOENT);
        }
        break;
    }
    case FS_FREE_SIZE: {
        uint64_t free_bytes = FILE_LIMIT;
        answer = 0;
        memcpy(m + 4, &free_bytes, 8);
        memcpy(m + 12, &answer, 4);
        return 0;
    }
    case FS_GET_ERRNO:
        answer = fs_errno;
        break;
    default: {
        /* Links, listings, owners and modes: nothing gfpia is known to ask for. */
        static const int32_t failed = -1;
        char number[16];
        snprintf(number, sizeof number, "0x%x", command);
        note("other", number, "a file command this program does not have, refused");
        fs_errno = ENOSYS;
        if (command == FS_DIR_OPEN)
            memcpy(m + 12, &failed, 4);
        else if (command == FS_DIR_READ)
            memcpy(m + 4 + 19 + NAME, &failed, 4);
        break;
    }
    }
    memcpy(m + 4, &answer, 4);
    return 0;
}

static int files_dispatch(void *m, size_t length)
{
    if (length < FILE_BUFFER)
        return -1;
    pthread_mutex_lock(&file_lock);
    int r = files_dispatch_locked(m);
    pthread_mutex_unlock(&file_lock);
    return r;
}

/* ---- listener 0x7000: a whole piece of a file per request ---- */

static int gpfs_dispatch(void *buffer, size_t length)
{
    uint8_t *m = buffer;
    char name[NAME], to[NAME], path[NAME + sizeof store], path2[NAME + sizeof store];
    uint32_t command, offset, count, zero = 0;
    int32_t error = 0;
    int fd;

    if (length < GPFS_BUFFER)
        return -1;
    memcpy(&command, m, 4);
    if (command == 12) {   /* the version question: 2 */
        uint32_t version = 2;
        memcpy(m + 4, &version, 4);
        memcpy(m + 8, &zero, 4);
        return 0;
    }
    memcpy(name, m + 4, NAME);
    memcpy(to, m + 4 + NAME, NAME);
    memcpy(&offset, m + 4 + NAME, 4);
    memcpy(&count, m + 8 + NAME, 4);
    name[NAME - 1] = to[NAME - 1] = 0;
    pthread_mutex_lock(&file_lock);
    counted->file_calls++;
    if (command < 4 || command > 11) {
        error = ENOSYS;
    } else if (place(name, path, sizeof path) != FILE_OF_OURS) {
        counted->names_refused++;
        note("whole", name, "not one of ours, \"does not exist\"");
        error = ENOENT;
    } else if (command == 4 || command == 8) {   /* read: data, then partition /persist */
        ssize_t n = -1;
        fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd >= 0)
            n = pread(fd, m + 12, count < GPFS_DATA ? count : GPFS_DATA, offset);
        error = n < 0 ? errno : 0;
        note("read", name, error ? "none yet" : "from RAM");
        if (fd >= 0)
            close(fd);
        count = n < 0 ? 0 : (uint32_t)n;
        memcpy(m + 8, &count, 4);
    } else if (command == 5 || command == 9) {
        ssize_t n = -1;
        if (count > GPFS_DATA || offset > FILE_LIMIT) {
            error = EINVAL;
        } else {
            fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0)
                n = pwrite(fd, m + 16 + NAME, count, offset);   /* command, name, offset, count, backup, data */
            error = n < 0 ? errno : 0;
            if (fd >= 0)
                close(fd);
        }
        note("write", name, error ? "refused" : "in RAM");
        counted->files_written += !error;
        count = n < 0 ? 0 : (uint32_t)n;
        memcpy(m + 8, &count, 4);
    } else if (command == 6 || command == 10) {
        error = unlink(path) ? errno : 0;
        note("remove", name, error ? "there was none" : "removed from RAM");
    } else {
        error = place(to, path2, sizeof path2) != FILE_OF_OURS ? ENOENT : rename(path, path2) ? errno : 0;
        note("rename", to, error ? "refused" : "renamed in RAM");
    }
    pthread_mutex_unlock(&file_lock);
    memcpy(m + 4, &error, 4);
    return 0;
}

/* ---- listener 0x2000: the RPMB, read only ---- */

static int rpmb_dispatch(void *buffer, size_t length)
{
    uint8_t *m = buffer;
    uint32_t command;

    if (length < RPMB_BUFFER)
        return -1;
    memcpy(&command, m, 4);
    if (command == TZ_CM_CMD_RPMB_INIT) {
        tz_sd_device_init_req_t request;
        rpmb_init_info_t info = {0};
        memcpy(&request, m, sizeof request);
        counted->rpmb_inits++;
        int32_t status = rpmb_init(&info);
        tz_sd_device_init_res_v02_t answer = {
            .cmd_id = command, .version = request.version >= RPMB_LSTNR_VERSION_2 ? RPMB_LSTNR_VERSION_2 : RPMB_LSTNR_VERSION_1,
            .status = status, .num_sectors = info.size, .rel_wr_count = info.rel_wr_count, .dev_type = info.dev_type};
        memcpy(m, &answer, answer.version == RPMB_LSTNR_VERSION_2 ? sizeof answer : sizeof(tz_sd_device_init_res_t));
        return 0;
    }
    if (command == TZ_CM_CMD_RPMB_READ || command == TZ_CM_CMD_RPMB_WRITE) {
        tz_rpmb_rw_req_t request;
        tz_rpmb_rw_res_t answer = {.cmd_id = command, .status = -1, .res_buff_offset = sizeof answer};
        memcpy(&request, m, sizeof request);
        answer.version = request.version;
        if (command == TZ_CM_CMD_RPMB_WRITE) {
            if (!counted->rpmb_writes_refused++)
                printf("NOTE  an RPMB write was asked for and refused (only the first is printed; the count is at the end)\n");
        } else {
            counted->rpmb_reads++;
            if (request.num_sectors && request.num_sectors <= (length - sizeof answer) / RPMB_BLK_SIZE &&
                request.req_buff_offset % 4 == 0 && request.req_buff_offset <= length - RPMB_BLK_SIZE) {
                uint32_t got = 0;
                answer.status = rpmb_read((uint32_t *)(m + request.req_buff_offset), request.num_sectors,
                                          (uint32_t *)(m + sizeof answer), &got);
                answer.res_buff_len = got;
            }
            counted->rpmb_read_errors += answer.status != 0;
        }
        memcpy(m, &answer, sizeof answer);
        return 0;
    }
    if (command == TZ_CM_CMD_RPMB_PARTITION) {
        tz_sd_rpmb_partition_rsp_t answer = {.cmd_id = command, .status = (uint32_t)-1, .rsp_buff_offset = sizeof answer};
        memcpy(m, &answer, sizeof answer);
        return 0;
    }
    return -1;
}

#endif
