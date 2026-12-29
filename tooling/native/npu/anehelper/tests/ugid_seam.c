// SPDX-License-Identifier: BSD-2-Clause-Patent
// Test seam for the helper's identity switch, without root: anestore.c and anecore.c built with
// -Dpthread_setugid_np=seam_setugid -Dgeteuid=seam_geteuid -Dgetegid=seam_getegid -Dproc_pidinfo=seam_proc_pidinfo see
// a process that is root (geteuid() 0) and whose per-thread switch to a client's identity works; the files are then
// opened with the tester's own rights.
// ANESTORE_SEAM_KERNEL=UID:GID: after a switch the thread's identity reads as these instead of the ones asked for (a
// switch the kernel did not make).
// ANESTORE_SEAM_SAME_CRED=1: the helper's own credential is root with one group and the client (this process, as
// proc_pidinfo reports it) is root too (uid 0 gid 0). The kernel's switch to uid 0 gid 0 then changes nothing, so the
// restore (KAUTH_UID_NONE, KAUTH_GID_NONE) fails with EPERM as it does on the device.
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/kauth.h>
#include <sys/proc_info.h>
#include <libproc.h>
#include <unistd.h>
#undef proc_pidinfo
extern int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);

static __thread int switched;
static __thread uid_t thread_uid;
static __thread gid_t thread_gid;

int seam_setugid(uid_t uid, gid_t gid)
{
    if (uid == KAUTH_UID_NONE) {                                // restore
        const int same = switched && thread_uid == 0 && thread_gid == 0 && getenv("ANESTORE_SEAM_SAME_CRED");
        switched = 0; thread_uid = 0; thread_gid = 0;
        if (same) { errno = EPERM; return EPERM; }
        return 0;
    }
    switched = 1;
    thread_uid = uid; thread_gid = gid;
    const char *k = getenv("ANESTORE_SEAM_KERNEL");
    unsigned ku, kg;
    if (k && sscanf(k, "%u:%u", &ku, &kg) == 2) { thread_uid = ku; thread_gid = kg; }
    return 0;
}

uid_t seam_geteuid(void) { return switched ? thread_uid : 0; }
gid_t seam_getegid(void) { return switched ? thread_gid : 0; }

int seam_proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize)
{
    const int n = proc_pidinfo(pid, flavor, arg, buffer, buffersize);
    if (flavor == PROC_PIDTBSDINFO && n == (int)sizeof(struct proc_bsdinfo) && pid == getpid() && getenv("ANESTORE_SEAM_SAME_CRED")) {
        struct proc_bsdinfo *info = buffer;
        info->pbi_uid = 0; info->pbi_gid = 0;                  // the client is root too
    }
    return n;
}
