// SPDX-License-Identifier: BSD-2-Clause-Patent
// piano-ane-cpu: the helper's child that computes networks with the system's own CPU runtime (Espresso for the older
// network format, E5RT for ML Programs, both in the Espresso framework). The networks come from files clients chose, and
// the runtime does not survive every malformed one: so this process gives up everything it does not need before it
// touches either. It has no user's rights, no system services, no network, no device but IOSurface (E5RT's buffers), and
// writes nowhere but in the store. Without system services it cannot reach the neural engine's daemons either, so a
// computation here never comes back to the helper.
// usage (by the helper only): piano-ane-cpu STORE, the socket on descriptor 3
#include <IOSurface/IOSurfaceRef.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <grp.h>
#include <limits.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sandbox.h>
#include <time.h>

#ifdef PIANO_ANE_CPU_INJECT
#define PIANO_ANE_INJECT "ANE_CPU_INJECT"          // the variable that asks for failures
#endif
#include "anechild.h"
#include "anecpu_wire.h"

// ---- the runtime's calls (read in the 27.3 binaries; every one was called on a Mac)

typedef struct { void *plan; int index; } EspNet;
typedef struct { int domain, status; const char *text; } EspError;
typedef struct {
    void *data, *reserved;
    uint64_t dim[4], stride[4];
    uint64_t width, height, channels, batch, sequence;
    uint64_t s_width, s_height, s_channels, s_batch, s_sequence;      // in elements
    int storage;
} EspBuffer;
enum { kEspCPU = 0, kEspFloat32 = 0x10020, kEspInput = 0x10000, kEspOutput = 0x20000, kEspRuntimeOwns = 0x10000 };
typedef struct E5 *E5;
enum { kE5MaskCPU = 1, kE5UInt8 = 0, kE5Float = 4 };

#define ESPRESSO(X) \
    X(void *, espresso_create_context, (int engine, int device)) \
    X(void *, espresso_create_plan, (void *context, int priority)) \
    X(int, espresso_plan_add_network, (void *plan, const char *path, int storage, EspNet *net)) \
    X(int, espresso_network_select_configuration, (EspNet net, const char *name)) \
    X(const char *, espresso_get_input_blob_name, (EspNet net, size_t i)) \
    X(int, espresso_network_declare_output, (EspNet net, const char *blob)) \
    X(int, espresso_plan_build, (void *plan)) \
    X(int, espresso_network_bind_buffer, (EspNet net, const char *blob, EspBuffer *b, int direction, int mode, int flags)) \
    X(int, espresso_plan_execute_sync, (void *plan)) \
    X(EspError, espresso_plan_get_error_info, (void *plan)) \
    X(int, espresso_plan_destroy, (void *plan)) \
    X(int, espresso_context_destroy, (void *context))
#define E5RT(X) \
    X(int, e5rt_e5_compiler_config_options_create, (E5 *)) \
    X(int, e5rt_e5_compiler_config_options_set_cache_bundle_location, (E5, const char *)) \
    X(int, e5rt_e5_compiler_config_options_release, (E5 *)) \
    X(int, e5rt_e5_compiler_create_with_config, (E5 *, E5)) \
    X(int, e5rt_e5_compiler_release, (E5 *)) \
    X(int, e5rt_e5_compiler_options_create, (E5 *)) \
    X(int, e5rt_e5_compiler_options_set_compute_device_types_mask, (E5, uint64_t)) \
    X(int, e5rt_e5_compiler_options_set_mil_entry_points, (E5, const char *const *, size_t)) \
    X(int, e5rt_e5_compiler_options_release, (E5 *)) \
    X(int, e5rt_e5_compiler_compile, (E5, const char *, E5, E5 *)) \
    X(int, e5rt_program_library_retain_program_function, (E5, const char *, E5 *)) \
    X(int, e5rt_program_library_release, (E5 *)) \
    X(int, e5rt_program_function_release, (E5 *)) \
    X(int, e5rt_precompiled_compute_op_create_options_create_with_program_function, (E5 *, E5)) \
    X(int, e5rt_precompiled_compute_op_create_options_release, (E5 *)) \
    X(int, e5rt_execution_stream_operation_create_precompiled_compute_operation_with_options, (E5 *, E5)) \
    X(int, e5rt_execution_stream_operation_release, (E5 *)) \
    X(int, e5rt_execution_stream_operation_get_num_inputs, (E5, size_t *)) \
    X(int, e5rt_execution_stream_operation_get_num_outputs, (E5, size_t *)) \
    X(int, e5rt_execution_stream_operation_retain_input_port, (E5, const char *, E5 *)) \
    X(int, e5rt_execution_stream_operation_retain_output_port, (E5, const char *, E5 *)) \
    X(int, e5rt_io_port_retain_tensor_desc, (E5, E5 *)) \
    X(int, e5rt_io_port_bind_buffer_object, (E5, E5)) \
    X(int, e5rt_io_port_is_surface, (E5, bool *)) \
    X(int, e5rt_io_port_bind_surface_object, (E5, E5)) \
    X(int, e5rt_surface_object_create_from_iosurface, (E5 *, IOSurfaceRef)) \
    X(int, e5rt_surface_object_release, (E5 *)) \
    X(int, e5rt_io_port_release, (E5 *)) \
    X(int, e5rt_tensor_desc_get_shape, (E5, size_t *, const size_t **)) \
    X(int, e5rt_tensor_desc_get_strides, (E5, size_t *, const size_t **)) \
    X(int, e5rt_tensor_desc_get_size, (E5, size_t *)) \
    X(int, e5rt_tensor_desc_retain_dtype, (E5, E5 *)) \
    X(int, e5rt_tensor_desc_release, (E5 *)) \
    X(int, e5rt_tensor_desc_dtype_get_component_dtype, (E5, int *)) \
    X(int, e5rt_tensor_desc_dtype_get_element_size, (E5, size_t *)) \
    X(int, e5rt_tensor_desc_dtype_release, (E5 *)) \
    X(int, e5rt_buffer_object_create_from_data_pointer, (E5 *, void *, size_t)) \
    X(int, e5rt_buffer_object_release, (E5 *)) \
    X(int, e5rt_execution_stream_create, (E5 *)) \
    X(int, e5rt_execution_stream_encode_operation, (E5, E5)) \
    X(int, e5rt_execution_stream_execute_sync, (E5)) \
    X(int, e5rt_execution_stream_reset, (E5)) \
    X(int, e5rt_execution_stream_release, (E5 *)) \
    X(const char *, e5rt_get_last_error_message, (void))
#define DECLARE(result, name, arguments) static result (*name) arguments;
ESPRESSO(DECLARE) E5RT(DECLARE)

static int load_runtime(char *why, size_t n)
{
    void *h = dlopen("/System/Library/PrivateFrameworks/Espresso.framework/Espresso", RTLD_NOW | RTLD_LOCAL);
    if (!h) { snprintf(why, n, "%s", dlerror()); return -1; }
#define FIND(result, name, arguments) if (!(name = (result (*) arguments)dlsym(h, #name))) { snprintf(why, n, "the system runtime has no " #name); return -1; }
    ESPRESSO(FIND) E5RT(FIND)
    return 0;
}

// ---- programs

typedef struct {                               // a tensor in the runtime's memory: four dimensions, strides in bytes
    char *data;
    void *own;                                 // ML Programs: the memory is ours,
    IOSurfaceRef picture;                      // or for a picture this surface's
    int elem;                                  // 2 or 4; 1 (inputs only): bytes
    size_t dim[4], stride[4];
} Place;

typedef struct {
    ACJob *job;
    size_t job_bytes, in_bytes, out_bytes;
    float *in, *out;
    uint32_t (*shape)[4];                      // of the outputs, as told to the helper
    Place *place;                              // inputs, then outputs
    void *context, *plan; EspNet net;
    E5 stream, op;
    uint64_t bytes;
    int built;
} Slot;

static Slot g_slot[kAWSlots];
static pthread_mutex_t g_say = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_building;

static double now_s(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec + ts.tv_nsec * 1e-9; }

static uint64_t footprint(void)
{
    task_vm_info_data_t v;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &n) ? 0 : v.phys_footprint;
}

static _Thread_local const char *t_dir;        // the folder of the program at work: left out of the runtime's messages

static int refuse(AWMessage *a, const char *what, const char *why)
{
    const size_t skip = t_dir ? strlen(t_dir) : 0;
    char said[1200];
    snprintf(said, sizeof said, "%s", why && *why ? why : "no reason given");
    for (char *p; skip && (p = strstr(said, t_dir));) { p[skip] == '/' ? memmove(p, p + skip + 1, strlen(p + skip + 1) + 1) : memmove(p, p + skip, strlen(p + skip) + 1); }
    snprintf(a->text, sizeof a->text, "%s: %s", what, said);
    for (char *p = a->text; *p; p++) if ((unsigned char)*p < 0x20) *p = ' ';
    return -1;
}

// Between a tensor in the runtime's memory and packed float32.
static void copy(const Place *p, float *packed, int store)
{
    for (size_t n = 0; n < p->dim[0]; n++) for (size_t c = 0; c < p->dim[1]; c++) for (size_t y = 0; y < p->dim[2]; y++, packed += p->dim[3]) {
        char *row = p->data + n * p->stride[0] + c * p->stride[1] + y * p->stride[2];
        const size_t step = p->stride[3], w = p->dim[3];
        if (p->elem == 4 && step == 4) { if (store) memcpy(row, packed, w * 4); else memcpy(packed, row, w * 4); }
        else if (p->elem == 4) for (size_t x = 0; x < w; x++) { if (store) memcpy(row + x * step, &packed[x], 4); else memcpy(&packed[x], row + x * step, 4); }
        else if (p->elem == 1) for (size_t x = 0; x < w; x++) row[x * step] = (char)(uint8_t)packed[x];           // bytes: inputs only
        else if (store) for (size_t x = 0; x < w; x++) { const _Float16 v = (_Float16)packed[x]; memcpy(row + x * step, &v, 2); }
        else for (size_t x = 0; x < w; x++) { _Float16 v; memcpy(&v, row + x * step, 2); packed[x] = (float)v; }
    }
}

static void drop(Slot *s)
{
    if (s->plan) espresso_plan_destroy(s->plan);
    if (s->context) espresso_context_destroy(s->context);
    if (s->stream) e5rt_execution_stream_release(&s->stream);
    if (s->op) e5rt_execution_stream_operation_release(&s->op);
    for (uint32_t i = 0; s->place && i < s->job->n_in + s->job->n_out; i++) { free(s->place[i].own); if (s->place[i].picture) CFRelease(s->place[i].picture); }
    free(s->place); free(s->shape);
    if (s->in) munmap(s->in, s->in_bytes);
    if (s->out) munmap(s->out, s->out_bytes);
    if (s->job) munmap(s->job, s->job_bytes);
    memset(s, 0, sizeof *s);
}

// ---- the older network format

static int esp_place(Slot *s, uint32_t i, AWMessage *a)
{
    const int output = i >= s->job->n_in;
    const char *name = s->job->tensor[i].name;
    EspBuffer b = {0};
    Place *p = &s->place[i];
    if (espresso_network_bind_buffer(s->net, name, &b, output ? kEspOutput : kEspInput, kEspRuntimeOwns, kEspRuntimeOwns)) return refuse(a, name, espresso_plan_get_error_info(s->plan).text);
    if (!b.data || b.storage != kEspFloat32 || b.sequence > 1) return refuse(a, name, "the runtime gives no float memory for it");
    const uint64_t dim[4] = {b.batch ? b.batch : 1, b.channels, b.height, b.width}, stride[4] = {b.s_batch, b.s_channels, b.s_height, b.s_width};
    p->data = b.data; p->elem = 4;
    for (int k = 0; k < 4; k++) { p->dim[k] = dim[k]; p->stride[k] = stride[k] * 4; }
    return 0;
}

static int build_net(Slot *s, AWMessage *a)
{
    const ACJob *j = s->job;
    char path[1200];
    const char *name;
    size_t own = 0;
    snprintf(path, sizeof path, "%s/" kACNetFolder "/" kACNetFile, j->dir);
    if (!(s->context = espresso_create_context(kEspCPU, -1)) || !(s->plan = espresso_create_plan(s->context, 0))) return refuse(a, "plan", "not made");
#define TRY(what, call) if (call) return refuse(a, what, espresso_plan_get_error_info(s->plan).text)
    TRY("network", espresso_plan_add_network(s->plan, path, kEspFloat32, &s->net));
    if (j->config[0]) TRY("configuration", espresso_network_select_configuration(s->net, j->config));
    // The network's own inputs must be exactly the program's: the runtime ignores what is given to any other value.
    for (; own <= j->n_in && (name = espresso_get_input_blob_name(s->net, own)); own++) {
        uint32_t i = 0;
        while (i < j->n_in && strcmp(name, j->tensor[i].name)) i++;
        if (i == j->n_in) return refuse(a, name, "an input of the network that the program does not have");
    }
    if (own != j->n_in) return refuse(a, "inputs", "the network does not take all of the program's");
    for (uint32_t i = 0; i < j->n_out; i++) TRY(j->tensor[j->n_in + i].name, espresso_network_declare_output(s->net, j->tensor[j->n_in + i].name));
    TRY("build", espresso_plan_build(s->plan));
    for (uint32_t i = 0; i < j->n_in + j->n_out; i++) if (esp_place(s, i, a)) return -1;
    return 0;
}

static int run_net(Slot *s, AWMessage *a)
{
    TRY("run", espresso_plan_execute_sync(s->plan));
#undef TRY
    for (uint32_t i = s->job->n_in; i < s->job->n_in + s->job->n_out; i++) if (esp_place(s, i, a)) return -1;      // an output may move with a run
    return 0;
}

// ---- ML Programs

// An input that is a picture of 32BGRA pixels: a surface of the size the program gives, its four bytes as channels.
static const char *picture(Place *p, E5 port, const uint32_t shape[4])
{
    enum { kChannels = 4 };
    const int width = (int)shape[3], height = (int)shape[2], pixel = kChannels;
    const uint32_t format = 'BGRA';
    if (shape[0] != 1 || shape[1] != kChannels) return "not a picture of four channels";
    CFNumberRef number[] = {CFNumberCreate(NULL, kCFNumberIntType, &width), CFNumberCreate(NULL, kCFNumberIntType, &height), CFNumberCreate(NULL, kCFNumberIntType, &pixel),
                            CFNumberCreate(NULL, kCFNumberSInt32Type, &format)};
    const void *key[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat};
    CFDictionaryRef wanted = CFDictionaryCreate(NULL, key, (const void **)number, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (int i = 0; i < 4; i++) CFRelease(number[i]);
    p->picture = IOSurfaceCreate(wanted);
    CFRelease(wanted);
    if (!p->picture) return "no surface";
    *p = (Place){.picture = p->picture, .data = IOSurfaceGetBaseAddress(p->picture), .elem = 1, .dim = {1, kChannels, shape[2], shape[3]},
                 .stride = {0, 1, IOSurfaceGetBytesPerRow(p->picture), kChannels}};
    E5 object = NULL;
    const char *wrong = e5rt_surface_object_create_from_iosurface(&object, p->picture) || e5rt_io_port_bind_surface_object(port, object) ? e5rt_get_last_error_message() : NULL;
    if (object) e5rt_surface_object_release(&object);
    return wrong;
}

static int build_mil(Slot *s, AWMessage *a)
{
    const ACJob *j = s->job;
    char path[1200], cache[1200], fn[264];
    E5 config = NULL, compiler = NULL, options = NULL, library = NULL, function = NULL, create = NULL;
    size_t n_in = 0, n_out = 0;
    int bad = -1;
    snprintf(path, sizeof path, "%s/" kACNetFolder "/" kACMilFile, j->dir);
    snprintf(cache, sizeof cache, "%s/" kACCacheFolder, j->dir);
#define TRY(what, call) if (call) { refuse(a, what, e5rt_get_last_error_message()); goto done; }
    TRY("compiler", e5rt_e5_compiler_config_options_create(&config));
    TRY("compiler", e5rt_e5_compiler_config_options_set_cache_bundle_location(config, cache));
    TRY("compiler", e5rt_e5_compiler_create_with_config(&compiler, config));
    TRY("compiler", e5rt_e5_compiler_options_create(&options));
    TRY("compiler", e5rt_e5_compiler_options_set_compute_device_types_mask(options, kE5MaskCPU));
    const char *const entry = j->function[0] ? j->function : "main";      // the one function that is compiled: "main" by itself
    TRY("compiler", e5rt_e5_compiler_options_set_mil_entry_points(options, &entry, 1));
    TRY("compile", e5rt_e5_compiler_compile(compiler, path, options, &library));
    // Its configurations are exposed as <function>_<configuration>.
    snprintf(fn, sizeof fn, "%s%s%s", entry, j->config[0] ? "_" : "", j->config);
    TRY("function", e5rt_program_library_retain_program_function(library, fn, &function));
    TRY("operation", e5rt_precompiled_compute_op_create_options_create_with_program_function(&create, function));
    TRY("operation", e5rt_execution_stream_operation_create_precompiled_compute_operation_with_options(&s->op, create));
    TRY("operation", e5rt_execution_stream_operation_get_num_inputs(s->op, &n_in));
    TRY("operation", e5rt_execution_stream_operation_get_num_outputs(s->op, &n_out));
    if (n_in != j->n_in || n_out != j->n_out) { refuse(a, "operation", "another number of tensors"); goto done; }
    for (uint32_t i = 0; i < j->n_in + j->n_out; i++) {
        const char *name = j->tensor[i].name;
        Place *p = &s->place[i];
        E5 port = NULL, desc = NULL, type = NULL, buffer = NULL;
        size_t rank = 0, ranks = 0, item = 0, size = 0;
        const size_t *dim = NULL, *stride = NULL;
        int kind = 0;
        const char *wrong = NULL;
        bool surface = false;
        if ((i < j->n_in ? e5rt_execution_stream_operation_retain_input_port : e5rt_execution_stream_operation_retain_output_port)(s->op, name, &port) ||
            e5rt_io_port_is_surface(port, &surface)) wrong = e5rt_get_last_error_message();
        else if (surface && i < j->n_in) wrong = picture(p, port, j->tensor[i].shape);
        else if (e5rt_io_port_retain_tensor_desc(port, &desc) || e5rt_tensor_desc_get_shape(desc, &rank, &dim) || e5rt_tensor_desc_get_strides(desc, &ranks, &stride) ||
            e5rt_tensor_desc_get_size(desc, &size) || e5rt_tensor_desc_retain_dtype(desc, &type) || e5rt_tensor_desc_dtype_get_component_dtype(type, &kind) ||
            e5rt_tensor_desc_dtype_get_element_size(type, &item)) wrong = e5rt_get_last_error_message();
        else if (rank > 4 || ranks != rank || !size || !(kind == kE5Float ? item == 2 || item == 4 : kind == kE5UInt8 && item == 1 && i < j->n_in))
            wrong = "not a tensor of floats (an input: or bytes) of up to four dimensions";
        else {
            p->elem = (int)item;
            for (size_t k = 0; k < 4; k++) { const int in = k + rank >= 4; p->dim[k] = in ? dim[k + rank - 4] : 1; p->stride[k] = in ? stride[k + rank - 4] : 0; }
            if (posix_memalign(&p->own, 16384, (size + 16383) & ~(size_t)16383)) { p->own = NULL; wrong = "out of memory"; }
            else {
                memset(p->own, 0, size);
                p->data = p->own;
                if (e5rt_buffer_object_create_from_data_pointer(&buffer, p->own, size) || e5rt_io_port_bind_buffer_object(port, buffer)) wrong = e5rt_get_last_error_message();
            }
        }
        if (wrong) refuse(a, name, wrong);
        if (buffer) e5rt_buffer_object_release(&buffer);
        if (type) e5rt_tensor_desc_dtype_release(&type);
        if (desc) e5rt_tensor_desc_release(&desc);
        if (port) e5rt_io_port_release(&port);
        if (wrong) goto done;
    }
    TRY("stream", e5rt_execution_stream_create(&s->stream));
    bad = 0;
done:
    if (create) e5rt_precompiled_compute_op_create_options_release(&create);
    if (function) e5rt_program_function_release(&function);
    if (library) e5rt_program_library_release(&library);
    if (options) e5rt_e5_compiler_options_release(&options);
    if (compiler) e5rt_e5_compiler_release(&compiler);
    if (config) e5rt_e5_compiler_config_options_release(&config);
    return bad;
}
#undef TRY

static int run_mil(Slot *s, AWMessage *a)
{
    for (uint32_t i = 0; i < s->job->n_in; i++) if (s->place[i].picture) IOSurfaceUnlock(s->place[i].picture, 0, NULL);
    if (e5rt_execution_stream_reset(s->stream) || e5rt_execution_stream_encode_operation(s->stream, s->op) || e5rt_execution_stream_execute_sync(s->stream))
        return refuse(a, "run", e5rt_get_last_error_message());
    return 0;
}

// ---- work

static int compute(Slot *s, AWMessage *a)
{
    const ACJob *j = s->job;
    size_t at = 0;
    for (uint32_t i = 0; i < j->n_in; i++) if (s->place[i].picture) IOSurfaceLock(s->place[i].picture, 0, NULL);
    for (uint32_t i = 0; i < j->n_in; i++) { copy(&s->place[i], s->in + at / sizeof(float), 1); at = ac_after(at, ac_count(j->tensor[i].shape)); }
    if (j->kind == kACMil ? run_mil(s, a) : run_net(s, a)) return -1;
    for (uint32_t i = 0; i < j->n_out; i++) {
        const Place *p = &s->place[j->n_in + i];
        for (int k = 0; k < 4; k++) if (p->dim[k] != s->shape[i][k]) return refuse(a, j->tensor[j->n_in + i].name, "its shape changed");
    }
    return 0;
}

static void work_build(Slot *s, AWMessage *a)
{
    ACJob *j = s->job;
    const uint64_t before = footprint();
    const int alone = ++g_building == 1;
    const char *point = j->prove ? "prove" : "build";                     // for failures on demand
    size_t at = 0;
    a->kind = kAWBuilt; a->result = kAWRefused;
    t_dir = j->dir;
    s->place = calloc(j->n_in + j->n_out, sizeof *s->place);
    s->shape = calloc(j->n_out, sizeof *s->shape);
    (void)injected(point, NULL);
    if (!s->place || !s->shape || injected(point, "nomem")) { a->result = kAWNoMemory; refuse(a, "memory", "none left"); goto done; }
    if (injected(point, "error")) { refuse(a, point, "injected"); goto done; }
    if (j->kind == kACMil ? build_mil(s, a) : build_net(s, a)) goto done;
    for (uint32_t i = 0; i < j->n_in; i++) {
        const uint32_t *want = j->tensor[i].shape;
        const size_t *is = s->place[i].dim;
        if (is[0] != want[0] || is[1] != want[1] || is[2] != want[2] || is[3] != want[3]) {
            snprintf(a->text, sizeof a->text, "input %.60s: %zux%zux%zux%zu in the network, %ux%ux%ux%u in the program", j->tensor[i].name, is[0], is[1], is[2], is[3], want[0], want[1], want[2], want[3]);
            goto done;
        }
        at = ac_after(at, ac_count(want));
    }
    if (at > s->in_bytes) { refuse(a, "inputs", "memory"); goto done; }
    for (uint32_t i = 0; i < j->n_out; i++) for (int k = 0; k < 4; k++) {
        const size_t d = s->place[j->n_in + i].dim[k];
        if (d < 1 || d > UINT32_MAX) { refuse(a, j->tensor[j->n_in + i].name, "shape"); goto done; }
        s->shape[i][k] = (uint32_t)d;
    }
    if (j->prove && compute(s, a)) goto done;
    for (uint32_t i = 0; i < j->n_out; i++) memcpy(j->tensor[j->n_in + i].shape, s->shape[i], sizeof s->shape[i]);
    a->result = kAWGood;
    s->built = 1;
done:
    (void)point;
    a->total_bytes = footprint();
    a->bytes = alone && a->total_bytes > before ? a->total_bytes - before : s->in_bytes;
    g_building--;
    if (a->result != kAWGood) drop(s);
}

static void work_run(Slot *s, AWMessage *a)
{
    const ACJob *j = s->job;
    size_t at = 0;
    a->kind = kAWRan; a->result = kAWFailed;
    t_dir = NULL;
    if (!s->built || !s->out) { refuse(a, "run", "nothing in this slot"); return; }
    t_dir = j->dir;
#ifdef PIANO_ANE_INJECT
    memset(s->out, 0x55, s->out_bytes);                                   // what a run that ends half way leaves behind
#endif
    (void)injected("run", NULL);
    if (injected("run", "error")) { refuse(a, "run", "injected"); return; }
    if (compute(s, a)) return;
    for (uint32_t i = 0; i < j->n_out; i++) {
        const size_t count = ac_count(s->shape[i]);
        if (at + count * sizeof(float) > s->out_bytes) { refuse(a, "outputs", "memory"); return; }
        copy(&s->place[j->n_in + i], s->out + at / sizeof(float), 0);
        at = ac_after(at, count);
    }
    a->total_bytes = footprint();
    a->result = kAWGood;
}

// ---- the process

// From here on this process can do nothing but compute and write into the store's cache folders.
static int confine(const char *store, char *why, size_t n)
{
    char real[PATH_MAX], text[PATH_MAX + 1200], *said = NULL;
    if (!realpath(store, real) || strpbrk(real, "\"\\")) { snprintf(why, n, "store folder: %s", strerror(errno)); return -1; }
    if (geteuid() == 0) {
        const gid_t nobody = (gid_t)-2;
        if (setgroups(1, &nobody) || setgid(nobody) || setuid((uid_t)-2) || !getuid() || !geteuid() || !setuid(0)) { snprintf(why, n, "root rights not given up: %s", strerror(errno)); return -1; }
    }
    snprintf(text, sizeof text,
             "(version 1)(allow default)"
             "(deny mach-lookup)(deny mach-register)(deny network*)(deny process-fork)(deny process-exec*)(deny signal (target others))"
             "(deny iokit-open*)(allow iokit-open* (iokit-user-client-class \"IOSurfaceRootUserClient\"))"
             "(deny file-write*)(allow file-write* (subpath \"%s\"))"
             "(deny file-read* (subpath \"/Users\")(subpath \"/private/var\")(subpath \"/Volumes\"))(allow file-read* (subpath \"%s\")(subpath \"/private/var/db/dyld\"))"
             "(allow file-read-metadata)", real, real);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if (sandbox_init(text, 0, &said)) { snprintf(why, n, "sandbox: %.120s", said ? said : "refused"); return -1; }
#pragma clang diagnostic pop
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "piano-ane-cpu is started by piano-aned-helper\n"); return 2; }
    const int one = 1;
    setsockopt(kAWSocket, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
    AWMessage up = {.kind = kAWUp, .result = kAWFailed};
    (void)injected("open", NULL);
    if (injected("open", "error")) snprintf(up.text, sizeof up.text, "injected");
    else if (!confine(argv[1], up.text, sizeof up.text) && !load_runtime(up.text, sizeof up.text)) up.result = kAWGood;
    aw_answer(&up);
    if (up.result != kAWGood) return 1;

    AWMessage q;
    int fds[kAWMaxFds];
    dispatch_queue_t work = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
    // The helper sends nothing for a slot that is at work, so a slot belongs to one thread at a time.
    while (aw_next(&q, fds)) {
        Slot *s = &g_slot[q.slot % kAWSlots];
        const AWMessage m = q;
        if (m.kind == kAWDrop) { drop(s); continue; }
        if (m.kind == kAWBuild) {
            drop(s);
            s->job_bytes = (size_t)m.job_bytes; s->in_bytes = (size_t)m.in_bytes;
            s->job = aw_map(&fds[0], m.job_bytes, PROT_READ | PROT_WRITE);
            s->in = aw_map(&fds[1], m.in_bytes, PROT_READ);
            if (!s->job || !s->in) return 1;
        } else if (m.kind == kAWRun) {
            if (m.out_bytes) {
                if (s->out) munmap(s->out, s->out_bytes);
                s->out_bytes = (size_t)m.out_bytes;
                if (!(s->out = aw_map(&fds[0], m.out_bytes, PROT_READ | PROT_WRITE))) return 1;
            }
        } else return 1;
        dispatch_async(work, ^{
            AWMessage a = {.slot = m.slot};
            const double t = now_s();
            if (m.kind == kAWBuild) work_build(s, &a); else work_run(s, &a);
            a.seconds = now_s() - t;
            pthread_mutex_lock(&g_say);
            aw_answer(&a);
            if (a.kind == kAWRan) (void)injected("ran", NULL);
            pthread_mutex_unlock(&g_say);
        });
    }
    _exit(0);                                  // whatever is still at work has nobody left to answer
}
