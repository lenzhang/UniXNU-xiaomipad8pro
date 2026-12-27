// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host experiment: can the system's own CPU runtime stand in for the engine on one segment of a network?
//   cpu_segment NET.espresso.net GRAPHDIR [CUTNET.espresso.net]
// CUTNET is NET without the layers outside the segment (cut_net.py). Without it the cut is only declared, which the runtime
// honours at a network's outputs but not at an inner input: it then computes that blob itself (the line says cut=NO).
// GRAPHDIR holds what the engine's compiler gets for the segment: key.json (the model key, which names the segment's
// inputs and outputs) and net.plist. A CPU-only plan is cut at exactly those blobs, run on fixed inputs, and compared
// with our plain executor (anegraph_cpu.c) when that accepts the graph. Every _ANEClient load and evaluate is counted:
// a CPU-only plan must make none. One line: segment ... cpu= outputs= executor= cos= max_diff= engine_calls= ms_*.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <math.h>
#include <objc/runtime.h>
#include <stdatomic.h>
#include <time.h>
#include "../anegraph_cpu.h"

typedef struct { void *plan; int index; } EspNet;
typedef struct { int domain, status; const char *text; } EspError;
typedef struct {
    void *data, *reserved;
    uint64_t dim[4], stride[4];
    uint64_t width, height, channels, batch, sequence;
    uint64_t s_width, s_height, s_channels, s_batch, s_sequence;
    int storage;
} EspBuffer;
enum { kMax = 256 };
static _Atomic int engine_calls;
static double now_ms(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-6; }
static uint64_t some(uint64_t v) { return v ? v : 1; }
static uint64_t count_of(const EspBuffer *b) { return b->width * b->height * b->channels * some(b->batch) * some(b->sequence); }
static uint64_t place(const EspBuffer *b, uint64_t i)
{
    const uint64_t x = i % b->width, y = (i /= b->width) % b->height, c = (i /= b->height) % b->channels, n = (i /= b->channels) % some(b->batch), s = i / some(b->batch);
    return s * b->s_sequence + n * b->s_batch + c * b->s_channels + y * b->s_height + x * b->s_width;
}
static void count_engine_calls(void)
{
    dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW);
    Class c = NSClassFromString(@"_ANEClient");
    unsigned n = 0;
    Method *all = class_copyMethodList(c, &n);
    for (unsigned i = 0; i < n; i++) {
        const char *name = sel_getName(method_getName(all[i]));
        if (strncmp(name, "loadModel:", 10) && strncmp(name, "loadRealTimeModel:", 18) && strncmp(name, "compileModel:", 13) && strncmp(name, "evaluate", 8) && strncmp(name, "compiledModelExists", 19)) continue;
        method_setImplementation(all[i], imp_implementationWithBlock(^BOOL(id me) { (void)me; atomic_fetch_add(&engine_calls, 1); return NO; }));
    }
    free(all);
}
static int same_name(const char *blob, const char *port, NSDictionary *plain)
{
    NSString *p = @(port);
    if (plain[p]) p = plain[p];
    if ([p hasSuffix:@"@output"]) p = [p substringToIndex:p.length - 7];
    return !strcmp(blob, p.UTF8String);
}

// A value handed over from another segment or from the caller's context is called X_ctx_tx_default__N in the key; X is the blob.
static const char *blob_name(NSString *k)
{
    const NSRange r = [k rangeOfString:@"_ctx_tx_" options:NSBackwardsSearch];
    return (r.location == NSNotFound ? k : [k substringToIndex:r.location]).UTF8String;
}

// Noise in [0, 1); on anything the size of a picture, a bright disc on a dark ground with a little noise (something to find).
static float pattern(const EspBuffer *b, uint64_t e, unsigned long i)
{
    uint64_t z = (e + 1) * 0x9e3779b97f4a7c15u + i * 0x2545f4914f6cdd1du;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9u; z = (z ^ (z >> 27)) * 0x94d049bb133111ebu;
    const float noise = (float)((z ^ (z >> 31)) >> 40) / 16777216.f;
    if (b->width < 64 || b->height < 64) return noise;
    const float x = ((float)(e % b->width) + 0.5f) / (float)b->width - 0.5f, y = ((float)(e / b->width % b->height) + 0.5f) / (float)b->height - 0.5f;
    return (x * x + y * y < 0.06f ? 0.85f : 0.1f) + 0.05f * noise;
}


int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 3 && argc != 4) { fprintf(stderr, "usage: cpu_segment NET.espresso.net GRAPHDIR [CUTNET.espresso.net]\n"); return 2; }
        void *h = dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_NOW);
        void *(*create_context)(int, int) = dlsym(h, "espresso_create_context"), *(*create_plan)(void *, int) = dlsym(h, "espresso_create_plan");
        int (*add_network)(void *, const char *, int, EspNet *) = dlsym(h, "espresso_plan_add_network"), (*build)(void *) = dlsym(h, "espresso_plan_build"), (*execute)(void *) = dlsym(h, "espresso_plan_execute_sync");
        int (*in)(EspNet, const char *) = dlsym(h, "espresso_network_declare_input"), (*out)(EspNet, const char *) = dlsym(h, "espresso_network_declare_output");
        int (*bind)(EspNet, const char *, EspBuffer *, int, int, int) = dlsym(h, "espresso_network_bind_buffer");
        EspError (*error_info)(void *) = dlsym(h, "espresso_plan_get_error_info");
        if (!create_context || !create_plan || !add_network || !build || !execute || !in || !out || !bind || !error_info) { printf("segment cpu=no-runtime\n"); return 1; }
        count_engine_calls();
        NSString *dir = @(argv[2]);
        NSDictionary *key = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfFile:[dir stringByAppendingPathComponent:@"key.json"]] ?: NSData.data options:0 error:NULL];
        NSArray *ins = [[key[@"inputs"] allKeys] sortedArrayUsingSelector:@selector(compare:)], *outs = [[key[@"outputs"] allKeys] sortedArrayUsingSelector:@selector(compare:)];
        if (!ins.count || !outs.count || ins.count > kMax || outs.count > kMax) { printf("segment cpu=no-key\n"); return 1; }
        // What the segment's inputs hold in a real run: a second CPU plan of the network, cut at exactly those blobs. Inputs of
        // the network itself get the fixed pattern in both places.
        const char *(*input_name)(EspNet, size_t) = dlsym(h, "espresso_get_input_blob_name");
        static EspBuffer fb[kMax];
        int fed[kMax] = {0}, n_fed = 0;
        if (input_name) {
            void *before = create_plan(create_context(0, -1), 0);
            EspNet whole = {0};
            int bad = add_network(before, argv[1], 0x10020, &whole);
            NSMutableSet *own = [NSMutableSet set];
            const char *nm;
            for (size_t i = 0; !bad && i < kMax && (nm = input_name(whole, i)); i++) [own addObject:@(nm)];
            for (NSUInteger i = 0; !bad && i < ins.count; i++) if (![own containsObject:@(blob_name(ins[i]))]) { bad = out(whole, blob_name(ins[i])); fed[i] = 1; n_fed++; }
            if (!bad && n_fed) bad = build(before);
            for (NSString *k in own) if (!bad && n_fed) {
                EspBuffer b = {0};
                bad = bind(whole, k.UTF8String, &b, 0x10000, 0x10000, 0x10000) || !b.data || b.storage != 0x10020;
                for (uint64_t e = 0; !bad && e < count_of(&b); e++) ((float *)b.data)[place(&b, e)] = pattern(&b, e, 0);
            }
            for (int pass = 0; pass < 2 && !bad && n_fed; pass++) {
                for (NSUInteger i = 0; !bad && i < ins.count; i++) if (fed[i]) { memset(&fb[i], 0, sizeof fb[i]); bad = bind(whole, blob_name(ins[i]), &fb[i], 0x20000, 0x10000, 0x10000); }
                if (!pass && !bad) bad = execute(before);
            }
            if (bad) { memset(fed, 0, sizeof fed); n_fed = -1; }
        }
        const char *stage = "open";
        static EspBuffer ib[kMax], ob[kMax];
        void *plan = create_plan(create_context(0, -1), 0);
        EspNet net = {0};
        double ms = 0, build_ms = now_ms();
        int rc = add_network(plan, argv[argc == 4 ? 3 : 1], 0x10020, &net);
        if (!rc) stage = "declare";
        for (NSString *k in ins) if (!rc) rc = in(net, blob_name(k));
        for (NSString *k in outs) if (!rc) rc = out(net, blob_name(k));
        if (!rc) { stage = "build"; rc = build(plan); }
        build_ms = now_ms() - build_ms;
        if (!rc) stage = "bind-input";
        for (NSUInteger i = 0; !rc && i < ins.count; i++) rc = bind(net, blob_name(ins[i]), &ib[i], 0x10000, 0x10000, 0x10000);
        if (!rc) stage = "bind-output";
        for (NSUInteger i = 0; !rc && i < outs.count; i++) rc = bind(net, blob_name(outs[i]), &ob[i], 0x20000, 0x10000, 0x10000);
        int moved = 0;                                      // inputs whose blob is laid out otherwise than the key says [W, H, D, C, N]
        for (NSUInteger i = 0; !rc && i < ins.count; i++) {
            NSArray *w = key[@"inputs"][ins[i]][@"shape"];
            const uint64_t have[5] = {ib[i].width, ib[i].height, 1, ib[i].channels, some(ib[i].batch)};
            if (getenv("CPU_SEGMENT_SHAPES")) printf("  input %s key=[%s] blob=[%llu,%llu,%llu,%llu]\n", [ins[i] UTF8String], [w componentsJoinedByString:@","].UTF8String, have[0], have[1], have[3], have[4]);
            for (NSUInteger k = 0; k < 5 && k < w.count; k++) if (some([w[k] unsignedLongLongValue]) != have[k]) { moved++; break; }
        }
        for (int run = 0; !rc && run < 3; run++) {
            for (NSUInteger i = 0; i < ins.count; i++) {
                const uint64_t n = count_of(&ib[i]);
                if (!ib[i].data || ib[i].storage != 0x10020) { rc = -100; stage = "input-storage"; break; }
                if (fed[i] && count_of(&fb[i]) != n) { rc = -101; stage = "input-shape"; break; }
                for (uint64_t k = 0; k < n; k++) ((float *)ib[i].data)[place(&ib[i], k)] = fed[i] ? ((float *)fb[i].data)[place(&fb[i], k)] : pattern(&ib[i], k, i);
            }
            if (rc) break;
            stage = "run";
            const double t0 = now_ms();
            rc = execute(plan);
            const double t = now_ms() - t0;
            if (!run || t < ms) ms = t;
        }
        if (!rc) stage = "rebind-output";                  // a shape may be known only after the run
        for (NSUInteger i = 0; !rc && i < outs.count; i++) { memset(&ob[i], 0, sizeof ob[i]); rc = bind(net, blob_name(outs[i]), &ob[i], 0x20000, 0x10000, 0x10000); }
        if (rc) {
            NSString *why = [@(error_info(plan).text ?: "") stringByReplacingOccurrencesOfString:@"\n" withString:@" "];
            printf("segment cpu=%s-failed rc=%d engine_calls=%d why=\"%.200s\"\n", stage, rc, atomic_load(&engine_calls), why.UTF8String);
            return 0;
        }
        printf("segment cpu=ok inputs=%lu real_inputs=%d other_shape=%d outputs=%lu ms_cpu=%.2f build_ms=%.0f", ins.count, n_fed, moved, outs.count, ms, build_ms);
        char err[300] = "";
        AGGraph *g = ag_load(argv[2], err, sizeof err);
        if (!g) printf(" executor=refused");
        else {
            NSMutableDictionary *plain = [NSMutableDictionary dictionary];                          // escaped name -> blob name
            NSDictionary *top = [NSDictionary dictionaryWithContentsOfFile:[dir stringByAppendingPathComponent:@"net.plist"]], *d = top[[top[@"Networks"] firstObject]];
            for (NSString *k in d) if ([d[k] isKindOfClass:NSDictionary.class]) { id u = d[k][@"UnescapedName"] ?: d[k][@"InputNameUnescaped"] ?: d[k][@"OutputNameUnescaped"]; if ([u isKindOfClass:NSString.class]) plain[k] = u; }
            const float *gi[kMax] = {0}; float *go[kMax] = {0};
            int bad = ag_input_count(g) > kMax || ag_output_count(g) > kMax;
            for (int i = 0; !bad && i < ag_input_count(g); i++) {
                const AGPort p = ag_input(g, i);
                for (NSUInteger k = 0; k < ins.count; k++) if (same_name([ins[k] UTF8String], p.name, plain) && count_of(&ib[k]) == (uint64_t)p.c * p.h * p.w) {
                    float *v = malloc(count_of(&ib[k]) * 4);
                    for (uint64_t e = 0; e < count_of(&ib[k]); e++) v[e] = fed[k] ? ((float *)fb[k].data)[place(&fb[k], e)] : pattern(&ib[k], e, k);
                    gi[i] = v;
                }
                if (!gi[i]) { bad = 1; printf(" unmatched-input=%s", p.name); }
            }
            for (int i = 0; !bad && i < ag_output_count(g); i++) { const AGPort p = ag_output(g, i); go[i] = calloc((size_t)p.c * p.h * p.w, 4); }
            const double t0 = now_ms();
            if (bad || ag_run(g, gi, go, 1, err, sizeof err)) printf(" executor=failed");
            else {
                double worst = 1, diff = 0, worst_cpu = 0, worst_ours = 0; int compared = 0; NSString *which = @"-";
                const double t = now_ms() - t0;
                for (int i = 0; i < ag_output_count(g); i++) for (NSUInteger k = 0; k < outs.count; k++) {
                    const AGPort p = ag_output(g, i);
                    if (!same_name([outs[k] UTF8String], p.name, plain) || count_of(&ob[k]) != (uint64_t)p.c * p.h * p.w || !ob[k].data || ob[k].storage != 0x10020) continue;
                    double ab = 0, aa = 0, bb = 0;
                    for (uint64_t e = 0; e < count_of(&ob[k]); e++) { const double a = ((float *)ob[k].data)[place(&ob[k], e)], b = go[i][e]; ab += a * b; aa += a * a; bb += b * b; diff = fmax(diff, fabs(a - b)); }
                    const double cosine = aa == 0 && bb == 0 ? 1 : aa == 0 || bb == 0 ? 0 : ab / sqrt(aa * bb);
                    if (!compared || !(cosine >= worst)) { worst = cosine; which = outs[k]; worst_cpu = sqrt(aa); worst_ours = sqrt(bb); }
                    compared++;
                }
                printf(" executor=ok compared=%d cos=%.6f max_diff=%.3g worst=%s norms=%.3g/%.3g ms_executor=%.2f", compared, worst, diff, which.UTF8String, worst_cpu, worst_ours, t);
            }
        }
        // Known-positive for the cut: with the values handed over changed, some output has to change. A plan that computes them
        // itself from the network's own inputs does not notice.
        if (n_fed > 0) {
            double was = 0, now = 0, moved_by = 0;
            float *kept[kMax] = {0};
            for (NSUInteger i = 0; i < outs.count; i++) if (ob[i].data && ob[i].storage == 0x10020) { kept[i] = malloc(count_of(&ob[i]) * 4); for (uint64_t e = 0; e < count_of(&ob[i]); e++) kept[i][e] = ((float *)ob[i].data)[place(&ob[i], e)]; }
            for (NSUInteger i = 0; i < ins.count; i++) for (uint64_t k = 0; k < count_of(&ib[i]); k++) ((float *)ib[i].data)[place(&ib[i], k)] = fed[i] ? 0.37f + ((float *)fb[i].data)[place(&fb[i], k)] * 1.5f : pattern(&ib[i], k, i);
            const int again = execute(plan);
            for (NSUInteger i = 0; !again && i < outs.count; i++) if (kept[i]) for (uint64_t e = 0; e < count_of(&ob[i]); e++) { was = kept[i][e]; now = ((float *)ob[i].data)[place(&ob[i], e)]; moved_by = fmax(moved_by, fabs(was - now)); }
            printf(" cut=%s", again ? "rerun-failed" : moved_by > 0 ? "yes" : "NO");
        }
        printf(" engine_calls=%d\n", atomic_load(&engine_calls));
        return 0;
    }
}
