/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, Leo Zhang. All rights reserved. */
/* The start picture stays on the panel until the installer's first screen (W-458).
 *
 * The bootloader's picture is in the memory /chosen/framebuffer names. The command line (build-environment, CMDLINE) keeps the text
 * console off that framebuffer, so nothing draws there. When the display driver has taken the panel over, its framebuffer is empty:
 * this program, started first by init, then gives the text console to it and draws the picture again. It waits for the kernel's
 * message about the new framebuffer, not for a time.
 *
 * From then to the installer's first screen the console takes only what is worse than an error, so an ordinary start shows no
 * text; an oops or a panic raises the level itself (console_verbose) and is drawn over the picture. That level is one for all
 * consoles, pstore's too: what it holds back goes to pstore's other zone, /dev/pmsg0. The interface sets the level back.
 *
 * keep-picture --text: the text console is on the panel and visible, for init's message that the installer does not start. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>
#include <glob.h>

#include <linux/fb.h>
#include <linux/kd.h>
#include <linux/netlink.h>

#define CONSOLE_LEVEL 8           /* syslog(2) SYSLOG_ACTION_CONSOLE_LEVEL */
#define QUIET 2                   /* KERN_EMERG and KERN_ALERT */
#define TAINT_DIE (1UL << 7)      /* an oops has happened */

struct picture {
    uint32_t width, height, stride;
    uint8_t *pixels;
};

/* The first LEN bytes of the file at PATH, ended by 0; the bytes read, or -1. */
static ssize_t slurp(const char *path, void *data, size_t len)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    ssize_t n = read(fd, data, len);
    close(fd);
    return n;
}

static int cells(const char *path, uint32_t *value, int count)
{
    uint8_t raw[16];
    if (slurp(path, raw, sizeof raw) != count * 4)
        return 0;
    for (int i = 0; i < count; i++)
        value[i] = (uint32_t)raw[4 * i] << 24 | raw[4 * i + 1] << 16 | raw[4 * i + 2] << 8 | raw[4 * i + 3];
    return 1;
}

/* A copy of the bootloader's picture. */
static int firmware_picture(struct picture *p)
{
#define FRAMEBUFFER "/proc/device-tree/chosen/framebuffer/"
    uint32_t region, phandle, reg[4];
    glob_t nodes;
    uint64_t base = 0, size = 0;
    if (!cells(FRAMEBUFFER "width", &p->width, 1) || !cells(FRAMEBUFFER "height", &p->height, 1) ||
        !cells(FRAMEBUFFER "stride", &p->stride, 1) || !cells(FRAMEBUFFER "memory-region", &region, 1))
        return 0;
    if (glob("/proc/device-tree/reserved-memory/*/phandle", 0, NULL, &nodes))
        return 0;
    for (size_t i = 0; i < nodes.gl_pathc && !size; i++) {
        char path[512];
        if (!cells(nodes.gl_pathv[i], &phandle, 1) || phandle != region)
            continue;
        snprintf(path, sizeof path, "%.*sreg", (int)(strlen(nodes.gl_pathv[i]) - strlen("phandle")), nodes.gl_pathv[i]);
        if (!cells(path, reg, 4))
            break;
        base = (uint64_t)reg[0] << 32 | reg[1];
        size = (uint64_t)reg[2] << 32 | reg[3];
    }
    globfree(&nodes);
    size_t bytes = (size_t)p->stride * p->height;
    if (!bytes || bytes % 8 || bytes > size || p->stride / 4 < p->width)
        return 0;
    int mem = open("/dev/mem", O_RDONLY | O_CLOEXEC);
    if (mem < 0)
        return 0;
    const volatile uint64_t *from = mmap(NULL, bytes, PROT_READ, MAP_SHARED, mem, (off_t)base);
    close(mem);
    if (from == MAP_FAILED)
        return 0;
    /* The mapping is device memory, which takes aligned accesses only: no memcpy. */
    uint64_t *to = malloc(bytes);
    for (size_t i = 0; to && i < bytes / 8; i++)
        to[i] = from[i];
    munmap((void *)from, bytes);
    p->pixels = (uint8_t *)to;
    return to != NULL;
}

/* Whether fb0 is the display driver's, not the one on the bootloader's framebuffer, whose device is /chosen/framebuffer. */
static int driver_has_the_panel(void)
{
    static const char firmware[] = "/chosen/framebuffer";
    char node[512];
    if (access("/sys/class/graphics/fb0", F_OK))
        return 0;
    ssize_t n = readlink("/sys/class/graphics/fb0/device/of_node", node, sizeof node), len = sizeof firmware - 1;
    return n < len || memcmp(node + n - len, firmware, (size_t)len);
}

static void console_on(int fb)
{
    struct fb_con2fbmap map = { .console = 1, .framebuffer = 0 };
    if (ioctl(fb, FBIOPUT_CON2FBMAP, &map))
        perror("keep-picture: text console");
}

static void draw(int fb, const struct picture *p)
{
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    if (ioctl(fb, FBIOGET_VSCREENINFO, &var) || ioctl(fb, FBIOGET_FSCREENINFO, &fix) || var.bits_per_pixel != 32 ||
        var.xres != p->width || var.yres != p->height || (uint64_t)fix.line_length * var.yres > fix.smem_len) {
        fprintf(stderr, "keep-picture: the framebuffers differ\n");
        return;
    }
    uint8_t *to = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    if (to == MAP_FAILED) {
        perror("keep-picture: framebuffer");
        return;
    }
    for (uint32_t y = 0; y < p->height; y++)
        memcpy(to + (size_t)y * fix.line_length, p->pixels + (size_t)y * p->stride, (size_t)p->width * 4);
    munmap(to, fix.smem_len);
}

static int console_level(void)
{
    char text[64] = "";
    return slurp("/proc/sys/kernel/printk", text, sizeof text - 1) > 0 ? atoi(text) : 0;
}

/* What the console's level holds back, to /dev/pmsg0, until something raises the level. */
static void keep_messages(int log)
{
    int pmsg = open("/dev/pmsg0", O_WRONLY | O_CLOEXEC);
    char record[8192];
    while (pmsg >= 0) {
        ssize_t n = read(log, record, sizeof record - 1);
        if (n < 0 && (errno == EPIPE || errno == EINTR))
            continue;   /* EPIPE: records were overwritten before they were read */
        if (n <= 0 || console_level() != QUIET)
            return;
        record[n] = 0;
        if ((atoi(record) & 7) >= QUIET && write(pmsg, record, (size_t)n) != n)
            return;
    }
}

int main(int argc, char **argv)
{
    int text = argc == 2 && !strcmp(argv[1], "--text");
    if (argc > 1 && !text) {
        puts("usage: keep-picture [--text]");
        return strcmp(argv[1], "--help") != 0;
    }
    int tty = open("/dev/tty0", O_RDWR | O_CLOEXEC);
    if (text) {
        int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
        if (fb >= 0)
            console_on(fb);
        return ioctl(tty, KDSETMODE, KD_TEXT) != 0;
    }

    /* The kernel's messages are asked for before the first look, so none is missed. */
    struct sockaddr_nl kernel = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    int events = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
    if (events < 0 || bind(events, (struct sockaddr *)&kernel, sizeof kernel)) {
        perror("keep-picture: uevents");
        return 1;
    }
    struct picture picture = { 0 };
    int have = firmware_picture(&picture);
    if (!have)
        fprintf(stderr, "keep-picture: no picture of the bootloader\n");
    while (!driver_has_the_panel()) {
        char event[4096];
        if (recv(events, event, sizeof event, 0) < 0 && errno != ENOBUFS && errno != EINTR)
            return 1;
    }
    close(events);
    int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);   /* waits until its registration is complete */
    if (fb < 0) {
        perror("keep-picture: fb0");
        return 1;
    }
    char tainted[32] = "";
    slurp("/proc/sys/kernel/tainted", tainted, sizeof tainted - 1);
    if (strtoul(tainted, NULL, 10) & TAINT_DIE) {
        console_on(fb);   /* with the text of the oops, which a picture would hide */
        return 0;
    }
    int log = open("/dev/kmsg", O_RDONLY | O_CLOEXEC);
    if (log >= 0)
        lseek(log, 0, SEEK_END);
    if (klogctl(CONSOLE_LEVEL, NULL, QUIET))
        perror("keep-picture: console level");
    static const char clear[] = "\033[H\033[2J\033[3J";
    if (tty >= 0 && write(tty, clear, sizeof clear - 1) < 0)
        perror("keep-picture: tty0");
    console_on(fb);
    if (have)
        draw(fb, &picture);
    free(picture.pixels);
    close(fb);
    close(tty);
    if (log >= 0)
        keep_messages(log);
    return 0;
}
