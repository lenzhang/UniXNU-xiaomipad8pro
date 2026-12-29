// SPDX-License-Identifier: BSD-2-Clause-Patent
// anehwx_table MODEL.HWX MODEL.MIL TABLE: read a compiled program's tensor descriptors and write the store's table for
// a model.mil, as the helper does at create. Host test tool.
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

#include "../anehwx.h"
#include "../anemil.h"

int main(int argc, char **argv)
{
    char err[256] = "";
    AHWProgram p;
    if (argc != 4) { fprintf(stderr, "usage: anehwx_table MODEL.HWX MODEL.MIL TABLE\n"); return 2; }
    const int fd = open(argv[1], O_RDONLY);
    if (fd < 0 || ahw_read(fd, &p, err, sizeof err)) { fprintf(stderr, "refused: %s\n", err); return 1; }
    if (ahw_check_procedures(&p, err, sizeof err)) { fprintf(stderr, "refused: %s\n", err); ahw_free(&p); return 1; }
    close(fd);
    const int rc = ag_write_table(argv[3], argv[2], &p);
    ahw_free(&p);
    return rc ? 1 : 0;
}
