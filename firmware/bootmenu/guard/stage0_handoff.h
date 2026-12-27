/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 *   - One 4 KiB DRAM mailbox page (`[boot.stage0] mailbox_base`):
 *       +0x40: 64-byte same-boot Stage 0 -> UEFI handoff record (STAGE0_HANDOFF_MAGIC,
 *              CRC-32 sealed, consumed and magic-cleared by UEFI).
 *   - Freestanding C11 / C++17 with zero external header dependencies so Stage 0,
 *     EDK II, XNU kexts, Linux tools and host tests compile the exact same code.
 */
#ifndef BOOT_STAGE0_HANDOFF_H
#define BOOT_STAGE0_HANDOFF_H

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __UINT8_TYPE__
typedef __UINT8_TYPE__   stage0_u8;
typedef __UINT16_TYPE__  stage0_u16;
typedef __UINT32_TYPE__  stage0_u32;
typedef __UINT64_TYPE__  stage0_u64;
#else
typedef unsigned char      stage0_u8;
typedef unsigned short     stage0_u16;
typedef unsigned int       stage0_u32;
typedef unsigned long long stage0_u64;
#endif

/* ---- Boot target identifiers ---- */

enum stage0_id {
	STAGE0_ID_NONE     = 0u, /* handoff only: no override, UEFI follows ESP menu config */
	STAGE0_ID_ANDROID  = 1u, /* boot Android via ABL */
	STAGE0_ID_MACOS    = 2u, /* boot macOS via UEFI */
	STAGE0_ID_LINUX    = 3u, /* boot Linux via UEFI */
	STAGE0_ID_MENU     = 4u, /* show the UEFI boot menu */
	STAGE0_ID_FASTBOOT = 5u  /* enter ABL fastboot via UEFI */
};

static inline int stage0_id_is_request_target(unsigned id)
{
	return id >= STAGE0_ID_ANDROID && id <= STAGE0_ID_FASTBOOT;
}

/* ---- Installed-OS bitmap (bit STAGE0_ID_*, u32 LE in ADT, u32 BE in FDT) ---- */

#define STAGE0_OS_BIT(id)      (1u << (unsigned)(id))
#define STAGE0_OS_ANDROID      STAGE0_OS_BIT(STAGE0_ID_ANDROID)
#define STAGE0_OS_MACOS        STAGE0_OS_BIT(STAGE0_ID_MACOS)
#define STAGE0_OS_LINUX        STAGE0_OS_BIT(STAGE0_ID_LINUX)
#define STAGE0_OS_ALL_MASK     (STAGE0_OS_ANDROID | STAGE0_OS_MACOS | STAGE0_OS_LINUX)

static inline int stage0_id_is_os(unsigned id)
{
	return id == STAGE0_ID_ANDROID || id == STAGE0_ID_MACOS || id == STAGE0_ID_LINUX;
}

static inline int stage0_os_installed(stage0_u32 mask, unsigned id)
{
	return stage0_id_is_os(id) && ((mask & STAGE0_OS_BIT(id)) != 0u);
}

enum stage0_boot_stage {
	STAGE0_BOOT_STAGE_NONE       = 0x00u,
	STAGE0_BOOT_STAGE_STAGE0     = 0xB1u,
	STAGE0_BOOT_STAGE_UEFI       = 0xB2u,
	STAGE0_BOOT_STAGE_DARWINBOOT = 0xB3u,
	STAGE0_BOOT_STAGE_XNU        = 0xB4u
};

static inline int stage0_boot_stage_is_ours(stage0_u8 val)
{
	return val >= STAGE0_BOOT_STAGE_STAGE0 && val <= STAGE0_BOOT_STAGE_XNU;
}

static inline const char *stage0_boot_stage_name(stage0_u8 val)
{
	switch (val) {
	case STAGE0_BOOT_STAGE_NONE:
		return "none";
	case STAGE0_BOOT_STAGE_STAGE0:
		return "stage0";
	case STAGE0_BOOT_STAGE_UEFI:
		return "uefi";
	case STAGE0_BOOT_STAGE_DARWINBOOT:
		return "darwinboot";
	case STAGE0_BOOT_STAGE_XNU:
		return "xnu";
	default:
		return "foreign";
	}
}

/* ---- 4 KiB same-boot DRAM handoff page (+0x40) ---- */

#define STAGE0_MAILBOX_BYTES    4096u
#define STAGE0_HANDOFF_OFFSET   0x40u
#define STAGE0_MAILBOX_USED     0x80u

#define STAGE0_HANDOFF_MAGIC    0x4F48304547415453ULL /* "STAGE0HO" little-endian */
#define STAGE0_RECORD_VERSION   1u
#define STAGE0_RECORD_BYTES     64u
#define STAGE0_RECORD_BODY      60u

#define STAGE0_HANDOFF_VERSION  STAGE0_RECORD_VERSION
#define STAGE0_HANDOFF_BYTES    STAGE0_RECORD_BYTES
#define STAGE0_HANDOFF_BODY     STAGE0_RECORD_BODY

/* Debounced hardware key state bits in `keys`. */
#define STAGE0_KEY_VOL_UP       0x01u
#define STAGE0_KEY_VOL_DOWN     0x02u
#define STAGE0_KEY_POWER        0x04u
#define STAGE0_KEY_VOL_MASK     (STAGE0_KEY_VOL_UP | STAGE0_KEY_VOL_DOWN)

/* Boot mode observed in ABL /chosen/bootargs (`boot_mode`). */
#define STAGE0_MODE_NORMAL      0u
#define STAGE0_MODE_CHARGER     1u
#define STAGE0_MODE_RECOVERY    2u
#define STAGE0_MODE_INVALID     3u

/* Handoff status flags in `flags`. */
#define STAGE0_HF_REQ_CLEARED   0x01u /* valid one-shot request cleared & verified 0 */
#define STAGE0_HF_REQ_CLEAR_ERR 0x02u /* clearing one-shot failed; fell back to default */
#define STAGE0_HF_FORCE_MENU    0x04u /* UEFI must display the boot menu */
#define STAGE0_HF_HAVE_ANDROID  0x08u /* boot_a carries an Android kernel */
#define STAGE0_HF_ALL_MASK      0x0Fu

/*
 * Same-boot Stage 0 -> UEFI handoff record (+0x40 in DRAM mailbox_base, 16
 * naturally aligned 32-bit words for MMU-off Device-nGnRnE stores).
 */
struct stage0_record {
	stage0_u64 magic;          /*  0: STAGE0_HANDOFF_MAGIC (written last) */
	stage0_u32 version;        /*  8: STAGE0_RECORD_VERSION */
	stage0_u32 flags;          /* 12: STAGE0_HF_* */
	stage0_u32 request_target; /* 16: request target read by Stage 0 (0 or 1..5) */
	stage0_u32 target;         /* 20: enum stage0_id (0..5) */
	stage0_u32 keys;           /* 24: debounced STAGE0_KEY_* bitmask */
	stage0_u32 boot_mode;      /* 28: STAGE0_MODE_* */
	stage0_u32 reserved[7];    /* 32: must be 0 */
	stage0_u32 checksum;       /* 60: IEEE 802.3 CRC-32 over bytes 0..59 */
};

typedef char stage0_record_size_check[(sizeof(struct stage0_record) == STAGE0_RECORD_BYTES) ? 1 : -1];

#if defined(__GNUC__) || defined(__clang__)
typedef stage0_u32 stage0_word_a __attribute__((__may_alias__));
#else
typedef stage0_u32 stage0_word_a;
#endif

static inline void stage0_mb(void)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#elif defined(__GNUC__) || defined(__clang__)
	__sync_synchronize();
#endif
}

static inline void stage0_record_zero(struct stage0_record *r)
{
	stage0_word_a *words = (stage0_word_a *)r;
	unsigned i;

	for (i = 0u; i < STAGE0_RECORD_BYTES / 4u; ++i) {
		words[i] = 0u;
#if defined(__GNUC__) || defined(__clang__)
		__asm__ volatile("" ::: "memory");
#endif
	}
}

static inline volatile void *stage0_handoff_slot(volatile void *mailbox_base)
{
	return mailbox_base
		? (volatile void *)((volatile stage0_u8 *)mailbox_base + STAGE0_HANDOFF_OFFSET)
		: (volatile void *)0;
}

/* Table-free IEEE 802.3 CRC-32 (polynomial 0xEDB88320): emits no .rodata. */
static inline stage0_u32 stage0_crc32(const stage0_u8 *data, unsigned length)
{
	stage0_u32 crc = ~0u;
	unsigned i, bit;

	for (i = 0; i < length; ++i) {
		crc ^= data[i];
		for (bit = 0; bit < 8u; ++bit)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

static inline void stage0_record_seal(struct stage0_record *r, stage0_u64 magic)
{
	unsigned i;

	r->magic = magic;
	r->version = STAGE0_RECORD_VERSION;
	for (i = 0u; i < sizeof(r->reserved) / sizeof(r->reserved[0]); ++i)
		r->reserved[i] = 0u;
	r->checksum = stage0_crc32((const stage0_u8 *)r, STAGE0_RECORD_BODY);
}

static inline int stage0_record_valid(const struct stage0_record *r, stage0_u64 expected_magic)
{
	unsigned i;

	if (!r || expected_magic != STAGE0_HANDOFF_MAGIC)
		return 0;
	if (r->magic != expected_magic || r->version != STAGE0_RECORD_VERSION)
		return 0;
	for (i = 0u; i < sizeof(r->reserved) / sizeof(r->reserved[0]); ++i)
		if (r->reserved[i])
			return 0;
	if ((r->flags & ~STAGE0_HF_ALL_MASK) != 0u)
		return 0;
	if (r->request_target > STAGE0_ID_FASTBOOT || r->target > STAGE0_ID_FASTBOOT)
		return 0;
	if (r->boot_mode > STAGE0_MODE_INVALID)
		return 0;
	return stage0_crc32((const stage0_u8 *)r, STAGE0_RECORD_BODY) == r->checksum;
}

/*
 * Publish `r` to `slot` using 32-bit aligned volatile stores, clearing magic
 * first and writing magic last so an interrupted write is never mistaken for
 * a valid record.
 */
static inline void stage0_record_write_mmio(
	volatile void *slot,
	struct stage0_record *r,
	stage0_u64 magic)
{
	volatile stage0_u32 *dst = (volatile stage0_u32 *)slot;
	const stage0_word_a *src = (const stage0_word_a *)r;
	unsigned i;

	stage0_record_seal(r, magic);
	dst[0] = 0u;
	dst[1] = 0u;
	stage0_mb();
	for (i = 2u; i < STAGE0_RECORD_BYTES / 4u; ++i)
		dst[i] = src[i];
	stage0_mb();
	dst[0] = src[0];
	dst[1] = src[1];
	stage0_mb();
}

/*
 * Write a 64-byte Stage 0 -> UEFI handoff record at `mailbox_base + 0x40` with
 * magic written last.
 */
static inline void stage0_handoff_write(volatile void *mailbox_base, struct stage0_record *h)
{
	volatile void *slot = stage0_handoff_slot(mailbox_base);

	if (!slot || !h)
		return;
	stage0_record_write_mmio(slot, h, STAGE0_HANDOFF_MAGIC);
}

/*
 * Read, validate and consume a handoff record at `mailbox_base + 0x40`.
 * Returns 1 and zeroes magic at `+0x40` when valid; returns 0 without writing
 * when absent, stale or corrupt.
 */
static inline int stage0_handoff_consume(volatile void *mailbox_base, struct stage0_record *out)
{
	volatile stage0_u32 *slot = (volatile stage0_u32 *)stage0_handoff_slot(mailbox_base);
	stage0_word_a *dst = (stage0_word_a *)out;
	unsigned i;

	if (!slot || !out)
		return 0;
	stage0_record_zero(out);
	for (i = 0u; i < STAGE0_RECORD_BYTES / 4u; ++i)
		dst[i] = slot[i];
	if (!stage0_record_valid(out, STAGE0_HANDOFF_MAGIC))
		return 0;
	slot[0] = 0u;
	slot[1] = 0u;
	stage0_mb();
	return 1;
}

#ifdef __cplusplus
}
#endif

#endif /* BOOT_STAGE0_HANDOFF_H */
