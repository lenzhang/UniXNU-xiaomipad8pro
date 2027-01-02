/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Piano selector requests use the measured sdam@7100 byte. Boot stages
 * and failure counts share the two CRC-protected macos_nvram slots.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __linux__
#include <dirent.h>
#endif

#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include "../../firmware/selector/bootflag.h"
#include "../../firmware/bootmenu/guard/PianoSession.h"
#define BOOT_SWITCH_SDAM_OF_SUFFIX "sdam@7100"
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif

struct cli_opts {
    const char *cmd;
    const char *target;
    const char *mailbox_file;
    const char *nvram_file;
    int         no_reboot;
};


static void usage(FILE *out)
{
    fprintf(out, "usage: boot-switch next <macos|linux|android|menu|fastboot> [--no-reboot]\n"
                 "       boot-switch clear-attempts\n");
#ifdef __linux__
    fprintf(out, "       boot-switch list | default <macos|linux|android> | dump | boot-stage\n");
#endif
}

static int parse_target(const char *s, const char **canonical, unsigned *id_out)
{
    if (!s) return -1;
    if (strcasecmp(s, "android") == 0) { *canonical = "android"; *id_out = STAGE0_ID_ANDROID; return 0; }
    if (strcasecmp(s, "macos") == 0)   { *canonical = "macos";   *id_out = STAGE0_ID_MACOS;   return 0; }
    if (strcasecmp(s, "linux") == 0 || strcasecmp(s, "ubuntu") == 0) {
        *canonical = "linux"; *id_out = STAGE0_ID_LINUX; return 0;
    }
    if (strcasecmp(s, "menu") == 0)     { *canonical = "menu";     *id_out = STAGE0_ID_MENU;     return 0; }
    if (strcasecmp(s, "fastboot") == 0) { *canonical = "fastboot"; *id_out = STAGE0_ID_FASTBOOT; return 0; }
    return -1;
}

static int parse_cli(int argc, char **argv, struct cli_opts *o)
{
    memset(o, 0, sizeof(*o));
    if (argc < 2) return -1;
    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) { usage(stdout); exit(0); }
#ifdef __linux__
    /* The policy asks no password for what the desktop entries do: a restart into another system, and nothing else. */
    const char *name;
    unsigned id;
    if (getenv("PKEXEC_UID") && (argc != 3 || strcmp(argv[1], "next") != 0 || parse_target(argv[2], &name, &id) != 0 ||
                                 !stage0_id_is_os(id))) {
        fprintf(stderr, "boot-switch: pkexec runs only next <macos|linux|android>; use sudo for the rest\n");
        return -1;
    }
#endif
    o->cmd = argv[1];
    int i = 2;
#ifdef __linux__
    int need_target = strcmp(o->cmd, "next") == 0 || strcmp(o->cmd, "default") == 0;
    int valid_noarg = strcmp(o->cmd, "clear-attempts") == 0 || strcmp(o->cmd, "list") == 0 ||
                      strcmp(o->cmd, "dump") == 0 || strcmp(o->cmd, "boot-stage") == 0;
#else
    int need_target = strcmp(o->cmd, "next") == 0;
    int valid_noarg = strcmp(o->cmd, "clear-attempts") == 0;
#endif
    if (need_target) {
        if (i >= argc || argv[i][0] == '-') return -1;
        o->target = argv[i++];
    } else if (!valid_noarg) {
        return -1;
    }
    while (i < argc) {
        const char *arg = argv[i++];
        if (strcmp(arg, "--no-reboot") == 0) o->no_reboot = 1;
#ifdef __linux__
        else if (strcmp(arg, "--mailbox-file") == 0 && i < argc) o->mailbox_file = argv[i++];
        else if (strcmp(arg, "--nvram-file") == 0 && i < argc) o->nvram_file = argv[i++];
#endif
        else return -1;
    }
    return 0;
}

static int run_argv(char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) { execv(argv[0], argv); _exit(127); }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

#ifdef __linux__

static int capture_lsblk(const char *prog, const char *dev, char *out, size_t cap)
{
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        char *args[] = { "lsblk", "-dnro", "PARTTYPE,PARTLABEL", (char *)dev, NULL };
        close(pfd[0]);
        if (dup2(pfd[1], STDOUT_FILENO) < 0) _exit(127);
        close(pfd[1]);
        if (prog[0] == '/') execv(prog, args);
        else execvp(prog, args);
        _exit(127);
    }
    close(pfd[1]);
    size_t total = 0;
    for (ssize_t n; total + 1 < cap && (n = read(pfd[0], out + total, cap - 1 - total)) != 0;) {
        if (n > 0) total += (size_t)n;
        else if (errno != EINTR) break;
    }
    close(pfd[0]);
    out[total] = '\0';
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

/*
 * Read /proc/device-tree/chosen/piano,installed-os (big-endian u32 bitmap).
 * Returns:
 *   1: present and valid; *mask_out receives the decoded bitmap.
 *   0: absent (ENOENT/ENOTDIR, e.g. older firmware or host test without DT).
 *  -1: present but unreadable or malformed (length != 4).
 */
static int read_chosen(const char *property, stage0_u32 *mask_out)
{
    const char *dt_dir = "/proc/device-tree";
    if (getenv("PKEXEC_UID") == NULL) {
        const char *override = getenv("BOOT_SWITCH_DT_DIR");
        if (override && override[0]) dt_dir = override;
    }
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/chosen/%s", dt_dir, property) >= (int)sizeof(path))
        return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT || errno == ENOTDIR) return 0;
        fprintf(stderr, "boot-switch: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    unsigned char buf[5];
    ssize_t n = read(fd, buf, sizeof(buf));
    int saved = errno;
    close(fd);
    if (n != 4) {
        fprintf(stderr, "boot-switch: invalid %s (%s)\n",
                path, n < 0 ? strerror(saved) : "expected 4 bytes");
        return -1;
    }
    *mask_out = ((stage0_u32)buf[0] << 24) |
                ((stage0_u32)buf[1] << 16) |
                ((stage0_u32)buf[2] << 8)  |
                (stage0_u32)buf[3];
    return 1;
}

static void format_installed_csv(stage0_u32 mask, char *out, size_t cap)
{
    out[0] = '\0';
    const struct { unsigned id; const char *name; } entries[] = {
        { STAGE0_ID_MACOS,   "macos" },
        { STAGE0_ID_LINUX,   "linux" },
        { STAGE0_ID_ANDROID, "android" },
    };
    size_t used = 0;
    for (size_t i = 0; i < sizeof(entries) / sizeof(entries[0]); ++i) {
        if (!stage0_os_installed(mask, entries[i].id)) continue;
        int n = snprintf(out + used, cap - used, "%s%s", used ? "," : "", entries[i].name);
        if (n > 0 && (size_t)n < cap - used) used += (size_t)n;
    }
}

static int check_target_installed(unsigned target_id, const char *canonical)
{
    if (!stage0_id_is_os(target_id)) return 0;
    stage0_u32 mask = 0;
    int inv = read_chosen("piano,installed-os", &mask);
    if (inv < 0) return -1;
    if (inv > 0 && !stage0_os_installed(mask, target_id)) {
        fprintf(stderr, "boot-switch: operating system '%s' is not installed\n", canonical);
        return -1;
    }
    return 0;
}

static int resolve_verified_partition(const char *name, const char *type, const char *link_env, char *part_dev, size_t cap)
{
    char link_path[PATH_MAX];
    const char *lsblk_bin = "/usr/bin/lsblk";
    snprintf(link_path, sizeof(link_path), "/dev/disk/by-partlabel/%s", name);
    if (getenv("PKEXEC_UID") == NULL) {
        const char *override = getenv(link_env);
        if (override && override[0] && strlen(override) < sizeof(link_path)) strcpy(link_path, override);
        lsblk_bin = "lsblk";
    }
    char resolved[PATH_MAX], line[256], guid[64], label[64], extra[8];
    if (!realpath(link_path, resolved) || strlen(resolved) + 1 >= cap) {
        fprintf(stderr, "boot-switch: partition %s not found: %s\n", link_path, strerror(errno));
        return -1;
    }
    if (capture_lsblk(lsblk_bin, resolved, line, sizeof(line)) != 0 ||
        sscanf(line, "%63s %63s %7s", guid, label, extra) != 2 ||
        strcasecmp(guid, type) != 0 ||
        strcmp(label, name) != 0) {
        fprintf(stderr, "boot-switch: %s failed lsblk type %s / '%s' check\n", resolved, type, name);
        return -1;
    }
    strcpy(part_dev, resolved);
    return 0;
}

static int path_ends_with_suffix(const char *path, const char *suffix)
{
    size_t len = strlen(path);
    size_t slen = strlen(suffix);
    return len > slen && path[len - slen - 1] == '/' && strcmp(path + len - slen, suffix) == 0;
}

static int find_sdam_nvmem(char *out, size_t cap)
{
    const char *nvmem_dir = "/sys/bus/nvmem/devices";
    if (getenv("PKEXEC_UID") == NULL) {
        const char *override = getenv("BOOT_SWITCH_NVMEM_DIR");
        if (override && override[0]) nvmem_dir = override;
    }

    DIR *dir = opendir(nvmem_dir);
    if (!dir) {
        fprintf(stderr, "boot-switch: open %s: %s\n", nvmem_dir, strerror(errno));
        return -1;
    }
    int found = 0;
    struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, "spmi_sdam", 9) != 0) continue;
        char of_link[PATH_MAX], of_real[PATH_MAX], nvmem_path[PATH_MAX];
        if (snprintf(of_link, sizeof(of_link), "%s/%s/of_node", nvmem_dir, de->d_name) >= (int)sizeof(of_link))
            continue;
        if (!realpath(of_link, of_real)) continue;
        if (!path_ends_with_suffix(of_real, BOOT_SWITCH_SDAM_OF_SUFFIX)) continue;
        if (snprintf(nvmem_path, sizeof(nvmem_path), "%s/%s/nvmem", nvmem_dir, de->d_name) >= (int)sizeof(nvmem_path))
            continue;

        if (strlen(nvmem_path) + 1 > cap) continue;
        strcpy(out, nvmem_path);
        found = 1;
        break;
    }
    closedir(dir);
    if (!found) fprintf(stderr, "boot-switch: no sdam@7100 under %s\n", nvmem_dir);
    return found ? 0 : -1;
}

static int sdam_pread8(void *ctx, stage0_u8 reg, stage0_u8 *val)
{
    int fd = *(const int *)ctx;
    return pread(fd, val, 1, (off_t)reg) == 1 ? 0 : -1;
}

static int sdam_pwrite8(void *ctx, stage0_u8 reg, stage0_u8 val)
{
    int fd = *(const int *)ctx;
    if (pwrite(fd, &val, 1, (off_t)reg) != 1) return -1;
    stage0_u8 rb = (stage0_u8)~val;
    if (pread(fd, &rb, 1, (off_t)reg) != 1 || rb != val) return -1;
    return 0;
}

static int open_verified_sdam(const char *file_override, int flags, const char **path_out, char *resolved, size_t cap)
{
    const char *path = file_override;
    if (!path) {
        if (find_sdam_nvmem(resolved, cap) != 0) return -1;
        path = resolved;
    }
    int fd = open(path, flags | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "boot-switch: open %s: %s\n", path, strerror(errno));
        return -1;
    }

    *path_out = path;
    return fd;
}

/* The boot guard slots in macos_nvram, or in `--nvram-file` for tests. */
struct nvram_ctx {
    int            fd;
    unsigned char *block;
};

static int nvram_read(void *ctx, unsigned slot, boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    const struct nvram_ctx *c = ctx;
    if (pread(c->fd, c->block, BOOT_GUARD_SLOT_BYTES, (off_t)slot * BOOT_GUARD_SLOT_BYTES) != BOOT_GUARD_SLOT_BYTES)
        return -1;
    memcpy(record, c->block, BOOT_GUARD_RECORD_BYTES);
    return 0;
}

static int nvram_write(void *ctx, unsigned slot, const boot_guard_u8 record[BOOT_GUARD_RECORD_BYTES])
{
    const struct nvram_ctx *c = ctx;
    memset(c->block, 0, BOOT_GUARD_SLOT_BYTES);
    memcpy(c->block, record, BOOT_GUARD_RECORD_BYTES);
    return pwrite(c->fd, c->block, BOOT_GUARD_SLOT_BYTES, (off_t)slot * BOOT_GUARD_SLOT_BYTES) == BOOT_GUARD_SLOT_BYTES
        ? 0 : -1;
}

/* Writes reach the medium before pwrite returns: O_DSYNC on a block device with O_DIRECT is a FUA write. */
static int nvram_open(const char *file_override, int writable, struct nvram_ctx *c, struct boot_guard_io *io)
{
    char dev[PATH_MAX];
    const char *path = file_override;
    int flags = (writable ? O_RDWR | O_DSYNC : O_RDONLY) | O_CLOEXEC;
    if (!path) {
        if (resolve_verified_partition(BOOT_GUARD_PART_NAME, BOOT_GUARD_PART_TYPE, "BOOT_SWITCH_NVRAM_LINK",
                                       dev, sizeof(dev)) != 0)
            return -1;
        path = dev;
        flags |= O_DIRECT;
    }
    if (posix_memalign((void **)&c->block, BOOT_GUARD_SLOT_BYTES, BOOT_GUARD_SLOT_BYTES) != 0) return -1;
    c->fd = open(path, flags);
    if (c->fd < 0) {
        fprintf(stderr, "boot-switch: open %s: %s\n", path, strerror(errno));
        free(c->block);
        return -1;
    }
    io->read = nvram_read;
    io->write = nvram_write;
    io->ctx = c;
    return 0;
}

static void nvram_close(struct nvram_ctx *c)
{
    close(c->fd);
    free(c->block);
}

static int linux_guard_clear(const char *file_override)
{
    struct nvram_ctx c;
    struct boot_guard_io io;
    if (nvram_open(file_override, 1, &c, &io) != 0) return -1;
    int rc = boot_guard_clear(&io);
    if (rc != 0) fprintf(stderr, "boot-switch: failed to write the boot guard to %s\n", BOOT_GUARD_PART_NAME);
    nvram_close(&c);
    return rc;
}


static int linux_guard_stage(const char *file_override)
{
    struct nvram_ctx c;
    struct boot_guard_io io;
    struct boot_guard_state st;
    if (nvram_open(file_override, 0, &c, &io) != 0) return -1;
    boot_guard_load(&io, &st);
    nvram_close(&c);
    printf("current=%s previous=%s\n", stage0_boot_stage_name(st.current), stage0_boot_stage_name(st.previous));
    return st.slot < 0 ? -1 : 0;
}

static int linux_request(const struct cli_opts *o, unsigned target, int persistent)
{
    char resolved[PATH_MAX];
    const char *path;
    int fd = open_verified_sdam(o->mailbox_file, O_RDWR, &path, resolved, sizeof(resolved));
    if (fd < 0) return -1;
    stage0_u8 old;
    unsigned next;
    int request = target == STAGE0_ID_ANDROID ? PIANO_REQ_ONCE_ANDROID :
                  target == STAGE0_ID_LINUX ? PIANO_REQ_ONCE_UBUNTU :
                  target == STAGE0_ID_NONE ? PIANO_REQ_ONCE_CLEAR : PIANO_REQ_ONCE_MACOS;
    if (persistent)
        request = target == STAGE0_ID_ANDROID ? PIANO_REQ_DEFAULT_ANDROID :
                  target == STAGE0_ID_LINUX ? PIANO_REQ_DEFAULT_UBUNTU : PIANO_REQ_DEFAULT_MACOS;
    int rc = -1;
    if (sdam_pread8(&fd, PIANO_BOOTFLAG_OFFSET, &old) ||
        piano_bootflag_apply(old, request, &next)) goto done;
    struct nvram_ctx c;
    struct boot_guard_io io;
    int special = target == STAGE0_ID_MENU || target == STAGE0_ID_FASTBOOT;
    int opened = !persistent && nvram_open(o->nvram_file, 1, &c, &io) == 0;
    if (!opened && special) goto done;
    if (opened && piano_special_request(&io, target)) goto close_guard;
    rc = old == next ? 0 : sdam_pwrite8(&fd, PIANO_BOOTFLAG_OFFSET, (stage0_u8)next);
    if (opened && rc && special) (void)piano_special_request(&io, 0);
    if (opened && !rc && target) (void)boot_guard_clear(&io);
close_guard:
    if (opened) nvram_close(&c);
done:
    close(fd);
    if (rc) fprintf(stderr, "boot-switch: request failed on %s\n", path);
    return rc;
}

static int linux_sdam_dump(const char *file_override)
{
    char resolved[PATH_MAX];
    const char *path;
    int fd = open_verified_sdam(file_override, O_RDONLY, &path, resolved, sizeof(resolved));
    if (fd < 0) return -1;
    stage0_u8 b;
    int rc = sdam_pread8(&fd, PIANO_BOOTFLAG_OFFSET, &b);
    if (!rc) printf("flag=0x%02x\n", b);
    close(fd);
    return rc;
}

static int linux_guard_dump(const char *file_override)
{
    struct nvram_ctx c;
    struct boot_guard_io io;
    struct boot_guard_state st;
    if (nvram_open(file_override, 0, &c, &io) != 0) return -1;
    boot_guard_load(&io, &st);
    nvram_close(&c);
    printf("guard=launcher:%u boot_bin:%u macos:%u linux:%u slot:%d sequence:%u\n",
           st.g.launcher, st.g.boot_bin, st.g.macos, st.g.linux_os, st.slot, st.sequence);
    return 0;
}

static int trigger_os_reboot(void)
{
    sync();
    const char *bins[][3] = {
        { "/usr/bin/systemctl", "reboot", NULL }, { "/bin/systemctl", "reboot", NULL },
        { "/usr/sbin/reboot", NULL, NULL },       { "/sbin/reboot", NULL, NULL },
    };
    for (size_t i = 0; i < sizeof(bins) / sizeof(bins[0]); ++i) {
        if (access(bins[i][0], X_OK) == 0 && run_argv((char *const *)bins[i]) == 0) return 0;
    }
    fprintf(stderr, "boot-switch: failed to invoke system reboot\n");
    return -1;
}

#endif /* __linux__ */

#ifdef __APPLE__


static int macos_request(int target)
{
    if (!sysctlbyname("machdep.piano_next_boot", NULL, NULL, &target, sizeof(target))) return 0;
    perror("boot-switch: piano_next_boot");
    return -1;
}

static int trigger_os_reboot(void)
{
    sync();
    char *args[] = { "/sbin/shutdown", "-r", "now", NULL };
    return run_argv(args);
}

#endif /* __APPLE__ */

int main(int argc, char **argv)
{
    struct cli_opts opts;
    if (parse_cli(argc, argv, &opts) != 0) {
        usage(stderr);
        return 2;
    }

#ifdef __linux__
    if (strcmp(opts.cmd, "list") == 0) {
        stage0_u32 inv_mask = 0;
        int inv = read_chosen("piano,installed-os", &inv_mask);

        if (inv <= 0) return 1;
        char csv[32];
        format_installed_csv(inv_mask, csv, sizeof(csv));
        puts(csv);
        return 0;
    }
    if (!strcmp(opts.cmd, "next") || !strcmp(opts.cmd, "default") || !strcmp(opts.cmd, "clear-attempts")) {
        stage0_u32 temporary = 0;
        if (read_chosen("piano,temporary", &temporary) < 0 || temporary) return 1;
    }
    if (strcmp(opts.cmd, "default") == 0) {
        const char *canonical = NULL;
        unsigned target_id = STAGE0_ID_NONE;
        if (parse_target(opts.target, &canonical, &target_id) != 0 || !stage0_id_is_os(target_id)) {
            fprintf(stderr, "boot-switch: unknown operating system '%s' (expected macos, linux or android)\n", opts.target);
            return 1;
        }
        if (check_target_installed(target_id, canonical) != 0) return 1;

        return linux_request(&opts, target_id, 1) != 0;
    }
#endif
    if (strcmp(opts.cmd, "next") == 0) {
        const char *canonical = NULL;
        unsigned target_id = STAGE0_ID_NONE;
        if (parse_target(opts.target, &canonical, &target_id) != 0) {
            fprintf(stderr, "boot-switch: unknown boot target '%s' (expected macos, linux, android, menu or fastboot)\n", opts.target);
            return 2;
        }
#ifdef __linux__
        if (check_target_installed(target_id, canonical) != 0) return 1;

        if (linux_request(&opts, target_id, 0)) return 1;
        if (!opts.no_reboot && trigger_os_reboot() != 0) {
            (void)linux_request(&opts, STAGE0_ID_NONE, 0);
            return 1;
        }
#elif defined(__APPLE__)
        if (macos_request((int)target_id)) return 1;
        if (!opts.no_reboot && trigger_os_reboot() != 0) {
            (void)macos_request(STAGE0_ID_NONE);
            return 1;
        }
#endif
        return 0;
    }
#ifdef __linux__
    if (strcmp(opts.cmd, "dump") == 0) {
        int rc = linux_sdam_dump(opts.mailbox_file);
        return (linux_guard_dump(opts.nvram_file) == 0 && rc == 0) ? 0 : 1;
    }
    if (strcmp(opts.cmd, "boot-stage") == 0) {
        return linux_guard_stage(opts.nvram_file) == 0 ? 0 : 1;
    }
    return linux_guard_clear(opts.nvram_file) == 0 ? 0 : 1;
#elif defined(__APPLE__)

    return macos_request(-1) != 0;
#endif
}
