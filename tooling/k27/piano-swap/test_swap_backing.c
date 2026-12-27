/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The kernel's swap files, run on the host: osfmk/vm/vm_compressor_backing_store.c as the patched tree has it, with
 * c_seg_switch_state(), c_seg_swapin_requeue() and c_seg_swapin() of vm_compressor.c (compressor_part.h), compiled
 * with the options the tree's kernel configuration gives. The segments go out through the swapout thread's own loop
 * and come back through c_seg_swapin(). tooling/k27/test-piano-swap.py builds it and runs each case by its name.
 */
#include <setjmp.h>
#include <stdarg.h>
#include <sys/wait.h>
#include <unistd.h>
#include "swap_backing_env.h"

/* --- the stand-ins' state ------------------------------------------------------------------------------------- */
#define SEG             65536u
#define FILE_SLOTS      16384u                  /* 1 GiB in 64 KiB slots */
#define SEGMENTS        256u

struct vnode { char path[64]; uint64_t size; uint8_t **slot; int open; };
static struct vnode files[128];
static unsigned files_made, files_unlinked, opens_refused, disk_writes, disk_reads;
static bool volume_writable = true, volume_full, fail_writes, cipher_missing, random_missing;
static uint64_t now_ns = 100 * NSEC_PER_SEC;
static uint8_t key_seen[2][32];
static int key_len[2];

static jmp_buf blocked;
static bool vlog = false;

_Noreturn void
panic(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("panic: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	_exit(99);
}

int
klog(const char *fmt, ...)
{
	if (vlog) {
		va_list ap;
		va_start(ap, fmt);
		vfprintf(stderr, fmt, ap);
		va_end(ap);
	}
	return 0;
}

struct thread the_thread;
counter_t vm_statistics_swapins, vm_statistics_swapouts;
struct vm_pageout_vminfo vm_pageout_vminfo;
struct vmcs_stats vmcs_stats;
uint64_t vm_page_swap_count, vm_page_swapped_count;
uint32_t available_pages = 1u << 20, available_non_compressed_pages = 1u << 20;

uint64_t mach_absolute_time(void) { return now_ns; }
void thread_wakeup(event_t e) { (void)e; }
void assert_wait(event_t e, int how) { (void)e; (void)how; }
void assert_wait_timeout(event_t e, int how, uint64_t n, uint64_t scale) { (void)e; (void)how; now_ns += n * scale; }
void thread_block(void (*k)(void *, wait_result_t)) { if (k) longjmp(blocked, 1); }
void sched_cond_wait(sched_cond_atomic_t *c, int how, void (*k)(void *, wait_result_t))
{ (void)how; (void)k; *c = 0; longjmp(blocked, 1); }

#include "vm_compressor_backing_store.c"
#undef printf

/* --- the disk -------------------------------------------------------------------------------------------------- */
static struct { void *ctx; int error; } inflight[VM_SWAPOUT_LIMIT_MAX];
static unsigned inflight_count;

void
vm_swapfile_open(const char *path, struct vnode **vp)
{
	struct vnode *v = NULL;
	*vp = NULL;
	if (!volume_writable) {
		opens_refused++;
		return;
	}
	for (unsigned i = 0; i < 128; i++) {
		if (files[i].open && strcmp(files[i].path, path) == 0) {
			v = &files[i];                          /* O_TRUNC of the same file */
		}
	}
	for (unsigned i = 0; !v && i < 128; i++) {
		if (!files[i].open) {
			v = &files[i];
		}
	}
	assert(v && strlen(path) < sizeof(v->path));
	strcpy(v->path, path);
	v->open = 1;
	if (!v->slot) {
		v->slot = calloc(FILE_SLOTS, sizeof(*v->slot));
	}
	*vp = v;
}

int
vm_swapfile_preallocate(struct vnode *vp, uint64_t *size, boolean_t *pin)
{
	(void)pin;
	if (volume_full) {
		return 28;
	}
	vp->size = *size;
	files_made++;
	return 0;
}

void
vm_swapfile_close(uint64_t path, struct vnode *vp)
{
	assert(strcmp((const char *)path, vp->path) == 0);
	for (unsigned i = 0; i < FILE_SLOTS; i++) {
		free(vp->slot[i]);
		vp->slot[i] = NULL;
	}
	if (vp->size) {
		files_unlinked++;
	}
	vp->open = 0;
	vp->size = 0;
}

int
vm_swapfile_io(struct vnode *vp, uint64_t offset, uint64_t start, int npages, int flags, void *upl)
{
	const size_t bytes = (size_t)npages * PAGE_SIZE;
	uint8_t **slot = &vp->slot[offset / SEG];
	int error = 0;

	assert(offset % SEG == 0 && bytes <= SEG && offset + bytes <= vp->size);
	if (flags & SWAP_READ) {
		disk_reads++;
		assert(*slot);
		memcpy((void *)start, *slot, bytes);
	} else if (fail_writes) {
		error = 5;
	} else {
		disk_writes++;
		if (!*slot) {
			*slot = calloc(1, SEG);
		}
		memcpy(*slot, (const void *)start, bytes);
	}
	if (upl) {                                              /* completes later, as the real I/O does */
		struct upl_io_completion *c = upl;
		assert(c->io_done == vm_swapout_iodone && inflight_count < VM_SWAPOUT_LIMIT_MAX);
		inflight[inflight_count].ctx = c->io_context;
		inflight[inflight_count++].error = error;
		return 0;
	}
	return error;
}

int vnode_getwithref(struct vnode *vp) { assert(vp->open); return 0; }
void vnode_put(struct vnode *vp) { (void)vp; }
int vnode_trim_list(struct vnode *vp, struct trim_list *tl, boolean_t only) { (void)vp; (void)tl; (void)only; return 0; }
boolean_t vnode_pager_isSSD(struct vnode *vp) { (void)vp; return TRUE; }
void vnode_setswapmount(struct vnode *vp) { (void)vp; }
int64_t vnode_getswappin_avail(struct vnode *vp) { (void)vp; return 0; }
#if CONFIG_FREEZE
int vm_swap_vol_get_budget(struct vnode *vp, uint64_t *daily) { (void)vp; *daily = 0; return 0; }
#endif

void
vm_pageout_io_throttle(void)
{
	const unsigned n = inflight_count;
	inflight_count = 0;
	for (unsigned i = 0; i < n; i++) {
		vm_swapout_iodone(inflight[i].ctx, inflight[i].error);
	}
}

/* --- the cipher: a keystream of the keys, the tweak and the offset. Only the interface is AES-XTS's --------------- */
static uint64_t
mix(uint64_t x)
{
	x += 0x9e3779b97f4a7c15ull;
	x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
	x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
	return x ^ (x >> 31);
}

int
cc_rand_generate(void *out, size_t n)
{
	static uint64_t seed = 0x1227;
	if (random_missing) {
		return -1;
	}
	for (size_t i = 0; i < n; i++) {
		((uint8_t *)out)[i] = (uint8_t)mix(seed++);
	}
	return 0;
}

uint32_t
xts_start(uint32_t cipher, const uint8_t *iv, const uint8_t *key1, int len1, const uint8_t *key2, int len2,
    uint32_t rounds, uint32_t options, symmetric_xts *xts)
{
	(void)cipher; (void)iv; (void)rounds; (void)options;
	if (cipher_missing) {
		return 1;
	}
	key_len[0] = len1; key_len[1] = len2;
	assert(len1 <= 32 && len2 <= 32);
	memcpy(key_seen[0], key1, (size_t)len1);
	memcpy(key_seen[1], key2, (size_t)len2);
	xts->enc = 0;
	for (int i = 0; i < len1; i++) {
		xts->enc = mix(xts->enc ^ key1[i] ^ ((uint64_t)key2[i] << 8));
	}
	xts->dec = xts->enc;
	return 0;
}

static int
stream(const uint8_t *in, unsigned long n, uint8_t *out, const uint8_t *iv, uint64_t key)
{
	uint64_t tweak, word;
	memcpy(&tweak, iv, 8);
	assert(n % 16 == 0);
	for (unsigned long i = 0; i < n; i += 8) {
		memcpy(&word, in + i, 8);
		word ^= mix(key ^ mix(tweak + i));
		memcpy(out + i, &word, 8);
	}
	return 0;
}

int xts_encrypt(const uint8_t *pt, unsigned long n, uint8_t *ct, const uint8_t *iv, symmetric_xts *x)
{ return stream(pt, n, ct, iv, x->enc); }
int xts_decrypt(const uint8_t *ct, unsigned long n, uint8_t *pt, const uint8_t *iv, symmetric_xts *x)
{ return stream(ct, n, pt, iv, x->dec); }

/* --- the compressor's side --------------------------------------------------------------------------------------- */
vm_compressor_config_t vm_compressor_mode = VM_PAGER_COMPRESSOR_WITH_SWAP;
vm_map_t compressor_map;
uint32_t c_seg_bufsize = SEG, c_seg_allocsize = SEG + PAGE_SIZE, c_seg_off_limit;
int c_seg_fixed_array_len;
vm_offset_t c_buffers;
lck_mtx_t c_list_lock_storage;
lck_rw_t c_page_replacement_lock;
bool c_debug_events, write_protect_c_segs, memorystatus_swap_all_apps, freezer_incore_cseg_acct;
int vm_compressor_test_seg_wp;
int c_overage_swapped_count, compaction_swapper_running;
queue_head_t c_age_list_head, c_major_list_head, c_filling_list_head, c_bad_list_head, c_swapio_list_head;
queue_head_t c_early_swapout_list_head, c_regular_swapout_list_head, c_late_swapout_list_head;
queue_head_t c_early_swappedin_list_head, c_regular_swappedin_list_head, c_late_swappedin_list_head;
queue_head_t c_swappedout_list_head, c_swappedout_sparse_list_head;
uint32_t c_age_count, c_early_swappedin_count, c_regular_swappedin_count, c_late_swappedin_count;
uint32_t c_early_swapout_count, c_regular_swapout_count, c_late_swapout_count, c_donate_swapout_count;
uint32_t c_swappedout_count, c_swappedout_sparse_count, c_swapio_count, c_major_count, c_bad_count, c_empty_count;
uint32_t c_filling_count, c_segment_count, c_segments_nearing_limit = UINT_MAX;
uint32_t c_segment_pages_compressed_nearing_limit = UINT_MAX;
int32_t c_segment_pages_compressed_incore, c_segment_pages_compressed_incore_late_swapout;
uint64_t first_c_segment_to_warm_generation_id, last_c_segment_to_warm_generation_id;
boolean_t hibernate_flushing, hibernate_no_swapspace;
uint64_t swapout_target_age, dont_trim_until_ts;
_Atomic uint64_t compressor_bytes_used;
atomic_counter_t c_pages_swapped_by_reason[C_SWAPOUT_REASON_MAX + 1], c_pages_swap_by_reason[C_SWAPOUT_REASON_MAX + 1];
uint32_t vm_compressor_minorcompact_threshold_divisor = 20, vm_compressor_majorcompact_threshold_divisor = 25;
uint32_t vm_compressor_unthrottle_threshold_divisor = 35, vm_compressor_catchup_threshold_divisor = 50;
uint32_t vm_compressor_minorcompact_threshold_divisor_overridden, vm_compressor_majorcompact_threshold_divisor_overridden;
uint32_t vm_compressor_unthrottle_threshold_divisor_overridden, vm_compressor_catchup_threshold_divisor_overridden;

void c_seg_trim_tail(c_segment_t s) { (void)s; }
void c_seg_need_delayed_compaction(c_segment_t s, boolean_t locked) { (void)s; (void)locked; }
void c_seg_sleep(c_segment_t s) { (void)s; panic("no other thread holds a segment here"); }
void c_seg_update_task_owner(c_segment_t s, task_t t) { (void)s; (void)t; }
void c_seg_free_locked(c_segment_t s) { (void)s; panic("no segment is empty here"); }
void memorystatus_kill_on_VM_compressor_space_shortage(boolean_t async) { (void)async; }
bool memorystatus_swap_over_trigger(uint64_t f) { (void)f; return true; }
static bool c_seg_minor_compaction_and_unlock(c_segment_t s, bool clear) { (void)clear; s->c_lock.held = 0; return false; }
static inline bool lck_mtx_try_lock_spin_always(lck_mtx_t *l) { lck_mtx_lock(l); return true; }

void
kernel_memory_populate(vm_offset_t a, vm_size_t n, int f, int tag)
{
	(void)f; (void)tag;
	memset((void *)a, 0xdb, n);
}
void
kernel_memory_depopulate(vm_offset_t a, vm_size_t n, int f, int tag)
{
	(void)f; (void)tag;
	memset((void *)a, 0xdb, n);                             /* the pages are gone */
}

#include "compressor_part.h"                                    /* the three functions of vm_compressor.c */

/* --- the test --------------------------------------------------------------------------------------------------- */
#define CHECK(e) do { if (!(e)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE_NAME__, __LINE__, #e); exit(1); } } while (0)

static struct c_segment segs[SEGMENTS];

static uint8_t
plain(unsigned seg, unsigned i)
{
	return (uint8_t)("a page of the user's memory: "[i % 29] + (seg >> 5) + (i >> 12));
}

static void
run(void (*body)(void *, wait_result_t))
{
	if (setjmp(blocked) == 0) {
		body(NULL, 0);
	}
}

static void
swapout(void)
{
	run(vm_swapout_thread_continue);
}

static void
boot(void)
{
	queue_head_t *heads[] = { &c_age_list_head, &c_major_list_head, &c_filling_list_head, &c_bad_list_head,
		&c_swapio_list_head, &c_early_swapout_list_head, &c_regular_swapout_list_head, &c_late_swapout_list_head,
		&c_early_swappedin_list_head, &c_regular_swappedin_list_head, &c_late_swappedin_list_head,
		&c_swappedout_list_head, &c_swappedout_sparse_list_head };
	for (unsigned i = 0; i < sizeof(heads) / sizeof(heads[0]); i++) {
		queue_init(heads[i]);
	}
	c_buffers = (vm_offset_t)aligned_alloc(PAGE_SIZE, (size_t)c_seg_allocsize * SEGMENTS);
	vm_swapout_create_threads();
	vm_compressor_swap_init_swap_file_limit();
	vm_compressor_swap_init();
	swapout();                                              /* the thread's first wait */
}

/* The compressor filled segment i and chose it for swap. */
static c_segment_t
fill(unsigned i)
{
	c_segment_t s = &segs[i];
	uint8_t *buffer = (uint8_t *)C_SEG_BUFFER_ADDRESS(i);

	memset(s, 0, sizeof(*s));
	s->c_mysegno = i;
	s->c_store.c_buffer = (int32_t *)buffer;
	s->c_bytes_used = (int32_t)SEG;
	s->c_slots_used = 16;
	s->c_nextoffset = s->c_populated_offset = SEG / 4;
	s->c_swapout_reason = C_SWAPOUT_REG;
	c_segment_pages_compressed_incore += 16;
	compressor_bytes_used += SEG;
	for (unsigned b = 0; b < SEG; b++) {
		buffer[b] = plain(i, b);
	}
	s->c_state = C_IS_FILLING;
	queue_enter(&c_filling_list_head, s, c_segment_t, c_age_list);
	c_filling_count++;
	lck_mtx_lock(c_list_lock);
	lck_mtx_lock(&s->c_lock);
	c_seg_switch_state(s, C_ON_SWAPOUT_Q, FALSE);
	lck_mtx_unlock(&s->c_lock);
	lck_mtx_unlock(c_list_lock);
	return s;
}

static bool
intact(unsigned i)
{
	const uint8_t *buffer = (const uint8_t *)segs[i].c_store.c_buffer;
	for (unsigned b = 0; b < SEG; b++) {
		if (buffer[b] != plain(i, b)) {
			return false;
		}
	}
	return true;
}

static void
swapin(unsigned i)
{
	c_page_replacement_disallowed_start();
	lck_mtx_lock(&segs[i].c_lock);
	CHECK(c_seg_swapin(&segs[i], FALSE, FALSE) == 0);
	lck_mtx_unlock(&segs[i].c_lock);
	c_page_replacement_disallowed_end();
}

/* 16-byte blocks of the disk that are a block of the text, whatever its place: the text's period is 29 bytes. */
static unsigned
plaintext_blocks(void)
{
	unsigned hits = 0;
	for (unsigned f = 0; f < 128; f++) {
		for (unsigned s = 0; files[f].slot && s < FILE_SLOTS; s++) {
			const uint8_t *d = files[f].slot[s];
			for (unsigned b = 0; d && b < SEG; b += 16) {
				const uint8_t delta = (uint8_t)(d[b + 14] - d[b + 15]);
				for (unsigned at = 0; at < 29; at++) {
					bool same = delta == (uint8_t)(plain(0, at + 14) - plain(0, at + 15));
					for (unsigned k = 0; same && k < 15; k++) {
						same = (uint8_t)(d[b + k] - d[b + k + 1]) == (uint8_t)(plain(0, at + k) - plain(0, at + k + 1));
					}
					hits += same;
				}
			}
		}
	}
	return hits;
}

static void
create_files(void)
{
	run(vm_swapfile_create_thread_continue);
}

/* A swap file whose slots are all taken: the state 16,384 swap-outs leave. */
static void
fill_files(void)
{
	struct swapfile *f;
	vm_swapfile_total_segs_used = 0;
	queue_iterate(&swf_global_queue, f, struct swapfile *, swp_queue) {
		if (f->swp_flags & SWAP_READY) {
			memset(f->swp_bitmap, 0xff, f->swp_nsegs >> 3);
			f->swp_nseginuse = f->swp_nsegs;
			vm_swapfile_total_segs_used += f->swp_nsegs;
		}
	}
}

/* Nothing leaves memory readable, and it all comes back. */
static void
case_protected(void)
{
	compressor_store_stop_compaction = FALSE;               /* launchd: vm.swap_enabled */
	create_files();
	CHECK(files_made == 1);
	for (unsigned i = 0; i < 64; i++) {
		fill(i);
	}
	swapout();
	CHECK(disk_writes == 64 && c_swappedout_count == 64 && c_swapio_count == 0);
	CHECK(plaintext_blocks() == 0);
	CHECK(key_len[0] == 32 && key_len[1] == 32 && memcmp(key_seen[0], key_seen[1], 32) != 0);
	for (unsigned i = 0; i < 64; i++) {
		swapin(i);
		CHECK(intact(i));
	}
	CHECK(c_swappedout_count == 0 && c_age_count == 64 && vm_swap_get_failures == 0);
}

/* The same text in two segments is two texts on the disk. */
static void
case_tweak(void)
{
	compressor_store_stop_compaction = FALSE;
	create_files();
	fill(0);
	fill(1);                                                /* plain() is the same for segments 0 to 31 */
	swapout();
	CHECK(files[0].slot[0] && files[0].slot[1]);
	CHECK(memcmp(files[0].slot[0], files[0].slot[1], SEG) != 0);
}

/* The disk refuses the write: the segment is readable in memory again and stays in the compressor. */
static void
case_write_failure(void)
{
	compressor_store_stop_compaction = FALSE;
	create_files();
	fail_writes = true;
	for (unsigned i = 0; i < 12; i++) {
		fill(i);
	}
	swapout();
	CHECK(vm_swap_put_failures == 12 && disk_writes == 0);
	CHECK(c_age_count == 12 && c_swappedout_count == 0 && vm_swapfile_total_segs_used == 12);
#if ENCRYPTED_SWAP
	CHECK(vm_page_encrypt_counter == 12 * 16 && vm_page_decrypt_counter == 12 * 16);
#else
	CHECK(!"the option is not built");
#endif
	for (unsigned i = 0; i < 12; i++) {
		CHECK(intact(i));
	}
	vm_swap_handle_delayed_trims(TRUE);                     /* and its slots are free again */
	CHECK(vm_swapfile_total_segs_used == 0);
}

/* No cipher, or no random key: the kernel stops before a byte reaches the disk. It never writes the text instead. */
static void
case_no_cipher(void)
{
	for (int what = 0; what < 2; what++) {
		int out[2], status;
		unsigned written = 0;
		CHECK(pipe(out) == 0);
		const pid_t child = fork();
		if (child == 0) {
			cipher_missing = what == 0;
			random_missing = what == 1;
			compressor_store_stop_compaction = FALSE;
			create_files();
			fill(0);
			swapout();
			(void)!write(out[1], &disk_writes, sizeof(disk_writes));
			_exit(0);
		}
		close(out[1]);
		CHECK(waitpid(child, &status, 0) == child);
		(void)!read(out[0], &written, sizeof(written));
		close(out[0]);
		CHECK(written == 0);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 99);
	}
}

/* The files grow to a Mac's hundred, and only then is the swap space out. */
static void
case_growth(void)
{
	compressor_store_stop_compaction = FALSE;
	available_non_compressed_pages = available_pages / 5;   /* below the unthrottle mark */
	for (int i = 0; i < 200; i++) {
		create_files();
		fill_files();
		if (vm_num_swap_files < 100) {
			CHECK(!vm_swap_out_of_space());
		}
		now_ns += NSEC_PER_SEC;
	}
	CHECK(vm_num_swap_files == 100 && files_made == 100);
	CHECK(vm_swap_get_max_configured_space() == 100ull << 30);
	CHECK(vm_swap_get_total_space() == 100ull << 30 && vm_swap_get_free_space() == 0);
	CHECK(vm_swap_low_on_space() && vm_swap_out_of_space());
	CHECK(strcmp(files[0].path, SWAP_FILE_NAME "0") == 0 && strcmp(files[99].path, SWAP_FILE_NAME "99") == 0);
}

/* No writable volume, then a full one: no file, no text lost, a try every 15 s, and swap once the volume is there. */
static void
case_no_backing(void)
{
	compressor_store_stop_compaction = FALSE;
	volume_writable = false;
	for (unsigned i = 0; i < 4; i++) {
		fill(i);
	}
	create_files();
	swapout();
	CHECK(files_made == 0 && disk_writes == 0 && vm_swap_put_failures_no_swap_file == 4);
	CHECK(c_age_count == 4 && c_swappedout_count == 0);
	for (unsigned i = 0; i < 4; i++) {
		CHECK(intact(i));
	}
	const unsigned refused = opens_refused;
	create_files();
	CHECK(opens_refused == refused);                        /* not before 15 s */
	volume_writable = true;
	volume_full = true;
	now_ns += 16 * NSEC_PER_SEC;
	create_files();
	CHECK(vm_num_swap_files == 0 && files_made == 0);
	volume_full = false;
	now_ns += 16 * NSEC_PER_SEC;
	create_files();
	CHECK(vm_num_swap_files == 1);
	for (unsigned i = 4; i < 8; i++) {
		fill(i);
	}
	swapout();
	CHECK(disk_writes == 4 && c_swappedout_count == 4 && plaintext_blocks() == 0);
}

/* Pressure over: the empty files leave the disk, then the emptiest one moves its segments, as they are, to another. */
static void
case_reclaim(void)
{
	struct swapfile *f, *first;

	compressor_store_stop_compaction = FALSE;
	available_non_compressed_pages = available_pages / 5;
	create_files();
	for (unsigned i = 0; i < 32; i++) {
		fill(i);
	}
	swapout();
	first = (struct swapfile *)queue_first(&swf_global_queue);
	CHECK(disk_writes == 32 && first->swp_nseginuse == 32);
	while (vm_num_swap_files < 4) {                         /* three more, each made while the others count as full */
		vm_swapfile_total_segs_used = vm_swapfile_total_segs_alloced;
		create_files();
	}
	first->swp_nseginuse = first->swp_nsegs;                /* the first file full: the next 64 go to the second */
	for (unsigned i = 32; i < 96; i++) {
		fill(i);
	}
	swapout();
	CHECK(((struct swapfile *)queue_next(&first->swp_queue))->swp_nseginuse == 64);
	first->swp_nseginuse = 32;                              /* and what its bitmap says again */
	vm_swapfile_total_segs_used = 96;

	run(vm_swapfile_gc_thread_continue);
	CHECK(files_unlinked == 3 && vm_num_swap_files == 1 && first->swp_flags == SWAP_REUSE);
	CHECK(vmcs_stats.reclaim_swapins == 32 * 16 && vm_swapfile_total_segs_used == 96);
	CHECK(plaintext_blocks() == 0 && vm_swap_get_failures == 0);
	for (unsigned i = 0; i < 96; i++) {
		swapin(i);
		CHECK(intact(i));
	}
	fill_files();                                           /* pressure again: the name is used again */
	create_files();
	queue_iterate(&swf_global_queue, f, struct swapfile *, swp_queue) {
		CHECK(f->swp_index <= 4);
	}
	CHECK(vm_num_swap_files == 2 && first->swp_flags == SWAP_READY);
}

/* Before launchd turns swap on, and with no memory pressure, nothing is written. */
static void
case_not_enabled(void)
{
	create_files();
	fill(0);
	swapout();
	CHECK(files_made == 0 && disk_writes == 0 && c_regular_swapout_count == 1 && intact(0));
}

/* The swapout thread's I/O tier follows the memory left. */
static void
case_pressure(void)
{
	compressor_store_stop_compaction = FALSE;
	create_files();
	for (unsigned i = 0; i < 4; i++) {
		fill(i);
	}
	swapout();
	CHECK(vm_swapper_throttle == THROTTLE_LEVEL_COMPRESSOR_TIER2 && vm_swapout_limit == 4);
	available_non_compressed_pages = available_pages / 6;   /* below unthrottle (1/3.5) and catch-up (1/5) */
	for (unsigned i = 4; i < 68; i++) {
		fill(i);
	}
	swapout();
	CHECK(vm_swapper_throttle == THROTTLE_LEVEL_COMPRESSOR_TIER0 && vm_swapout_limit == 8);
	available_non_compressed_pages = available_pages;
	for (unsigned i = 68; i < 76; i++) {
		fill(i);
	}
	swapout();
	CHECK(vm_swapper_throttle == THROTTLE_LEVEL_COMPRESSOR_TIER2 && vm_swapout_limit == 4);
	CHECK(c_swappedout_count == 76 && plaintext_blocks() == 0);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*body)(void); } cases[] = {
		{ "protected", case_protected }, { "tweak", case_tweak }, { "write-failure", case_write_failure },
		{ "no-cipher", case_no_cipher }, { "growth", case_growth }, { "no-backing", case_no_backing },
		{ "reclaim", case_reclaim }, { "not-enabled", case_not_enabled }, { "pressure", case_pressure },
	};
	for (unsigned i = 0; argc == 2 && i < sizeof(cases) / sizeof(cases[0]); i++) {
		if (strcmp(argv[1], cases[i].name) == 0) {
			boot();
			cases[i].body();
			return 0;
		}
	}
	return 2;
}
