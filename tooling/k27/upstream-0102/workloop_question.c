// SPDX-License-Identifier: GPL-2.0-or-later
// k27 0245: the kernel's own filt_wlattach() and filt_wltouch(). The question of macOS 27's libdispatch who holds a queue leaves no
// knote, wakes nobody and names no owner; every other call goes the way it went.
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#define __improbable(x) (x)
enum { KQ_WORKLOOP = 1, EV_DISABLE = 8, EV_CLEAR = 0x20, EV_ERROR = 0x4000, FILTER_THREADREQ_NODEFEER = 0x80, FILTER_ACTIVE = 1, FILTER_UPDATE_REQ_QOS = 0x40, EPREEMPTDISABLED_ = -1 };
enum { THREAD_QOS_UNSPECIFIED = 0 };
enum { FILT_WLATTACH, FILT_WLTOUCH };
#define EPREEMPTDISABLED EPREEMPTDISABLED_
#define NOTE_WL_THREAD_REQUEST 0x1u
#define NOTE_WL_SYNC_WAIT 0x4u
#define NOTE_WL_SYNC_WAKE 0x8u
#define NOTE_WL_SYNC_IPC 0x80000000u
#define NOTE_WL_COMMANDS_MASK 0x8000000fu
#define NOTE_WL_UPDATE_QOS 0x10u
#define NOTE_WL_END_OWNERSHIP 0x20u
#define NOTE_WL_DISCOVER_OWNER 0x80u
#define NOTE_WL_IGNORE_ESTALE 0x100u
typedef uint32_t kq_index_t, thread_qos_t;
struct kqueue { int kq_state; };
struct kqworkloop { struct kqueue kqwl_kqueue; uint64_t kqwl_dynamicid; struct { int tr_kq_qos_index; } kqwl_request; };
struct kevent_qos_s { uint32_t fflags; uint16_t flags; int64_t data; };
struct knote { struct kqueue *kq; uint32_t kn_sfflags; uint16_t kn_flags; uint64_t kn_id; int kn_qos; int error; bool failed; };
static int updates, remembered, update_error;
static struct kqueue *knote_get_kq(struct knote *kn) { return kn->kq; }
static uint32_t _pthread_priority_thread_qos(int q) { return (uint32_t)q; }
static void knote_set_error(struct knote *kn, int error) { kn->error = error; kn->failed = true; }
static int filt_wlvalidate_kev_flags(struct knote *kn, struct kevent_qos_s *kev, thread_qos_t *qos) { (void)kn; (void)kev; *qos = 0; return 0; }
static int filt_wlupdate(struct kqworkloop *w, struct knote *kn, struct kevent_qos_s *kev, kq_index_t q, int op) { (void)w; (void)kn; (void)kev; (void)q; (void)op; updates++; return update_error; }
static int filt_wlupdate_sync_ipc(struct kqworkloop *w, struct knote *kn, struct kevent_qos_s *kev, int op) { (void)w; (void)kn; (void)kev; (void)op; updates++; return 0; }
static void filt_wlremember_last_update(struct knote *kn, struct kevent_qos_s *kev, int error) { (void)kn; (void)kev; (void)error; remembered++; }
static int kevent_register_wait_prepare(struct knote *kn, struct kevent_qos_s *kev, int r) { (void)kn; (void)kev; return r; }

#include "workloop.h"	// the kernel's two functions, and what 0245 adds before them

int
main(void)
{
	struct kqworkloop loop = {{KQ_WORKLOOP}, 42, {0}};
	const uint32_t ask = NOTE_WL_SYNC_WAKE | NOTE_WL_DISCOVER_OWNER | NOTE_WL_IGNORE_ESTALE;
	for (int look = 0; look < 2; look++) {
		struct kevent_qos_s kev = {ask | (look ? 0x200u : 0), EV_DISABLE, 0};
		struct knote kn = {&loop.kqwl_kqueue, kev.fflags, EV_DISABLE, 7, 0, 99, false};
		updates = remembered = 0;
		assert(filt_wlattach(&kn, &kev) == 0);
		// failed without an error: the caller gets a receipt, and no knote stays behind
		assert(look ? updates == 0 && kn.failed && kn.error == 0 : updates == 1 && !kn.failed);
		struct knote waiting = {&loop.kqwl_kqueue, NOTE_WL_SYNC_WAIT, EV_DISABLE, 7, 0, 99, false};
		updates = 0;
		(void)filt_wltouch(&waiting, &kev);
		assert(updates == !look && remembered == !look && waiting.kn_sfflags == NOTE_WL_SYNC_WAIT && !waiting.failed);
	}
	// a request for a thread, and a wait, with the bit or without it, go on as before
	for (uint32_t bit = 0; bit <= 0x200; bit += 0x200) {
		struct kevent_qos_s kev = {NOTE_WL_SYNC_WAIT | bit, EV_DISABLE, 0};
		struct knote kn = {&loop.kqwl_kqueue, kev.fflags, EV_DISABLE, 7, 0, 99, false};
		updates = 0;
		(void)filt_wlattach(&kn, &kev);
		(void)filt_wltouch(&kn, &kev);
		assert(updates == 2 && !kn.failed);
	}
	return 0;
}
