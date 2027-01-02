// SPDX-License-Identifier: BSD-2-Clause-Patent
// The text is Apple's MIL, as Core ML's compiler writes it into <model>.mlmodelc/model.mil: one or more functions
// (each procedure selects one by its name, see func_for) in static single assignment form. Two spellings are read:
// program(1.0) wraps every literal in a tensor type, later versions write scalars bare. Large constants sit in a weight
// file (blob storage version 2: a 64-byte record at the stated offset with the marker, the element type, the byte count
// and the offset of the values). A function's FlexibleShapeInformation names its default and enumerated input shapes.
//
// Every value has its logical shape (any rank). The executor's units work on [channel, height, width]; since both are
// row-major, a value is given to a unit in any three-way grouping of its dimensions, with a Reshape unit when the
// grouping changes. Operations that only rename dimensions (reshape, squeeze, expand_dims, casts between float types)
// therefore make no unit of their own.
#include "anemil.h"

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "anecache.h"
#include "anegraph_internal.h"

enum { kRank = 8, kMaxText = 64 << 20, kMaxDepth = 32, kMaxOps = 100000, kMaxBuilt = 400000 };

typedef struct { const char *p; int n; } Str;
typedef enum { tOther, tString, tBool, tInt8, tUInt8, tInt16, tUInt16, tInt32, tUInt64, tFloat16, tFloat32 } DType;
typedef struct { DType t; int rank; long long d[kRank]; } Type;          // a dimension of -1 is not fixed

typedef struct { Type type; const char *text; Str blob; long long off; } Lit;   // text: after the bracket; or a place in the weight file
typedef enum { aOther, aRef, aLit, aTuple } AKind;
typedef struct Arg { Str name; AKind kind; Str ref; Lit lit; struct Arg *item; int n_items; } Arg;
typedef struct { Str name, text; Arg *arg; int n_args, first_out, n_out, needed; } Op;      // text: the whole statement

// A value while units are made: a unit's output (node >= 0), or numbers known now (data).
typedef struct { int rank; long long d[kRank]; int node; float *data; } SV;
typedef struct { Str name, declared; Type type; int op; const Arg *lit; SV sv; int bound, needed; } Val;     // op -1: a function input

typedef struct Block { struct Block *next; } Block;
typedef struct Func {
    Str name;                              // the function's name in the model text
    const char *start;                     // at "func"
    const char *after_name;                // right after the name
    const char *inputs;                    // at '(' of the inputs
    Str attrs;                             // [] after the inputs, or empty
    Op *op; int n_op;
    Val *val; int n_val;
    ANNames number;
    struct Func *next;
} Func;
typedef struct {
    jmp_buf out;
    char *err; size_t errlen;
    const char *text, *at, *end;
    const char *body;                      // at the program's '{', before its functions
    Func *funcs, **func_tail;              // all functions, in the file's order
    Func *func;                            // the one selected for the work
    const char *inputs;                    // the bracket that opens the selected function's inputs
    Block *keep, *temp;                    // memory for the whole load / for one operation
    Op *op; int n_op, cap_op;
    Val *val; int n_val, cap_val;
    ANNames number;                        // of a name in val[]
    const char *bundle;
    const AGOpeners *openers;
    struct { Str name; int fd; long long size; } file[kMaxWeightFiles];
    int n_file;
    long long budget;                      // constant elements still allowed
    Unit *u; int n_u, cap_u;               // in the order made; put into the graph's order at the end
    int *final;
    AGGraph *g;
    char where[96];                        // what is being translated, for the units' names
    int serial;
} B;

__attribute__((noreturn, format(printf, 2, 3))) static void die(B *b, const char *fmt, ...)
{
    if (b->err && b->errlen) { va_list ap; va_start(ap, fmt); vsnprintf(b->err, b->errlen, fmt, ap); va_end(ap); }
    longjmp(b->out, 1);
}

static void *take(B *b, Block **list, size_t n)
{
    Block *k = calloc(1, sizeof *k + 8 + n);
    if (!k) die(b, "out of memory");
    k->next = *list; *list = k;
    return (char *)k + 16;                 // malloc's alignment is kept
}
static void drop(Block **list) { while (*list) { Block *k = *list; *list = k->next; free(k); } }
static void *grow(B *b, void *p, int n, int *cap, size_t size, int limit)
{
    if (n < *cap) return p;
    if (n >= limit) die(b, "more than %d elements in the model text", limit);
    const int want = *cap ? *cap * 2 : 256;
    void *q = realloc(p, (size_t)want * size);
    if (!q) die(b, "out of memory");
    *cap = want;
    return q;
}

static int is(Str s, const char *lit) { return s.n == (int)strlen(lit) && !memcmp(s.p, lit, (size_t)s.n); }
static Str str(const char *s) { return (Str){s, (int)strlen(s)}; }
static int same(Str a, Str b) { return a.n == b.n && !memcmp(a.p, b.p, (size_t)a.n); }

// ---- text

static int line_of(const B *b) { int l = 1; for (const char *p = b->text; p < b->at; p++) l += *p == '\n'; return l; }
__attribute__((noreturn)) static void bad(B *b, const char *what) { die(b, "model.mil line %d: %s", line_of(b), what); }
static void space(B *b)
{
    for (;;) {
        while (*b->at == ' ' || *b->at == '\t' || *b->at == '\n' || *b->at == '\r') b->at++;
        if (b->at[0] != '/' || b->at[1] != '/') return;
        while (*b->at && *b->at != '\n') b->at++;
    }
}
static int peek(B *b) { space(b); return *b->at; }
static int accept(B *b, char c) { if (peek(b) != c) return 0; b->at++; return 1; }
static void expect(B *b, char c) { if (!accept(b, c)) { char m[24]; snprintf(m, sizeof m, "expected '%c'", c); bad(b, m); } }
static int word_char(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.'; }
static Str word(B *b)
{
    space(b);
    Str s = {b->at, 0};
    while (word_char(*b->at)) b->at++;
    const ptrdiff_t n = b->at - s.p;
    if (n < 1 || n > 1000) bad(b, "expected a name");
    s.n = (int)n;
    return s;
}
static void skip_string(B *b)
{
    b->at++;
    while (*b->at && *b->at != '"') { if (*b->at == '\\' && b->at[1]) b->at++; b->at++; }
    if (!*b->at) bad(b, "string without an end");
    b->at++;
}
// Skip to after the bracket that closes the one already passed.
static void skip_closed(B *b, char close)
{
    char want[kMaxDepth];
    int depth = 0;
    want[depth++] = close;
    while (depth) {
        const char c = *b->at;
        if (!c) bad(b, "bracket without an end");
        if (c == '"') { skip_string(b); continue; }
        b->at++;
        if (c == want[depth - 1]) { depth--; continue; }
        if (c == '(' || c == '[' || c == '{' || c == '<') {
            if (depth == kMaxDepth) bad(b, "brackets nested too deeply");
            want[depth++] = c == '(' ? ')' : c == '[' ? ']' : c == '{' ? '}' : '>';
        } else if (c == ')' || c == ']' || c == '}' || c == '>') bad(b, "bracket");
    }
}

static DType dtype(Str s)
{
    static const struct { const char *n; DType t; } known[] = {{"string", tString}, {"bool", tBool}, {"int8", tInt8}, {"uint8", tUInt8}, {"int16", tInt16}, {"uint16", tUInt16}, {"int32", tInt32},
        {"uint64", tUInt64}, {"fp16", tFloat16}, {"fp32", tFloat32}};
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++) if (is(s, known[i].n)) return known[i].t;
    return tOther;
}

static Type type_after(B *b, Str head)
{
    Type t = {0};
    if (!is(head, "tensor")) {
        t.t = dtype(head);
        if (accept(b, '<')) { skip_closed(b, '>'); t.t = tOther; }
        return t;
    }
    expect(b, '<');
    t.t = dtype(word(b));
    expect(b, ',');
    expect(b, '[');
    while (!accept(b, ']')) {
        if (t.rank == kRank) bad(b, "tensor of more than 8 dimensions");
        const int c = peek(b);
        if (c >= '0' && c <= '9') {
            char *end;
            errno = 0;
            t.d[t.rank] = strtoll(b->at, &end, 10);
            if (errno || t.d[t.rank] > INT_MAX) bad(b, "dimension");
            b->at = end;
        } else { t.d[t.rank] = -1; if (accept(b, '?')) {} else word(b); }
        t.rank++;
        if (!accept(b, ',') && peek(b) != ']') bad(b, "dimension list");
    }
    expect(b, '>');
    return t;
}

static long long elements(const Type *t)
{
    long long n = 1;
    for (int i = 0; i < t->rank; i++) { if (t->d[i] < 1 || n > kMaxElems / t->d[i]) return -1; n *= t->d[i]; }
    return n;
}

static Arg value(B *b, int depth);
static Arg *arguments(B *b, char close, int *n, int depth)
{
    Arg *list = NULL;
    int cap = 0, count = 0;
    while (!accept(b, close)) {
        if (count == cap) {
            Arg *more = take(b, &b->keep, (size_t)(cap ? cap * 2 : 8) * sizeof *more);
            if (count) memcpy(more, list, (size_t)count * sizeof *more);
            list = more; cap = cap ? cap * 2 : 8;
        }
        const Str name = word(b);
        expect(b, '=');
        list[count] = value(b, depth);
        list[count++].name = name;
        if (!accept(b, ',') && peek(b) != close) bad(b, "argument list");
    }
    *n = count;
    return list;
}

static Arg value(B *b, int depth)
{
    Arg a = {0};
    if (depth > kMaxDepth) bad(b, "values nested too deeply");
    const int c = peek(b);
    if (c == '"') { a.kind = aLit; a.lit.type.t = tString; a.lit.text = b->at; skip_string(b); return a; }
    if (c == '(') {
        int cap = 0;
        b->at++;
        a.kind = aTuple;
        while (!accept(b, ')')) {
            if (a.n_items == cap) {
                Arg *more = take(b, &b->keep, (size_t)(cap ? cap * 2 : 4) * sizeof *more);
                if (cap) memcpy(more, a.item, (size_t)cap * sizeof *more);
                a.item = more; cap = cap ? cap * 2 : 4;
            }
            a.item[a.n_items++] = value(b, depth + 1);
            if (!accept(b, ',') && peek(b) != ')') bad(b, "tuple");
        }
        return a;
    }
    if (c == '[' || c == '{') { b->at++; skip_closed(b, c == '[' ? ']' : '}'); return a; }
    if (c == '-' || c == '+') { b->at++; word(b); return a; }
    const Str head = word(b);
    const int next = peek(b);
    if ((head.p[0] >= '0' && head.p[0] <= '9') || is(head, "true") || is(head, "false")) return a;
    if (next != '<' && next != '(') { a.kind = aRef; a.ref = head; return a; }
    a.lit.type = type_after(b, head);
    expect(b, '(');
    a.kind = a.lit.type.t == tOther ? aOther : aLit;
    space(b);
    if (!strncmp(b->at, "BLOBFILE", 8) && !word_char(b->at[8])) {
        int n = 0;
        b->at += 8;
        expect(b, '(');
        const Arg *f = arguments(b, ')', &n, depth + 1), *path = NULL, *off = NULL;
        for (int i = 0; i < n; i++) { if (is(f[i].name, "path")) path = &f[i]; if (is(f[i].name, "offset")) off = &f[i]; }
        if (!path || path->kind != aLit || path->lit.type.t != tString || !path->lit.text || !off || off->kind != aLit || !off->lit.text) bad(b, "weight file reference");
        const char *p = path->lit.text;
        while (*p != '"') p++;                          // the parser has seen the closing quote
        const char *e = ++p;
        while (*e != '"') { if (*e == '\\') bad(b, "weight file path"); e++; }
        if (e - p > 1000) bad(b, "weight file path");
        a.lit.blob = (Str){p, (int)(e - p)};
        errno = 0;
        char *end;
        a.lit.off = strtoll(off->lit.text, &end, 10);
        if (errno || end == off->lit.text || a.lit.off < 0) bad(b, "weight file offset");
        expect(b, ')');
        return a;
    }
    a.lit.text = b->at;
    if (a.lit.type.t == tString) {                      // the quote has to be there: the readers above rely on it
        while (accept(b, '[')) {}
        if (peek(b) != '"') { a.kind = aOther; }
        b->at = a.lit.text;
    }
    skip_closed(b, ')');
    return a;
}

static Val *find(const B *b, Str name)
{
    const int i = an_get(&b->number, name.p, (size_t)name.n);
    return i < 0 ? NULL : &b->val[i];
}
static Str since(const B *b, const char *from) { return (Str){from, (int)(b->at - from)}; }      // the text is below 2^31 bytes
static void define(B *b, Str declared, Str name, Type type, int op)
{
    if (find(b, name)) die(b, "model.mil defines %.*s twice", name.n > 80 ? 80 : name.n, name.p);
    b->val = grow(b, b->val, b->n_val, &b->cap_val, sizeof *b->val, 4 * kMaxOps);
    b->val[b->n_val] = (Val){.name = name, .declared = declared, .type = type, .op = op, .sv = {.node = -1}, .bound = -1};
    if (an_put(&b->number, name.p, (size_t)name.n, b->n_val)) die(b, "out of memory");
    b->n_val++;
}

static void statement(B *b)
{
    const int first = b->n_val, self = b->n_op;
    space(b);
    const char *const from = b->at;
    do {
        const Str head = word(b);
        const Type t = type_after(b, head);
        const Str declared = since(b, head.p);
        define(b, declared, word(b), t, self);
    } while (accept(b, ','));
    expect(b, '=');
    Op o = {.name = word(b), .first_out = first, .n_out = b->n_val - first};
    if (accept(b, '<')) skip_closed(b, '>');
    expect(b, '(');
    int n = 0, m = 0;
    Arg *in = arguments(b, ')', &n, 0), *at = NULL;
    if (accept(b, '[')) at = arguments(b, ']', &m, 0);    // attributes: the name, a const's value, a constexpr's parameters
    expect(b, ';');
    o.text = since(b, from);
    o.arg = take(b, &b->keep, (size_t)(n + m + 1) * sizeof *o.arg);
    if (n) memcpy(o.arg, in, (size_t)n * sizeof *in);
    for (int i = 0; i < m; i++) if (!is(at[i].name, "name")) o.arg[n++] = at[i];
    o.n_args = n;
    if (is(o.name, "const")) {
        if (o.n_out != 1 || n != 1 || !is(o.arg[0].name, "val")) bad(b, "const");
        b->val[first].lit = &o.arg[0];
    }
    b->op = grow(b, b->op, b->n_op, &b->cap_op, sizeof *b->op, kMaxOps);
    b->op[b->n_op++] = o;
}

static void parse_function(B *b)
{
    Func *f = take(b, &b->keep, sizeof *f);
    memset(f, 0, sizeof *f);
    space(b);
    const char *start = b->at;
    if (!is(word(b), "func")) bad(b, "expected a function");
    f->start = start;
    f->name = word(b);
    f->after_name = b->at;
    if (accept(b, '<')) skip_closed(b, '>');
    expect(b, '(');
    f->inputs = b->at - 1;
    b->op = NULL; b->n_op = 0; b->cap_op = 0;
    b->val = NULL; b->n_val = 0; b->cap_val = 0;
    b->number = (ANNames){0};
    while (!accept(b, ')')) {
        const Str head = word(b);
        const Type t = type_after(b, head);
        const Str declared = since(b, head.p);
        define(b, declared, word(b), t, -1);
        if (!accept(b, ',') && peek(b) != ')') bad(b, "function inputs");
    }
    space(b);
    if (peek(b) == '[') {
        const char *s = b->at;
        b->at++;
        skip_closed(b, ']');
        f->attrs = (Str){s, (int)(b->at - s)};
    }
    expect(b, '{');
    while (!accept(b, '}')) statement(b);
    expect(b, '-'); expect(b, '>');
    expect(b, '(');
    skip_closed(b, ')');
    accept(b, ';');
    f->op = b->op; f->n_op = b->n_op; f->val = b->val; f->n_val = b->n_val; f->number = b->number;
    for (Func *g = b->funcs; g; g = g->next)
        if (g->name.n == f->name.n && !memcmp(g->name.p, f->name.p, (size_t)f->name.n))
            die(b, "model.mil defines the function %.*s twice", f->name.n > 80 ? 80 : f->name.n, f->name.p);
    *b->func_tail = f;
    b->func_tail = &f->next;
    b->op = NULL; b->n_op = 0; b->cap_op = 0;
    b->val = NULL; b->n_val = 0; b->cap_val = 0;
    b->number = (ANNames){0};
}

static void parse(B *b)
{
    if (!is(word(b), "program")) bad(b, "not a MIL program");
    expect(b, '(');
    const Str version = word(b);
    if (version.n < 3 || memcmp(version.p, "1.", 2)) bad(b, "MIL program version");
    expect(b, ')');
    if (accept(b, '[')) skip_closed(b, ']');
    expect(b, '{');
    b->body = b->at;
    b->func_tail = &b->funcs;
    while (peek(b) != '}') parse_function(b);
    expect(b, '}');
    accept(b, ';');
    if (!b->funcs) bad(b, "no function");
}

int ag_mil_has_function(int fd, const char *name, size_t len)
{
    static const char word[] = "func ";
    struct stat st;
    char *text = len && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= kMaxText ? malloc((size_t)st.st_size + 1) : NULL;
    int found = 0;
    if (text && pread(fd, text, (size_t)st.st_size, 0) == st.st_size) {
        const char *end = text + st.st_size;
        for (const char *p = text; !found && (p = memmem(p, (size_t)(end - p), word, sizeof word - 1));) {
            p += sizeof word - 1;
            found = (size_t)(end - p) > len && !memcmp(p, name, len) && (p[len] == '<' || p[len] == '(');
        }
    }
    free(text);
    return found;
}

// The function a procedure selects: the longest F with procedure == F, F + "_ane" (configuration "") or F + "_ane_" + C
// (configuration C). Where the engine computes several parts of one function, the later ones are F + "_ane0", F + "_ane1"
// (seen: md10-text-encoder, main_ctx_512_ane and main_ctx_512_ane0). Sets the procedure's configuration, segment and
// the function's name.
static void switch_func(B *b, Func *f)
{
    b->func = f;
    b->op = f->op; b->n_op = f->n_op; b->cap_op = 0;
    b->val = f->val; b->n_val = f->n_val; b->cap_val = 0;
    b->number = f->number;
    b->inputs = f->inputs;
}

static Func *func_for(B *b, APProcedure *q)
{
    Func *best = NULL;
    int best_len = -1, cfg_len = 0, segment = 0;
    const char *cfg = "";
    const size_t pl = strlen(q->name);
    for (Func *f = b->funcs; f; f = f->next) {
        const size_t fl = (size_t)f->name.n;
        const char *c = NULL;
        size_t cl = 0;
        int part = 0;
        if (pl == fl && !memcmp(q->name, f->name.p, fl)) { c = ""; cl = 0; }
        else if (pl == fl + 4 && !memcmp(q->name, f->name.p, fl) && !memcmp(q->name + fl, "_ane", 4)) { c = ""; cl = 0; }
        else if (pl > fl + 5 && !memcmp(q->name, f->name.p, fl) && !memcmp(q->name + fl, "_ane_", 5)) { c = q->name + fl + 5; cl = pl - fl - 5; }
        else if (pl > fl + 4 && pl < fl + 8 && !memcmp(q->name, f->name.p, fl) && !memcmp(q->name + fl, "_ane", 4) &&
                 strspn(q->name + fl + 4, "0123456789") == pl - fl - 4) { c = ""; part = atoi(q->name + fl + 4) + 1; }
        if (c && (int)fl > best_len) { best = f; best_len = (int)fl; cfg = c; cfg_len = (int)cl; segment = part; }
    }
    if (!best) die(b, "procedure %.80s: no function in model.mil", q->name);
    if (cfg_len >= (int)sizeof q->config) die(b, "procedure %.80s: configuration", q->name);
    snprintf(q->config, sizeof q->config, "%.*s", cfg_len, cfg);
    snprintf(q->function, sizeof q->function, "%.*s", best->name.n > (int)sizeof q->function - 1 ? (int)sizeof q->function - 1 : best->name.n, best->name.p);
    q->segment = segment;
    switch_func(b, best);
    return best;
}

// ---- constants

static const char kModelPath[] = "@model_path/";
static int open_file(B *b, Str name)
{
    const int pl = (int)sizeof kModelPath - 1;
    char rel[1024];
    for (int i = 0; i < b->n_file; i++) if (same(b->file[i].name, name)) return i;
    if (name.n <= pl || memcmp(name.p, kModelPath, (size_t)pl)) die(b, "weight file path %.*s", name.n > 100 ? 100 : name.n, name.p);
    snprintf(rel, sizeof rel, "%.*s", name.n - pl, name.p + pl);
    for (const char *p = rel; p; p = strchr(p, '/') ? strchr(p, '/') + 1 : NULL)
        if (!*p || *p == '/' || (p[0] == '.' && p[1] == '.' && (!p[2] || p[2] == '/'))) die(b, "weight file path %.100s", rel);
    if (b->n_file == kMaxWeightFiles) die(b, "more than %d weight files", kMaxWeightFiles);
    struct stat st;
    char path[2100];
    snprintf(path, sizeof path, "%s/%s", b->bundle, rel);
    const int fd = b->openers && b->openers->model ? b->openers->model(b->openers->ctx, b->bundle, rel) : open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) die(b, "weight file %.100s not readable", rel);
    b->file[b->n_file].fd = fd; b->file[b->n_file].name = name; b->n_file++;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) die(b, "weight file %.100s is not a file", rel);
    b->file[b->n_file - 1].size = st.st_size;
    return b->n_file - 1;
}

static size_t item_size(DType t) { return t == tFloat16 ? 2 : t == tFloat32 || t == tInt32 ? 4 : t == tInt8 || t == tUInt8 ? 1 : 0; }

// The bytes of a constant in the weight file. Read, not mapped: a file that shrinks under us gives an error, not a fault.
static const unsigned char *blob(B *b, const Lit *l, long long count)
{
    static const struct { DType t; uint32_t id; } ids[] = {{tFloat16, 1}, {tFloat32, 2}, {tUInt8, 3}, {tInt8, 4}, {tInt32, 14}};
    const int f = open_file(b, l->blob);
    const long long size = b->file[f].size;
    uint8_t rec[32];
    uint32_t mark, id, want = 0;
    uint64_t bytes, data;
    if (size < (long long)sizeof rec || l->off > size - (long long)sizeof rec || pread(b->file[f].fd, rec, sizeof rec, l->off) != (ssize_t)sizeof rec)
        die(b, "weights at %lld outside the file of %lld bytes", l->off, size);
    memcpy(&mark, rec, 4); memcpy(&id, rec + 4, 4); memcpy(&bytes, rec + 8, 8); memcpy(&data, rec + 16, 8);
    for (size_t i = 0; i < sizeof ids / sizeof ids[0]; i++) if (ids[i].t == l->type.t) want = ids[i].id;
    if (mark != 0xDEADBEEFu) die(b, "no weight record at %lld", l->off);
    if (!want || id != want || bytes != (uint64_t)count * item_size(l->type.t)) die(b, "weight record at %lld: type %u, %llu bytes; the model says %lld elements", l->off, id, (unsigned long long)bytes, count);
    if (data > (uint64_t)size || bytes > (uint64_t)size - data) die(b, "weights [%llu, +%llu) outside the file of %lld bytes", (unsigned long long)data, (unsigned long long)bytes, size);
    unsigned char *p = take(b, &b->temp, bytes);
    for (uint64_t done = 0; done < bytes;) {
        const uint64_t part = bytes - done < (1u << 30) ? bytes - done : 1u << 30;
        const ssize_t k = pread(b->file[f].fd, p + done, part, (off_t)(data + done));
        if (k <= 0) die(b, "weight file: read error");
        done += (uint64_t)k;
    }
    return p;
}

// Next number of a literal's text, passing brackets and commas; 0 at its end.
static int next_number(B *b, const char **at, double *f, long long *i)
{
    const char *p = *at;
    while (*p == ' ' || *p == ',' || *p == '[' || *p == ']' || *p == '\n' || *p == '\t' || *p == '\r') p++;
    if (*p == ')' || !*p) return 0;
    char *end = NULL;
    if (!strncmp(p, "true", 4)) { *f = 1; *i = 1; end = (char *)p + 4; }
    else if (!strncmp(p, "false", 5)) { *f = 0; *i = 0; end = (char *)p + 5; }
    else {
        *f = strtod(p, &end);
        *i = fabs(*f) < 9e15 ? (long long)*f : LLONG_MIN;
    }
    if (end == p || word_char(*end)) die(b, "number in a constant");
    *at = end;
    return 1;
}

static float *numbers(B *b, const Lit *l, long long *count)
{
    const long long n = elements(&l->type);
    if (n < 0) die(b, "constant size");
    if (l->type.t == tString || l->type.t == tOther || l->type.t == tUInt64) die(b, "constant type");
    if ((b->budget -= n) < 0) die(b, "more than %d constant elements", kMaxElems);
    if (l->blob.p) {
        const unsigned char *p = blob(b, l, n);
        float *out = take(b, &b->temp, (size_t)n * sizeof *out);
        for (long long i = 0; i < n; i++) switch (l->type.t) {
            case tFloat16: { _Float16 h; memcpy(&h, p + 2 * i, 2); out[i] = (float)h; break; }
            case tFloat32: memcpy(&out[i], p + 4 * i, 4); break;
            case tInt32: { int32_t v; memcpy(&v, p + 4 * i, 4); out[i] = (float)v; break; }
            case tInt8: out[i] = (float)(signed char)p[i]; break;
            default: out[i] = (float)p[i]; break;
        }
        *count = n;
        return out;
    }
    // Every element takes at least one character: a short text cannot ask for a large block.
    if (n > b->end - l->text) die(b, "constant with fewer values than its type");
    float *out = take(b, &b->temp, (size_t)n * sizeof *out);
    const char *at = l->text;
    double f; long long v, k = 0;
    while (next_number(b, &at, &f, &v)) { if (k == n) die(b, "constant with more values than its type"); out[k++] = (float)f; }
    if (k != n) die(b, "constant with fewer values than its type");
    *count = n;
    return out;
}

static long long count_of(const SV *s) { long long n = 1; for (int i = 0; i < s->rank; i++) n *= s->d[i]; return n; }

// ---- operation parameters

static const Arg *arg(const Op *o, const char *name) { for (int i = 0; i < o->n_args; i++) if (is(o->arg[i].name, name)) return &o->arg[i]; return NULL; }
static const Lit *literal(const B *b, const Arg *a)
{
    if (a && a->kind == aRef) { const Val *v = find(b, a->ref); a = v ? v->lit : NULL; }
    return a && a->kind == aLit ? &a->lit : NULL;
}
static const Lit *constant(B *b, const Op *o, const char *name, int required)
{
    const Arg *a = arg(o, name);
    if (!a) { if (required) die(b, "%s has no %s", b->where, name); return NULL; }
    const Lit *l = literal(b, a);
    if (!l) die(b, "%s: %s is not a constant", b->where, name);
    return l;
}
static int whole(DType t) { return t == tInt8 || t == tUInt8 || t == tInt16 || t == tUInt16 || t == tInt32; }
// Integers (or booleans) of a constant parameter, or numbers that follow from the shapes (known()); -1 when it is absent.
static int ints(B *b, const Op *o, const char *name, long long *out, int max)
{
    const Arg *a = arg(o, name);
    const Val *made = a && a->kind == aRef ? find(b, a->ref) : NULL;
    if (made && !made->lit && made->sv.node < 0 && made->sv.data && whole(made->type.t)) {
        const long long n = count_of(&made->sv);
        if (n > max) die(b, "%s: %s has too many values", b->where, name);
        for (long long i = 0; i < n; i++) out[i] = (long long)made->sv.data[i];
        return (int)n;
    }
    const Lit *l = constant(b, o, name, 0);
    if (!l) return -1;
    if (!whole(l->type.t) && l->type.t != tBool) die(b, "%s: %s is not whole numbers", b->where, name);
    const long long n = elements(&l->type);
    if (n < 0 || n > max) die(b, "%s: %s has too many values", b->where, name);
    if (l->blob.p) {
        const unsigned char *p = blob(b, l, n);
        for (long long i = 0; i < n; i++) {
            int32_t v = 0;
            if (l->type.t == tInt32) memcpy(&v, p + 4 * i, 4); else v = l->type.t == tInt8 ? (signed char)p[i] : p[i];
            out[i] = v;
        }
        return (int)n;
    }
    const char *at = l->text;
    double f; long long v; int k = 0;
    while (next_number(b, &at, &f, &v)) { if (k == n) break; if (v < INT_MIN || v > INT_MAX) die(b, "%s: %s", b->where, name); out[k++] = v; }
    if (k != n) die(b, "%s: %s has fewer values than its type", b->where, name);
    return k;
}
static long long integer(B *b, const Op *o, const char *name, long long fallback) { long long v; return ints(b, o, name, &v, 1) == 1 ? v : fallback; }
static double real(B *b, const Op *o, const char *name, double fallback)
{
    const Lit *l = constant(b, o, name, 0);
    long long n;
    if (!l) return fallback;
    const float *v = numbers(b, l, &n);
    if (n != 1) die(b, "%s: %s is not one number", b->where, name);
    return v[0];
}
static Str string(B *b, const Op *o, const char *name, const char *fallback)
{
    const Lit *l = constant(b, o, name, 0);
    if (!l) return (Str){fallback, (int)strlen(fallback)};
    if (l->type.t != tString) die(b, "%s: %s is not a string", b->where, name);
    const char *p = l->text;
    while (*p != '"') p++;
    const char *e = ++p;
    while (*e != '"') e += *e == '\\' ? 2 : 1;
    return (Str){p, e - p > 1000 ? 1000 : (int)(e - p)};
}

// ---- values and units

static void check(B *b, const Val *v, const SV *s)
{
    int ok = v->type.rank == s->rank;
    for (int i = 0; ok && i < s->rank; i++) ok = v->type.d[i] < 0 || v->type.d[i] == s->d[i];
    if (!ok) die(b, "%s: the model states another shape for %.*s", b->where, v->name.n > 60 ? 60 : v->name.n, v->name.p);
}

// The one kind of computed constant that is read: numbers stored as 8-bit integers with a scale and an offset per slice.
static SV dequantize(B *b, const Op *o)
{
    const Lit *q = constant(b, o, "quantized_data", 1);
    long long n, ns, nz;
    float *v = numbers(b, q, &n);
    const float *scale = numbers(b, constant(b, o, "scale", 1), &ns), *zero = numbers(b, constant(b, o, "zero_point", 1), &nz);
    long long axis = integer(b, o, "axis", 0), after = 1;
    SV y = {.rank = q->type.rank, .node = -1, .data = v};
    memcpy(y.d, q->type.d, sizeof y.d);
    if (axis < 0) axis += y.rank;
    if (y.rank && (axis < 0 || axis >= y.rank)) die(b, "%s: axis", b->where);
    const long long len = y.rank ? y.d[axis] : 1;
    if ((ns != 1 && ns != len) || (nz != 1 && nz != len)) die(b, "%s: scale", b->where);
    for (int i = (int)axis + 1; i < y.rank; i++) after *= y.d[i];
    for (long long i = 0; i < n; i++) { const long long k = i / after % len; v[i] = (v[i] - zero[nz == 1 ? 0 : k]) * scale[ns == 1 ? 0 : k]; }
    return y;
}

// Weights stored as whole numbers with a shift and a scale per block: value = (data - offset) * scale. Offset and scale
// broadcast over data's shape from the right ([C, 1, 1, 1] over [C, Cin, Kh, Kw], or the same shape as data).
static SV blockwise(B *b, const Op *o, int half)
{
    const Lit *d = constant(b, o, "data", 1), *off = constant(b, o, "offset", 1), *sc = constant(b, o, "scale", 1);
    if ((d->type.t != tUInt8 && d->type.t != tInt8) || (off->type.t != tUInt8 && off->type.t != tInt8) || (sc->type.t != tFloat16 && sc->type.t != tFloat32))
        die(b, "%s: blockwise shift and scale", b->where);
    long long nd, no, ns;
    float *v = numbers(b, d, &nd);
    const float *vo = numbers(b, off, &no), *vs = numbers(b, sc, &ns);
    SV y = {.rank = d->type.rank, .node = -1, .data = v};
    memcpy(y.d, d->type.d, sizeof y.d);
    const int r = y.rank, ro = off->type.rank, rs = sc->type.rank;
    for (int k = 0; k < r; k++) {
        const long long dim = y.d[k];
        const long long od = k < r - ro ? 1 : off->type.d[k - (r - ro)], sd = k < r - rs ? 1 : sc->type.d[k - (r - rs)];
        if (dim < 1 || (od != 1 && od != dim) || (sd != 1 && sd != dim)) die(b, "%s: blockwise shift and scale", b->where);
    }
    // Row-major broadcast strides of offset and scale, from the right.
    long long so[kRank], ss[kRank], oo = 1, os = 1;
    for (int k = r - 1; k >= 0; k--) {
        const long long od = k < r - ro ? 1 : off->type.d[k - (r - ro)], sd = k < r - rs ? 1 : sc->type.d[k - (r - rs)];
        so[k] = od == 1 ? 0 : oo; if (od > 1) oo *= od;
        ss[k] = sd == 1 ? 0 : os; if (sd > 1) os *= sd;
    }
    for (long long i = 0; i < nd; i++) {
        long long rem = i, io = 0, is = 0;
        for (int k = r - 1; k >= 0; k--) { const long long c = rem % y.d[k]; rem /= y.d[k]; io += c * so[k]; is += c * ss[k]; }
        const float x = (v[i] - vo[io]) * vs[is];
        v[i] = half ? (float)(_Float16)x : x;                     // the op's result is a half-precision tensor
    }
    (void)no; (void)ns;
    return y;
}

static SV read_arg(B *b, const Arg *a, const char *what)
{
    const Val *v = a && a->kind == aRef ? find(b, a->ref) : NULL;
    if (v && v->bound < 0 && v->op >= 0 && is(b->op[v->op].name, "constexpr_affine_dequantize")) {
        const SV s = dequantize(b, &b->op[v->op]);
        check(b, v, &s);
        return s;
    }
    if (v && v->bound < 0 && v->op >= 0 && is(b->op[v->op].name, "constexpr_blockwise_shift_scale")) {
        const SV s = blockwise(b, &b->op[v->op], v->type.t == tFloat16);
        check(b, v, &s);
        return s;
    }
    if (v && !v->lit) {
        if (v->sv.node < 0 && !v->sv.data) die(b, "%s: %s (%.*s) is not available", b->where, what, v->name.n > 60 ? 60 : v->name.n, v->name.p);
        return v->sv;
    }
    const Lit *l = literal(b, a);
    if (!l) die(b, "%s: no operand %s", b->where, what);
    SV s = {.rank = l->type.rank, .node = -1};
    long long n;
    memcpy(s.d, l->type.d, sizeof s.d);
    s.data = numbers(b, l, &n);
    return s;
}
static SV operand(B *b, const Op *o, const char *name) { return read_arg(b, arg(o, name), name); }

static int add_unit(B *b, int kind, int in0, long long c, long long h, long long w)
{
    if (c < 1 || h < 1 || w < 1 || c > kMaxDim || h > kMaxDim || w > kMaxDim || c * h > kMaxElems / w) die(b, "%s: tensor size [%lld, %lld, %lld]", b->where, c, h, w);
    b->u = grow(b, b->u, b->n_u, &b->cap_u, sizeof *b->u, kMaxBuilt);
    Unit *x = &b->u[b->n_u];
    memset(x, 0, sizeof *x);
    x->kind = kind; x->last_use = -1; x->c = (int)c; x->h = (int)h; x->w = (int)w;
    x->sy = x->sx = x->dy = x->dx = 1; x->groups = 1; x->scale_s = 1.f;
    if (in0 >= 0) { x->in[0] = in0; x->n_in = 1; }
    b->n_u++;                                              // owned by the list from here on
    char name[128];
    snprintf(name, sizeof name, "%s.%d", b->where, b->serial++);
    if (!(x->name = strdup(name))) die(b, "out of memory");
    return b->n_u - 1;
}

// The value as a unit output of shape [c, h, w].
static int as_node(B *b, const SV *s, long long c, long long h, long long w)
{
    if (s->node < 0) {
        const int k = add_unit(b, -2, -1, c, h, w);
        const size_t bytes = (size_t)(c * h * w) * sizeof(float);
        if (c * h * w != count_of(s)) die(b, "%s: constant size", b->where);
        if (!(b->u[k].data = malloc(bytes))) die(b, "out of memory");
        memcpy(b->u[k].data, s->data, bytes);
        return k;
    }
    int n = s->node;
    const Unit *x = &b->u[n];
    if ((long long)x->c * x->h * x->w != c * h * w) die(b, "%s: operand size", b->where);
    if (x->c == c && x->h == h && x->w == w) return n;
    if (x->kind == kReshape) { n = x->in[0]; x = &b->u[n]; if (x->c == c && x->h == h && x->w == w) return n; }
    return add_unit(b, kReshape, n, c, h, w);
}

// A grouping of a shape's dimensions into three runs: [0, i), [i, j), [j, rank).
typedef struct { int i, j; } Split;
static void group(const long long *d, int rank, Split s, long long out[3])
{
    out[0] = out[1] = out[2] = 1;
    for (int k = 0; k < rank; k++) out[k < s.i ? 0 : k < s.j ? 1 : 2] *= d[k];
}
// Find the grouping in which every run holds dimensions of one mark only (mark -1 goes with anything) and fits the
// executor's limits. The plain one ([..., H, W]) is preferred. mark_of receives each run's mark.
static int split(const long long *d, const int *mark, int rank, Split *out, int mark_of[3])
{
    for (int try = -1; try < (rank + 1) * (rank + 1); try++) {
        const Split s = try < 0 ? (Split){rank > 2 ? rank - 2 : 0, rank > 1 ? rank - 1 : 0} : (Split){try / (rank + 1), try % (rank + 1)};
        long long g[3];
        int ok = s.i <= s.j;
        if (!ok) continue;
        mark_of[0] = mark_of[1] = mark_of[2] = -1;
        for (int k = 0; ok && k < rank; k++) {
            int *m = &mark_of[k < s.i ? 0 : k < s.j ? 1 : 2];
            if (mark[k] < 0) continue;
            if (*m >= 0 && *m != mark[k]) ok = 0;
            *m = mark[k];
        }
        group(d, rank, s, g);
        if (ok && g[0] <= kMaxDim && g[1] <= kMaxDim && g[2] <= kMaxDim) { *out = s; return 0; }
    }
    return -1;
}

// Any grouping, for units that treat every element alike.
static int plain(B *b, const SV *s)
{
    int mark[kRank], m[3];
    long long g[3];
    Split sp;
    if (s->node >= 0) return s->node;
    for (int i = 0; i < s->rank; i++) mark[i] = -1;
    if (split(s->d, mark, s->rank, &sp, m)) die(b, "%s: tensor size", b->where);
    group(s->d, s->rank, sp, g);
    return as_node(b, s, g[0], g[1], g[2]);
}
static SV result(const SV *shape, int node) { SV r = *shape; r.node = node; r.data = NULL; return r; }
static int like(B *b, int kind, int in) { const Unit x = b->u[in]; return add_unit(b, kind, in, x.c, x.h, x.w); }

static SV neuron(B *b, const SV *x, int sub, float lo, float hi)
{
    const int n = like(b, kNeuron, plain(b, x));
    b->u[n].sub = sub; b->u[n].lo = lo; b->u[n].hi = hi;
    return result(x, n);
}

// (x + bias) * scale
static SV gain(B *b, const SV *x, float bias, float scale)
{
    const int n = like(b, kGoc, plain(b, x));
    b->u[n].bias_s = bias; b->u[n].scale_s = scale;
    return result(x, n);
}

static SV elementwise(B *b, int sub, SV x, SV y)
{
    SV out = {.node = -1};
    if (y.node < 0 && x.node >= 0 && count_of(&y) == 1 && y.rank <= x.rank) {
        if (sub == kAdd) return gain(b, &x, y.data[0], 1.f);
        if (sub == kSub) return gain(b, &x, -y.data[0], 1.f);
        if (sub == kMul) return gain(b, &x, 0.f, y.data[0]);
    }
    if (x.node < 0 && y.node >= 0 && count_of(&x) == 1 && x.rank <= y.rank) {
        if (sub == kAdd) return gain(b, &y, x.data[0], 1.f);
        if (sub == kSub) return gain(b, &y, -x.data[0], -1.f);
        if (sub == kMul) return gain(b, &y, 0.f, x.data[0]);
    }
    const int r = x.rank > y.rank ? x.rank : y.rank;
    long long dx[kRank], dy[kRank], gx[3], gy[3];
    int mark[kRank], m[3];
    Split sp;
    for (int i = 0; i < r; i++) {
        dx[i] = i < r - x.rank ? 1 : x.d[i - (r - x.rank)];
        dy[i] = i < r - y.rank ? 1 : y.d[i - (r - y.rank)];
        if (dx[i] != dy[i] && dx[i] != 1 && dy[i] != 1) die(b, "%s: shapes do not go together", b->where);
        out.d[i] = dx[i] > dy[i] ? dx[i] : dy[i];
        mark[i] = out.d[i] == 1 ? -1 : dx[i] == dy[i] ? 0 : dx[i] == 1 ? 1 : 2;
    }
    out.rank = r;
    if (split(out.d, mark, r, &sp, m)) die(b, "%s: broadcast over more than three groups of dimensions", b->where);
    group(dx, r, sp, gx); group(dy, r, sp, gy);
    const int nx = as_node(b, &x, gx[0], gx[1], gx[2]), ny = as_node(b, &y, gy[0], gy[1], gy[2]);
    long long g[3];
    group(out.d, r, sp, g);
    const int n = add_unit(b, kElt, nx, g[0], g[1], g[2]);
    b->u[n].in[1] = ny; b->u[n].n_in = 2; b->u[n].sub = sub;
    out.node = n;
    return out;
}

// One dimension on its own in one of the three runs; returns the run (0 channel, 1 height, 2 width).
static int one_axis(B *b, const long long *d, int rank, long long axis, Split *sp)
{
    int mark[kRank], m[3];
    if (axis < 0) axis += rank;
    if (axis < 0 || axis >= rank) die(b, "%s: axis", b->where);
    for (int i = 0; i < rank; i++) mark[i] = i == axis ? 1 : d[i] == 1 ? -1 : 0;
    if (split(d, mark, rank, sp, m)) die(b, "%s: tensor size", b->where);
    return m[0] == 1 ? 0 : m[1] == 1 ? 1 : 2;
}

static SV view(B *b, SV x, int axis, long long off, long long size)
{
    if (off < 0 || size < 1 || off > x.d[axis] || size > x.d[axis] - off) die(b, "%s: range [%lld, +%lld) of %lld", b->where, off, size, x.d[axis]);
    if (size == x.d[axis]) return x;
    Split sp;
    long long g[3];
    const int run = one_axis(b, x.d, x.rank, axis, &sp);
    group(x.d, x.rank, sp, g);
    const int in = as_node(b, &x, g[0], g[1], g[2]);
    g[run] = size;
    const int n = add_unit(b, kView, in, g[0], g[1], g[2]);
    b->u[n].axis = run; b->u[n].off = (int)off;
    SV r = result(&x, n);
    r.d[axis] = size;
    return r;
}

static SV concat(B *b, const SV *part, int parts, long long axis)
{
    SV out = part[0];
    if (axis < 0) axis += out.rank;
    if (axis < 0 || axis >= out.rank) die(b, "%s: axis", b->where);
    if (parts > kMaxInputs) die(b, "%s: %d operands", b->where, parts);
    long long total = 0;
    for (int k = 0; k < parts; k++) {
        if (part[k].rank != out.rank) die(b, "%s: shapes do not go together", b->where);
        for (int i = 0; i < out.rank; i++) if (i != axis && part[k].d[i] != out.d[i]) die(b, "%s: shapes do not go together", b->where);
        total += part[k].d[axis];
        if (total > kMaxElems) die(b, "%s: tensor size", b->where);
    }
    if (parts == 1) return result(&out, plain(b, &out));
    out.d[axis] = total;
    Split sp;
    int in[kMaxInputs];
    long long g[3];
    const int run = one_axis(b, out.d, out.rank, axis, &sp);
    for (int k = 0; k < parts; k++) { if (k && part[k].node >= 0 && part[k].node == part[k - 1].node) { in[k] = in[k - 1]; continue; } group(part[k].d, out.rank, sp, g); in[k] = as_node(b, &part[k], g[0], g[1], g[2]); }
    group(out.d, out.rank, sp, g);
    const int n = add_unit(b, kConcat, in[0], g[0], g[1], g[2]);
    memcpy(b->u[n].in, in, (size_t)parts * sizeof *in);
    b->u[n].n_in = parts; b->u[n].axis = run;
    out.node = n; out.data = NULL;
    return out;
}

static SV reduce(B *b, SV x, int axes, int sub)             // axes: a bit per dimension; reduced ones stay as 1
{
    int mark[kRank], m[3];
    long long g[3];
    Split sp;
    SV out = x;
    for (int i = 0; i < x.rank; i++) { mark[i] = x.d[i] == 1 ? -1 : axes >> i & 1; if (axes >> i & 1) out.d[i] = 1; }
    if (split(x.d, mark, x.rank, &sp, m)) {                 // too scattered for one unit: one dimension at a time
        for (int i = 0; i < x.rank; i++) if ((axes >> i & 1) && x.d[i] != 1) {
            if (axes == 1 << i) die(b, "%s: tensor size", b->where);
            x = reduce(b, x, 1 << i, sub);
        }
        return x;
    }
    group(x.d, x.rank, sp, g);
    const int in = as_node(b, &x, g[0], g[1], g[2]);
    int bits = 0;
    for (int k = 0; k < 3; k++) if (m[k] == 1) { bits |= 1 << k; g[k] = 1; }
    if (!bits) return result(&out, in);
    const int n = add_unit(b, kReduce, in, g[0], g[1], g[2]);
    b->u[n].sub = sub; b->u[n].axes = bits;
    return result(&out, n);
}

static SV transpose_three(B *b, SV x, const long long g[3], const int perm[3])
{
    const int in = as_node(b, &x, g[0], g[1], g[2]);
    const int n = add_unit(b, kTranspose, in, g[perm[0]], g[perm[1]], g[perm[2]]);
    memcpy(b->u[n].perm, perm, sizeof b->u[n].perm);
    return result(&x, n);                                    // only the node is of use to the caller
}

static SV transpose(B *b, SV x, const int *perm)
{
    SV out = x;
    int at[kRank], n = 0;                                    // source dimensions larger than 1, in the target's order
    long long len[kRank];
    for (int i = 0; i < x.rank; i++) out.d[i] = x.d[perm[i]];
    for (int i = 0; i < x.rank; i++) if (x.d[perm[i]] > 1) at[n++] = perm[i];
    int cur[kRank], rank_in = 0, moved = 0;                  // renumber them 0..n-1 in source order
    for (int i = 0; i < x.rank; i++) if (x.d[i] > 1) { len[rank_in] = x.d[i]; for (int k = 0; k < n; k++) if (at[k] == i) cur[k] = rank_in; rank_in++; }
    for (int k = 0; k < n; k++) moved |= cur[k] != k;
    if (!moved) return out;
    if (x.node < 0) {                                        // numbers known now: move them now
        const long long total = count_of(&x);
        long long step[kRank], idx[kRank] = {0}, s = 1;
        float *d = take(b, &b->temp, (size_t)total * sizeof *d);
        for (int i = n - 1; i >= 0; i--) { step[i] = s; s *= len[i]; }
        long long from = 0;
        for (long long k = 0; k < total; k++) {
            d[k] = x.data[from];
            for (int i = n - 1; i >= 0; i--) {
                from += step[cur[i]];
                if (++idx[i] < len[cur[i]]) break;
                from -= step[cur[i]] * len[cur[i]];
                idx[i] = 0;
            }
        }
        out.data = d;
        return out;
    }
    // Dimensions that stay neighbours move as one, as long as there are more than three.
    while (n > 3) {
        int k = 0;
        while (k + 1 < n && !(cur[k + 1] == cur[k] + 1 && len[cur[k]] * len[cur[k + 1]] <= kMaxDim)) k++;
        if (k + 1 >= n) break;
        const int s = cur[k];
        len[s] *= len[s + 1];
        for (int i = s + 1; i + 1 < n; i++) len[i] = len[i + 1];
        for (int i = k + 1; i + 1 < n; i++) cur[i] = cur[i + 1];
        n--;
        for (int i = 0; i < n; i++) if (cur[i] > s) cur[i]--;
    }
    if (n <= 3) {
        long long g[3] = {1, 1, 1};
        int p[3] = {0, 1, 2};
        for (int i = 0; i < n; i++) { g[3 - n + i] = len[i]; p[3 - n + i] = 3 - n + cur[i]; }
        x = transpose_three(b, x, g, p);
    } else {
        // Bring the wanted dimensions to the front one after the other. order: the source dimensions as they lie now.
        // Moving X before M in P M X S takes two exchanges of three runs: P (M)(X S) -> P (X S)(M), then (P X)(S)(M) -> (P X)(M)(S).
        int order[kRank];
        static const int swap_last[3] = {0, 2, 1};
        for (int i = 0; i < n; i++) order[i] = i;
        for (int k = 0; k < n; k++) {
            int j = k;
            while (order[j] != cur[k]) j++;
            if (j == k) continue;
            long long P = 1, M = 1, S = 1;
            const long long X = len[order[j]];
            for (int i = 0; i < k; i++) P *= len[order[i]];
            for (int i = k; i < j; i++) M *= len[order[i]];
            for (int i = j + 1; i < n; i++) S *= len[order[i]];
            const long long first[3] = {P, M, X * S}, second[3] = {P * X, S, M};
            x = transpose_three(b, x, first, swap_last);
            if (S > 1) x = transpose_three(b, x, second, swap_last);
            const int moving = order[j];
            for (int i = j; i > k; i--) order[i] = order[i - 1];
            order[k] = moving;
        }
    }
    out.node = x.node;
    return out;
}

static int dim_of(int letter, const int *list, const SV *s)
{
    for (int i = 0; i < s->rank; i++) if (list[i] == letter && s->d[i] > 1) return i;
    return -1;
}

// Sum of products over the letters both operands have and the result does not (matmul, linear, einsum). A dimension of
// size 1 counts as absent, which is what broadcasting means here.
static SV contract(B *b, SV x, const int *lx, SV y, const int *ly, const int *lo, int no)
{
    int px[kRank], py[kRank], nx = 0, ny = 0;
    long long L = 1, M = 1, K = 1, R = 1;
    SV out = {.rank = no, .node = -1};
    for (int i = 0; i < x.rank; i++) for (int k = 0; k < i; k++) if (lx[i] == lx[k]) die(b, "%s: a dimension named twice", b->where);
    for (int i = 0; i < y.rank; i++) for (int k = 0; k < i; k++) if (ly[i] == ly[k]) die(b, "%s: a dimension named twice", b->where);
    int left[kRank], both[kRank], right[kRank], sum[kRank], nl = 0, nb = 0, nr = 0, ns = 0;
    for (int i = 0; i < no; i++) {
        const int ix = dim_of(lo[i], lx, &x), iy = dim_of(lo[i], ly, &y);
        if (ix >= 0 && iy >= 0 && x.d[ix] != y.d[iy]) die(b, "%s: shapes do not go together", b->where);
        out.d[i] = ix >= 0 ? x.d[ix] : iy >= 0 ? y.d[iy] : 1;
        if (ix >= 0 && iy >= 0) both[nb++] = lo[i]; else if (ix >= 0) left[nl++] = lo[i]; else if (iy >= 0) right[nr++] = lo[i];
    }
    for (int i = 0; i < x.rank; i++) if (x.d[i] > 1) {
        int kept = 0;
        for (int k = 0; k < no; k++) kept |= lo[k] == lx[i];
        if (kept) continue;
        const int iy = dim_of(lx[i], ly, &y);
        if (iy < 0 || y.d[iy] != x.d[i]) die(b, "%s: shapes do not go together", b->where);
        sum[ns++] = lx[i];
    }
    for (int i = 0; i < y.rank; i++) if (y.d[i] > 1) {
        int kept = 0;
        for (int k = 0; k < no; k++) kept |= lo[k] == ly[i];
        if (!kept && dim_of(ly[i], lx, &x) < 0) die(b, "%s: shapes do not go together", b->where);
    }
    // left operand as [L][M][K], right operand as [K][M][R]: the executor's matrix product, one per height
    for (int i = 0; i < nl; i++) { px[nx++] = dim_of(left[i], lx, &x); L *= x.d[px[nx - 1]]; }
    for (int i = 0; i < nb; i++) { px[nx++] = dim_of(both[i], lx, &x); M *= x.d[px[nx - 1]]; }
    for (int i = 0; i < ns; i++) { px[nx++] = dim_of(sum[i], lx, &x); K *= x.d[px[nx - 1]]; }
    for (int i = 0; i < ns; i++) py[ny++] = dim_of(sum[i], ly, &y);
    for (int i = 0; i < nb; i++) py[ny++] = dim_of(both[i], ly, &y);
    for (int i = 0; i < nr; i++) { py[ny++] = dim_of(right[i], ly, &y); R *= y.d[py[ny - 1]]; }
    for (int i = 0; i < x.rank; i++) if (x.d[i] == 1) px[nx++] = i;
    for (int i = 0; i < y.rank; i++) if (y.d[i] == 1) py[ny++] = i;
    if (nx != x.rank || ny != y.rank) die(b, "%s: shapes do not go together", b->where);
    x = transpose(b, x, px); y = transpose(b, y, py);
    const int a = as_node(b, &x, L, M, K), c = as_node(b, &y, K, M, R);
    const int n = add_unit(b, kMatMul, a, L, M, R);
    b->u[n].in[1] = c; b->u[n].n_in = 2;
    // the product lies as left, both, right; the result wants its own order
    SV mid = {.rank = no, .node = n};
    int order[kRank], k = 0, back[kRank];
    for (int s = 0; s < 4; s++) {
        const int *list = s == 0 ? left : s == 1 ? both : right;
        const int m = s == 0 ? nl : s == 1 ? nb : s == 2 ? nr : 0;
        for (int i = 0; i < m; i++) for (int q = 0; q < no; q++) if (lo[q] == list[i]) order[k++] = q;
    }
    for (int q = 0; q < no; q++) if (out.d[q] == 1) order[k++] = q;
    if (k != no) die(b, "%s: result dimensions", b->where);
    for (int i = 0; i < no; i++) { mid.d[i] = out.d[order[i]]; back[order[i]] = i; }
    return transpose(b, mid, back);
}

// ---- operations

typedef struct { int k[2], s[2], d[2], p[4]; } Window;       // height, width; p: top, bottom, left, right

static void two(B *b, const Op *o, const char *name, int flat, int out[2])
{
    long long v[2] = {1, 1};
    const int want = flat ? 1 : 2, n = ints(b, o, name, v + (flat ? 1 : 0), want);
    if (n >= 0 && n != want) die(b, "%s: %s has %d values", b->where, name, n);
    for (int i = 0; i < 2; i++) { if (v[i] < 1 || v[i] > kMaxDim) die(b, "%s: %s", b->where, name); out[i] = (int)v[i]; }
}

// Strides, dilations and padding of a convolution or a pooling over in[2]; the kernel is set by the caller.
static void window(B *b, const Op *o, int flat, const long long in[2], Window *w)
{
    two(b, o, "strides", flat, w->s);
    two(b, o, "dilations", flat, w->d);
    const Str type = string(b, o, "pad_type", "valid");
    long long p[4] = {0};
    memset(w->p, 0, sizeof w->p);
    if (is(type, "custom")) {
        const int want = flat ? 2 : 4, n = ints(b, o, "pad", p + (flat ? 2 : 0), want);
        if (n != want) die(b, "%s: pad", b->where);
        for (int i = 0; i < 4; i++) { if (p[i] < 0 || p[i] > kMaxDim) die(b, "%s: pad", b->where); w->p[i] = (int)p[i]; }
    } else if (is(type, "same") || is(type, "same_lower")) {
        for (int i = 0; i < 2; i++) {
            long long total = ((in[i] + w->s[i] - 1) / w->s[i] - 1) * w->s[i] + (long long)(w->k[i] - 1) * w->d[i] + 1 - in[i];
            if (total < 0) total = 0;
            if (total > kMaxDim) die(b, "%s: pad", b->where);
            const int less = (int)(total / 2), more = (int)(total - less), lower = is(type, "same_lower");
            w->p[2 * i] = lower ? more : less; w->p[2 * i + 1] = lower ? less : more;
        }
    } else if (!is(type, "valid")) die(b, "%s: pad_type %.*s", b->where, type.n > 20 ? 20 : type.n, type.p);
}

static void set_window(Unit *x, const Window *w)
{
    x->kh = w->k[0]; x->kw = w->k[1]; x->sy = w->s[0]; x->sx = w->s[1]; x->dy = w->d[0]; x->dx = w->d[1];
    x->pt = w->p[0]; x->pb = w->p[1]; x->pl = w->p[2]; x->pr = w->p[3];
}

// The last two dimensions as height and width of an [N, C, H, W] or [N, C, L] value (then the height is 1).
static int planes(B *b, const SV *x, long long hw[2])
{
    if (x->rank != 3 && x->rank != 4) die(b, "%s: operand of %d dimensions", b->where, x->rank);
    hw[0] = x->rank == 4 ? x->d[2] : 1; hw[1] = x->d[x->rank - 1];
    if (x->d[0] * x->d[1] > kMaxDim) die(b, "%s: tensor size", b->where);
    return as_node(b, x, x->d[0] * x->d[1], hw[0], hw[1]);
}

static SV with_bias(B *b, SV out, const float *bias, int repeat, int count)     // per channel; the node's channels are repeat * count
{
    const int n = like(b, kGoc, out.node);
    float *t = malloc((size_t)repeat * count * sizeof *t);
    if (!t) die(b, "out of memory");
    for (int r = 0; r < repeat; r++) memcpy(t + (size_t)r * count, bias, (size_t)count * sizeof *t);
    b->u[n].bias = t;
    out.node = n;
    return out;
}

static SV convolution(B *b, const Op *o)
{
    const SV x = operand(b, o, "x"), weight = operand(b, o, "weight");
    const int flat = x.rank == 3;
    long long in[2];
    Window w;
    const int node = planes(b, &x, in);
    if (weight.node >= 0) die(b, "%s: weights that are not constant", b->where);
    if (weight.rank != x.rank) die(b, "%s: weights of %d dimensions", b->where, weight.rank);
    const long long N = x.d[0], cin = x.d[1], cout = weight.d[0], cg = weight.d[1], groups = integer(b, o, "groups", 1);
    if (groups < 1 || cin % groups || cout % groups || cin / groups != cg || N * cout > kMaxDim) die(b, "%s: groups", b->where);
    if ((flat ? 1 : weight.d[2]) > kMaxDim || weight.d[weight.rank - 1] > kMaxDim) die(b, "%s: kernel", b->where);
    w.k[0] = flat ? 1 : (int)weight.d[2]; w.k[1] = (int)weight.d[weight.rank - 1];
    window(b, o, flat, in, &w);
    long long out[2];
    for (int i = 0; i < 2; i++) {
        const long long room = in[i] + w.p[2 * i] + w.p[2 * i + 1] - ((long long)(w.k[i] - 1) * w.d[i] + 1);
        if (room < 0) die(b, "%s: kernel larger than its input", b->where);
        out[i] = room / w.s[i] + 1;
    }
    const int n = add_unit(b, kConv, node, N * cout, out[0], out[1]);
    Unit *u = &b->u[n];
    set_window(u, &w);
    u->groups = (int)(N * groups); u->cin = (int)(N * cin);        // a batch is more groups with the same weights
    const long long total = N * cout * cg * w.k[0] * w.k[1];
    if (total > kMaxElems) die(b, "%s: weights", b->where);
    float *k = u->kernel = malloc((size_t)total * sizeof *k);
    if (!k) die(b, "out of memory");
    for (int r = 0; r < w.k[0]; r++) for (int s = 0; s < w.k[1]; s++) for (long long rep = 0; rep < N; rep++)
        for (long long c = 0; c < cout; c++) for (long long i = 0; i < cg; i++)
            *k++ = weight.data[((c * cg + i) * w.k[0] + r) * w.k[1] + s];
    SV y = x;
    y.d[1] = cout; y.d[x.rank - 1] = out[1];
    if (!flat) y.d[2] = out[0];
    y.node = n;
    if (!arg(o, "bias")) return y;
    const SV bias = operand(b, o, "bias");
    if (bias.node >= 0 || count_of(&bias) != cout) die(b, "%s: bias", b->where);
    return with_bias(b, y, bias.data, (int)N, (int)cout);
}

static SV pooling(B *b, const Op *o, const Val *declared, int sub)
{
    const SV x = operand(b, o, "x");
    const int flat = x.rank == 3, ceiling = (int)integer(b, o, "ceil_mode", 0), exclude = (int)integer(b, o, "exclude_padding_from_average", 0);
    long long in[2], out[2];
    Window w;
    const int node = planes(b, &x, in);
    two(b, o, "kernel_sizes", flat, w.k);
    window(b, o, flat, in, &w);
    for (int i = 0; i < 2; i++) {
        long long room = in[i] + w.p[2 * i] + w.p[2 * i + 1] - w.k[i];
        const long long extra = ceiling && room >= 0 ? (w.s[i] - room % w.s[i]) % w.s[i] : 0;
        if (room < 0) die(b, "%s: window larger than its input", b->where);
        // Rounding the output size up adds a last window that reaches past the padding; the declared shape says
        // whether this model has it (a window that would start past the input is left out).
        const long long full = (room + extra) / w.s[i] + 1, want_dim = i == 0 && flat ? 1 : declared->type.rank == x.rank ? declared->type.d[x.rank - 2 + i] : -1;
        const long long want = want_dim < 0 ? -1 : want_dim;       // a declared ? is unknown
        out[i] = room / w.s[i] + 1;
        if (extra && full == want) {
            if (sub == kAvg && !exclude) die(b, "%s: average over a window past the padding", b->where);
            w.p[2 * i + 1] += (int)extra;
            out[i] = full;
        }
        if ((out[i] - 1) * w.s[i] - w.p[2 * i] >= in[i] || w.p[2 * i] >= w.k[i]) die(b, "%s: a window with no input element", b->where);
    }
    const int n = add_unit(b, kPool, node, x.d[0] * x.d[1], out[0], out[1]);
    set_window(&b->u[n], &w);
    b->u[n].sub = sub; b->u[n].exclude_pad = exclude;
    SV y = result(&x, n);
    y.d[x.rank - 1] = out[1];
    if (!flat) y.d[2] = out[0];
    return y;
}

static SV upsample(B *b, const Op *o, int sub)
{
    const SV x = operand(b, o, "x");
    long long in[2], out[2];
    const double f[2] = {real(b, o, "scale_factor_height", 1), real(b, o, "scale_factor_width", 1)};
    if (x.rank != 4) die(b, "%s: operand of %d dimensions", b->where, x.rank);
    const int node = planes(b, &x, in);
    for (int i = 0; i < 2; i++) {
        if (!(f[i] >= 0.01 && f[i] <= 256)) die(b, "%s: factor", b->where);
        if (sub == kNearest && f[i] != floor(f[i])) die(b, "%s: factor %g", b->where, f[i]);
        out[i] = (long long)floor((double)in[i] * f[i] + 1e-3);
        if (out[i] < 1) die(b, "%s: factor", b->where);
    }
    int grid = kHalfPixel;
    if (sub == kLinear) {
        const int corners = (int)integer(b, o, "align_corners", 1), half = (int)integer(b, o, "half_pixel_centers", !corners);
        if (corners && half) die(b, "%s: align_corners with half_pixel_centers", b->where);
        grid = corners ? kAlignCorners : half ? kHalfPixel : kAsymmetric;
    }
    const int n = add_unit(b, kResize, node, x.d[0] * x.d[1], out[0], out[1]);
    b->u[n].sub = sub; b->u[n].grid = grid;
    b->u[n].fy = (double)out[0] / (double)in[0]; b->u[n].fx = (double)out[1] / (double)in[1];
    SV y = result(&x, n);
    y.d[2] = out[0]; y.d[3] = out[1];
    return y;
}

static SV resample(B *b, const Op *o)
{
    const SV x = operand(b, o, "x"), at = operand(b, o, "coordinates");
    if (!is(string(b, o, "sampling_mode", "?"), "bilinear") || !is(string(b, o, "padding_mode", "?"), "constant") ||
        !is(string(b, o, "coordinates_mode", "?"), "normalized_minus_one_to_one") || !integer(b, o, "align_corners", 0) ||
        !is(string(b, o, "coordinates_format", "xy"), "xy") || !is(string(b, o, "coordinates_type", "absolute"), "absolute")) die(b, "%s: sampling form", b->where);
    if (x.rank != 4 || at.rank != 4 || x.d[0] != 1 || at.d[0] != 1 || at.d[3] != 2) die(b, "%s: batch or shape", b->where);
    const float fill = (float)real(b, o, "padding_value", 0);
    const int in = as_node(b, &x, x.d[1], x.d[2], x.d[3]), grid = as_node(b, &at, at.d[1], at.d[2], 2);
    const int n = add_unit(b, kSample, in, x.d[1], at.d[1], at.d[2]);
    b->u[n].in[1] = grid; b->u[n].n_in = 2; b->u[n].lo = fill;
    SV y = result(&x, n);
    y.d[2] = at.d[1]; y.d[3] = at.d[2];
    return y;
}

static SV padding(B *b, const Op *o)
{
    const SV x = operand(b, o, "x");
    long long p[2 * kRank], g[3];
    const int n = ints(b, o, "pad", p, 2 * kRank);
    const Str mode = string(b, o, "mode", "constant");
    const int sub = is(mode, "constant") ? kFill : is(mode, "replicate") ? kReplicate : is(mode, "reflect") ? kReflect : -1;
    int mark[kRank], m[3], amount[3][2] = {{0}};
    Split sp;
    if (sub < 0) die(b, "%s: mode %.*s", b->where, mode.n > 20 ? 20 : mode.n, mode.p);
    if (n < 0 || n % 2 || n / 2 > x.rank) die(b, "%s: pad", b->where);
    const int first = x.rank - n / 2;                        // the amounts are for the last dimensions
    SV out = x;
    for (int i = 0; i < x.rank; i++) {
        const long long before = i < first ? 0 : p[2 * (i - first)], after = i < first ? 0 : p[2 * (i - first) + 1];
        if (before < 0 || after < 0 || before > kMaxDim || after > kMaxDim || (sub == kReflect && (before >= x.d[i] || after >= x.d[i]))) die(b, "%s: pad", b->where);
        out.d[i] += before + after;
        mark[i] = before || after ? 1 + i : x.d[i] == 1 ? -1 : 0;
    }
    if (split(out.d, mark, x.rank, &sp, m)) die(b, "%s: padding over more than three groups of dimensions", b->where);
    for (int k = 0; k < 3; k++) if (m[k] > 0 && m[k] - 1 >= first) { amount[k][0] = (int)p[2 * (m[k] - 1 - first)]; amount[k][1] = (int)p[2 * (m[k] - 1 - first) + 1]; }
    group(x.d, x.rank, sp, g);
    const int in = as_node(b, &x, g[0], g[1], g[2]);
    const float fill = (float)real(b, o, "constant_val", 0);
    const int u = add_unit(b, kPad, in, g[0] + amount[0][0] + amount[0][1], g[1] + amount[1][0] + amount[1][1], g[2] + amount[2][0] + amount[2][1]);
    Unit *q = &b->u[u];
    q->sub = sub; q->lo = fill;
    q->cf = amount[0][0]; q->cb = amount[0][1]; q->pt = amount[1][0]; q->pb = amount[1][1]; q->pl = amount[2][0]; q->pr = amount[2][1];
    return result(&out, u);
}

static SV slice(B *b, const Op *o, int by_size)
{
    SV x = operand(b, o, "x");
    long long begin[kRank], end[kRank], step[kRank], bm[kRank] = {0}, em[kRank] = {0}, sm[kRank] = {0};
    if (ints(b, o, "begin", begin, kRank) != x.rank || ints(b, o, by_size ? "size" : "end", end, kRank) != x.rank) die(b, "%s: begin and end", b->where);
    if (!by_size) {
        for (int i = 0; i < kRank; i++) step[i] = 1;
        ints(b, o, "stride", step, kRank); ints(b, o, "begin_mask", bm, kRank); ints(b, o, "end_mask", em, kRank); ints(b, o, "squeeze_mask", sm, kRank);
        for (int i = 0; i < x.rank; i++) if (step[i] != 1 && !sm[i]) die(b, "%s: stride %lld", b->where, step[i]);
    }
    SV y = x;
    for (int i = 0; i < x.rank; i++) {
        const long long d = x.d[i];
        long long from = bm[i] && !sm[i] ? 0 : begin[i] < 0 ? begin[i] + d : begin[i], to;
        if (by_size) to = end[i] == -1 ? d : from + end[i];
        else to = sm[i] ? from + 1 : em[i] ? d : end[i] < 0 ? end[i] + d : end[i] > d ? d : end[i];
        y = view(b, y, i, from, to - from);
    }
    SV out = y;
    out.rank = 0;
    for (int i = 0; i < x.rank; i++) if (!sm[i]) out.d[out.rank++] = y.d[i];
    return out;
}

static SV softmax(B *b, const Op *o)
{
    const SV x = operand(b, o, "x");
    Split sp;
    long long g[3];
    const int run = one_axis(b, x.d, x.rank, integer(b, o, "axis", -1), &sp);
    group(x.d, x.rank, sp, g);
    const int n = add_unit(b, kSoftmax, as_node(b, &x, g[0], g[1], g[2]), g[0], g[1], g[2]);
    b->u[n].axis = run;
    return result(&x, n);
}

static SV reduction(B *b, const Op *o, int sub)
{
    const SV x = operand(b, o, "x");
    long long axes[kRank];
    int bits = 0;
    const int n = ints(b, o, "axes", axes, kRank), keep = (int)integer(b, o, "keep_dims", 0);
    for (int i = 0; i < n; i++) {
        const long long a = axes[i] < 0 ? axes[i] + x.rank : axes[i];
        if (a < 0 || a >= x.rank) die(b, "%s: axes", b->where);
        bits |= 1 << a;
    }
    if (n <= 0) bits = (1 << x.rank) - 1;
    SV y = reduce(b, x, bits, sub);
    if (keep) return y;
    SV out = y;
    out.rank = 0;
    for (int i = 0; i < x.rank; i++) if (!(bits >> i & 1)) out.d[out.rank++] = x.d[i];
    return out;
}

// The last dimensions of x as rows: each less its mean and by the root of its variance, then times gamma plus beta.
static SV layer_norm(B *b, const Op *o)
{
    SV x = operand(b, o, "x");
    long long axes[kRank], g[3];
    int bits = 0;
    const int n = ints(b, o, "axes", axes, kRank);
    for (int i = 0; i < n; i++) { const long long a = axes[i] < 0 ? axes[i] + x.rank : axes[i]; if (a < 0 || a >= x.rank) die(b, "%s: axes", b->where); bits |= 1 << a; }
    if (n < 1 || bits != ((1 << x.rank) - 1) - ((1 << (x.rank - n)) - 1)) die(b, "%s: axes that are not the last ones", b->where);
    group(x.d, x.rank, (Split){x.rank > n ? x.rank - n - 1 : 0, x.rank - n}, g);
    if (g[0] > kMaxDim || g[1] > kMaxDim || g[2] > kMaxDim) die(b, "%s: tensor size", b->where);
    const float eps = (float)real(b, o, "epsilon", 1e-5);
    if (!(eps > 0)) die(b, "%s: epsilon", b->where);              // the DSP would take one of its own
    const int k = add_unit(b, kNorm, as_node(b, &x, g[0], g[1], g[2]), g[0], g[1], g[2]);
    b->u[k].lo = eps;
    SV y = result(&x, k);
    if (arg(o, "gamma")) y = elementwise(b, kMul, y, operand(b, o, "gamma"));
    return arg(o, "beta") ? elementwise(b, kAdd, y, operand(b, o, "beta")) : y;
}

// select(cond = equal(x, a number), a = a number, b = x): x with that number replaced. The only comparison that is read.
static SV replace(B *b, const Op *o)
{
    const Arg *c = arg(o, "cond"), *other = arg(o, "b");
    const Val *v = c && c->kind == aRef ? find(b, c->ref) : NULL;
    const Op *e = v && v->op >= 0 && v->bound < 0 && is(b->op[v->op].name, "equal") ? &b->op[v->op] : NULL;
    const Arg *x = e ? arg(e, "x") : NULL;
    if (!x || x->kind != aRef || !other || other->kind != aRef || !same(x->ref, other->ref)) die(b, "%s: a selection that does not replace a number", b->where);
    const float what = (float)real(b, e, "y", NAN), with = (float)real(b, o, "a", NAN);
    if (isnan(what) || isnan(with)) die(b, "%s: a selection that does not replace a number", b->where);
    const SV s = operand(b, o, "b");
    return neuron(b, &s, kReplace, what, with);
}

static SV linear(B *b, const Op *o)
{
    const SV x = operand(b, o, "x"), weight = operand(b, o, "weight");
    if (x.rank < 1 || weight.rank != 2 || weight.d[1] != x.d[x.rank - 1]) die(b, "%s: shapes do not go together", b->where);
    const long long in = weight.d[1], out = weight.d[0];
    const int has_bias = arg(o, "bias") != NULL;
    SV bias = {0}, y = x;
    if (has_bias) { bias = operand(b, o, "bias"); if (count_of(&bias) != out && count_of(&bias) != 1) die(b, "%s: bias", b->where); }
    y.d[x.rank - 1] = out;
    if (count_of(&x) == in && weight.node < 0 && (!has_bias || (bias.node < 0 && count_of(&bias) == out))) {      // one vector: a 1 x 1 convolution
        const int n = add_unit(b, kConv, as_node(b, &x, in, 1, 1), out, 1, 1);
        Unit *u = &b->u[n];
        u->kh = u->kw = 1; u->cin = (int)in;
        u->kernel = malloc((size_t)(in * out) * sizeof(float));
        if (!u->kernel) die(b, "out of memory");
        memcpy(u->kernel, weight.data, (size_t)(in * out) * sizeof(float));
        y.node = n; y.data = NULL;
        return has_bias ? with_bias(b, y, bias.data, 1, (int)out) : y;
    }
    int lx[kRank], lo[kRank];
    const int lw[2] = {'o', 'k'};
    for (int i = 0; i < x.rank; i++) lx[i] = lo[i] = i + 1;
    lx[x.rank - 1] = 'k'; lo[x.rank - 1] = 'o';
    y = contract(b, x, lx, weight, lw, lo, x.rank);
    return has_bias ? elementwise(b, kAdd, y, bias) : y;
}

static SV matmul(B *b, const Op *o)
{
    const SV x = operand(b, o, "x"), y = operand(b, o, "y");
    const int tx = (int)integer(b, o, "transpose_x", 0), ty = (int)integer(b, o, "transpose_y", 0);
    if (x.rank < 2 || y.rank < 2) die(b, "%s: operand of one dimension", b->where);
    const int r = x.rank > y.rank ? x.rank : y.rank;
    int lx[kRank], ly[kRank], lo[kRank];
    for (int i = 0; i < x.rank - 2; i++) lx[i] = i + r - x.rank + 1;                 // batch dimensions, counted from the right
    for (int i = 0; i < y.rank - 2; i++) ly[i] = i + r - y.rank + 1;
    for (int i = 0; i < r - 2; i++) lo[i] = i + 1;
    lx[x.rank - 2] = tx ? 'k' : 'n'; lx[x.rank - 1] = tx ? 'n' : 'k';
    ly[y.rank - 2] = ty ? 'm' : 'k'; ly[y.rank - 1] = ty ? 'k' : 'm';
    lo[r - 2] = 'n'; lo[r - 1] = 'm';
    if (x.d[x.rank - (tx ? 2 : 1)] != y.d[y.rank - (ty ? 1 : 2)]) die(b, "%s: shapes do not go together", b->where);
    return contract(b, x, lx, y, ly, lo, r);
}

static SV einsum(B *b, const Op *o)
{
    const Str eq = string(b, o, "equation", "");
    const Arg *v = arg(o, "values");
    if (!v || v->kind != aTuple || v->n_items != 2) die(b, "%s: operands", b->where);
    const SV x = read_arg(b, &v->item[0], "values"), y = read_arg(b, &v->item[1], "values");
    int list[3][kRank], n[3] = {0}, at = 0;
    for (int i = 0; i < eq.n; i++) {
        const char c = eq.p[i];
        if (c == ' ') continue;
        if (c == ',' && at == 0) { at = 1; continue; }
        if (c == '-' && at == 1 && i + 1 < eq.n && eq.p[i + 1] == '>') { at = 2; i++; continue; }
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) || n[at] == kRank) die(b, "%s: equation %.*s", b->where, eq.n > 60 ? 60 : eq.n, eq.p);
        list[at][n[at]++] = c;
    }
    if (at != 2 || n[0] != x.rank || n[1] != y.rank) die(b, "%s: equation %.*s", b->where, eq.n > 60 ? 60 : eq.n, eq.p);
    for (int i = 0; i < n[2]; i++) for (int k = 0; k < i; k++) if (list[2][i] == list[2][k]) die(b, "%s: a dimension named twice", b->where);
    return contract(b, x, list[0], y, list[1], list[2], n[2]);
}

static void set(B *b, Val *v, SV s)
{
    check(b, v, &s);
    s.node = plain(b, &s); s.data = NULL;
    v->sv = s;
}

// Whole numbers that follow from the shapes: they stay numbers, for the parameters of later operations.
static void known(B *b, Val *v, SV s)
{
    const size_t bytes = (size_t)count_of(&s) * sizeof(float);
    check(b, v, &s);
    if (s.node >= 0 || !s.data || !whole(v->type.t) || count_of(&s) > kMaxInputs) die(b, "%s: whole numbers that are computed", b->where);
    s.data = memcpy(take(b, &b->keep, bytes), s.data, bytes);
    v->sv = s;
}
// One dimension of a tensor's shape, all of them put together again, and conversions between.
static int whole_numbers(B *b, const Op *o, Val *v)
{
    float at[kMaxInputs];
    long long which[kMaxInputs];
    SV s = {.rank = 1, .node = -1, .data = at};
    if (is(o->name, "shape")) {
        const SV x = operand(b, o, "x");
        s.d[0] = x.rank;
        for (int i = 0; i < x.rank; i++) at[i] = (float)x.d[i];
    } else if (is(o->name, "gather") && whole(v->type.t)) {
        const SV x = operand(b, o, "x");
        const int n = ints(b, o, "indices", which, kMaxInputs);
        if (x.node >= 0 || !x.data || x.rank != 1 || n < 1 || integer(b, o, "axis", 0) || integer(b, o, "batch_dims", 0)) die(b, "%s: whole numbers that are computed", b->where);
        for (int i = 0; i < n; i++) {
            const long long k = which[i] < 0 ? which[i] + x.d[0] : which[i];
            if (k < 0 || k >= x.d[0]) die(b, "%s: indices", b->where);
            at[i] = x.data[k];
        }
        s.rank = v->type.rank ? 1 : 0; s.d[0] = n;
        if (!s.rank && n != 1) die(b, "%s: indices", b->where);
    } else if (is(o->name, "concat") && whole(v->type.t)) {
        const Arg *a = arg(o, "values");
        long long n = 0;
        if (!a || a->kind != aTuple || integer(b, o, "axis", 0) || integer(b, o, "interleave", 0)) die(b, "%s: operands", b->where);
        for (int i = 0; i < a->n_items; i++) {
            const SV x = read_arg(b, &a->item[i], "values");
            const long long k = count_of(&x);
            if (x.node >= 0 || !x.data || x.rank > 1 || n + k > kMaxInputs) die(b, "%s: whole numbers that are computed", b->where);
            memcpy(at + n, x.data, (size_t)k * sizeof *at);
            n += k;
        }
        s.d[0] = n;
    } else if (is(o->name, "cast") && whole(v->type.t)) {
        s = operand(b, o, "x");
        if (s.node < 0) for (long long i = 0; i < count_of(&s); i++) if (s.data[i] != truncf(s.data[i]) || fabsf(s.data[i]) > 0x1p24f) die(b, "%s: whole numbers", b->where);
    } else return 0;
    known(b, v, s);
    return 1;
}

static void translate(B *b, const Op *o)
{
    static const struct { const char *name; int sub; } elt[] = {{"add", kAdd}, {"sub", kSub}, {"mul", kMul}, {"real_div", kDiv}, {"maximum", kMax}, {"minimum", kMin}};
    Val *v = &b->val[o->first_out];
    const Str n = o->name;
    snprintf(b->where, sizeof b->where, "%.*s %.*s", n.n > 40 ? 40 : n.n, n.p, v->name.n > 50 ? 50 : v->name.n, v->name.p);
    for (size_t i = 0; i < sizeof elt / sizeof elt[0]; i++) if (is(n, elt[i].name)) { set(b, v, elementwise(b, elt[i].sub, operand(b, o, "x"), operand(b, o, "y"))); return; }
    if (is(n, "split")) {
        const SV x = operand(b, o, "x");
        long long size[kMaxInputs], axis = integer(b, o, "axis", 0), at = 0;
        const int given = ints(b, o, "split_sizes", size, kMaxInputs);
        if (axis < 0) axis += x.rank;
        if (axis < 0 || axis >= x.rank) die(b, "%s: axis", b->where);
        if (given < 0 ? x.d[axis] % o->n_out : given != o->n_out) die(b, "%s: sizes", b->where);
        for (int i = 0; i < o->n_out; i++) { const long long k = given < 0 ? x.d[axis] / o->n_out : size[i]; set(b, &b->val[o->first_out + i], view(b, x, (int)axis, at, k)); at += k; }
        return;
    }
    if (o->n_out != 1) die(b, "operation %.*s is not served", n.n > 80 ? 80 : n.n, n.p);
    if (is(n, "equal") || whole_numbers(b, o, v)) return;       // equal: read by the selection that asks for it (replace())
    if (is(n, "conv")) set(b, v, convolution(b, o));
    else if (is(n, "linear")) set(b, v, linear(b, o));
    else if (is(n, "matmul")) set(b, v, matmul(b, o));
    else if (is(n, "einsum")) set(b, v, einsum(b, o));
    else if (is(n, "relu")) { const SV x = operand(b, o, "x"); set(b, v, neuron(b, &x, kRelu, 0, 0)); }
    else if (is(n, "relu6")) { const SV x = operand(b, o, "x"); set(b, v, neuron(b, &x, kClamp, 0, 6)); }
    else if (is(n, "sigmoid")) { const SV x = operand(b, o, "x"); set(b, v, neuron(b, &x, kSigmoid, 0, 0)); }
    else if (is(n, "tanh")) { const SV x = operand(b, o, "x"); set(b, v, neuron(b, &x, kTanh, 0, 0)); }
    else if (is(n, "exp")) { const SV x = operand(b, o, "x"); set(b, v, neuron(b, &x, kExp, 0, 0)); }
    else if (is(n, "gelu")) {
        const SV x = operand(b, o, "x");
        if (!is(string(b, o, "mode", "EXACT"), "TANH_APPROXIMATION")) die(b, "%s: mode", b->where);
        set(b, v, neuron(b, &x, kGelu, 0, 0));
    }
    else if (is(n, "select")) set(b, v, replace(b, o));
    else if (is(n, "layer_norm")) set(b, v, layer_norm(b, o));
    else if (is(n, "silu")) { SV x = operand(b, o, "x"); x = result(&x, plain(b, &x)); set(b, v, elementwise(b, kMul, x, neuron(b, &x, kSigmoid, 0, 0))); }
    else if (is(n, "square")) { SV x = operand(b, o, "x"); x = result(&x, plain(b, &x)); set(b, v, elementwise(b, kMul, x, x)); }
    else if (is(n, "clip")) {
        const SV x = operand(b, o, "x");
        const float lo = (float)real(b, o, "alpha", -INFINITY), hi = (float)real(b, o, "beta", INFINITY);
        if (!(lo <= hi)) die(b, "%s: range", b->where);
        set(b, v, neuron(b, &x, kClamp, lo, hi));
    }
    else if (is(n, "avg_pool")) set(b, v, pooling(b, o, v, kAvg));
    else if (is(n, "max_pool")) set(b, v, pooling(b, o, v, kPoolMax));
    else if (is(n, "reduce_mean")) set(b, v, reduction(b, o, kAvg));
    else if (is(n, "reduce_sum")) set(b, v, reduction(b, o, kSum));
    else if (is(n, "reduce_max")) set(b, v, reduction(b, o, kPoolMax));
    else if (is(n, "concat")) {
        const Arg *a = arg(o, "values");
        SV part[kMaxInputs];
        if (!a || a->kind != aTuple || a->n_items < 1 || a->n_items > kMaxInputs) die(b, "%s: operands", b->where);
        if (integer(b, o, "interleave", 0)) die(b, "%s: interleave", b->where);
        for (int i = 0; i < a->n_items; i++) part[i] = read_arg(b, &a->item[i], "values");
        set(b, v, concat(b, part, a->n_items, integer(b, o, "axis", 0)));
    }
    else if (is(n, "tile")) {
        SV x = operand(b, o, "x");
        long long reps[kRank];
        if (ints(b, o, "reps", reps, kRank) != x.rank) die(b, "%s: reps", b->where);
        x = result(&x, plain(b, &x));
        for (int i = 0; i < x.rank; i++) {
            SV part[kMaxInputs];
            if (reps[i] < 1 || reps[i] > kMaxInputs) die(b, "%s: reps", b->where);
            for (int k = 0; k < reps[i]; k++) part[k] = x;
            if (reps[i] > 1) x = concat(b, part, (int)reps[i], i);
        }
        set(b, v, x);
    }
    else if (is(n, "reshape") || is(n, "squeeze") || is(n, "expand_dims") || is(n, "identity") || is(n, "cast")) {
        SV x = operand(b, o, "x");
        if (v->type.t != tFloat16 && v->type.t != tFloat32 && v->type.t != tUInt8) die(b, "%s: result is not a float tensor", b->where);
        // A declared ? (a flexible dimension) takes the operand's element count divided by the known dimensions.
        const long long total = count_of(&x);
        long long known = 1, dims[kRank];
        int unknown = 0;
        for (int i = 0; i < v->type.rank; i++) {
            dims[i] = v->type.d[i];
            if (dims[i] < 0) unknown++; else known *= dims[i];
            if (known > kMaxElems) die(b, "%s: shape", b->where);
        }
        if (unknown > 1 || known < 1 || total % known) die(b, "%s: shape", b->where);
        for (int i = 0; i < v->type.rank; i++) if (dims[i] < 0) dims[i] = total / known;
        if (unknown ? known * (total / known) != total : known != total) die(b, "%s: shape", b->where);
        if (is(n, "cast") || is(n, "identity")) check(b, v, &x);
        x.rank = v->type.rank;
        memcpy(x.d, dims, sizeof x.d);
        set(b, v, x);
    }
    else if (is(n, "transpose")) {
        const SV x = operand(b, o, "x");
        long long p[kRank];
        int perm[kRank], seen = 0;
        if (ints(b, o, "perm", p, kRank) != x.rank) die(b, "%s: perm", b->where);
        for (int i = 0; i < x.rank; i++) {
            if (p[i] < 0) p[i] += x.rank;
            if (p[i] < 0 || p[i] >= x.rank || (seen >> p[i] & 1)) die(b, "%s: perm", b->where);
            seen |= 1 << p[i]; perm[i] = (int)p[i];
        }
        set(b, v, transpose(b, x, perm));
    }
    else if (is(n, "pad")) set(b, v, padding(b, o));
    else if (is(n, "slice_by_index")) set(b, v, slice(b, o, 0));
    else if (is(n, "slice_by_size")) set(b, v, slice(b, o, 1));
    else if (is(n, "softmax")) set(b, v, softmax(b, o));
    else if (is(n, "upsample_bilinear")) set(b, v, upsample(b, o, kLinear));
    else if (is(n, "upsample_nearest_neighbor")) set(b, v, upsample(b, o, kNearest));
    else if (is(n, "resample")) set(b, v, resample(b, o));
    else die(b, "operation %.*s is not served", n.n > 80 ? 80 : n.n, n.p);
}

// ---- the cut

// The model's tensor for a name in the compiled program. Core ML's compiler marks outputs with "@output"; when it splits
// a model between engines, the tensors at the seams carry the name of the engine they go to (seen: _ane, _bnns). A tensor
// that is a result of the function too has "MEM_OPT" in hexadecimal before that (seen: hidden_embed_4D454D5F4F5054_bnns).
static Val *bound_value(B *b, const char *name, int output)
{
    static const char *const seam[] = {"_ane", "_bnns"};
    Str s = {name, (int)strlen(name)};
    static const char mark[] = "@output", kept[] = "_4D454D5F4F5054";
    const int ml = (int)sizeof mark - 1, kl = (int)sizeof kept - 1;
    if (output && s.n > ml && !memcmp(s.p + s.n - ml, mark, (size_t)ml)) s.n -= ml;
    Val *v = find(b, s);
    for (size_t i = 0; !v && i < sizeof seam / sizeof seam[0]; i++) {
        const int l = (int)strlen(seam[i]);
        if (s.n <= l || memcmp(s.p + s.n - l, seam[i], (size_t)l)) continue;
        const Str own = {s.p, s.n - l};
        v = find(b, own);
        if (!v && own.n > kl && !memcmp(own.p + own.n - kl, kept, (size_t)kl)) v = find(b, (Str){own.p, own.n - kl});
    }
    if (!v) die(b, "tensor %.100s of the compiled program is not in model.mil", name);
    if (v->lit) die(b, "tensor %.100s of the compiled program is a constant in model.mil", name);
    return v;
}

// The program's [N, C, H, W] against the model's shape, both with leading ones. The element type is a float, or type.
static void match(B *b, const Val *v, const char *name, const long long d[4], DType type)
{
    int ok = v->type.rank <= 4;
    for (int i = 0; ok && i < 4; i++) {
        const long long want = i < 4 - v->type.rank ? 1 : v->type.d[i - (4 - v->type.rank)];
        ok = want < 0 || d[i] == want;                        // a declared ? (flexible dimension) matches
    }
    if (!ok) die(b, "tensor %.80s: [%lld, %lld, %lld, %lld] in the compiled program, another shape in model.mil", name, d[0], d[1], d[2], d[3]);
    if (v->type.t != tFloat16 && v->type.t != tFloat32 && v->type.t != type) die(b, "tensor %.80s is not a float tensor in model.mil", name);
}

// The same, with the executor's shape in out.
static void match_unit(B *b, const Val *v, const AHWTensor *t, long long out[3])
{
    const long long d[4] = {t->n, t->c, t->h, t->w};
    match(b, v, t->name, d, t->type == kAHWUInt8 ? tUInt8 : tFloat32);
    if (t->n > 1 && (t->interleave != 1 || t->batch != t->plane * t->c)) die(b, "tensor %.80s: batch layout", t->name);
    out[0] = d[0] * d[1]; out[1] = d[2]; out[2] = d[3];
}

static void need(B *b, const Arg *a)
{
    for (int i = 0; i < a->n_items; i++) need(b, &a->item[i]);
    Val *v = a->kind == aRef ? find(b, a->ref) : NULL;
    if (a->kind == aRef && !v) die(b, "model.mil uses %.*s without defining it", a->ref.n > 80 ? 80 : a->ref.n, a->ref.p);
    if (v) v->needed = 1;
}

// Which operations lie between the bound inputs and the needed outputs: from the last to the first, stopping at the inputs.
static void mark(B *b)
{
    for (int i = b->n_op - 1; i >= 0; i--) {
        Op *o = &b->op[i];
        for (int j = 0; j < o->n_out; j++) { const Val *v = &b->val[o->first_out + j]; o->needed |= v->needed && v->bound < 0; }
        if (o->needed) for (int j = 0; j < o->n_args; j++) need(b, &o->arg[j]);
    }
    for (int i = 0; i < b->n_val; i++) if (b->val[i].needed && b->val[i].op < 0 && b->val[i].bound < 0)
        die(b, "the function input %.*s is needed, and the compiled program does not take it", b->val[i].name.n > 80 ? 80 : b->val[i].name.n, b->val[i].name.p);
}

static Val *tensor_of(B *b, Val *v, const char *name);
static void check_shapes(B *b, const APProcedure *q, const Func *f);

static void build(B *b, const void *ctx)
{
    const AHWProgram *p = ctx;
    // The procedure the compiled program's descriptors belong to (one procedure here): its function and configuration.
    APProcedure tq = {0};
    APPort *tp = take(b, &b->temp, (size_t)(p->count + 1) * sizeof *tp);
    memset(tp, 0, (size_t)(p->count + 1) * sizeof *tp);
    snprintf(tq.name, sizeof tq.name, "%.*s", (int)sizeof tq.name - 1, p->procedure);
    tq.port = tp;
    for (int i = 0; i < p->count; i++) {
        const AHWTensor *t = &p->t[i];
        APPort *a = &tp[i];
        a->output = t->output; a->elem_bytes = t->type; a->n = t->n; a->c = t->c; a->d = 1; a->h = t->h; a->w = t->w;
        a->interleave = t->interleave; a->batch = t->batch; a->plane = t->plane; a->row = t->row;
        snprintf(a->name, sizeof a->name, "%s", t->name);
        *(t->output ? &tq.n_out : &tq.n_in) += 1;
    }
    const Func *f = func_for(b, &tq);
    check_shapes(b, &tq, f);
    AGGraph *g = b->g = calloc(1, sizeof *g);
    if (!g) die(b, "out of memory");
    for (int i = 0; i < p->count; i++) if (p->t[i].output) g->n_out++; else g->n_in++;
    if (g->n_in < 1 || g->n_in > kMaxInputs) die(b, "%d inputs", g->n_in);
#define ROOM(f, n) if (!(g->f = calloc((size_t)(n) + 1, sizeof *g->f))) die(b, "out of memory")
    ROOM(out_value, g->n_out); ROOM(out_name, g->n_out); ROOM(out_row, g->n_out); ROOM(out_plane, g->n_out); ROOM(out_bytes, g->n_out);
    ROOM(in_row, g->n_in); ROOM(in_plane, g->n_in); ROOM(in_bytes, g->n_in); ROOM(in_interleave, g->n_in);
    g->from_mil = 1;
    snprintf(g->net_name, sizeof g->net_name, "%s", p->procedure);
    int k = 0;
    for (int i = 0; i < p->count; i++) if (!p->t[i].output) {
        const AHWTensor *t = &p->t[i];
        Val *v = bound_value(b, t->name, 0);
        Val *u = tensor_of(b, v, t->name);             // a picture is bound as the tensor the model makes of it
        long long s[3];
        match_unit(b, u, t, s);
        if (u->bound >= 0) die(b, "tensor %.80s is bound twice", t->name);
        snprintf(b->where, sizeof b->where, "input");
        const int n = add_unit(b, -1, -1, s[0], s[1], s[2]);
        free(b->u[n].name);
        if (!(b->u[n].name = strdup(t->name))) die(b, "out of memory");
        g->in_row[k] = t->row; g->in_plane[k] = t->plane; g->in_bytes[k] = t->type; g->in_interleave[k] = t->interleave;
        u->bound = k++;
        // The bound value's shape is the descriptor's: the model's declared ? dimensions take the concrete ones.
        const long long td[4] = {t->n, t->c, t->h, t->w};
        u->sv.rank = u->type.rank;
        memset(u->sv.d, 0, sizeof u->sv.d);
        for (int j = 0; j < u->type.rank; j++) u->sv.d[j] = u->type.d[j] > 0 ? u->type.d[j] : td[4 - u->type.rank + j];
        u->sv.node = n;
    }
    for (int i = 0; i < p->count; i++) if (p->t[i].output) bound_value(b, p->t[i].name, 1)->needed = 1;
    mark(b);
    for (int i = 0; i < b->n_op; i++) if (b->op[i].needed && !is(b->op[i].name, "const") && !is(b->op[i].name, "constexpr_affine_dequantize") &&
                                          !is(b->op[i].name, "constexpr_blockwise_shift_scale")) {
        translate(b, &b->op[i]);
        drop(&b->temp);
    }
    k = 0;
    for (int i = 0; i < p->count; i++) if (p->t[i].output) {
        const AHWTensor *t = &p->t[i];
        const Val *v = bound_value(b, t->name, 1);
        long long s[3];
        match_unit(b, v, t, s);
        if (t->type == kAHWUInt8 || t->interleave != 1) die(b, "tensor %.80s: output layout", t->name);
        if (v->sv.node < 0) die(b, "output %.80s is a constant", t->name);
        snprintf(b->where, sizeof b->where, "output");
        g->out_value[k] = as_node(b, &v->sv, s[0], s[1], s[2]);
        g->out_row[k] = t->row; g->out_plane[k] = t->plane; g->out_bytes[k] = t->type;
        if (!(g->out_name[k] = strdup(t->name))) die(b, "out of memory");
        k++;
    }
#undef ROOM
    // The graph's order: inputs, constants, units.
    int *final = b->final = calloc((size_t)b->n_u + 1, sizeof *final);
    Unit *v = calloc((size_t)b->n_u + 1, sizeof *v);
    if (!final || !v) { free(v); die(b, "out of memory"); }
    int at = 0;
    for (int pass = -1; pass >= -3; pass--) for (int i = 0; i < b->n_u; i++) {
        const int kind = b->u[i].kind;
        if (pass == -3 ? kind < 0 : kind != pass) continue;
        final[i] = at; v[at++] = b->u[i];
        if (kind == -2) g->n_const++; else if (kind >= 0) g->n_units++;
    }
    free(b->u); b->u = NULL;                    // the graph owns the units now
    b->n_u = 0;
    g->v = v;
    for (int i = g->n_in + g->n_const; i < at; i++) for (int j = 0; j < v[i].n_in; j++) { v[i].in[j] = final[v[i].in[j]]; v[v[i].in[j]].last_use = i; v[v[i].in[j]].readers++; }
    for (int i = 0; i < g->n_out; i++) { g->out_value[i] = final[g->out_value[i]]; v[g->out_value[i]].is_output = 1; }
}

// Read and parse the model, then do the work with it. 0, or -1 with the reason in err. The graph the work made is in *made.
static int with_model(const char *model_mil, const AGOpeners *openers, void (*work)(B *, const void *), const void *ctx, AGGraph **made, char *err, size_t errlen)
{
    char bundle[1100];
    const char *slash = model_mil ? strrchr(model_mil, '/') : NULL;
    B *b = calloc(1, sizeof *b);
    if (!b || !slash || slash == model_mil || snprintf(bundle, sizeof bundle, "%.*s", (int)(slash - model_mil), model_mil) >= (int)sizeof bundle) {
        free(b);
        if (err && errlen) snprintf(err, errlen, "model path");
        return -1;
    }
    b->err = err; b->errlen = errlen; b->bundle = bundle; b->openers = openers; b->budget = kMaxElems;
    int fd = openers && openers->model ? openers->model(openers->ctx, bundle, slash + 1) : open(model_mil, O_RDONLY | O_NONBLOCK);
    struct stat st;
    char *text = NULL;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 1 || st.st_size > kMaxText) { if (err && errlen) snprintf(err, errlen, "%.120s not readable", model_mil); }
    else if (!(text = malloc((size_t)st.st_size + 1)) || pread(fd, text, (size_t)st.st_size, 0) != st.st_size) { free(text); text = NULL; if (err && errlen) snprintf(err, errlen, "%.120s: read error", model_mil); }
    if (fd >= 0) close(fd);
    int rc = -1;
    volatile int parsed = 0;                                    // set after setjmp: kept across a longjmp
    if (text) {
        text[st.st_size] = 0;
        b->text = b->at = text; b->end = text + st.st_size;
        if (!setjmp(b->out)) { parse(b); parsed = 1; work(b, ctx); if (made) { *made = b->g; b->g = NULL; } rc = 0; }
    }
    ag_free(b->g);
    for (int i = 0; i < b->n_u; i++) { free(b->u[i].name); free(b->u[i].kernel); free(b->u[i].scale); free(b->u[i].bias); free(b->u[i].data); }
    for (int i = 0; i < b->n_file; i++) close(b->file[i].fd);
    for (Func *f = b->funcs; f; f = f->next) { free(f->op); free(f->val); an_free(&f->number); }
    if (!parsed) { free(b->op); free(b->val); an_free(&b->number); }      // the function being parsed when the parse stopped
    drop(&b->keep); drop(&b->temp);
    free(b->u); free(b->final); free(text); free(b);
    return rc;
}

// ---- the graph cache's digest: model.mil, the weight files it names, and the compiled program's tensors

static void digest_u64(CC_SHA256_CTX *c, uint64_t v)
{
    unsigned char b[8];
    for (int i = 0; i < 8; i++) b[i] = (unsigned char)(v >> (8 * i));
    CC_SHA256_Update(c, b, sizeof b);
}

static int open_named(const AGOpeners *openers, const char *bundle, const char *rel)
{
    if (openers && openers->model) return openers->model(openers->ctx, bundle, rel);
    char path[2100];
    if (snprintf(path, sizeof path, "%s/%s", bundle, rel) >= (int)sizeof path) return -1;
    return open(path, O_RDONLY | O_NONBLOCK);
}

// SHA-256 of a fixed label, the model.mil's bytes, each weight file's path and bytes (in the text's order), and the
// procedure's descriptors. 0, or -1 when a file the model names cannot be read.
static int mil_digest(const char *model_mil, const AHWProgram *program, const AGOpeners *openers, unsigned char out[32])
{
    const char *slash = model_mil ? strrchr(model_mil, '/') : NULL;
    char bundle[1100];
    if (!slash || slash == model_mil || snprintf(bundle, sizeof bundle, "%.*s", (int)(slash - model_mil), model_mil) >= (int)sizeof bundle) return -1;
    const int fd = open_named(openers, bundle, slash + 1);
    struct stat st;
    if (fd < 0) return -1;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 1 || st.st_size > kMaxText) { close(fd); return -1; }
    char *text = malloc((size_t)st.st_size + 1);
    if (!text || pread(fd, text, (size_t)st.st_size, 0) != st.st_size) { free(text); close(fd); return -1; }
    close(fd);
    text[st.st_size] = 0;
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    static const char label[] = "piano-ane-mil-graph 1\n";
    CC_SHA256_Update(&c, label, sizeof label - 1);
    digest_u64(&c, (uint64_t)st.st_size);
    CC_SHA256_Update(&c, text, (CC_LONG)st.st_size);
    static const char mark[] = "\"@model_path/";
    const size_t ml = sizeof mark - 1;
    char seen[16][1024];
    int n_seen = 0, rc = 0;
    const char *end_text = text + st.st_size;
    for (const char *p = text; rc == 0 && p < end_text;) {
        const char *found = memmem(p, (size_t)(end_text - p), mark, ml);
        if (!found) break;
        const char *start = found + ml, *end = memchr(start, '"', (size_t)(end_text - start));
        p = found + 1;
        if (!end) continue;
        const size_t rl = (size_t)(end - start);
        if (rl < 1 || rl >= sizeof seen[0]) { rc = -1; break; }
        int dup = 0;
        for (int i = 0; i < n_seen && !dup; i++) dup = strlen(seen[i]) == rl && !memcmp(seen[i], start, rl);
        if (dup) continue;
        if (n_seen == (int)(sizeof seen / sizeof seen[0])) { rc = -1; break; }
        memcpy(seen[n_seen], start, rl);
        seen[n_seen][rl] = 0;
        const int wfd = open_named(openers, bundle, seen[n_seen++]);
        struct stat wst;
        if (wfd < 0 || fstat(wfd, &wst) || !S_ISREG(wst.st_mode) || wst.st_size < 0) { if (wfd >= 0) close(wfd); rc = -1; break; }
        digest_u64(&c, rl); CC_SHA256_Update(&c, seen[n_seen - 1], (CC_LONG)rl);
        digest_u64(&c, (uint64_t)wst.st_size);
        char buf[1 << 16];
        for (off_t at = 0; at < wst.st_size && rc == 0;) {
            const size_t want = (size_t)(wst.st_size - at) < sizeof buf ? (size_t)(wst.st_size - at) : sizeof buf;
            const ssize_t k = pread(wfd, buf, want, at);
            if (k <= 0) rc = -1; else { CC_SHA256_Update(&c, buf, (CC_LONG)k); at += k; }
        }
        close(wfd);
    }
    free(text);
    if (rc) return -1;
    const size_t pl = strlen(program->procedure);
    digest_u64(&c, (uint64_t)pl); CC_SHA256_Update(&c, program->procedure, (CC_LONG)pl);
    digest_u64(&c, (uint64_t)program->count);
    for (int i = 0; i < program->count; i++) {
        const AHWTensor *t = &program->t[i];
        const size_t nl = strlen(t->name);
        digest_u64(&c, (uint64_t)nl); CC_SHA256_Update(&c, t->name, (CC_LONG)nl);
        digest_u64(&c, (uint64_t)t->output); digest_u64(&c, (uint64_t)t->type); digest_u64(&c, (uint64_t)t->interleave);
        digest_u64(&c, (uint64_t)t->n); digest_u64(&c, (uint64_t)t->c); digest_u64(&c, (uint64_t)t->h); digest_u64(&c, (uint64_t)t->w);
        digest_u64(&c, (uint64_t)t->batch); digest_u64(&c, (uint64_t)t->plane); digest_u64(&c, (uint64_t)t->row);
    }
    CC_SHA256_Final(out, &c);
    return 0;
}

AGGraph *ag_load_mil(const char *model_mil, const AHWProgram *program, const AGOpeners *openers, char *err, size_t errlen)
{
    ACConfig cfg;
    unsigned char d[32];
    const int cache = openers && openers->cache_root;
    const int have = cache && mil_digest(model_mil, program, openers, d) == 0;
    if (cache) cfg = (ACConfig){.root = openers->cache_root, .version = openers->cache_version, .limit = openers->cache_limit};
    if (have) {
        size_t len = 0;
        void *buf = acache_load(&cfg, "graph", d, &len);
        if (buf) {
            AGGraph *g = ag_unpack(buf, len);
            if (g) { g->has_digest = 1; memcpy(g->digest, d, 32); g->from_cache = 1; return g; }
        }
    }
    AGGraph *g = NULL;
    if (with_model(model_mil, openers, build, program, &g, err, errlen)) return NULL;
    if (have) {
        g->has_digest = 1;
        memcpy(g->digest, d, 32);
        void *buf = NULL;
        size_t len = 0;
        if (!ag_pack(g, &buf, &len)) { acache_store(&cfg, "graph", d, buf, len); free(buf); }
    }
    return g;
}

// ---- the cut

typedef struct { APProgram *p; FILE *out; AGKeepFile keep; void *ctx; Func **of; } CutJob;

static void open_files(B *b, const Arg *a)
{
    for (int i = 0; i < a->n_items; i++) open_files(b, &a->item[i]);
    if (a->kind == aLit && a->lit.blob.n) open_file(b, a->lit.blob);
}

static int starts(Str s, const char *with) { return s.n >= (int)strlen(with) && !memcmp(s.p, with, strlen(with)); }

// The tensor to compare with a program's input. For a picture of 32BGRA pixels among the function's inputs it is the one
// the model makes of it, [4, H, W] with blue first: the program describes the four bytes of a pixel as channels side by
// side. The cut itself keeps the picture and that statement: they are what the runtime chooses its way of computing by
// (measured on a text detector: built in 0.7 s with the picture, not within minutes with the tensor as its input).
static Val *tensor_of(B *b, Val *v, const char *name)
{
    static const char picture[] = "pixel_buffer<", bgra[] = "pixel_buffer<FMT_32BGRA,";
    if (v->op >= 0 || !starts(v->declared, picture)) return v;
    for (int i = 0; i < b->n_op && starts(v->declared, bgra); i++) {
        const Op *o = &b->op[i];
        if (is(o->name, "pixel_buffer_to_tensor") && o->n_args == 1 && o->n_out == 1 && o->arg[0].kind == aRef && find(b, o->arg[0].ref) == v) return &b->val[o->first_out];
    }
    die(b, "tensor %.80s: picture planes (%.*s)", name, v->declared.n > 60 ? 60 : v->declared.n, v->declared.p);
}

// ---- the function's FlexibleShapeInformation attribute: DefaultShapes and EnumeratedShapes

typedef struct PV { int kind; Str s; long long n; struct PV *item; int n_item; } PV;      // 's', 'n', 'l' list/tuple, 'd' dict (key, value pairs)
static void pv_space(const char **p, const char *e) { while (*p < e && (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r')) (*p)++; }
static PV *pv_new(B *b, int kind) { PV *v = take(b, &b->temp, sizeof *v); memset(v, 0, sizeof *v); v->kind = kind; return v; }
static void pv_push(B *b, PV *v, int *cap, const PV *x)
{
    if (v->n_item == *cap) {
        const int want = *cap ? *cap * 2 : 4;
        PV *more = take(b, &b->temp, (size_t)want * sizeof *more);
        if (v->n_item) memcpy(more, v->item, (size_t)v->n_item * sizeof *more);
        v->item = more; *cap = want;
    }
    v->item[v->n_item++] = *x;
}
static PV *pv_parse(B *b, const char **p, const char *e, int depth);
static PV *pv_list(B *b, const char **p, const char *e, char close, int dict, int depth)
{
    PV *v = pv_new(b, dict ? 'd' : 'l');
    int cap = 0;
    for (;;) {
        pv_space(p, e);
        if (*p >= e) die(b, "model.mil: FlexibleShapeInformation");
        if (**p == close) { (*p)++; return v; }
        if (dict) {
            if (**p != '{') die(b, "model.mil: FlexibleShapeInformation");
            (*p)++;
            PV *k = pv_parse(b, p, e, depth + 1);
            pv_space(p, e);
            if (*p >= e || **p != ',') die(b, "model.mil: FlexibleShapeInformation");
            (*p)++;
            PV *val = pv_parse(b, p, e, depth + 1);
            pv_space(p, e);
            if (*p >= e || **p != '}') die(b, "model.mil: FlexibleShapeInformation");
            (*p)++;
            pv_push(b, v, &cap, k); pv_push(b, v, &cap, val);
        } else {
            PV *item = pv_parse(b, p, e, depth + 1);
            pv_push(b, v, &cap, item);
        }
        pv_space(p, e);
        if (*p < e && **p == ',') { (*p)++; continue; }
    }
}
static PV *pv_parse(B *b, const char **p, const char *e, int depth)
{
    if (depth > 32) die(b, "model.mil: FlexibleShapeInformation");
    pv_space(p, e);
    if (*p >= e) die(b, "model.mil: FlexibleShapeInformation");
    const char c = **p;
    if (c == '"') {
        PV *v = pv_new(b, 's');
        const char *s = ++*p;
        while (*p < e && **p != '"') { if (**p == '\\' && *p + 1 < e) (*p)++; (*p)++; }
        if (*p >= e) die(b, "model.mil: FlexibleShapeInformation");
        v->s = (Str){s, (int)(*p - s)};
        (*p)++;
        return v;
    }
    if (c == '(' || c == '[' || c == '{') { (*p)++; return pv_list(b, p, e, c == '(' ? ')' : c == '[' ? ']' : '}', c == '{', depth); }
    if (c == '?' || c == '-' || c == '+' || (c >= '0' && c <= '9')) {
        PV *v = pv_new(b, 'n');
        if (c == '?') { v->n = -1; (*p)++; return v; }
        char *end = NULL;
        errno = 0;
        v->n = strtoll(*p, &end, 10);
        if (errno || end == *p || end > e) die(b, "model.mil: FlexibleShapeInformation");
        *p = end;
        return v;
    }
    PV *v = pv_new(b, 'o');
    const char *s = *p;
    while (*p < e && (word_char(**p) || **p == '<' || **p == '>' || **p == ':')) (*p)++;
    if (*p == s) (*p)++;
    v->s = (Str){s, (int)(*p - s)};
    return v;
}
// The value of FlexibleShapeInformation in an attribute list: the outer tuple of (name, value) pairs.
static PV *attr_flex(B *b, const Str *attrs)
{
    static const char key[] = "FlexibleShapeInformation";
    const char *p = attrs->p, *e = attrs->p + attrs->n;
    while (p < e) {
        pv_space(&p, e);
        if (p >= e) break;
        if (*p == '[' || *p == ']' || *p == ',') { p++; continue; }
        const char *name = p;
        while (p < e && word_char(*p)) p++;
        const int n = (int)(p - name);
        if (!n) { p++; continue; }
        pv_space(&p, e);
        if (p >= e || *p != '=') continue;
        p++;
        pv_space(&p, e);
        if (p >= e) break;
        PV *v = NULL;
        if (word_char(*p)) {
            const char *t0 = p;
            while (p < e && word_char(*p)) p++;
            if (p < e && *p == '<') {                        // a type: its angle brackets, nested
                int depth = 0;
                while (p < e) {
                    if (*p == '<') depth++;
                    else if (*p == '>') { depth--; if (!depth) { p++; break; } }
                    p++;
                }
            }
            if (p < e && *p == '(') { p++; v = pv_list(b, &p, e, ')', 0, 0); }
            else { p = t0; v = pv_parse(b, &p, e, 0); }
        } else v = pv_parse(b, &p, e, 0);
        if (n == (int)sizeof key - 1 && !memcmp(name, key, (size_t)n)) {
            if (!v) die(b, "model.mil: FlexibleShapeInformation");
            return v->kind == 'l' && v->n_item == 1 && v->item[0].kind == 'l' ? &v->item[0] : v;
        }
    }
    return NULL;
}
static const PV *pv_get(const PV *d, const char *key, size_t len)
{
    if (!d || d->kind != 'd') return NULL;
    for (int i = 0; i + 1 < d->n_item; i += 2) {
        const PV *k = &d->item[i];
        if (k->kind == 's' && k->s.n == (int)len && !memcmp(k->s.p, key, len)) return &d->item[i + 1];
    }
    return NULL;
}
static const PV *pv_pair(const PV *top, const char *name)
{
    const size_t len = strlen(name);
    if (!top || top->kind != 'l') return NULL;
    for (int i = 0; i < top->n_item; i++) {
        const PV *pair = &top->item[i];
        if (pair->kind != 'l' || pair->n_item < 2) continue;
        const PV *k = &pair->item[0];
        if (k->kind == 's' && k->s.n == (int)len && !memcmp(k->s.p, name, len)) return &pair->item[1];
    }
    return NULL;
}
static int pv_shape(const PV *sh, long long d[4])
{
    if (!sh || sh->kind != 'l' || sh->n_item < 1 || sh->n_item > 4) return -1;
    for (int i = 0; i < sh->n_item; i++) d[i] = sh->item[i].kind == 'n' ? sh->item[i].n : -1;
    return sh->n_item;
}

// The procedure's input shapes against the function's DefaultShapes (no configuration) or its EnumeratedShapes entry for
// the procedure's configuration (a consistency check of the compiled descriptors with the model).
static void check_shapes(B *b, const APProcedure *q, const Func *f)
{
    if (!f->attrs.n) return;
    const PV *top = attr_flex(b, &f->attrs);
    if (!top) return;
    const PV *def = pv_pair(top, "DefaultShapes"), *en = pv_pair(top, "EnumeratedShapes"), *chosen = NULL;
    if (q->config[0]) {
        if (!en) return;
        if (!(chosen = pv_get(en, q->config, strlen(q->config)))) die(b, "procedure %.80s: %s is not an enumerated shape in model.mil", q->name, q->config);
    } else chosen = def;
    if (!chosen) return;
    for (int i = 0; i < q->n_in; i++) {
        const APPort *p = &q->port[i];
        Val *fv = bound_value(b, p->name, 0);
        (void)tensor_of(b, fv, p->name);
        const PV *sh = pv_get(chosen, fv->name.p, (size_t)fv->name.n);
        if (!sh) die(b, "procedure %.80s: tensor %.*s has no shape in FlexibleShapeInformation in model.mil", q->name, fv->name.n > 80 ? 80 : fv->name.n, fv->name.p);
        long long kd[4];
        const int rank = pv_shape(sh, kd);
        const long long d[4] = {p->n, p->c, p->h, p->w};
        int ok = rank >= 0 && rank <= 4;
        for (int k = 0; ok && k < 4; k++) {
            const long long w = k < 4 - rank ? 1 : kd[k - (4 - rank)];
            ok = w < 0 || w == d[k];
        }
        if (!ok) die(b, "procedure %.80s: tensor %.80s: [%lld, %lld, %lld, %lld] in the compiled program, another shape in model.mil", q->name, p->name, d[0], d[1], d[2], d[3]);
    }
}

// One procedure's ports against its function: tensor names and shapes; for the cut, inputs bound and outputs needed too.
static void check_procedure(B *b, APProcedure *q, int bind)
{
    for (int i = 0; i < q->n_in + q->n_out; i++) {
        APPort *p = &q->port[i];
        Val *v = bound_value(b, p->name, p->output);
        Val *u = p->output ? v : tensor_of(b, v, p->name);
        const long long d[4] = {p->n, p->c, p->h, p->w};
        match(b, u, p->name, d, !p->output && p->elem_bytes == 1 ? tUInt8 : tFloat32);
        if (v->name.n >= (int)sizeof p->blob) die(b, "tensor %.80s: name", p->name);
        snprintf(p->blob, sizeof p->blob, "%.*s", v->name.n, v->name.p);
        if (!bind) continue;
        if (p->output) { v->needed = 1; continue; }
        if (v->bound >= 0) die(b, "tensor %.80s is bound twice", p->name);
        v->bound = i;
    }
    // The runtime leaves a result that is an input at zero and reports nothing (measured): the cut takes such an input
    // under a name of its own and copies it.
    for (int i = 0; i < q->n_in; i++) for (int k = q->n_in; k < q->n_in + q->n_out; k++) {
        char *blob = q->port[i].blob;
        if (strcmp(blob, q->port[k].blob)) continue;
        if (strlcat(blob, "_given", sizeof q->port[i].blob) >= sizeof q->port[i].blob || find(b, str(blob))) die(b, "tensor %.80s: name", q->port[i].name);
        break;
    }
    if (bind) mark(b);
}

// The first procedure with the same cut as procedure i: the same part of the same function (in another configuration).
static int first_like(const CutJob *j, int i)
{
    int k = 0;
    while (j->of[k] != j->of[i] || j->p->proc[k].segment != j->p->proc[i].segment) k++;
    return k;
}

static void cut_all(B *b, const void *ctx)
{
    CutJob *j = (CutJob *)ctx;
    APProgram *prog = j->p;
    int distinct = 0;
    for (int i = 0; i < prog->n_proc; i++) {
        APProcedure *q = &prog->proc[i];
        Func *f = func_for(b, q);
        check_shapes(b, q, f);
        check_procedure(b, q, 0);
        j->of[i] = f;
        distinct += first_like(j, i) == i;
    }
    // One cut serves all configurations. The only cut is written as main; of several each keeps its function's name, and a
    // later part of a function gets one of its own. The child names the function it has compiled.
    for (int i = 0; i < prog->n_proc; i++) {
        APProcedure *q = &prog->proc[i];
        const Func *f = j->of[i];
        char part[16] = "";
        if (q->segment) snprintf(part, sizeof part, "_part%d", q->segment);
        if (distinct == 1) snprintf(q->function, sizeof q->function, "main");
        else if (snprintf(q->function, sizeof q->function, "%.*s%s", f->name.n, f->name.p, part) >= (int)sizeof q->function) die(b, "procedure %.80s: name", q->name);
    }
    // The program's header up to its '{'; then each part the procedures select (once), cut at their tensors.
    fwrite(b->text, 1, (size_t)(b->body - b->text), j->out);
    int written = 0;
    for (int i = 0; i < prog->n_proc; i++) {
        if (first_like(j, i) != i) continue;
        APProcedure *q = &prog->proc[i];
        const Func *f = j->of[i];
        switch_func(b, j->of[i]);
        for (int k = 0; k < b->n_op; k++) b->op[k].needed = 0;              // another part of the function may have been cut
        for (int k = 0; k < b->n_val; k++) { b->val[k].needed = 0; b->val[k].bound = -1; }
        check_procedure(b, q, 1);
        if (!written && f == b->funcs) fwrite(b->body, 1, (size_t)(f->start - b->body), j->out);      // the model's first function: its own spacing (cut bytes unchanged)
        else fputc('\n', j->out);
        if (same(f->name, str(q->function))) fprintf(j->out, "%.*s", (int)(f->inputs - f->start), f->start);
        else fprintf(j->out, "func %s%.*s", q->function, (int)(f->inputs - f->after_name), f->after_name);
        for (int k = 0; k < q->n_in; k++) {
            const Val *v = bound_value(b, q->port[k].name, 0);
            fprintf(j->out, "%s%.*s %s", k ? ", " : "(", v->declared.n, v->declared.p, q->port[k].blob);
        }
        fprintf(j->out, ")");
        if (f->attrs.n) fprintf(j->out, " %.*s", f->attrs.n, f->attrs.p);
        fprintf(j->out, " {\n");
        for (int k = 0; k < q->n_in; k++) {
            const Val *v = bound_value(b, q->port[k].name, 0);
            if (!same(v->name, str(q->port[k].blob))) fprintf(j->out, "%.*s %.*s = identity(x = %s);\n", v->declared.n, v->declared.p, v->name.n, v->name.p, q->port[k].blob);
        }
        for (int k = 0; k < b->n_op; k++) if (b->op[k].needed) {
            for (int a = 0; a < b->op[k].n_args; a++) open_files(b, &b->op[k].arg[a]);
            fprintf(j->out, "%.*s\n", b->op[k].text.n, b->op[k].text.p);
        }
        fprintf(j->out, "} -> (");
        for (int k = 0; k < q->n_out; k++) fprintf(j->out, "%s%s", k ? ", " : "", q->port[q->n_in + k].blob);
        fprintf(j->out, ");\n");
        written++;
    }
    fprintf(j->out, "}\n");
    if (ferror(j->out)) die(b, "out of memory");
    const int skip = (int)sizeof kModelPath - 1;            // open_file has checked that each name starts with it
    for (int i = 0; i < b->n_file; i++) if (j->keep(j->ctx, b->file[i].name.p + skip, b->file[i].name.n - skip, b->file[i].fd))
        die(b, "weight file %.*s cannot be kept", b->file[i].name.n > 100 ? 100 : b->file[i].name.n, b->file[i].name.p);
}

int ag_cut_mil(const char *model_mil, APProgram *program, const AGOpeners *openers, FILE *out, AGKeepFile keep, void *ctx, char *err, size_t errlen)
{
    Func *of[kAPMaxProcedures];
    if (program->n_proc < 1 || program->n_proc > kAPMaxProcedures) { if (err && errlen) snprintf(err, errlen, "%d procedures", program->n_proc); return -1; }
    CutJob j = {program, out, keep, ctx, of};
    return with_model(model_mil, openers, cut_all, &j, NULL, err, errlen);
}

int ag_write_table(const char *path, const char *model_mil, const AHWProgram *p)
{
    for (const char *c = model_mil; *c; c++) if ((unsigned char)*c < 0x20) return -1;      // one line each
    if (p->procedures < 1 || p->procedures > kAHWMaxProcedures) return -1;
    const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    FILE *f = fd < 0 ? NULL : fdopen(fd, "w");
    if (!f) { if (fd >= 0) close(fd); return -1; }
    fprintf(f, "mil-source 2\n%s\n%d\n", model_mil, p->procedures);
    int listed = 0;
    for (int i = 0; i < p->count; i++) {
        const AHWTensor *a = &p->t[i];
        int seen = 0;
        for (int k = 0; k < i && !seen; k++) seen = !strcmp(p->t[k].procedure, a->procedure);
        if (seen) continue;
        int n = 0;
        for (int k = 0; k < p->count; k++) n += !strcmp(p->t[k].procedure, a->procedure);
        fprintf(f, "%s\n%d\n", a->procedure, n);
        for (int k = 0; k < p->count; k++) {
            const AHWTensor *t = &p->t[k];
            if (strcmp(t->procedure, a->procedure)) continue;
            fprintf(f, "%d %d %d %d %d %d %d %lld %lld %lld %s\n", t->output, t->type, t->interleave, t->n, t->c, t->h, t->w, t->batch, t->plane, t->row, t->name);
        }
        listed++;
    }
    const int broken = ferror(f) || listed != p->procedures;
    if (fclose(f) || broken) { unlink(path); return -1; }
    return 0;
}

static int line(FILE *f, char *out, size_t cap)
{
    if (!fgets(out, (int)cap, f)) return -1;
    const size_t n = strlen(out);
    if (!n || out[n - 1] != '\n') return -1;
    out[n - 1] = 0;
    return 0;
}

// The one table format (mil-source 2): the model's path, the number of procedures (in the compiled file's order), then
// for each its name, its tensor count and the tensors. A table of the old format is not read.
int ag_read_table(const char *path, char *model_mil, size_t len, AHWProgram *p, char *err, size_t errlen)
{
    char head[1400], name[260], names[kAPMaxProcedures][sizeof p->procedure];
    FILE *f = fopen(path, "r");
    int n_proc = 0, total = 0, rc;
    memset(p, 0, sizeof *p);
    rc = !f || line(f, head, sizeof head) || strcmp(head, "mil-source 2") || line(f, model_mil, len) || line(f, head, sizeof head) ||
         sscanf(head, "%d", &n_proc) != 1 || n_proc < 1 || n_proc > kAPMaxProcedures;
    if (!rc && !(p->t = calloc(kAHWMaxTensors, sizeof *p->t))) rc = 1;
    memset(names, 0, sizeof names);
    for (int k = 0; !rc && k < n_proc; k++) {
        int n = 0, at = 0;
        rc = line(f, name, sizeof name) || !name[0] || strlen(name) >= sizeof p->procedure;
        for (int j = 0; !rc && j < k; j++) if (!strcmp(names[j], name)) rc = 1;
        if (rc) break;
        snprintf(names[k], sizeof names[k], "%s", name);
        if (line(f, head, sizeof head) || sscanf(head, "%d", &n) != 1 || n < 1 || n > kAHWMaxTensors || total + n > kAHWMaxTensors) { rc = 1; break; }
        for (int i = 0; i < n; i++) {
            AHWTensor *t = &p->t[total];
            rc = line(f, head, sizeof head) || sscanf(head, "%d %d %d %d %d %d %d %lld %lld %lld %n", &t->output, &t->type, &t->interleave, &t->n, &t->c, &t->h, &t->w,
                                                      &t->batch, &t->plane, &t->row, &at) != 10 || !at || !head[at] || strlen(head + at) >= sizeof t->name ||
                 t->n < 1 || t->c < 1 || t->h < 1 || t->w < 1 || t->interleave < 1 || (t->type != 1 && t->type != 2 && t->type != 4);
            if (rc) break;
            snprintf(t->name, sizeof t->name, "%s", head + at);
            snprintf(t->procedure, sizeof t->procedure, "%s", name);
            total++;
        }
        if (!k) snprintf(p->procedure, sizeof p->procedure, "%s", name);
    }
    p->count = rc ? 0 : total;
    p->procedures = rc ? 0 : n_proc;
    if (f) fclose(f);
    if (rc) { ahw_free(p); p->procedures = 0; p->procedure[0] = 0; if (err && errlen) snprintf(err, errlen, "store table %.100s", path); return -1; }
    return 0;
}

AGGraph *ag_load_table(const char *path, const char *procedure, const AGOpeners *openers, char *err, size_t errlen)
{
    char model[1100];
    AHWProgram p;
    if (ag_read_table(path, model, sizeof model, &p, err, errlen)) return NULL;
    if (procedure) {
        int n = 0;
        for (int i = 0; i < p.count; i++) if (!strcmp(p.t[i].procedure, procedure)) p.t[n++] = p.t[i];
        p.count = n; p.procedures = n > 0;
        snprintf(p.procedure, sizeof p.procedure, "%s", procedure);
    }
    AGGraph *g = NULL;
    if (p.procedures == 1) g = ag_load_mil(model, &p, openers, err, errlen);
    else if (err && errlen) snprintf(err, errlen, p.procedures ? "%d configurations" : "no such configuration", p.procedures);
    ahw_free(&p);
    return g;
}
