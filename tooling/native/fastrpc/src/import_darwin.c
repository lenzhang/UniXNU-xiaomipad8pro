// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// import_darwin.c: fastrpc_import.h over the transport (the user client's IMPORT_READ, IMPORT_RELEASE, WINDOW_MAP and FREE).
#include "fastrpc_import.h"
#include "transport.h"
#include <sys/errno.h>

int fastrpc_import_readonly(const void *addr, uint64_t bytes, int *import, fastrpc_import_info *info) {
    if (!addr || !bytes || !import) return EINVAL;
    PfTransport *t = pf_port_transport();
    if (!t) return ENXIO;
    if (!t->import_read) return ENOTTY;
    const struct PfDspImportReadIn in = {(uint64_t)(uintptr_t)addr, bytes, 0};
    struct PfDspImportReadOut out = {-1, 0, 0, 0};
    const int rc = t->import_read(t, &in, &out);
    if (rc) return rc;
    *import = out.import;
    if (info) *info = (fastrpc_import_info){out.large, out.tables};
    return 0;
}

int fastrpc_import_release(int import) {
    PfTransport *t = pf_port_transport();
    if (!t) return ENXIO;
    return t->import_release ? t->import_release(t, import) : ENOTTY;
}

int fastrpc_window_map(int import, uint64_t offset, uint64_t bytes, int *fd, uint64_t *dsp_address) {
    if (!bytes || !fd) return EINVAL;
    PfTransport *t = pf_port_transport();
    if (!t) return ENXIO;
    if (!t->window_map) return ENOTTY;
    const struct PfDspWindowMapIn in = {import, 0, offset, bytes};
    struct PfDspWindowMapOut out = {-1, 0, 0};
    const int rc = t->window_map(t, &in, &out);
    if (rc) return rc;
    *fd = out.fd;
    if (dsp_address) *dsp_address = out.dsp;
    return 0;
}

int fastrpc_window_unmap(int fd) {
    PfTransport *t = pf_port_transport();
    return t ? t->free(t, fd) : ENXIO;
}
