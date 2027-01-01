// SPDX-License-Identifier: GPL-2.0-or-later
// Builds and runs four small OpenCL programs on the GPU (buffer, image, barrier, local memory argument) and compares every
// number with the CPU's. Exit status 0 when all of them agree, 1 when one does not, 2 when there is no OpenCL GPU device.
#define CL_SILENCE_DEPRECATION 1
#include <OpenCL/opencl.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { N = 256, GROUP = 16, W = 16, H = 8 };
static cl_context context;
static cl_command_queue queue;
static cl_device_id device;
static int failed;

static cl_kernel build(const char* name, const char* source)
{
    cl_int status = 0;
    cl_program program = clCreateProgramWithSource(context, 1, &source, 0, &status);
    status = clBuildProgram(program, 1, &device, "", 0, 0);
    if (status) {
        char log[4096] = "";
        clGetProgramBuildInfo(program, device, CL_PROGRAM_BUILD_LOG, sizeof log - 1, log, 0);
        printf("FAIL %s: clBuildProgram %d: %s\n", name, status, log);
        return 0;
    }
    cl_kernel kernel = clCreateKernel(program, name, &status);
    if (status) printf("FAIL %s: clCreateKernel %d\n", name, status);
    return status ? 0 : kernel;
}

static int run(const char* name, cl_kernel kernel, cl_uint dimensions, const size_t* offset, const size_t* global, const size_t* local)
{
    cl_int status = clEnqueueNDRangeKernel(queue, kernel, dimensions, offset, global, local, 0, 0, 0);
    if (!status) status = clFinish(queue);
    if (status) printf("FAIL %s: run %d\n", name, status);
    return status;
}

static void verdict(const char* name, int status, int wrong, int total)
{
    if (status || wrong) failed = 1;
    printf("%s %s: status=%d wrong=%d of %d\n", status || wrong ? "FAIL" : "PASS", name, status, wrong, total);
}

static void buffer_case(size_t start)
{
    const char* name = "buffer_kernel";
    cl_kernel k = build(name, "kernel void buffer_kernel(global const int* in, global int* out, int m, float f) {"
                              " int i = get_global_id(0);"
                              " out[i] = mad24(in[i], m, 7) + clamp(i, 2, m) + popcount(i) + convert_int_rtz(sqrt(f) * 2.0f)"
                              "        + (int)get_global_offset(0) + (int)get_global_size(0); }");
    if (!k) { failed = 1; return; }
    int in[N], out[N], m = 9, wrong = 0;
    float f = 16.0f;
    cl_int s;
    for (int i = 0; i < N; ++i) in[i] = i * 3 - 100;
    memset(out, 0xee, sizeof out);
    cl_mem a = clCreateBuffer(context, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, sizeof in, in, &s);
    cl_mem b = clCreateBuffer(context, CL_MEM_READ_WRITE | CL_MEM_COPY_HOST_PTR, sizeof out, out, &s);
    clSetKernelArg(k, 0, sizeof a, &a); clSetKernelArg(k, 1, sizeof b, &b);
    clSetKernelArg(k, 2, sizeof m, &m); clSetKernelArg(k, 3, sizeof f, &f);
    size_t offset = start, global = N - start;
    s = run(name, k, 1, start ? &offset : 0, &global, 0);
    if (!s) s = clEnqueueReadBuffer(queue, b, CL_TRUE, 0, sizeof out, out, 0, 0, 0);
    for (int i = 0; i < N; ++i) {
        int low = i < 2 ? 2 : i > m ? m : i;
        int want = i < (int)start ? (int)0xeeeeeeee : in[i] * m + 7 + low + __builtin_popcount(i) + 8 + (int)start + (int)global;
        wrong += out[i] != want;
    }
    verdict(start ? "buffer_offset" : "buffer", s, wrong, N);
}

static void image_case(void)
{
    const char* name = "image_kernel";
    cl_kernel k = build(name, "constant sampler_t s = CLK_NORMALIZED_COORDS_FALSE | CLK_ADDRESS_CLAMP_TO_EDGE | CLK_FILTER_NEAREST;"
                              "kernel void image_kernel(read_only image2d_t src, write_only image2d_t dst, global float* out) {"
                              " int2 p = (int2)(get_global_id(0), get_global_id(1)); int w = get_image_width(src);"
                              " float4 v = read_imagef(src, s, (int2)(w - 1 - p.x, p.y));"
                              " write_imagef(dst, p, v * 2.0f + 1.0f); vstore4(v, p.y * w + p.x, out); }");
    if (!k) { failed = 1; return; }
    float in[H][W][4], out[H][W][4], copy[H][W][4];
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) for (int c = 0; c < 4; ++c) in[y][x][c] = y * 100 + x * 4 + c;
    cl_image_format format = {CL_RGBA, CL_FLOAT};
    cl_int s;
    cl_mem src = clCreateImage2D(context, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, &format, W, H, 0, in, &s);
    cl_mem dst = clCreateImage2D(context, CL_MEM_WRITE_ONLY, &format, W, H, 0, 0, &s);
    cl_mem b = clCreateBuffer(context, CL_MEM_WRITE_ONLY, sizeof copy, 0, &s);
    clSetKernelArg(k, 0, sizeof src, &src); clSetKernelArg(k, 1, sizeof dst, &dst); clSetKernelArg(k, 2, sizeof b, &b);
    size_t global[2] = {W, H}, origin[3] = {0, 0, 0}, region[3] = {W, H, 1};
    s = run(name, k, 2, 0, global, 0);
    if (!s) s = clEnqueueReadImage(queue, dst, CL_TRUE, origin, region, 0, 0, out, 0, 0, 0);
    if (!s) s = clEnqueueReadBuffer(queue, b, CL_TRUE, 0, sizeof copy, copy, 0, 0, 0);
    int wrong = 0;
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) for (int c = 0; c < 4; ++c)
        wrong += out[y][x][c] != in[y][W - 1 - x][c] * 2 + 1 || copy[y][x][c] != in[y][W - 1 - x][c];
    verdict("image", s, wrong, W * H * 4);
}

static void local_case(int argument)
{
    // Each group reverses its items through local memory, with a barrier between the write and the read.
    const char* name = argument ? "local_argument" : "local_variable";
    cl_kernel k = build(name, argument
        ? "kernel void local_argument(global const int* in, global int* out, local int* t) {"
          " int l = get_local_id(0), n = get_local_size(0); t[l] = in[get_global_id(0)];"
          " barrier(CLK_LOCAL_MEM_FENCE); out[get_global_id(0)] = t[n - 1 - l] + get_group_id(0); }"
        : "kernel void local_variable(global const int* in, global int* out) { local int t[16];"
          " int l = get_local_id(0), n = get_local_size(0); t[l] = in[get_global_id(0)];"
          " barrier(CLK_LOCAL_MEM_FENCE); out[get_global_id(0)] = t[n - 1 - l] + get_group_id(0); }");
    if (!k) { failed = 1; return; }
    int in[N], out[N] = {0}, wrong = 0;
    cl_int s;
    for (int i = 0; i < N; ++i) in[i] = i * i;
    cl_mem a = clCreateBuffer(context, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, sizeof in, in, &s);
    cl_mem b = clCreateBuffer(context, CL_MEM_WRITE_ONLY, sizeof out, 0, &s);
    clSetKernelArg(k, 0, sizeof a, &a); clSetKernelArg(k, 1, sizeof b, &b);
    if (argument) clSetKernelArg(k, 2, GROUP * sizeof(int), 0);
    size_t global = N, local = GROUP;
    s = run(name, k, 1, 0, &global, &local);
    if (!s) s = clEnqueueReadBuffer(queue, b, CL_TRUE, 0, sizeof out, out, 0, 0, 0);
    for (int i = 0; i < N; ++i) wrong += out[i] != in[i / GROUP * GROUP + GROUP - 1 - i % GROUP] + i / GROUP;
    verdict(name, s, wrong, N);
}

// The Metal driver this process runs on, with its build's UUID: a result says nothing without it.
static void driver(void)
{
    for (uint32_t i = 0; i < _dyld_image_count(); ++i) {
        const char* path = _dyld_get_image_name(i);
        if (!path || (!strstr(path, "NativeAdrenoMetal") && !strstr(path, "AGXMetal"))) continue;
        const struct mach_header_64* header = (const struct mach_header_64*)_dyld_get_image_header(i);
        const struct load_command* command = (const struct load_command*)(header + 1);
        printf("driver %s ", path);
        for (uint32_t c = 0; c < header->ncmds; ++c, command = (const struct load_command*)((const char*)command + command->cmdsize))
            if (command->cmd == LC_UUID)
                for (int b = 0; b < 16; ++b) printf("%02x", ((const struct uuid_command*)command)->uuid[b]);
        putchar('\n');
    }
}

int main(void)
{
    setvbuf(stdout, 0, _IOLBF, 0);
    cl_platform_id platform;
    cl_int s;
    if (clGetPlatformIDs(1, &platform, 0) || clGetDeviceIDs(platform, CL_DEVICE_TYPE_GPU, 1, &device, 0)) {
        puts("NONE no OpenCL GPU device");
        return 2;
    }
    char text[256] = "";
    clGetDeviceInfo(device, CL_DEVICE_NAME, sizeof text - 1, text, 0);
    printf("device %s\n", text);
    context = clCreateContext(0, 1, &device, 0, 0, &s);
    queue = clCreateCommandQueue(context, device, 0, &s);
    driver();
    buffer_case(0);
    buffer_case(32);
    image_case();
    local_case(1);
    local_case(0);
    printf("%s\n", failed ? "FAIL opencl" : "PASS opencl");
    return failed;
}
