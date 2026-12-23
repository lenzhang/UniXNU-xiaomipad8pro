/* SPDX-License-Identifier: MIT */
// Host harness only (frontend-replay.sh --record-to): the front-end recorder counts a trigger only when it is owned by
// root, which the host cannot create without sudo. Inserted next to the bundle-host interposer, this reports uid 0
// for fstat of a file named piano-frontend-record.<program> (the trigger, not a .pfr output), so the round trip runs
// the production trigger path apart from that one field.
#include <fcntl.h>
#include <limits.h>
#include <string.h>
#include <sys/stat.h>

static int replay_fstat(int fd, struct stat* st)
{
    const int rc = fstat(fd, st);
    char path[PATH_MAX];
    if (rc == 0 && S_ISREG(st->st_mode) && fcntl(fd, F_GETPATH, path) == 0) {
        const char* base = strrchr(path, '/');
        base = base ? base + 1 : path;
        const size_t len = strlen(base);
        if (strncmp(base, "piano-frontend-record.", 22) == 0 && (len < 4 || strcmp(base + len - 4, ".pfr") != 0))
            st->st_uid = 0;
    }
    return rc;
}

__attribute__((used)) static const struct {
    const void* replacement;
    const void* original;
} replay_interposers[] __attribute__((section("__DATA,__interpose"))) = {{(const void*)replay_fstat, (const void*)fstat}};
