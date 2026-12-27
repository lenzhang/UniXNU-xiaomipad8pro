/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "../stage0_handoff.h"

static int g_checks;
static int g_fails;

#define CHECK(cond, ...)                                                       \
	do {                                                                   \
		++g_checks;                                                    \
		if (!(cond)) {                                                 \
			++g_fails;                                             \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);   \
			fprintf(stderr, __VA_ARGS__);                          \
			fprintf(stderr, "\n");                                 \
		}                                                              \
	} while (0)

static void test_handoff_record(void)
{
	stage0_u8 mailbox[STAGE0_MAILBOX_BYTES];
	struct stage0_record in_ho, out_ho;

	memset(mailbox, 0, sizeof(mailbox));
	CHECK(stage0_handoff_consume(mailbox, &out_ho) == 0, "all-zero handoff slot rejected");

	memset(&in_ho, 0, sizeof(in_ho));
	in_ho.flags = STAGE0_HF_REQ_CLEARED | STAGE0_HF_HAVE_ANDROID;
	in_ho.request_target = STAGE0_ID_LINUX;
	in_ho.target = STAGE0_ID_LINUX;
	in_ho.keys = STAGE0_KEY_VOL_DOWN;
	in_ho.boot_mode = STAGE0_MODE_NORMAL;

	stage0_handoff_write(mailbox, &in_ho);
	const struct stage0_record *slot1 =
		(const struct stage0_record *)(mailbox + STAGE0_HANDOFF_OFFSET);
	CHECK(stage0_record_valid(slot1, STAGE0_HANDOFF_MAGIC) == 1, "written handoff valid");

	/* Flip every single bit across all 64 bytes of +0x40: each must fail and stay untouched. */
	for (unsigned byte = 0u; byte < STAGE0_RECORD_BYTES; ++byte) {
		for (unsigned bit = 0u; bit < 8u; ++bit) {
			stage0_u8 bad_mb[STAGE0_MAILBOX_BYTES];
			struct stage0_record orig_bad, tmp;

			memcpy(bad_mb, mailbox, sizeof(bad_mb));
			bad_mb[STAGE0_HANDOFF_OFFSET + byte] ^= (stage0_u8)(1u << bit);
			memcpy(&orig_bad, bad_mb + STAGE0_HANDOFF_OFFSET, sizeof(orig_bad));
			CHECK(stage0_handoff_consume(bad_mb, &tmp) == 0,
			      "corrupt handoff byte %u bit %u accepted", byte, bit);
			CHECK(memcmp(bad_mb + STAGE0_HANDOFF_OFFSET, &orig_bad, sizeof(orig_bad)) == 0,
			      "corrupt handoff untouched");
		}
	}

	/* First consume succeeds and clears magic at +0x40; second consume rejects. */
	memset(&out_ho, 0, sizeof(out_ho));
	CHECK(stage0_handoff_consume(mailbox, &out_ho) == 1, "valid handoff consumed");
	CHECK(out_ho.request_target == STAGE0_ID_LINUX && out_ho.target == STAGE0_ID_LINUX &&
	      out_ho.keys == STAGE0_KEY_VOL_DOWN,
	      "consumed handoff fields match");
	CHECK(slot1->magic == 0ULL, "consume cleared magic at +0x40");
	CHECK(stage0_handoff_consume(mailbox, &out_ho) == 0, "second consume rejected");
}

int main(void)
{
    test_handoff_record();
    printf("%d handoff checks, %d failures\n", g_checks, g_fails);
    return g_fails != 0;
}
