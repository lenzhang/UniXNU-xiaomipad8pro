// SPDX-License-Identifier: BSD-2-Clause-Patent
// ane_h16_sim: a Mac process sees the tablet's engine (class h16, served by our helper) instead of the Mac's own.
// Host analysis only; nothing outside the process changes. Two builds of this one file (build-h16-sim.sh):
//
//   ane_h16_ir NET.espresso.net KEY OUTDIR [NAME=INT ...]
//       the compiler service's own translation (context 0x2718, open, segment key, build, dump) for class h16: writes the
//       compiler input graph, net.plist and net.additional.weights. For the two networks captured on the tablet the
//       result equals the capture in every unit and every weight byte (a unit-by-unit and weight-by-weight comparison (REA-coverage-sweep-1222.md)).
//   ane_h16_ir --mil FOLDER OUTDIR
//       the compiler's translation of an ML Program (FOLDER/model.mil and its weights) for class h16: writes model.hwx.
//   ane_h16_sim.dylib   (DYLD_INSERT_LIBRARIES, with ANE_SIM_ROOT=<empty folder>; e.g. in front of ane_sweep)
//       the engine client class answers compile with ane_h16_ir and load / evaluate with the helper's own request
//       handling (anecore.c and what it uses, with the CPU child piano-ane-cpu in the dylib's folder) through a transport
//       that stays in the process: the real clients (Espresso, Vision, Core ML) segment, bind and convert exactly as they
//       do on a system that presents h16.
//       ANE_SIM_ROOT/sim.log has one line per compile and load; core.log is the helper's own log, with the routes of each
//       process at its end.
//       With ANE_SIM_DSP=<the DSP child> (and ANE_SIM_DSP_LIB=<folder of the graph library>) translated programs run in
//       that child, the library's CPU backend standing in for the DSP; core.log then has the self-check of each program's
//       first run (against the system runtime on the same inputs).
// Not simulated: the kernel transport, the daemons, the compiled program's own description of its tensors (taken from
// the graph here) and timing.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <poll.h>
#include <mach-o/dyld.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void present_h16(void)
{
    dlopen("/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine", RTLD_NOW);
    Class meta = object_getClass(NSClassFromString(@"_ANEDeviceInfo"));
    NSDictionary *say = @{@"aneSubType": @"h16", @"aneSubTypeAndVariant": @"h16", @"aneArchitectureType": @"h16", @"aneSubTypeVariant": @"", @"aneSubTypeProductVariant": @""};
    for (NSString *name in say) {
        NSString *value = say[name];
        Method m = class_getInstanceMethod(meta, NSSelectorFromString(name));
        if (m) method_setImplementation(m, imp_implementationWithBlock(^id(id me) { (void)me; return value; }));
    }
}

#ifdef ANE_H16_IR
typedef struct { void *plan; int index; } EspNet;
typedef struct { int domain, status; const char *text; } EspError;
static int compile_mil(NSString *folder, NSString *out)
{
    void *h = dlopen("/System/Library/PrivateFrameworks/ANECompiler.framework/ANECompiler", RTLD_NOW);
    unsigned (*compile)(NSDictionary *, NSDictionary *, void (^)(unsigned, NSDictionary *)) = h ? dlsym(h, "ANECCompile") : NULL;
    if (!compile) { fprintf(stderr, "no compiler\n"); return 2; }
    __block unsigned told = 0;
    const unsigned rc = compile(@{@"InputNetworks": @[@{@"NetworkSourceFileName": @"model.mil", @"NetworkSourcePath": [folder stringByAppendingString:@"/"]}],
                                  @"OutputFilePath": [out stringByAppendingString:@"/"], @"OutputFileName": @"model.hwx"}, @{@"TargetArchitecture": @"h16"},
                                ^(unsigned status, NSDictionary *said) { told = status; if (status) fprintf(stderr, "status=%u %s\n", status, [[said description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "].UTF8String); });
    return rc || told ? 1 : 0;
}
int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc == 4 && !strcmp(argv[1], "--mil")) return compile_mil(@(argv[2]), @(argv[3]));
        if (argc < 4) { fprintf(stderr, "usage: ane_h16_ir NET KEY OUTDIR [NAME=INT ...]\n"); return 2; }
        present_h16();
        void *h = dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_NOW);
        void *(*create_context)(int, int) = dlsym(h, "espresso_create_context"), *(*create_plan)(void *, int) = dlsym(h, "espresso_create_plan");
        int (*set_option)(void *, const char *, int) = dlsym(h, "espresso_context_set_int_option"), (*add_network)(void *, const char *, int, EspNet *) = dlsym(h, "espresso_plan_add_network");
        int (*set_key)(EspNet, const char *) = dlsym(h, "espresso_network_compiler_set_metadata_key"), (*build)(void *) = dlsym(h, "espresso_plan_build"), (*dump)(void *, void *) = dlsym(h, "espresso_dump_ir");
        EspError (*error_info)(void *) = dlsym(h, "espresso_plan_get_error_info");
        if (!create_context || !create_plan || !set_option || !add_network || !set_key || !build || !dump || !error_info) return 2;
        void *ctx = create_context(0x2718, -1);
        for (int i = 4; i < argc; i++) { char *eq = strchr(argv[i], '='); if (eq) { *eq = 0; set_option(ctx, argv[i], atoi(eq + 1)); } }
        void *plan = create_plan(ctx, 0);
        EspNet net = {0};
        int rc = add_network(plan, argv[1], 0x10020, &net);
        if (!rc) rc = set_key(net, argv[2]);
        if (!rc) rc = build(plan);
        struct { const char *path; void *zero; } out = {argv[3], NULL};
        if (!rc) rc = dump(plan, &out);
        if (rc) { const EspError e = error_info(plan); fprintf(stderr, "rc=%d status=%d %s\n", rc, e.status, e.text ? e.text : ""); return 1; }
        return 0;
    }
}
#else

#include "../aneabi.h"
#include "../anecore.h"
#include "../anecpu.h"
#include "../aneport.h"

static AHCore *core;
static NSString *root, *ir_tool;
static FILE *sim_log;
static NSObject *gate;                          // one call at a time
static struct { int there; uint32_t status; uint8_t out[256]; uint32_t len; } answer;
static ASConfig store;

static int t_complete(void *c, uint64_t r, uint32_t status, const void *out, uint32_t len)
{
    (void)c; (void)r;
    answer.there = 1; answer.status = status; answer.len = len < sizeof answer.out ? len : sizeof answer.out;
    if (out) memcpy(answer.out, out, answer.len);
    return 0;
}
static int t_copy_in(void *c, uint64_t r, uint64_t a, void *b, uint32_t n) { (void)c; (void)r; memcpy(b, (const void *)(uintptr_t)a, n); return 0; }
static int t_copy_out(void *c, uint64_t r, uint64_t a, const void *b, uint32_t n) { (void)c; (void)r; memcpy((void *)(uintptr_t)a, b, n); return 0; }
static int t_map(void *c, uint64_t r, uint32_t id, int writable, AHSurface *out)
{
    (void)c; (void)r; (void)writable;
    IOSurfaceRef s = IOSurfaceLookup(id);
    if (!s) return -1;
    IOSurfaceLock(s, 0, NULL);
    *out = (AHSurface){IOSurfaceGetBaseAddress(s), IOSurfaceGetAllocSize(s), (uint64_t)(uintptr_t)s, 0};
    return 0;
}
static int t_unmap(void *c, uint64_t token) { (void)c; IOSurfaceRef s = (IOSurfaceRef)(uintptr_t)token; IOSurfaceUnlock(s, 0, NULL); CFRelease(s); return 0; }

static FILE *core_log;
static void at_end(void) { ah_write_routes(core, core_log); }
// What the helper's service loop does until the call has its answer.
static void turn(void)
{
    struct pollfd p[kAHMaxFds];
    int fd[kAHMaxFds];
    const int n = ah_fds(core, fd);
    const double wake = ah_wake(core);
    for (int i = 0; i < n; i++) p[i] = (struct pollfd){.fd = fd[i], .events = POLLIN};
    poll(p, (nfds_t)n, wake > 1 ? 1000 : wake > 0 ? (int)(wake * 1000) + 1 : 0);
    ah_poll(core);
}

static uint32_t call(uint32_t path, uint32_t selector, const void *in, uint32_t in_len, uint32_t out_len)
{
    AHRequest r = {.request_id = 1, .client_id = 1, .pid = getpid(), .path = path, .selector = selector, .scalar_in_count = 1, .scalar_in = {1}, .struct_in = in_len, .struct_out = out_len, .inl = in};
    snprintf(r.process, sizeof r.process, "sim");
    memset(&answer, 0, sizeof answer);
    ah_handle(core, &r);
    while (!answer.there) turn();
    return answer.status;
}
static NSError *error_for(NSString *what)
{
    return [NSError errorWithDomain:@"ane_h16_sim" code:6 userInfo:@{NSLocalizedDescriptionKey: what}];
}
static NSString *sha(NSString *s) { char h[65]; as_sha256_hex((s ?: @"").UTF8String, h); return @(h); }
static NSString *model_path(id model) { return [(NSURL *)[model valueForKey:@"modelURL"] path]; }
// <sha of the source record>_<sha of the key>. A program made of an ML Program is loaded by the identifier its compile gave.
static NSString *source_path(id model, NSDictionary *opts)
{
    NSURL *u = [model valueForKey:@"sourceURL"];
    return u.path.length && [opts[@"kANEFModelCacheIdentifierUsingSourceURLKey"] boolValue] ? u.path : model_path(model);
}
static NSString *id_of(id model, NSDictionary *opts)
{
    NSString *known = [model valueForKey:@"cacheURLIdentifier"];
    return known.length ? known : [NSString stringWithFormat:@"%@_%@", sha(source_path(model, opts)), sha([model valueForKey:@"key"])];
}
static NSString *net_of(NSString *path)
{
    return [path hasSuffix:@".espresso.net"] ? path : [path stringByAppendingPathComponent:@"model.espresso.net"];
}
static NSString *last_line(NSString *file)
{
    NSArray *l = [[[NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:NULL] stringByTrimmingCharactersInSet:NSCharacterSet.newlineCharacterSet] componentsSeparatedByString:@"\n"];
    return l.lastObject ?: @"";
}

// What the daemon and its compiler service leave on disk for a model: the source record, for a network-file model the
// compiler input, for an ML Program the compiled program. Nothing more is written for other models (precompiled ones).
static BOOL sim_compile(id model, NSDictionary *opts, NSError **err)
{
    NSString *path = model_path(model), *key = [model valueForKey:@"key"], *net = net_of(path), *id_text = id_of(model, opts);
    NSFileManager *fm = NSFileManager.defaultManager;
    NSString *program = [NSString stringWithFormat:@"%@/aned/sim/ModelAssetsCache/app/%@", root, [id_text stringByReplacingOccurrencesOfString:@"_" withString:@"/"]], *input = [NSString stringWithFormat:@"%@/aned/tmp/app/%@/%@", root, sha(net), sha(key)];
    if ([path hasSuffix:@".hwx"] || [fm fileExistsAtPath:[program stringByAppendingPathComponent:@"model.src"]]) return YES;      // compiled ahead of time: the daemon has no record of it
    [fm createDirectoryAtPath:program withIntermediateDirectories:YES attributes:nil error:NULL];
    [source_path(model, opts) writeToFile:[program stringByAppendingPathComponent:@"model.src"] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    const BOOL mil = [fm fileExistsAtPath:[path stringByAppendingPathComponent:@"model.mil"]];
    if (mil) input = program;
    else if (![fm fileExistsAtPath:net]) { fprintf(sim_log, "compile rc=- path=%s (no network file)\n", path.UTF8String); return YES; }
    [fm createDirectoryAtPath:input withIntermediateDirectories:YES attributes:nil error:NULL];
    if (!mil) [key writeToFile:[input stringByAppendingPathComponent:@"key.json"] atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    NSMutableArray *args = mil ? [@[ir_tool, @"--mil", path, program] mutableCopy] : [@[ir_tool, net, key, input] mutableCopy];
    for (id v in mil ? @[] : opts.allValues) if ([v isKindOfClass:NSDictionary.class]) for (NSString *k in v) if ([v[k] isKindOfClass:NSNumber.class]) [args addObject:[NSString stringWithFormat:@"%@=%d", k, [v[k] intValue]]];
    const char *argv[64] = {0};
    for (NSUInteger i = 0; i < args.count && i < 63; i++) argv[i] = [args[i] UTF8String];
    NSString *said = [input stringByAppendingPathComponent:@"ir.err"];
    posix_spawn_file_actions_t a;
    posix_spawn_file_actions_init(&a);
    posix_spawn_file_actions_addopen(&a, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&a, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&a, 2, said.UTF8String, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char *env[] = {NULL};                                // without the inserted library
    pid_t pid;
    int status = -1;
    if (!posix_spawn(&pid, argv[0], &a, NULL, (char *const *)argv, env)) waitpid(pid, &status, 0);
    posix_spawn_file_actions_destroy(&a);
    NSString *why = status ? last_line(said) : @"";
    fprintf(sim_log, "compile rc=%d path=%s key=%.16s input=%s %s\n", status, path.UTF8String, sha(key).UTF8String, input.UTF8String, why.UTF8String);
    if (status && err) *err = error_for([NSString stringWithFormat:@"compile (h16) failed: %@", why]);
    if (status) [fm removeItemAtPath:[program stringByAppendingPathComponent:@"model.src"] error:NULL];
    else if (mil) [model setValue:id_text forKey:@"cacheURLIdentifier"];
    return status == 0;
}

// As the compiled program describes them (compared with the attributes a Mac's engine gives for the same networks).
static NSDictionary *tensor(const APPort *p)
{
    NSString *name = @(p->name);
    const long long all = p->plane * (p->c / p->interleave);        // what the engine says where the compiler's input leaves a stride out
    return @{@"Name": name, @"Symbol": name, @"Type": p->elem_bytes == 1 ? p->below_zero ? @"Int8" : @"UInt8" : p->elem_bytes == 4 ? @"Float32" : @"Float16", @"Batches": @(p->n), @"Depth": @(p->d), @"Channels": @(p->c), @"Height": @(p->h),
             @"Width": @(p->w), @"Interleave": @(p->interleave), @"PlaneCount": @(p->c / p->interleave), @"RowStride": @(p->row), @"PlaneStride": @(p->plane), @"DepthStride": @(p->depth ? p->depth : all), @"BatchStride": @(p->batch ? p->batch : all)};
}
static NSDictionary *describe(const APProgram *g)
{
    NSMutableArray *names[2] = {[NSMutableArray array], [NSMutableArray array]}, *align[2] = {[NSMutableArray array], [NSMutableArray array]}, *procedures = [NSMutableArray array], *networks = [NSMutableArray array];
    NSMutableDictionary *ids = [NSMutableDictionary dictionary];
    for (int k = 0; k < g->n_proc; k++) {
        const APProcedure *q = &g->proc[k];
        NSMutableArray *lists[2] = {[NSMutableArray array], [NSMutableArray array]}, *index[2] = {[NSMutableArray array], [NSMutableArray array]};
        for (int i = 0; i < q->n_in + q->n_out; i++) {
            const int side = i >= q->n_in;
            [lists[side] addObject:tensor(&q->port[i])]; [index[side] addObject:@(names[side].count)];
            [names[side] addObject:@(q->port[i].name)]; [align[side] addObject:@0];
        }
        ids[@(q->name)] = @(k);
        [procedures addObject:@{@"ANEFModelProcedureID": @(k), @"ANEFModelInputSymbolIndexArray": index[0], @"ANEFModelOutputSymbolIndexArray": index[1]}];
        [networks addObject:@{@"Name": @(q->name), @"LiveInputList": lists[0], @"LiveOutputList": lists[1]}];
    }
    return @{@"ANEFModelDescription": @{@"kANEFModelInputSymbolsArrayKey": names[0], @"kANEFModelOutputSymbolsArrayKey": names[1], @"ANEFModelInput16KAlignmentArray": align[0],
                                        @"ANEFModelOutput16KAlignmentArray": align[1], @"kANEFModelProcedureNameToIDMapKey": ids, @"ANEFModelProcedures": procedures},
             @"NetworkStatusList": networks};
}
static BOOL sim_load(id model, NSDictionary *opts, NSError **err)
{
    if (!sim_compile(model, opts, err)) return NO;
    NSString *id_text = id_of(model, opts), *path = model_path(model) ?: id_text;
    uint8_t args[kAneCreateArgsBytes] = {0}, out[kAneCreateOutBytes] = {0}, dir[kAneDirBytes];
    const uint32_t me = (uint32_t)getpid();
    memcpy(args + kAneCreateArgsCacheId, id_text.UTF8String, 129);
    snprintf((char *)args + kAneCreateArgsIdentity, kAneCreateArgsIdentityText, "%s", [[opts[@"kANEFModelIdentityStrKey"] description] UTF8String] ?: "");
    memcpy(args + kAneCreateArgsClientPid, &me, 4);
    if ([path hasSuffix:@".hwx"]) snprintf((char *)args + kAneCreateArgsModelPath, kAneCreateArgsText, "%s", path.UTF8String);
    const uint64_t d[4] = {(uintptr_t)args, sizeof args, (uintptr_t)out, sizeof out};
    memcpy(dir, d, sizeof dir);
    const double t0 = aw_now();
    const uint32_t rc = call(kAnePathRegular, kAneRegCreate, dir, sizeof dir, 0);
    const double create_ms = (aw_now() - t0) * 1e3;
    if (rc) {
        char why[300];
        ah_reason(core, id_text.UTF8String, why, sizeof why);
        fprintf(sim_log, "load status=0x%x path=%s key=%.16s create_ms=%.0f %s\n", rc, path.UTF8String, id_text.UTF8String + 65, create_ms, why);
        if (err) *err = error_for([NSString stringWithFormat:@"create refused: %s", why]);
        return NO;
    }
    uint32_t n[2], procedures;
    memcpy(&n[0], out + kAneCreateOutInputs, 4); memcpy(&n[1], out + kAneCreateOutOutputs, 4); memcpy(&procedures, out + kAneCreateOutProcedures, 4);
    // Shapes and strides come from the compiled program on the tablet; here from the compiler's input it was made of, which
    // does not state the outputs' shapes: those the runtime told the helper at create.
    char why[400] = "", folder[1700], source[1100];
    ACNetwork network;
    APProgram ports;
    ASRights rights = as_rights_of(0);
    const AGOpeners openers = {as_open_weights, as_open_model, &rights};
    const ASClient client = {(int)me, "", rights, path.UTF8String};
    char net[1100] = "";
    const int how = as_resolve(&store, id_text.UTF8String, &client, folder, sizeof folder, source, sizeof source, why, sizeof why);
    int bad = how == 1 ? ap_read_compiled(source, &openers, &ports, net, sizeof net, why, sizeof why) : how ? how : ap_read(folder, &openers, &ports, why, sizeof why);
    if (net[0]) snprintf(source, sizeof source, "%s", net);
    if (bad || ac_prepare(&store, source, &rights, &ports, &network, why, sizeof why)) {
        if (err) *err = error_for([NSString stringWithFormat:@"no description: %s", why]);
        return NO;
    }
    ac_release(&network);
    NSDictionary *attributes = describe(&ports);
    // The helper's own description (populate) must name the same tensors in the same order.
    const uint64_t need = (uint64_t)(n[0] + n[1]) * kAneTensorBytes + (uint64_t)procedures * kAneProcBytes;
    uint8_t *buf = calloc(1, need);
    const uint64_t where[2] = {(uintptr_t)buf, need};
    memcpy(out + kAneCreateOutBuffer, where, sizeof where);
    BOOL same = !call(kAnePathRegular, kAneRegPopulate, dir, sizeof dir, 0) && procedures == (uint32_t)ports.n_proc;
    for (int side = 0; side < 2; side++) {
        NSArray *names = attributes[@"ANEFModelDescription"][side ? @"kANEFModelOutputSymbolsArrayKey" : @"kANEFModelInputSymbolsArrayKey"];
        const uint8_t *base = buf + (side ? (uint64_t)n[0] * kAneTensorBytes : 0) + (uint64_t)n[side] * kAneTensorNames;
        same = same && names.count == n[side];
        for (uint32_t i = 0; same && i < n[side]; i++) same = !strncmp((const char *)base + (uint64_t)i * kAneNameBytes, [names[i] UTF8String], kAneNameBytes - 1);
    }
    ap_free(&ports);
    free(buf);
    if (!same) { fprintf(sim_log, "populate differs path=%s\n", path.UTF8String); if (err) *err = error_for(@"populate differs"); return NO; }
    uint64_t handle;
    memcpy(&handle, out + kAneCreateOutHandle, 8);
    uint8_t prepare[kAnePrepareBytes] = {0};
    memcpy(prepare + kAnePrepareHandle, &handle, 8);
    call(kAnePathRegular, kAneRegPrepare, prepare, sizeof prepare, sizeof prepare);
    ((void (*)(id, SEL, id, uint64_t, uint64_t, uint64_t, char, uint32_t, uint32_t))objc_msgSend)(model, NSSelectorFromString(@"updateModelAttributes:state:programHandle:intermediateBufferHandle:queueDepth:numInputs:numOutputs:"),
        attributes, 3, handle, 0, 127, n[0], n[1]);
    [model setValue:id_text forKey:@"cacheURLIdentifier"];
    fprintf(sim_log, "load status=0x0 path=%s key=%.16s inputs=%u outputs=%u procedures=%u create_ms=%.0f\n", path.UTF8String, id_text.UTF8String + 65, n[0], n[1], procedures, create_ms);
    return YES;
}
// The signal events the kext signals at one point: at the start (types 2, sent, and 3, started) or at the end (type 0).
static void signal_events(id shared, int end)
{
    for (id e in [shared valueForKey:@"signalEvents"]) {
        const int64_t type = ((int64_t (*)(id, SEL))objc_msgSend)(e, NSSelectorFromString(@"eventType"));
        if (end ? type != 0 : type != 2 && type != 3) continue;
        ((void (*)(id, SEL, uint64_t))objc_msgSend)([e valueForKey:@"sharedEvent"], NSSelectorFromString(@"setSignaledValue:"),
                                                     ((uint64_t (*)(id, SEL))objc_msgSend)(e, NSSelectorFromString(@"value")));
    }
}

static BOOL sim_evaluate(id model, id req, NSError **err)
{
    uint8_t in[kAneReqBytes] = {0};
    NSArray *surfaces[2] = {[req valueForKey:@"inputArray"], [req valueForKey:@"outputArray"]}, *index[2] = {[req valueForKey:@"inputIndexArray"], [req valueForKey:@"outputIndexArray"]};
    const uint64_t handle = [[model valueForKey:@"programHandle"] unsignedLongLongValue];
    const uint32_t n_in = (uint32_t)surfaces[0].count, n_out = (uint32_t)surfaces[1].count, procedure = [[req valueForKey:@"procedureIndex"] unsignedIntValue];
    if (n_in + n_out > kAneReqMaxSurfaces) { if (err) *err = error_for(@"too many surfaces"); return NO; }
    memcpy(in + kAneReqHandle, &handle, 8); memcpy(in + kAneReqInputCount, &n_in, 4); memcpy(in + kAneReqOutputCount, &n_out, 4); memcpy(in + kAneReqProcedure, &procedure, 4);
    uint32_t k = 0;
    for (int side = 0; side < 2; side++) for (NSUInteger i = 0; i < surfaces[side].count; i++, k++) {
        id o = surfaces[side][i];
        const uint32_t sid = IOSurfaceGetID(((IOSurfaceRef (*)(id, SEL))objc_msgSend)(o, NSSelectorFromString(@"ioSurface"))), sym = [index[side][i] unsignedIntValue];
        if ([[o valueForKey:@"startOffset"] longLongValue]) fprintf(sim_log, "surface-offset path=%s\n", model_path(model).UTF8String);
        memcpy(in + kAneReqSurfaceIds + 4 * k, &sid, 4); memcpy(in + kAneReqSymbolIndices + 4 * k, &sym, 4);
    }
    // The request's shared events are the kext's (PianoAne control version 2), so this process plays its part: each wait
    // reached first (at most the kext's 60 s), types 2 and 3 signalled when the request goes to the helper, type 0 when it
    // ended, before the completion handler runs. The helper never sees the list.
    const id shared = [req valueForKey:@"sharedEvents"];
    for (id e in [shared valueForKey:@"waitEvents"]) {
        const uint64_t want = ((uint64_t (*)(id, SEL))objc_msgSend)(e, NSSelectorFromString(@"value"));
        if (!((BOOL (*)(id, SEL, uint64_t, uint64_t))objc_msgSend)([e valueForKey:@"sharedEvent"], NSSelectorFromString(@"waitUntilSignaledValue:timeoutMS:"), want, 60000)) {   // kPianoAneDefaultAsyncMs
            fprintf(sim_log, "request wait-event not reached value=%llu path=%s\n", (unsigned long long)want, model_path(model).UTF8String);
            if (err) *err = error_for(@"a wait event was not reached");
            return NO;
        }
    }
    signal_events(shared, 0);
    const uint32_t rc = call(kAnePathDirect, kAneDirRequest, in, sizeof in, kAneReqReplyBytes);
    signal_events(shared, 1);
    if (rc) { fprintf(sim_log, "request status=0x%x path=%s\n", rc, model_path(model).UTF8String); if (err) *err = error_for([NSString stringWithFormat:@"request failed: 0x%x", rc]); }
    void (^done)(BOOL, NSError *) = [req valueForKey:@"completionHandler"];
    if (done) done(rc == 0, rc ? *err : nil);
    return rc == 0;
}

// A request's surfaces ahead of it. The client library's own check of the reply: none, its caller reads no address.
static BOOL sim_map(id model, id req, BOOL map, NSError **err)
{
    uint8_t in[kAneMapBytes] = {0};
    const uint64_t handle = [[model valueForKey:@"programHandle"] unsignedLongLongValue];
    uint32_t n = 0;
    for (NSString *side in @[@"inputArray", @"outputArray"]) for (id o in [req valueForKey:side]) {
        const uint32_t sid = IOSurfaceGetID(((IOSurfaceRef (*)(id, SEL))objc_msgSend)(o, NSSelectorFromString(@"ioSurface")));
        if (n < kAneMapMaxSurfaces) memcpy(in + n * kAneMapEntryBytes, &sid, 4);
        n++;
    }
    memcpy(in + kAneMapHandle, &handle, 8); memcpy(in + kAneMapCount, &n, 4);
    const uint32_t rc = call(kAnePathDirect, map ? kAneDirMap : kAneDirUnmap, in, sizeof in, map ? sizeof in : 0);
    if (rc) { fprintf(sim_log, "map=%d status=0x%x path=%s\n", map, rc, model_path(model).UTF8String); if (err) *err = error_for([NSString stringWithFormat:@"map failed: 0x%x", rc]); }
    return rc == 0;
}

static void replace(Class c, NSString *name, id block)
{
    Method m = class_getInstanceMethod(c, NSSelectorFromString(name));
    if (m) method_setImplementation(m, imp_implementationWithBlock(block));
}
__attribute__((constructor)) static void start(void)
{
    @autoreleasepool {
        const char *r = getenv("ANE_SIM_ROOT"), *dsp = getenv("ANE_SIM_DSP");
        Dl_info me;
        if (!r || !dladdr((const void *)start, &me)) return;
        char self[1100];
        uint32_t len = sizeof self;
        if (dsp && !_NSGetExecutablePath(self, &len) && !strcmp(self, dsp)) return;     // the DSP's child inherits the environment
        root = @(r);
        NSString *tools = [@(me.dli_fname) stringByDeletingLastPathComponent];
        ir_tool = [tools stringByAppendingPathComponent:@"ane_h16_ir"];
        gate = [NSObject new];
        sim_log = fopen([root stringByAppendingPathComponent:@"sim.log"].UTF8String, "a");
        core_log = fopen([root stringByAppendingPathComponent:@"core.log"].UTF8String, "a");
        if (!sim_log || !core_log) abort();
        setvbuf(sim_log, NULL, _IOLBF, 0); setvbuf(core_log, NULL, _IOLBF, 0);
        store = (ASConfig){.daemon_root = {strdup([root stringByAppendingPathComponent:@"aned"].UTF8String)}, .n_roots = 1, .store_root = strdup([root stringByAppendingPathComponent:@"store"].UTF8String)};
        const AHTransport t = {NULL, t_complete, t_copy_in, t_copy_out, t_map, t_unmap, NULL, NULL, NULL};
        // ANE_CPU_INJECT reaches a child built with PIANO_ANE_CPU_INJECT (put it beside the library); nothing else of this process does.
        const char *fail = getenv("ANE_CPU_INJECT");
        const char *const env[] = {"HOME=/var/empty", "PATH=/usr/bin:/bin", fail ? strdup([NSString stringWithFormat:@"ANE_CPU_INJECT=%s", fail].UTF8String) : NULL, NULL};
        core = ah_create(&t, &store, &(AHChildren){.env = memcpy(malloc(sizeof env), env, sizeof env), .cpu = strdup([tools stringByAppendingPathComponent:@"piano-ane-cpu"].UTF8String), .dsp = dsp, .dsp_libraries = getenv("ANE_SIM_DSP_LIB"), .dsp_device = "CPU", .dsp_limit_s = 60}, core_log);
        if (!core) abort();
        while (ah_dsp_outlook(core) == 0) turn();
        atexit(at_end);
        present_h16();
        Class c = NSClassFromString(@"_ANEClient");
        replace(c, @"compileModel:options:qos:error:", ^BOOL(id s, id m, id o, unsigned q, NSError **e) { (void)s; (void)q; @synchronized(gate) { return sim_compile(m, o, e); } });
        id load = ^BOOL(id s, id m, id o, unsigned q, NSError **e) { (void)s; (void)q; @synchronized(gate) { return sim_load(m, o, e); } };
        replace(c, @"loadModel:options:qos:error:", load); replace(c, @"loadRealTimeModel:options:qos:error:", load);
        id unload = ^BOOL(id s, id m, id o, unsigned q, NSError **e) {
            (void)s; (void)o; (void)q; (void)e;
            @synchronized(gate) { const uint64_t h[2] = {[[m valueForKey:@"programHandle"] unsignedLongLongValue], 0}; if (h[0]) call(kAnePathRegular, kAneRegDestroy, h, sizeof h, 0); }
            return YES; };
        replace(c, @"unloadModel:options:qos:error:", unload); replace(c, @"unloadRealTimeModel:options:qos:error:", unload);
        replace(c, @"evaluateWithModel:options:request:qos:error:", ^BOOL(id s, id m, id o, id r2, unsigned q, NSError **e) { (void)s; (void)o; (void)q; NSError *x = nil; @synchronized(gate) { const BOOL ok = sim_evaluate(m, r2, &x); if (e) *e = x; return ok; } });
        replace(c, @"evaluateRealTimeWithModel:options:request:error:", ^BOOL(id s, id m, id o, id r2, NSError **e) { (void)s; (void)o; NSError *x = nil; @synchronized(gate) { const BOOL ok = sim_evaluate(m, r2, &x); if (e) *e = x; return ok; } });
        // Calls the helper does not answer.
        replace(c, @"loadModelNewInstance:options:modelInstParams:qos:error:", ^BOOL(id s, id m, id o, id p, unsigned q, NSError **e) { (void)s; (void)m; (void)o; (void)p; (void)q; fprintf(sim_log, "new instance: not answered\n"); if (e) *e = error_for(@"new instance: not answered"); return NO; });
        replace(c, @"mapIOSurfacesWithModel:request:cacheInference:error:", ^BOOL(id s, id m, id r2, BOOL b, NSError **e) { (void)s; (void)b; @synchronized(gate) { return sim_map(m, r2, YES, e); } });
        replace(c, @"unmapIOSurfacesWithModel:request:", ^(id s, id m, id r2) { (void)s; @synchronized(gate) { sim_map(m, r2, NO, NULL); } });
        BOOL (^exists)(id, id) = ^BOOL(id s, id m) { (void)s; NSString *p = [NSString stringWithFormat:@"%@/aned/sim/ModelAssetsCache/app/%@/model.src", root, [id_of(m, nil) stringByReplacingOccurrencesOfString:@"_" withString:@"/"]]; return [NSFileManager.defaultManager fileExistsAtPath:p]; };
        replace(c, @"compiledModelExistsFor:", exists);
        replace(c, @"purgeCompiledModel:", ^(id s, id m) { (void)s; (void)m; });
    }
}
#endif
