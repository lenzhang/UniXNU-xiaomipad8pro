// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "aneport.h"

#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>

#include "anemil.h"
#include "aneplist.h"

enum { kMaxSide = 1 << 20 };                       // a dimension; strides up to 2^40: no product below overflows
#define MAX_STRIDE (1ll << 40)
#define MAX_COUNT (1ll << 28)                      // elements of one tensor

static int fail(char *err, size_t n, const char *fmt, ...)
{
    if (err && n) { va_list ap; va_start(ap, fmt); vsnprintf(err, n, fmt, ap); va_end(ap); }
    return -1;
}

static int text(CFTypeRef v, char *out, size_t cap)
{
    char *s = cfstr(v);
    const size_t len = s ? strlen(s) : 0;
    int ok = len > 0 && len < cap;
    for (size_t i = 0; ok && i < len; i++) ok = (unsigned char)s[i] >= 0x20 && s[i] != 0x7f;     // the names go into logs and text files
    if (ok) memcpy(out, s, len + 1);
    free(s);
    return ok ? 0 : -1;
}

// ---- arithmetic

size_t ap_count(const APPort *p) { return (size_t)p->n * (size_t)p->c * (size_t)p->d * (size_t)p->h * (size_t)p->w; }
size_t ap_net_count(const APPort *p) { return p->net_c ? ap_count(p) / (size_t)p->c * (size_t)p->net_c : ap_count(p); }

static uint64_t row_at(const APPort *p, int n, int c, int d, int y)
{
    return (uint64_t)n * (uint64_t)p->batch + (uint64_t)(c / p->interleave) * (uint64_t)p->plane + (uint64_t)d * (uint64_t)p->depth +
           (uint64_t)y * (uint64_t)p->row + (uint64_t)(c % p->interleave) * (uint64_t)p->elem_bytes;
}

uint64_t ap_span(const APPort *p)
{
    const long long side[5] = {p->n, p->c, p->d, p->h, p->w}, stride[4] = {p->batch, p->plane, p->depth, p->row};
    long long count = 1;
    for (int i = 0; i < 5; i++) if (side[i] < 1 || side[i] > kMaxSide || (count *= side[i]) > MAX_COUNT) return 0;
    for (int i = 0; i < 4; i++) if (stride[i] < 0 || stride[i] > MAX_STRIDE) return 0;
    if (p->interleave < 1 || p->c % p->interleave) return 0;
    const long long row = (long long)p->w * p->interleave * p->elem_bytes;
    // Rows and planes must not run into each other; an axis of one element needs no stride.
    if (p->h > 1 && p->row < row) return 0;
    if (p->d > 1 && p->depth < p->row) return 0;
    if (p->c > p->interleave && p->plane < (p->h > 1 ? p->row : row)) return 0;
    if (p->n > 1 && p->batch < (p->h > 1 ? p->row : row)) return 0;
    return row_at(p, p->n - 1, p->c - 1, p->d - 1, p->h - 1) + (uint64_t)(p->w - 1) * (uint64_t)p->interleave * (uint64_t)p->elem_bytes + (uint64_t)p->elem_bytes;
}

uint64_t ap_surface(const APPort *p)
{
    const uint64_t planes = (uint64_t)p->plane * (uint64_t)(p->c / p->interleave), all = p->n > 1 ? (uint64_t)p->batch * (uint64_t)p->n : planes, span = ap_span(p);
    return all > span ? all : span;
}

void ap_blob_shape(const APPort *p, uint32_t b[4])
{
    b[0] = (uint32_t)(p->deep ? p->c : p->n); b[1] = (uint32_t)(p->deep ? p->d : p->net_c ? p->net_c : p->c); b[2] = (uint32_t)p->h; b[3] = (uint32_t)p->w;
}

int ap_set_shape(APPort *p, const uint32_t b[4], char *err, size_t n)
{
    for (int i = 0; i < 4; i++) if (b[i] < 1 || b[i] > kMaxSide) return fail(err, n, "output %.80s: shape %u x %u x %u x %u", p->name, b[0], b[1], b[2], b[3]);
    if (p->n) {
        uint32_t known[4];
        ap_blob_shape(p, known);
        return memcmp(known, b, sizeof known) ? fail(err, n, "output %.80s: shape %u x %u x %u x %u, not %u x %u x %u x %u", p->name, b[0], b[1], b[2], b[3], known[0], known[1], known[2], known[3]) : 0;
    }
    // Depth slices lie inside a channel's plane, channels inside a batch: the strides say how many there are of each. (A
    // depth stride that covers the whole batch is stated for tensors without a depth axis.)
    p->deep = p->depth > 0 && p->plane % p->depth == 0 && p->plane > 0 && p->batch % p->plane == 0 && p->batch / p->plane == b[0] && p->plane / p->depth == b[1];
    p->n = p->deep ? 1 : (int)b[0]; p->c = (int)(p->deep ? b[0] : b[1]); p->d = p->deep ? (int)b[1] : 1; p->h = (int)b[2]; p->w = (int)b[3];
    if (p->n > 1 && !p->batch) p->batch = p->plane * (p->c / p->interleave);
    if (ap_span(p)) return 0;
    p->n = 0;
    return fail(err, n, "output %.80s: shape %u x %u x %u x %u does not fit the stated surface", p->name, b[0], b[1], b[2], b[3]);
}

void ap_load(const APPort *p, const void *surface, float *out)
{
    const size_t step = (size_t)p->interleave * (size_t)p->elem_bytes;
    for (int n = 0; n < p->n; n++) for (int c = 0; c < p->c; c++) for (int d = 0; d < p->d; d++) for (int y = 0; y < p->h; y++, out += p->w) {
        const uint8_t *row = (const uint8_t *)surface + row_at(p, n, c, d, y);
        if (p->elem_bytes == 1) for (int x = 0; x < p->w; x++) out[x] = (float)row[step * (size_t)x];
        else if (p->elem_bytes == 4) for (int x = 0; x < p->w; x++) memcpy(&out[x], row + step * (size_t)x, 4);
        else for (int x = 0; x < p->w; x++) { _Float16 v; memcpy(&v, row + step * (size_t)x, 2); out[x] = (float)v; }
    }
}

void ap_load_net(const APPort *p, const void *surface, float *out)
{
    if (!p->net_c) { ap_load(p, surface, out); return; }
    const size_t step = (size_t)p->interleave;
    for (int n = 0; n < p->n; n++) for (int k = 0; k < p->net_c; k++) for (int y = 0; y < p->h; y++, out += p->w) {
        for (int x = 0; x < p->w; x++) out[x] = p->bias[k];
        for (int c = 0; c < p->c; c++) {
            const uint8_t *row = (const uint8_t *)surface + row_at(p, n, c, 0, y);
            const float m = p->matrix[k][c];
            if (m != 0) for (int x = 0; x < p->w; x++) out[x] += m * (float)row[step * (size_t)x];
        }
    }
}

int ap_numbers(const APPort *p, const float *v)
{
    const size_t n = ap_count(p);
    size_t bad = 0;
    for (size_t i = 0; i < n; i++) bad += v[i] != v[i];
    return !bad;
}

// The engine's rule for outputs in whole numbers: the
// value in half precision, halves go up, clamped to the type's range.
static uint8_t byte_of(float v, float least, float most) { return v >= most ? (uint8_t)(int)most : v > least ? (uint8_t)(int)floor((double)v + 0.5) : (uint8_t)(int)least; }

void ap_store(const APPort *p, const float *in, void *surface)
{
    const size_t step = (size_t)p->interleave * (size_t)p->elem_bytes;
    const float least = p->below_zero ? -128 : 0, most = p->below_zero ? 127 : 255;
    for (int n = 0; n < p->n; n++) for (int c = 0; c < p->c; c++) for (int d = 0; d < p->d; d++) for (int y = 0; y < p->h; y++, in += p->w) {
        uint8_t *row = (uint8_t *)surface + row_at(p, n, c, d, y);
        if (p->elem_bytes == 1) for (int x = 0; x < p->w; x++) row[step * (size_t)x] = byte_of((float)(_Float16)(in[x] * p->steps), least, most);
        else if (p->elem_bytes == 4) for (int x = 0; x < p->w; x++) memcpy(row + step * (size_t)x, &in[x], 4);
        else for (int x = 0; x < p->w; x++) { const _Float16 v = (_Float16)in[x]; memcpy(row + step * (size_t)x, &v, 2); }
    }
}

// ---- the compiler's input

typedef struct {
    CFDictionaryRef net;                           // the one network
    CFArrayRef weights;
    const char *dir;
    const AGOpeners *openers;
    char *err;
    size_t errlen;
    // The units that read or make a value, by the name the file gives it (some names are replaced by a hash there).
    CFMutableDictionaryRef reader, original;       // name -> first unit that reads it; name -> the network's name for it
} Reader;

static void note(Reader *r, CFTypeRef name, CFTypeRef original, CFDictionaryRef unit)
{
    if (!name || CFGetTypeID(name) != CFStringGetTypeID()) return;
    if (unit && !CFDictionaryContainsKey(r->reader, name)) CFDictionarySetValue(r->reader, name, unit);
    if (original && CFGetTypeID(original) == CFStringGetTypeID()) CFDictionarySetValue(r->original, name, original);
}

static void index_unit(const void *key, const void *value, void *ctx)
{
    (void)key;
    Reader *r = ctx;
    if (CFGetTypeID(value) != CFDictionaryGetTypeID()) return;
    CFTypeRef from = dget(value, "Bottom"), plain = dget(value, "UnescapedBottom");
    note(r, dget(value, "Name"), dget(value, "UnescapedName"), NULL);
    if (!from) return;
    if (CFGetTypeID(from) != CFArrayGetTypeID()) { note(r, from, plain, value); return; }
    const int listed = plain && CFGetTypeID(plain) == CFArrayGetTypeID() && CFArrayGetCount(plain) == CFArrayGetCount(from);
    for (CFIndex i = 0; i < CFArrayGetCount(from); i++) note(r, CFArrayGetValueAtIndex(from, i), listed ? CFArrayGetValueAtIndex(plain, i) : NULL, value);
}

// count float16 values or raw bytes of a weight file.
static int weight_bytes(Reader *r, long long index, long long offset, void *out, size_t len)
{
    CFTypeRef named = r->weights && index >= 0 && index < CFArrayGetCount(r->weights) ? CFArrayGetValueAtIndex(r->weights, (CFIndex)index) : NULL;
    char *path = cfstr(named);
    const int fd = path && offset >= 0 ? r->openers->weights(r->openers->ctx, r->dir, path) : -1;
    const int ok = fd >= 0 && pread(fd, out, len, (off_t)offset) == (ssize_t)len;
    if (fd >= 0) close(fd);
    free(path);
    return ok ? 0 : -1;
}

static CFDictionaryRef next_unit(const Reader *r, CFStringRef value) { return CFDictionaryGetValue(r->reader, value); }

// The units behind an 8-bit input, up to where the network's own first layer reads: an optional scale by one, a 1 x 1
// convolution, a bias. Any other form is refused.
static int pixel_matrix(Reader *r, APPort *p, CFStringRef name)
{
    long long v, index, offset, bias_index, bias_offset, bias_count;
    CFDictionaryRef u = next_unit(r, name), par = u ? dget_type(u, "Params", CFDictionaryGetTypeID()) : NULL;
    if (u && par && dstr_is(u, "Type", "GOC") && dint(par, "ScaleScalar", &v)) {
        CFTypeRef out = dget_type(u, "Name", CFStringGetTypeID());
        if (v != 0x3c00 || CFDictionaryGetCount(par) != 1 || !out) return fail(r->err, r->errlen, "input %.80s: scaled pixels", p->name);
        u = next_unit(r, out);
        par = u ? dget_type(u, "Params", CFDictionaryGetTypeID()) : NULL;
    }
    CFTypeRef made = u ? dget_type(u, "Name", CFStringGetTypeID()) : NULL;
    CFDictionaryRef after = made ? next_unit(r, made) : NULL, group = after ? dget_type(after, "Params", CFDictionaryGetTypeID()) : NULL;
    group = group && CFDictionaryGetCount(group) == 1 ? dget_type(group, "BiasScaleGroupData", CFDictionaryGetTypeID()) : NULL;
    long long kh = 0, kw = 0, cout = 0;
    if (!par || !group || !dstr_is(u, "Type", "Conv") || !dstr_is(after, "Type", "GOC") || !dstr_is(par, "KernelType", "Float16") || !dint(par, "KernelHeight", &kh) ||
        !dint(par, "KernelWidth", &kw) || kh != 1 || kw != 1 || !dint(u, "OutputChannels", &cout) || cout < 1 || cout > kAPMaxPixel || p->c > kAPMaxPixel || p->d != 1 ||
        dget(par, "Groups") || dget(par, "KernelScaleScalar") || dget(par, "KernelBiasScalar") || !dint(par, "KernelIndex", &index) || !dint(par, "KernelOffset", &offset) ||
        CFDictionaryGetCount(group) != 4 || !dstr_is(group, "BiasType", "Float16") || !dint(group, "BiasIndex", &bias_index) || !dint(group, "BiasOffset", &bias_offset) ||
        !dint(group, "BiasCount", &bias_count) || bias_count != cout)
        return fail(r->err, r->errlen, "input %.80s: pixels without the known colour matrix", p->name);
    const int cells = (int)cout * p->c, sparse = dstr_is(par, "KernelMode", "Sparse");
    uint8_t mask[2] = {0xff, 0xff};
    int used = 0;
    if (sparse) {
        long long mi, mo;
        if (!dint(par, "KernelMaskIndex", &mi) || !dint(par, "KernelMaskByteOffset", &mo) || weight_bytes(r, mi, mo, mask, 2)) return fail(r->err, r->errlen, "input %.80s: colour matrix mask", p->name);
    } else if (!dstr_is(par, "KernelMode", "Dense")) return fail(r->err, r->errlen, "input %.80s: colour matrix form", p->name);
    for (int i = 0; i < cells; i++) used += mask[i / 8] >> (i % 8) & 1;
    if (sparse && (!dint(par, "KernelCoeffCount", &v) || v != used)) return fail(r->err, r->errlen, "input %.80s: colour matrix mask", p->name);
    _Float16 k[kAPMaxPixel * kAPMaxPixel], b[kAPMaxPixel];
    if (!used || weight_bytes(r, index, offset, k, (size_t)used * 2) || weight_bytes(r, bias_index, bias_offset, b, (size_t)cout * 2))
        return fail(r->err, r->errlen, "input %.80s: colour matrix not readable", p->name);
    for (int i = 0, at = 0; i < cells; i++) p->matrix[i / p->c][i % p->c] = mask[i / 8] >> (i % 8) & 1 ? (float)k[at++] : 0;
    for (int i = 0; i < cout; i++) p->bias[i] = (float)b[i];
    p->net_c = (int)cout;
    return 0;
}

// One of the numbers a port states; absent: 0.
static long long number(CFDictionaryRef d, const char *side, const char *what)
{
    char key[64];
    long long v = 0;
    snprintf(key, sizeof key, "%s%s", side, what);
    return dint(d, key, &v) && v >= 0 && v <= MAX_STRIDE ? v : 0;
}

static int read_port(Reader *r, CFDictionaryRef d, CFStringRef name, CFTypeRef original, int output, APPort *p)
{
    const char *const side = output ? "Output" : "Input";
    char key[32], *type;
    memset(p, 0, sizeof *p);
    p->output = output;
    if (text(name, p->name, sizeof p->name) || text(original ? original : name, p->blob, sizeof p->blob)) return fail(r->err, r->errlen, "name of a tensor");
    char *context = strstr(p->blob, "_ctx_tx_");          // the compiler's mark for "under this configuration", not part of the network's name
    if (context && context != p->blob) *context = 0;
    snprintf(key, sizeof key, "%s4CCFormat", side);
    if (dget(d, key)) return fail(r->err, r->errlen, "%s %.80s: picture planes", output ? "output" : "input", p->name);
    snprintf(key, sizeof key, "%sType", side);
    type = cfstr(dget(d, key));
    p->below_zero = output && type && !strcmp(type, "Int8");
    p->elem_bytes = !type ? 0 : !strcmp(type, "Float16") ? 2 : !strcmp(type, "UInt8") || p->below_zero ? 1 : 0;
    if (!p->elem_bytes) fail(r->err, r->errlen, "%s %.80s: element type %.20s", output ? "output" : "input", p->name, type ? type : "not stated");
    free(type);
    if (!p->elem_bytes) return -1;
    const long long interleave = number(d, side, "Interleave");
    p->interleave = interleave >= 1 && interleave <= kMaxSide ? (int)interleave : 1;
    p->row = number(d, side, "RowStride"); p->plane = number(d, side, "PlaneStride"); p->depth = number(d, side, "DepthStride"); p->batch = number(d, side, "BatchStride");
    if (output) return 0;
    const long long dim[5] = {number(d, "", "BatchSize"), number(d, side, "Channels"), number(d, side, "Depth"), number(d, side, "Height"), number(d, side, "Width")};
    int *const to[5] = {&p->n, &p->c, &p->d, &p->h, &p->w};
    for (int i = 0; i < 5; i++) {
        const long long v = dim[i] || (i != 0 && i != 2) ? dim[i] : 1;                    // batch and depth are only stated when there is one
        if (v < 1 || v > kMaxSide) return fail(r->err, r->errlen, "input %.80s: shape", p->name);
        *to[i] = (int)v;
    }
    p->deep = dim[2] > 0 && p->depth > 0 && p->depth * p->d == p->plane;                  // see ap_set_shape
    if (p->n > 1 && !p->batch) p->batch = p->plane * (p->c / p->interleave);
    if (p->n > 1 && p->d > 1) return fail(r->err, r->errlen, "input %.80s: batch and depth", p->name);
    if (!ap_span(p)) return fail(r->err, r->errlen, "input %.80s: no usable surface strides", p->name);
    return p->elem_bytes == 1 ? pixel_matrix(r, p, name) : 0;
}

static int by_side_and_name(const void *a, const void *b)
{
    const APPort *p = a, *q = b;
    return p->output != q->output ? p->output - q->output : strcmp(p->name, q->name);
}

// The symbols' order. The compiler's input may list a tensor more than once with the same description; the engine has it once.
static int finish(APProcedure *q, char *err, size_t n)
{
    const int all = q->n_in + q->n_out;
    int kept = 0;
    qsort(q->port, (size_t)all, sizeof *q->port, by_side_and_name);
    for (int i = 0; i < all; i++) {
        APPort *p = &q->port[i];
        if (kept && !by_side_and_name(&q->port[kept - 1], p)) {
            if (memcmp(&q->port[kept - 1], p, sizeof *p)) return fail(err, n, "two tensors named %.80s", p->name);
            *(p->output ? &q->n_out : &q->n_in) -= 1;
        } else q->port[kept++] = *p;
    }
    return 0;
}

// The ports of one procedure: lists of descriptions (ProcedureList), or lists of names into the network.
static int read_procedure(Reader *r, APProcedure *q, CFArrayRef in, CFArrayRef out, int named)
{
    const CFIndex n_in = in ? CFArrayGetCount(in) : 0, n_out = out ? CFArrayGetCount(out) : 0;
    if (n_in < 1 || n_out < 1 || n_in + n_out > kAPMaxPorts) return fail(r->err, r->errlen, "%ld inputs, %ld outputs", (long)n_in, (long)n_out);
    q->port = calloc((size_t)(n_in + n_out), sizeof *q->port);
    if (!q->port) return fail(r->err, r->errlen, "out of memory");
    q->n_in = (int)n_in; q->n_out = (int)n_out;
    for (CFIndex i = 0; i < n_in + n_out; i++) {
        const int output = i >= n_in;
        CFTypeRef e = CFArrayGetValueAtIndex(output ? out : in, output ? i - n_in : i), name = e, plain = NULL, d = e;
        if (named) {
            d = CFGetTypeID(e) == CFStringGetTypeID() ? CFDictionaryGetValue(r->net, e) : NULL;
            // An input is known by the units that read it, an output by the unit it names.
            CFTypeRef value = output && d && CFGetTypeID(d) == CFDictionaryGetTypeID() ? dget(d, "Bottom") : e;
            if (value && CFGetTypeID(value) == CFStringGetTypeID() && !(plain = CFDictionaryGetValue(r->original, value))) plain = value;
        } else if (CFGetTypeID(e) == CFDictionaryGetTypeID()) {
            name = dget(e, output ? "OutputName" : "InputName");
            plain = dget(e, output ? "OutputNameUnescaped" : "InputNameUnescaped");
        }
        if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID() || !name || CFGetTypeID(name) != CFStringGetTypeID()) return fail(r->err, r->errlen, "description of tensor %ld", (long)i);
        if (read_port(r, d, name, plain, output, &q->port[i])) return -1;
    }
    return finish(q, r->err, r->errlen);
}

// A chain: one procedure whose operations run one after the other, each a network of the list, and a BindingList that says
// which value of an earlier one a later one reads. The compiler makes it by cutting one network file in pieces (VisionCore's
// detector_print_mixed26 on 27.3), so our cut of that file between the client's tensors computes all of them in one run:
// when every value that is handed over keeps its name, from an earlier piece to a later one. 0 when that holds, else -1.
enum { kMaxOperations = 16, kMaxBindings = 4096 };
static int operation(char name[][80], CFIndex n, CFTypeRef d)
{
    char own[80];
    if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID() || text(dget(d, "OperationName"), own, sizeof own)) return -1;
    for (int i = 0; i < n; i++) if (!strcmp(name[i], own)) return i;
    return -1;
}
static CFDictionaryRef unit_of(CFDictionaryRef net, CFTypeRef name)
{
    CFTypeRef u = name ? CFDictionaryGetValue(net, name) : NULL;
    return u && CFGetTypeID(u) == CFDictionaryGetTypeID() ? u : NULL;
}
static int reads(CFDictionaryRef unit, CFTypeRef value)
{
    CFTypeRef from = dget(unit, "Bottom");
    if (!from || CFGetTypeID(from) != CFArrayGetTypeID()) return from && CFEqual(from, value);
    return CFArrayContainsValue(from, CFRangeMake(0, CFArrayGetCount(from)), value);
}
static int read_chain(Reader *r, CFDictionaryRef top, CFDictionaryRef d, CFArrayRef ops)
{
    const CFIndex n = CFArrayGetCount(ops);
    char name[kMaxOperations][80];
    CFDictionaryRef net[kMaxOperations];
    if (n > kMaxOperations) return fail(r->err, r->errlen, "a chain of %ld operations", (long)n);
    for (CFIndex i = 0; i < n; i++) {
        CFTypeRef op = CFArrayGetValueAtIndex(ops, i), of = CFGetTypeID(op) == CFDictionaryGetTypeID() ? dget_type(op, "NetworkName", CFStringGetTypeID()) : NULL;
        net[i] = unit_of(top, of);
        if (!net[i] || operation(name, i, op) >= 0 || text(dget(op, "OperationName"), name[i], sizeof name[i])) return fail(r->err, r->errlen, "a chain: operation %ld", (long)i);
    }
    // The client's inputs feed the first one (the pixel rules read its units); its outputs may be any one's.
    for (int side = 0; side < 2; side++) {
        CFArrayRef list = dget_type(d, side ? "OutputList" : "InputList", CFArrayGetTypeID());
        for (CFIndex i = 0; list && i < CFArrayGetCount(list); i++) {
            const int at = operation(name, n, CFArrayGetValueAtIndex(list, i));
            if (at < 0 || (!side && at)) return fail(r->err, r->errlen, "a chain: %s %ld belongs to %s operation", side ? "output" : "input", (long)i, at < 0 ? "no" : "a later");
        }
    }
    CFArrayRef list = dget_type(d, "BindingList", CFArrayGetTypeID());
    const CFIndex bindings = list ? CFArrayGetCount(list) : 0;
    unsigned fed = 1;
    if (bindings > kMaxBindings) return fail(r->err, r->errlen, "a chain of %ld bindings", (long)bindings);
    for (CFIndex i = 0; i < bindings; i++) {
        CFTypeRef b = CFArrayGetValueAtIndex(list, i);
        CFDictionaryRef from = CFGetTypeID(b) == CFDictionaryGetTypeID() ? dget_type(b, "BindingBottom", CFDictionaryGetTypeID()) : NULL;
        CFDictionaryRef into = from ? dget_type(b, "BindingTop", CFDictionaryGetTypeID()) : NULL;
        const int a = operation(name, n, from), z = operation(name, n, into);
        if (a < 0 || z < 0 || a >= z) return fail(r->err, r->errlen, "a chain: binding %ld is not from an earlier operation to a later one", (long)i);
        CFTypeRef value = dget_type(from, "Name", CFStringGetTypeID()), read = dget_type(into, "Bottom", CFStringGetTypeID());
        CFDictionaryRef reader = unit_of(net[z], dget_type(into, "Name", CFStringGetTypeID()));
        if (!read || !reader || !unit_of(net[a], value) || !CFEqual(value, read) || !reads(reader, value))
            return fail(r->err, r->errlen, "a chain: binding %ld hands over a value under another name", (long)i);
        fed |= 1u << z;
    }
    return fed == (1u << n) - 1 ? 0 : fail(r->err, r->errlen, "a chain: an operation that reads nothing of an earlier one");
}

static int read_net(Reader *r, CFPropertyListRef top, APProgram *p)
{
    CFArrayRef nets = CFGetTypeID(top) == CFDictionaryGetTypeID() ? dget_type(top, "Networks", CFArrayGetTypeID()) : NULL;
    if (!nets || CFArrayGetCount(nets) < 1) return fail(r->err, r->errlen, "no network in the compiler's input");
    CFTypeRef list = dget(top, "ProcedureList"), name = CFArrayGetValueAtIndex(nets, 0);
    CFTypeRef only = list && CFGetTypeID(list) == CFArrayGetTypeID() && CFArrayGetCount(list) == 1 ? CFArrayGetValueAtIndex(list, 0) : NULL;
    CFArrayRef chain = only && CFGetTypeID(only) == CFDictionaryGetTypeID() ? dget_type(only, "OperationList", CFArrayGetTypeID()) : NULL;
    if (chain && CFArrayGetCount(chain) > 1) {
        if (read_chain(r, top, only, chain)) return -1;
        name = dget(CFArrayGetValueAtIndex(chain, 0), "NetworkName");
    } else if (chain = NULL, CFArrayGetCount(nets) != 1) return fail(r->err, r->errlen, "a program of %ld networks", (long)CFArrayGetCount(nets));
    CFTypeRef net = CFGetTypeID(name) == CFStringGetTypeID() ? CFDictionaryGetValue(top, name) : NULL;
    if (!net || CFGetTypeID(net) != CFDictionaryGetTypeID()) return fail(r->err, r->errlen, "network not in the compiler's input");
    r->net = net;
    r->weights = dget_type(net, "Weights", CFArrayGetTypeID());
    r->reader = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, NULL);
    r->original = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, NULL);
    if (!r->reader || !r->original) return fail(r->err, r->errlen, "out of memory");
    CFDictionaryApplyFunction(net, index_unit, r);
    const CFIndex n = !list ? 1 : CFGetTypeID(list) == CFArrayGetTypeID() ? CFArrayGetCount(list) : 0;
    if (n < 1 || n > kAPMaxProcedures) return fail(r->err, r->errlen, "%ld procedures", (long)n);
    if (!(p->proc = calloc((size_t)n, sizeof *p->proc))) return fail(r->err, r->errlen, "out of memory");
    p->n_proc = (int)n;
    if (!list) {
        if (text(name, p->proc[0].name, sizeof p->proc[0].name)) return fail(r->err, r->errlen, "name of the network");
        return read_procedure(r, &p->proc[0], dget_type(net, "Inputs", CFArrayGetTypeID()), dget_type(net, "Outputs", CFArrayGetTypeID()), 1);
    }
    for (CFIndex i = 0; i < n; i++) {
        APProcedure *q = &p->proc[i];
        CFTypeRef d = CFArrayGetValueAtIndex(list, i), ops = CFGetTypeID(d) == CFDictionaryGetTypeID() ? dget_type(d, "OperationList", CFArrayGetTypeID()) : NULL;
        if (!ops || (!chain && CFArrayGetCount(ops) != 1) || text(dget(d, "Name"), q->name, sizeof q->name)) return fail(r->err, r->errlen, "procedure %ld", (long)i);
        const char *config = strchr(q->name, '@');
        if (config && strcmp(config + 1, "default")) snprintf(q->config, sizeof q->config, "%s", config + 1);
        if (read_procedure(r, q, dget_type(d, "InputList", CFArrayGetTypeID()), dget_type(d, "OutputList", CFArrayGetTypeID()), 0)) return -1;
        for (CFIndex k = 0; k < i; k++) if (!strcmp(p->proc[k].name, q->name)) return fail(r->err, r->errlen, "two procedures named %.80s", q->name);
        // One cut of the network serves all configurations.
        if (q->n_in != p->proc[0].n_in || q->n_out != p->proc[0].n_out) return fail(r->err, r->errlen, "configurations with different tensors");
        for (int k = 0; k < q->n_in + q->n_out; k++) if (strcmp(q->port[k].blob, p->proc[0].port[k].blob)) return fail(r->err, r->errlen, "configurations with different tensors");
    }
    return 0;
}

// A tensor of a compiled file's descriptors: its name for the network is the program's without the "@output".
static int port_of(const AHWTensor *a, APPort *o, char *err, size_t n)
{
    *o = (APPort){.output = a->output, .elem_bytes = a->type, .n = a->n, .c = a->c, .d = 1, .h = a->h, .w = a->w, .interleave = a->interleave,
                  .batch = a->batch, .plane = a->plane, .row = a->row};
    snprintf(o->name, sizeof o->name, "%s", a->name);
    snprintf(o->blob, sizeof o->blob, "%s", a->name);
    char *end = a->output ? strrchr(o->blob, '@') : NULL;
    if (end) *end = 0;
    if (!ap_span(o)) return fail(err, n, "tensor %.80s: no usable surface strides", o->name);
    if (a->type == kAHWUInt8 && a->output) return fail(err, n, "output %.80s: 8-bit elements", o->name);
    return 0;
}

// One APProcedure per procedure of the table, in the order the compiled file has them (the table keeps it).
static int read_table(const char *path, APProgram *p, char *err, size_t n)
{
    AHWProgram t;
    if (ag_read_table(path, p->model, sizeof p->model, &t, err, n)) return -1;
    int rc = 0;
    if (t.procedures < 1 || t.procedures > kAPMaxProcedures) rc = fail(err, n, "%d procedures", t.procedures);
    if (!rc && !(p->proc = calloc((size_t)t.procedures, sizeof *p->proc))) rc = fail(err, n, "out of memory");
    p->is_mil = 1; p->n_proc = rc ? 0 : t.procedures;
    int *count = !rc ? calloc((size_t)t.procedures, sizeof *count) : NULL, used = 0;
    if (!rc && !count) rc = fail(err, n, "out of memory");
    for (int i = 0; !rc && i < t.count; i++) {
        int k = 0;
        while (k < used && strcmp(p->proc[k].name, t.t[i].procedure)) k++;
        if (k == used) {
            if (k == t.procedures) { rc = fail(err, n, "more procedures in the table than it states"); break; }
            snprintf(p->proc[k].name, sizeof p->proc[k].name, "%s", t.t[i].procedure);
            used++;
        }
        count[k]++;
    }
    for (int k = 0; !rc && k < used; k++) {
        if (count[k] > kAPMaxPorts) { rc = fail(err, n, "procedure %.80s: %d tensors", p->proc[k].name, count[k]); break; }
        if (!(p->proc[k].port = calloc((size_t)count[k], sizeof *p->proc[k].port))) rc = fail(err, n, "out of memory");
    }
    for (int i = 0; !rc && i < t.count; i++) {
        int k = 0;
        while (k < used && strcmp(p->proc[k].name, t.t[i].procedure)) k++;
        APProcedure *q = &p->proc[k];
        const AHWTensor *a = &t.t[i];
        rc = port_of(a, &q->port[q->n_in + q->n_out], err, n);
        *(a->output ? &q->n_out : &q->n_in) += 1;
    }
    for (int k = 0; !rc && k < used; k++) {
        APProcedure *q = &p->proc[k];
        if (!q->n_in || !q->n_out) rc = fail(err, n, "procedure %.80s: %d inputs, %d outputs", q->name, q->n_in, q->n_out);
        else rc = finish(q, err, n);
    }
    if (!rc && used != t.procedures) rc = fail(err, n, "%d procedures in the table, %d named", t.procedures, used);
    free(count);
    ahw_free(&t);
    return rc;
}

// ---- a program compiled ahead of time

static int open_in(const AGOpeners *o, const char *folder, const char *rel)
{
    char path[1500];
    if (o && o->model) return o->model(o->ctx, folder, rel);
    return snprintf(path, sizeof path, "%s/%s", folder, rel) < (int)sizeof path ? open(path, O_RDONLY | O_CLOEXEC) : -1;
}

// The network a compiled file was made of, in its folder: S.hwx -> S.net, else without the chip class before ".espresso"
// (X.H16.espresso.hwx -> X.espresso.net). 0 with the network's path in net, or -1.
// H, digits, letters or none: the device class in a compiled file's name (H16, H18G). Every file of the 27.3 image that
// the second rule below pairs has one there (H13 to H18: the frame enhancers, FRC's GridNet pyrlite; DESIGN-helper-kit14 A.3).
static int class_tag(const char *s, size_t len)
{
    size_t i = 1;
    if (len < 2 || s[0] != 'H') return 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') i++;
    if (i == 1) return 0;
    while (i < len && ((s[i] >= 'A' && s[i] <= 'Z') || (s[i] >= 'a' && s[i] <= 'z'))) i++;
    return i == len;
}

static int network_beside(const AGOpeners *o, const char *folder, const char *base, char *net, size_t len)
{
    static const char hwx[] = ".hwx", tail[] = ".espresso.hwx";
    const size_t n = strlen(base), t = sizeof tail - 1;
    char name[300];
    if (n <= sizeof hwx - 1 || n >= sizeof name - 8 || strcmp(base + n - (sizeof hwx - 1), hwx)) return -1;
    for (int k = 0; k < 2; k++) {
        if (k == 0) snprintf(name, sizeof name, "%.*s.net", (int)(n - (sizeof hwx - 1)), base);
        else {
            size_t dot = n > t && !strcmp(base + n - t, tail) ? n - t : 0;
            const size_t end = dot;
            while (dot > 0 && base[dot - 1] != '.') dot--;
            if (dot < 2 || !class_tag(base + dot, end - dot)) return -1;
            snprintf(name, sizeof name, "%.*s.espresso.net", (int)(dot - 1), base);
        }
        const int fd = open_in(o, folder, name);
        if (fd < 0) continue;
        close(fd);
        return snprintf(net, len, "%s/%s", folder, name) < (int)len ? 0 : -1;
    }
    return -1;
}

// One procedure for each the descriptors name, in their order, with the same tensors in each. Only float elements: an
// 8-bit input is a picture whose conversion into the network's values only the compiled program knows.
static int from_compiled(const AHWProgram *t, APProgram *p, char *err, size_t n)
{
    if (t->procedures < 1 || t->procedures > kAPMaxProcedures) return fail(err, n, "%d procedures", t->procedures);
    if (!(p->proc = calloc((size_t)t->procedures, sizeof *p->proc))) return fail(err, n, "out of memory");
    for (int i = 0; i < t->count; i++) {
        const AHWTensor *a = &t->t[i];
        int k = 0;
        while (k < p->n_proc && strcmp(p->proc[k].name, a->procedure)) k++;
        APProcedure *q = &p->proc[k];
        if (k == p->n_proc) {
            if (k == t->procedures || !(q->port = calloc((size_t)t->count, sizeof *q->port))) return fail(err, n, "out of memory");
            p->n_proc++;
            snprintf(q->name, sizeof q->name, "%s", a->procedure);
            const char *config = strchr(q->name, '@');
            if (config && strcmp(config + 1, "default")) snprintf(q->config, sizeof q->config, "%s", config + 1);
        }
        if (a->type == kAHWUInt8 && !a->output) return fail(err, n, "input %.80s: 8-bit picture input, its conversion is only in the compiled program", a->name);
        if (port_of(a, &q->port[q->n_in + q->n_out], err, n)) return -1;
        *(a->output ? &q->n_out : &q->n_in) += 1;
    }
    for (int k = 0; k < p->n_proc; k++) {
        APProcedure *q = &p->proc[k];
        if (!q->n_in || !q->n_out) return fail(err, n, "procedure %.80s: %d inputs, %d outputs", q->name, q->n_in, q->n_out);
        if (finish(q, err, n)) return -1;
        int same = q->n_in == p->proc[0].n_in && q->n_out == p->proc[0].n_out;          // one cut of the network serves all
        for (int i = 0; same && i < q->n_in + q->n_out; i++) same = !strcmp(q->port[i].blob, p->proc[0].port[i].blob);
        if (!same) return fail(err, n, "configurations with different tensors");
    }
    return 0;
}

int ap_read_compiled(const char *file, const AGOpeners *o, APProgram *p, char *net, size_t net_len, char *err, size_t n)
{
    char folder[1100];
    const char *slash = strrchr(file, '/');
    memset(p, 0, sizeof *p);
    if (net_len) net[0] = 0;
    if (!slash || slash == file || (size_t)(slash - file) >= sizeof folder) return fail(err, n, "the compiled file's path");
    snprintf(folder, sizeof folder, "%.*s", (int)(slash - file), file);
    if (network_beside(o, folder, slash + 1, net, net_len)) return fail(err, n, "no network beside it to read");
    const int fd = open_in(o, folder, slash + 1);
    if (fd < 0) return fail(err, n, "the compiled file is not readable for the program's client");
    AHWProgram t;
    int rc = ahw_read(fd, &t, err, n);
    close(fd);
    if (!rc) { rc = from_compiled(&t, p, err, n); ahw_free(&t); }
    if (rc) ap_free(p);
    return rc;
}

int ap_read(const char *dir, const AGOpeners *openers, APProgram *p, char *err, size_t n)
{
    char path[1800];
    memset(p, 0, sizeof *p);
    if (snprintf(path, sizeof path, "%s/net.plist", dir) >= (int)sizeof path) return fail(err, n, "path too long");
    int rc;
    if (access(path, F_OK)) {
        snprintf(path, sizeof path, "%s/%s", dir, kAGTableName);
        rc = read_table(path, p, err, n);
    } else {
        Reader r = {.dir = dir, .openers = openers, .err = err, .errlen = n};
        CFPropertyListRef top = plist_read(path);
        rc = top ? read_net(&r, top, p) : fail(err, n, "the compiler's input is not readable");
        if (r.reader) CFRelease(r.reader);
        if (r.original) CFRelease(r.original);
        if (top) CFRelease(top);
    }
    if (rc) ap_free(p);
    return rc;
}

void ap_free(APProgram *p)
{
    for (int i = 0; p->proc && i < p->n_proc; i++) free(p->proc[i].port);
    free(p->proc);
    memset(p, 0, sizeof *p);
}
