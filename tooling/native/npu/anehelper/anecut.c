// SPDX-License-Identifier: BSD-2-Clause-Patent
// The network file is JSON with commas allowed before a closing bracket. Its "layers" name the values they read
// ("bottom") and make ("top") in comma lists; weights are addressed by number in one file, so that file stays whole.
// "configurations" gives the shapes of the network's inputs under each configuration; the shape file gives every value's
// shape under the default one. An inner value that becomes an input needs both.
#include "anecut.h"

#include <compression.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "anenames.h"

enum { kMaxText = 256 << 20, kMaxDepth = 64, kMaxLayers = 200000, kMaxNames = 1 << 20, kMaxLinks = 1 << 22 };

typedef struct { const char *p, *end; } Span;                       // a value's text, without the space around it
typedef struct { Span text; int first_top, n_top, first_bottom, n_bottom, keep; } Layer;
typedef struct { int makers; unsigned char wanted, input; } Name;       // makers: link + 1

typedef struct {
    jmp_buf out;
    char *err; size_t errlen;
    char *arena; size_t arena_used, arena_cap;                      // unquoted names
    Layer *layer; int n_layer, cap_layer;
    Name *name; int n_name, cap_name;
    ANNames number, input, config;                                  // of a name in name[]; of one procedure's inputs; of the procedures by configuration
    int *link; int n_link, cap_link;                                // names of tops and bottoms, layer after layer
    int *next_maker, *owner;                                        // per link of a top: the next link that makes the same name, its layer
    Span rank[kAPMaxPorts];                                         // of the program's inputs, as the network's layers see them (every configuration has the same tensors)
    struct { float steps, below_zero; } scale[kAPMaxPorts];         // of the 8-bit outputs' names; steps 0: none
    int *todo; int n_todo;
    FILE *f; char *made; size_t made_len;                           // the text being written
} Cut;

__attribute__((noreturn, format(printf, 2, 3))) static void die(Cut *c, const char *fmt, ...)
{
    if (c->err && c->errlen) { va_list ap; va_start(ap, fmt); vsnprintf(c->err, c->errlen, fmt, ap); va_end(ap); }
    longjmp(c->out, 1);
}

static void *grow(Cut *c, void *p, int n, int *cap, size_t size, int limit, const char *what)
{
    if (n < *cap) return p;
    if (n >= limit) die(c, "network: more than %d %s", limit, what);
    const int want = *cap ? *cap * 2 : 1024;
    void *q = realloc(p, (size_t)want * size);
    if (!q) die(c, "out of memory");
    *cap = want;
    return q;
}

void ac_free(ACText *t) { free(t->text); *t = (ACText){NULL, 0}; }

// ---- the container

static uint64_t be64(const uint8_t *p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v = v << 8 | p[i]; return v; }

int ac_unpack(const void *file, size_t len, ACText *out, char *err, size_t n)
{
    static const struct { char mark; compression_algorithm a; } known[] = {{'e', COMPRESSION_LZFSE}, {'x', COMPRESSION_LZMA}, {'z', COMPRESSION_ZLIB}, {'4', COMPRESSION_LZ4}};
    const uint8_t *in = file;
    *out = (ACText){NULL, 0};
    if (len > kMaxText) { snprintf(err, n, "network file of %zu bytes", len); return -1; }
    if (len < 4 || memcmp(in, "pbz", 3)) {
        if (!(out->text = malloc(len + 1))) { snprintf(err, n, "out of memory"); return -1; }
        memcpy(out->text, in, len);
        out->text[out->len = len] = 0;
        return 0;
    }
    int method = -1;
    for (int i = 0; i < 4; i++) if (known[i].mark == (char)in[3]) method = i;
    // The sizes first: nothing is unpacked before the whole is known to fit.
    size_t total = 0;
    int ok = method >= 0 && len >= 12;
    for (size_t at = 12; ok && at < len;) {
        ok = len - at >= 16;
        const uint64_t size = ok ? be64(in + at) : 0, packed = ok ? be64(in + at + 8) : 0;
        ok = ok && packed <= len - at - 16 && size <= kMaxText - total && size >= 1;
        at += 16 + (size_t)packed; total += (size_t)size;
    }
    if (!ok || !(out->text = malloc(total + 1))) { snprintf(err, n, "network file: packed content"); return -1; }
    for (size_t at = 12; ok && at < len;) {
        const size_t size = (size_t)be64(in + at), packed = (size_t)be64(in + at + 8);
        if (size == packed) memcpy(out->text + out->len, in + at + 16, size);
        else ok = compression_decode_buffer((uint8_t *)out->text + out->len, size, in + at + 16, packed, NULL, known[method].a) == size;
        at += 16 + packed; out->len += size;
    }
    out->text[out->len] = 0;
    if (!ok) { ac_free(out); snprintf(err, n, "network file: cannot be unpacked"); return -1; }
    return 0;
}

// ---- JSON: text spans. Every function stays inside [p, end) and dies on anything it does not understand.

static const char *space(const char *p, const char *end) { while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++; return p; }

static const char *skip_string(Cut *c, const char *p, const char *end)
{
    for (p++; p < end && *p != '"'; p++) if (*p == '\\') p++;
    if (p >= end) die(c, "network: string without an end");
    return p + 1;
}

static Span value_at(Cut *c, const char *p, const char *end)
{
    char close[kMaxDepth];
    int depth = 0;
    Span v = {p = space(p, end), end};
    do {
        if (depth) p = space(p, end);
        if (p >= end) die(c, "network: text without an end");
        if (*p == '"') p = skip_string(c, p, end);
        else if (*p == '{' || *p == '[') {
            if (depth == kMaxDepth) die(c, "network: nested too deeply");
            close[depth++] = *p++ == '{' ? '}' : ']';
        } else if (*p == '}' || *p == ']') {
            if (!depth || close[depth - 1] != *p) die(c, "network: bracket");
            depth--; p++;
        } else if (depth && (*p == ',' || *p == ':')) p++;
        else {
            const char *from = p;
            while (p < end && !strchr(" \t\r\n,:{}[]\"", *p)) p++;       // a NUL byte ends it too
            if (p == from) die(c, "network: text");
        }
    } while (depth);
    v.end = p;
    return v;
}

// Walks an object's members (key set) or an array's elements (key NULL). 0 at its end.
static int next(Cut *c, Span *rest, Span *key, Span *value)
{
    const char *p = space(rest->p, rest->end);
    if (p < rest->end && *p == ',') p = space(p + 1, rest->end);
    if (p >= rest->end) return 0;
    if (key) {
        if (*p != '"') die(c, "network: name expected");
        const char *q = skip_string(c, p, rest->end);
        *key = (Span){p + 1, q - 1};
        q = space(q, rest->end);
        if (q >= rest->end || *q != ':') die(c, "network: ':' expected");
        p = q + 1;
    }
    *value = value_at(c, p, rest->end);
    rest->p = value->end;
    return 1;
}
static Span inside(Cut *c, Span v, char open, const char *what)
{
    if (v.end - v.p < 2 || *v.p != open) die(c, "network: %s has another form", what);
    return (Span){v.p + 1, v.end - 1};
}
static int is(Span s, const char *text) { return (size_t)(s.end - s.p) == strlen(text) && !memcmp(s.p, text, strlen(text)); }

// The string between the quotes, without escapes, in the arena.
static char *plain(Cut *c, Span s)
{
    const size_t len = (size_t)(s.end - s.p);
    if (len + 1 > c->arena_cap - c->arena_used) die(c, "network: names");         // the arena holds every string of the text once
    char *const out = c->arena + c->arena_used, *q = out;
    for (const char *p = s.p; p < s.end; p++) {
        if (*p != '\\') { *q++ = *p; continue; }
        if (++p == s.end) die(c, "network: escape");
        const char *const from = "\"\\/bfnrt", *at = strchr(from, *p);
        if (at && *at) { *q++ = "\"\\/\b\f\n\r\t"[at - from]; continue; }
        unsigned v = 0;
        if (*p != 'u' || s.end - p < 5) die(c, "network: escape");
        for (int i = 1; i <= 4; i++) {
            const char h = p[i];
            v = v << 4 | (unsigned)(h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : 16);
            if (v > 0xffff) die(c, "network: escape");
        }
        p += 4;
        if (!v || (v >= 0xd800 && v < 0xe000)) die(c, "network: escape");
        if (v < 0x80) *q++ = (char)v;
        else if (v < 0x800) { *q++ = (char)(0xc0 | v >> 6); *q++ = (char)(0x80 | (v & 63)); }
        else { *q++ = (char)(0xe0 | v >> 12); *q++ = (char)(0x80 | (v >> 6 & 63)); *q++ = (char)(0x80 | (v & 63)); }
    }
    *q = 0;
    c->arena_used += (size_t)(q - out) + 1;
    return out;
}
static char *string(Cut *c, Span v, const char *what)
{
    if (v.end - v.p < 2 || *v.p != '"') die(c, "network: %s is not a string", what);
    return plain(c, (Span){v.p + 1, v.end - 1});
}

// ---- names

static int intern(Cut *c, const char *s)
{
    const int i = an_get(&c->number, s, strlen(s));
    if (i >= 0) return i;
    c->name = grow(c, c->name, c->n_name, &c->cap_name, sizeof *c->name, kMaxNames, "names");
    if (an_put(&c->number, s, strlen(s), c->n_name)) die(c, "out of memory");
    c->name[c->n_name] = (Name){0};
    return c->n_name++;
}

// A comma list of names as links.
static int links(Cut *c, Span v, int *first)
{
    int n = 0;
    *first = c->n_link;
    for (char *s = string(c, v, "a layer's top or bottom"), *more; s; s = more) {
        if ((more = strchr(s, ','))) *more++ = 0;
        if (!*s) continue;
        c->link = grow(c, c->link, c->n_link, &c->cap_link, sizeof *c->link, kMaxLinks, "references");
        c->link[c->n_link++] = intern(c, s);
        n++;
    }
    return n;
}

static void read_layers(Cut *c, Span list)
{
    Span rest = inside(c, list, '[', "layers"), text, key, value;
    while (next(c, &rest, NULL, &text)) {
        c->layer = grow(c, c->layer, c->n_layer, &c->cap_layer, sizeof *c->layer, kMaxLayers, "layers");
        Layer l = {.text = text};
        for (Span in = inside(c, text, '{', "a layer"); next(c, &in, &key, &value);) {
            if (is(key, "top")) l.n_top = links(c, value, &l.first_top);
            if (is(key, "bottom")) l.n_bottom = links(c, value, &l.first_bottom);
        }
        c->layer[c->n_layer++] = l;
    }
}

// The 8-bit outputs get their scale from the network's numerical parameters: a value of the network
// times "qspec.ratio_to_float_model" is the byte (on 27.3 the compiler's inverse of it, where it states one, is the same
// number in half precision).
static float number(Cut *c, Span v)
{
    char text[64], *end;
    const size_t len = (size_t)(v.end - v.p);
    if (len >= sizeof text) die(c, "network: number");
    memcpy(text, v.p, len); text[len] = 0;
    const float f = strtof(text, &end);
    if (!len || end != text + len) die(c, "network: number");
    return f;
}
// A procedure's outputs have types of their own: one may give as float16 what another gives in 8 bits.
static void scale_bytes(Cut *c, const Span *parameters, APProgram *p)
{
    int some = 0;
    an_free(&c->input);                                // used here for the outputs by name
    for (int k = 0; k < p->n_proc; k++) for (int i = p->proc[k].n_in; i < p->proc[k].n_in + p->proc[k].n_out; i++) {
        const APPort *t = &p->proc[k].port[i];
        if (t->elem_bytes != 1 || an_get(&c->input, t->blob, strlen(t->blob)) >= 0) continue;
        if (some == kAPMaxPorts) die(c, "more than %d 8-bit outputs", kAPMaxPorts);
        if (an_put(&c->input, t->blob, strlen(t->blob), some++)) die(c, "out of memory");
    }
    if (!some) return;
    Span key, value, name, v;
    if (parameters->p) for (Span in = inside(c, *parameters, '{', "numerical parameters"); next(c, &in, &key, &value);) {
        const char *blob = plain(c, key);
        const int at = an_get(&c->input, blob, strlen(blob));
        if (at < 0) continue;
        float steps = 0, below_zero = 0;
        for (Span set = inside(c, value, '{', "numerical parameters"); next(c, &set, &name, &v);)
            if (is(name, "qspec.ratio_to_float_model")) steps = number(c, v); else if (is(name, "qspec.is_signed")) below_zero = number(c, v);
        c->scale[at].steps = steps > 0 && steps < 1e6f ? steps : 0;
        c->scale[at].below_zero = below_zero;
    }
    for (int k = 0; k < p->n_proc; k++) for (int i = p->proc[k].n_in; i < p->proc[k].n_in + p->proc[k].n_out; i++) {
        APPort *t = &p->proc[k].port[i];
        if (t->elem_bytes != 1) continue;
        const int at = an_get(&c->input, t->blob, strlen(t->blob));
        if (!(c->scale[at].steps > 0) || (c->scale[at].below_zero != 0) != t->below_zero) die(c, "output %.80s: the network has no scale for its 8-bit values", t->name);
        t->steps = c->scale[at].steps;
    }
}

// Marks the layers that make the outputs, from the outputs back to the inputs.
static int slice(Cut *c, const APProcedure *q)
{
    int kept = 0;
    c->next_maker = calloc((size_t)c->n_link + 1, sizeof *c->next_maker);
    c->owner = calloc((size_t)c->n_link + 1, sizeof *c->owner);
    c->todo = calloc((size_t)c->n_name + 1, sizeof *c->todo);
    if (!c->next_maker || !c->owner || !c->todo) die(c, "out of memory");
    for (int i = 0; i < c->n_layer; i++) for (int k = c->layer[i].first_top; k < c->layer[i].first_top + c->layer[i].n_top; k++) {
        Name *made = &c->name[c->link[k]];
        c->owner[k] = i; c->next_maker[k] = made->makers; made->makers = k + 1;
    }
    for (int i = 0; i < q->n_in + q->n_out; i++) {
        const int at = an_get(&c->number, q->port[i].blob, strlen(q->port[i].blob));
        if (at < 0) die(c, "tensor %.80s of the program is not in the network", q->port[i].blob);
        if (!q->port[i].output) c->name[at].input = 1;
        else if (!c->name[at].wanted) { c->name[at].wanted = 1; c->todo[c->n_todo++] = at; }
    }
    while (c->n_todo) {
        const Name *want = &c->name[c->todo[--c->n_todo]];
        if (want->input) continue;
        for (int k = want->makers; k; k = c->next_maker[k - 1]) {
            Layer *l = &c->layer[c->owner[k - 1]];
            if (l->keep) continue;
            l->keep = 1; kept++;
            for (int j = l->first_bottom; j < l->first_bottom + l->n_bottom; j++) {
                Name *from = &c->name[c->link[j]];
                if (!from->wanted) { from->wanted = 1; c->todo[c->n_todo++] = c->link[j]; }
            }
        }
    }
    if (!kept) die(c, "no layer between the program's tensors");
    return kept;
}

// ---- writing

static void open_text(Cut *c) { if (!(c->f = open_memstream(&c->made, &c->made_len))) die(c, "out of memory"); }
static void close_text(Cut *c, ACText *out)
{
    const int bad = ferror(c->f) | fclose(c->f);
    c->f = NULL;
    if (bad) die(c, "out of memory");
    *out = (ACText){c->made, c->made_len};
    c->made = NULL;
}
static void put(Cut *c, Span s) { fwrite(s.p, 1, (size_t)(s.end - s.p), c->f); }
static void put_string(Cut *c, const char *s)
{
    fputc('"', c->f);
    for (; *s; s++) if ((unsigned char)*s < 0x20) fprintf(c->f, "\\u%04x", (unsigned)*s); else { if (*s == '"' || *s == '\\') fputc('\\', c->f); fputc(*s, c->f); }
    fputc('"', c->f);
}

// The program's inputs by name.
static void index_inputs(Cut *c, const APProcedure *q)
{
    an_free(&c->input);
    for (int i = q->n_in - 1; i >= 0; i--) if (an_put(&c->input, q->port[i].blob, strlen(q->port[i].blob), i)) die(c, "out of memory");
}

// The members of an object of shapes, with those of the program's inputs that it does not have. all 0: only the program's
// inputs (the runtime refuses a configuration that names a value which is not an input of the network, and after the cut
// the network's first inputs may be none).
static void put_shapes(Cut *c, const Span *old, const APProcedure *q, int all)
{
    unsigned char has[kAPMaxPorts] = {0};
    Span key, value;
    const char *comma = "";
    index_inputs(c, q);
    fputc('{', c->f);
    if (old) for (Span in = inside(c, *old, '{', "shapes"); next(c, &in, &key, &value);) {
        const char *name = plain(c, key);
        const int ours = an_get(&c->input, name, strlen(name));
        if (ours >= 0) has[ours] = 1; else if (!all) continue;
        fprintf(c->f, "%s\"", comma); put(c, key); fprintf(c->f, "\": "); put(c, value);
        comma = ", ";
    }
    for (int i = 0; i < q->n_in; i++) if (!has[i]) {
        uint32_t b[4];
        ap_blob_shape(&q->port[i], b);
        fprintf(c->f, "%s", comma); put_string(c, q->port[i].blob);
        fprintf(c->f, ": {\"k\": %u, \"w\": %u, \"h\": %u, \"n\": %u, \"_rank\": ", b[1], b[3], b[2], b[0]);
        if (c->rank[i].p) put(c, c->rank[i]); else fprintf(c->f, "%d", q->port[i].deep ? 5 : 4);
        fputc('}', c->f);
        comma = ", ";
    }
    fputc('}', c->f);
}

// The configurations the program has procedures for, each with the shapes of all the program's inputs.
static void put_configurations(Cut *c, Span old, const APProgram *p)
{
    Span key, value;
    unsigned char has[kAPMaxProcedures] = {0};
    int written = 0, wanted = 0;
    for (int i = p->n_proc - 1; i >= 0; i--) if (p->proc[i].config[0]) {
        wanted++;
        if (an_put(&c->config, p->proc[i].config, strlen(p->proc[i].config), i)) die(c, "out of memory");
    }
    fputc('{', c->f);
    for (Span in = inside(c, old, '{', "configurations"); next(c, &in, &key, &value);) {
        const char *name = plain(c, key);
        const int at_proc = an_get(&c->config, name, strlen(name));
        if (at_proc < 0) continue;
        if (has[at_proc]++) die(c, "the network has the configuration %.80s twice", name);       // each one makes a copy of all shapes
        const APProcedure *q = &p->proc[at_proc];
        Span member, v, shapes = {0};
        fprintf(c->f, "%s\"", written++ ? ", " : ""); put(c, key); fprintf(c->f, "\": {");
        for (Span at = inside(c, value, '{', "a configuration"); next(c, &at, &member, &v);) {
            if (is(member, "input_shapes")) shapes = v;
            else if (!is(member, "outputs")) { fputc('"', c->f); put(c, member); fprintf(c->f, "\": "); put(c, v); fprintf(c->f, ", "); }     // the child names the outputs
        }
        fprintf(c->f, "\"input_shapes\": "); put_shapes(c, shapes.p ? &shapes : NULL, q, 0); fputc('}', c->f);
    }
    if (written != wanted) die(c, "the network has %d of the program's %d configurations", written, wanted);
    fputc('}', c->f);
}

static void cut(Cut *c, const ACText *net, const ACText *shape, APProgram *p, const char *weights_name, ACText *net_out, ACText *shape_out, ACInfo *info)
{
    const Span whole = value_at(c, net->text, net->text + net->len);
    const Span shape_text = shape->text ? value_at(c, shape->text, shape->text + shape->len) : (Span){0};
    const APProcedure *base = &p->proc[0];
    Span key, value, layers = {0}, configurations = {0}, parameters = {0};
    int configured = 0;
    for (int i = 0; i < p->n_proc; i++) { configured += p->proc[i].config[0] != 0; if (!p->proc[i].config[0]) base = &p->proc[i]; }
    // Strings are unquoted at most twice (the names of shapes and of configurations; the names of layers once).
    c->arena_cap = 2 * (net->len + shape->len) + 16;
    c->arena = malloc(c->arena_cap);
    if (!c->arena) die(c, "out of memory");
    for (Span in = inside(c, whole, '{', "the file"); next(c, &in, &key, &value);) {
        if (is(key, "layers")) layers = value;
        else if (is(key, "configurations")) configurations = value;
        else if (is(key, "numerical_parameters")) parameters = value;
        else if (is(key, "storage")) {
            const char *s = string(c, value, "storage");
            if (strlen(s) >= sizeof info->stored_name || strchr(s, '/') || !strcmp(s, "..") || !strcmp(s, ".")) die(c, "network: name of the weight file");
            snprintf(info->stored_name, sizeof info->stored_name, "%s", s);
        }
    }
    if (!layers.p) die(c, "network: no layers");
    if (configured && !configurations.p) die(c, "the network has no configurations");
    read_layers(c, layers);
    info->layers = c->n_layer;
    scale_bytes(c, &parameters, p);
    info->kept = slice(c, base);
    Span known = {0}, member, v;
    if (shape_text.p) for (Span in = inside(c, shape_text, '{', "the shape file"); next(c, &in, &key, &value);) if (is(key, "layer_shapes")) known = value;

    index_inputs(c, base);
    if (known.p) for (Span in = inside(c, known, '{', "shapes"); next(c, &in, &key, &value);) {
        const char *name = plain(c, key);
        const int ours = an_get(&c->input, name, strlen(name));
        if (ours >= 0) for (Span at = inside(c, value, '{', "a shape"); next(c, &at, &member, &v);) if (is(member, "_rank")) c->rank[ours] = v;
    }

    open_text(c);
    fputc('{', c->f);
    for (Span in = inside(c, whole, '{', "the file"); next(c, &in, &key, &value);) {
        if (is(key, "layers") || is(key, "configurations") || is(key, "storage")) continue;
        fputc('"', c->f); put(c, key); fprintf(c->f, "\": "); put(c, value); fprintf(c->f, ",\n");
    }
    if (configured) { fprintf(c->f, "\"configurations\": "); put_configurations(c, configurations, p); fprintf(c->f, ",\n"); }
    fprintf(c->f, "\"storage\": "); put_string(c, weights_name);
    fprintf(c->f, ",\n\"layers\": [");
    for (int i = 0, first = 1; i < c->n_layer; i++) if (c->layer[i].keep) { fprintf(c->f, first ? "\n" : ",\n"); put(c, c->layer[i].text); first = 0; }
    fprintf(c->f, "\n]}\n");
    close_text(c, net_out);

    open_text(c);
    fprintf(c->f, "{\"layer_shapes\": "); put_shapes(c, known.p ? &known : NULL, base, 1); fprintf(c->f, "}\n");
    close_text(c, shape_out);
}

int ac_cut_net(const ACText *net, const ACText *shape, APProgram *p, const char *weights_name, ACText *net_out, ACText *shape_out, ACInfo *info, char *err, size_t n)
{
    Cut *c = calloc(1, sizeof *c);
    *net_out = *shape_out = (ACText){NULL, 0};
    memset(info, 0, sizeof *info);
    if (!c) { snprintf(err, n, "out of memory"); return -1; }
    c->err = err; c->errlen = n;
    const int bad = setjmp(c->out);
    if (!bad) cut(c, net, shape, p, weights_name, net_out, shape_out, info);
    else { ac_free(net_out); ac_free(shape_out); }
    if (c->f) fclose(c->f);
    free(c->made); free(c->arena); free(c->layer); free(c->name); an_free(&c->number); an_free(&c->input); an_free(&c->config); free(c->link); free(c->next_maker); free(c->owner); free(c->todo); free(c);
    return bad ? -1 : 0;
}
