// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// llama_hexagon_smoke.cpp: the built backend's host smoke (the NPU lane's S4, build-llama-hexagon.sh's
// last step). dlopens libggml-hexagon.dylib exactly like llama.cpp's backend registry would, runs
// htpdrv_init() — the driver glue dlopen(s) libcdsprpc.so (the symlink to our port) and dlsyms every
// required symbol from it — then drives the fallback chain: the remote open answers AEE_ECONNREFUSED
// (no driver on the host) and dspqueue_create answers AEE_EUNSUPPORTED (no dspqueue service yet). Green
// means: the port satisfies the backend's runtime surface, and llama.cpp would fall back to the CPU.
#include <dlfcn.h>
#include <cstdio>
#include "AEEStdErr.h"
#include "dspqueue.h"
#include "remote.h"
#include "rpcmem.h"

typedef int (*htpdrv_init_t)(void);

int main(int argc, char **argv) {
    const char *lib = argc > 1 ? argv[1] : "libggml-hexagon.dylib";
    void *h = dlopen(lib, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "smoke: dlopen(%s) failed: %s\n", lib, dlerror());
        return 1;
    }
    auto init = (htpdrv_init_t)dlsym(h, "htpdrv_init");
    auto ropen = (decltype(&remote_handle64_open))dlsym(h, "remote_handle64_open");
    auto dq = (decltype(&dspqueue_create))dlsym(h, "dspqueue_create");
    auto alloc = (decltype(&rpcmem_alloc))dlsym(h, "rpcmem_alloc");
    if (!init || !ropen || !dq || !alloc) {
        fprintf(stderr, "smoke: dlsym failed (%s, %s)\n", init ? "ok" : "htpdrv_init", ropen ? "ok" : "remote_handle64_open");
        return 1;
    }
    const int rc = init();
    printf("htpdrv_init: %d (0 = the port's dlsym surface is complete)\n", rc);
    if (rc != 0) return 1;
    remote_handle64 handle = 0x1234;
    const int orc = ropen("libcalculator.so", &handle);
    printf("remote_handle64_open: %d (0x%x = AEE_ECONNREFUSED, the driver is absent)\n", orc, (unsigned)orc);
    if (orc != AEE_ECONNREFUSED) return 1;
    dspqueue_t q = nullptr;
    const int qrc = dq(3, 0, 8, 8, nullptr, nullptr, nullptr, &q);
    printf("dspqueue_create: %d (0x%x = AEE_EUNSUPPORTED, the CPU fallback's stop)\n", qrc, (unsigned)qrc);
    if (qrc != AEE_EUNSUPPORTED) return 1;
    void *m = alloc(25, 1, 4096);                  // the same chain rpcmem_alloc rides
    printf("rpcmem_alloc (driver absent): %s\n", m ? "unexpectedly succeeded" : "NULL, as expected");
    if (m) return 1;
    printf("smoke: green\n");
    return 0;
}
