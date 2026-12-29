// SPDX-License-Identifier: BSD-2-Clause-Patent
// Layout (our notes, checked on compiled programs of both chip generations, H16 and H17, 27 files): a Mach-O-like
// container, little endian. Header of 32 bytes: magic 0xBEEFFACE, cpu type 0x80, subtype (7 H16, 9 H17), file type 2,
// command count, command bytes, flags, reserved. Commands follow: u32 kind, u32 size. Kind 4 with u32 flavor 3 at +8
// describes one external tensor (offsets from the command's start; names are NUL-terminated inside the command); a
// program compiled with configurations has the tensors of each procedure ("0@default", "0@<configuration>"):
//   +0x14 direction (1 in, 2 out)   +0x18 procedure name   +0x20 tensor name   +0x24 element type (3 uint8, 5 float16,
//   6 float32)   +0x28 u32[5] batch, channels, height, width, depth   +0x50 u64[4] strides: batch, plane, row, element
//   +0x78 channels side by side
#include "anehwx.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { kHeader = 32, kDescriptor = 0x88, kCommandThread = 4, kFlavorTensor = 3, kMaxCommandBytes = 64 << 20 };

static int fail(char *err, size_t n, const char *fmt, ...)
{
    if (err && n) { va_list ap; va_start(ap, fmt); vsnprintf(err, n, fmt, ap); va_end(ap); }
    return -1;
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

// The text at offset field `at` of a command, copied into out. Control characters are refused: the names go into logs
// and into the store's text table.
static int text_at(const uint8_t *cmd, uint32_t size, uint32_t at, char *out, size_t cap)
{
    const uint32_t off = rd32(cmd + at);
    if (off < kDescriptor || off >= size) return -1;
    const size_t len = strnlen((const char *)cmd + off, size - off);
    if (!len || len == size - off || len >= cap) return -1;
    for (size_t i = 0; i < len; i++) if (cmd[off + i] < 0x20 || cmd[off + i] == 0x7f) return -1;
    memcpy(out, cmd + off, len + 1);
    return 0;
}

static int tensor(const uint8_t *cmd, uint32_t size, AHWProgram *p, char *err, size_t n)
{
    if (size < kDescriptor) return fail(err, n, "tensor description of %u bytes", size);
    if (p->count >= kAHWMaxTensors) return fail(err, n, "more than %d external tensors", kAHWMaxTensors);
    AHWTensor *t = &p->t[p->count];
    if (text_at(cmd, size, 0x20, t->name, sizeof t->name) || text_at(cmd, size, 0x18, t->procedure, sizeof t->procedure)) return fail(err, n, "name of external tensor %d", p->count);
    int known = 0;
    for (int i = 0; i < p->count && !known; i++) known = !strcmp(p->t[i].procedure, t->procedure);
    if (!known) p->procedures++;
    if (!p->count) snprintf(p->procedure, sizeof p->procedure, "%s", t->procedure);
    const uint32_t direction = rd32(cmd + 0x14), type = rd32(cmd + 0x24), interleave = rd32(cmd + 0x78);
    uint32_t dim[5];
    uint64_t stride[4];
    for (int i = 0; i < 5; i++) dim[i] = rd32(cmd + 0x28 + 4 * i);
    for (int i = 0; i < 4; i++) stride[i] = rd64(cmd + 0x50 + 8 * i);
    if (direction != 1 && direction != 2) return fail(err, n, "tensor %.80s: direction %u", t->name, direction);
    t->output = direction == 2;
    t->type = type == 3 ? kAHWUInt8 : type == 5 ? kAHWFloat16 : type == 6 ? kAHWFloat32 : 0;
    if (!t->type) {
        // A pixel format is told by its four letters ('420v': two planes, luma and chroma).
        const char code[5] = {(char)(type >> 24), (char)(type >> 16), (char)(type >> 8), (char)type, 0};
        int letters = 1;
        for (int i = 0; i < 4; i++) letters &= code[i] >= 0x20 && code[i] < 0x7f;
        return letters ? fail(err, n, "tensor %.80s: element type %u ('%s')", t->name, type, code) : fail(err, n, "tensor %.80s: element type %u", t->name, type);
    }
    if (dim[4] != 1) return fail(err, n, "tensor %.80s: depth %u", t->name, dim[4]);
    // Sizes stay far below the overflow of any later product: dimensions up to 2^20, strides up to 2^40.
    for (int i = 0; i < 4; i++) if (dim[i] < 1 || dim[i] > 1u << 20 || stride[i] > 1ull << 40) return fail(err, n, "tensor %.80s: size", t->name);
    if (interleave < 1 || interleave > dim[1] || dim[1] % interleave || stride[3] != (uint64_t)interleave * (unsigned)t->type)
        return fail(err, n, "tensor %.80s: %u channels side by side, element step %llu", t->name, interleave, (unsigned long long)stride[3]);
    t->n = (int)dim[0]; t->c = (int)dim[1]; t->h = (int)dim[2]; t->w = (int)dim[3];
    t->batch = (long long)stride[0]; t->plane = (long long)stride[1]; t->row = (long long)stride[2];
    t->interleave = (int)interleave;
    p->count++;
    return 0;
}

int ahw_read(int fd, AHWProgram *p, char *err, size_t n)
{
    uint8_t head[kHeader], *cmds = NULL;
    struct stat st;
    memset(p, 0, sizeof *p);
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < kHeader || pread(fd, head, kHeader, 0) != kHeader) return fail(err, n, "compiled program: not readable");
    if (rd32(head) != 0xBEEFFACEu) return fail(err, n, "compiled program: not the known container");
    const uint32_t count = rd32(head + 16), bytes = rd32(head + 20);
    if (bytes > kMaxCommandBytes || bytes > st.st_size - kHeader) return fail(err, n, "compiled program: command area outside the file");
    cmds = malloc((size_t)bytes + 1);
    p->t = calloc(kAHWMaxTensors, sizeof *p->t);
    int rc = !cmds || !p->t ? fail(err, n, "out of memory") : pread(fd, cmds, bytes, kHeader) != (ssize_t)bytes ? fail(err, n, "compiled program: short read") : 0;
    uint32_t at = 0;
    for (uint32_t i = 0; !rc && i < count; i++) {
        if (bytes - at < 8) { rc = fail(err, n, "compiled program: command %u outside the command area", i); break; }
        const uint32_t kind = rd32(cmds + at), size = rd32(cmds + at + 4);
        if (size < 8 || size > bytes - at) { rc = fail(err, n, "compiled program: command %u of %u bytes", i, size); break; }
        if (kind == kCommandThread && size >= 12 && rd32(cmds + at + 8) == kFlavorTensor) rc = tensor(cmds + at, size, p, err, n);
        at += size;
    }
    free(cmds);
    int outputs = 0;
    for (int i = 0; i < p->count; i++) outputs += p->t[i].output;
    if (!rc && !outputs) rc = fail(err, n, "compiled program: no output description");
    if (rc) ahw_free(p);
    return rc;
}

void ahw_free(AHWProgram *p) { free(p->t); memset(p, 0, sizeof *p); }

int ahw_check_procedures(const AHWProgram *p, char *err, size_t n)
{
    if (p->procedures < 1 || p->procedures > kAHWMaxProcedures) return fail(err, n, "%d procedures", p->procedures);
    for (int i = 0; i < p->count; i++) {
        const AHWTensor *t = &p->t[i];
        int first = 1;
        for (int k = 0; k < i && first; k++) first = strcmp(p->t[k].procedure, t->procedure) != 0;
        if (!first) continue;
        int in = 0, out = 0;
        for (int k = 0; k < p->count; k++) if (!strcmp(p->t[k].procedure, t->procedure)) { if (p->t[k].output) out++; else in++; }
        if (!in || !out) return fail(err, n, "procedure %.80s: %d inputs, %d outputs", t->procedure, in, out);
    }
    return 0;
}
