/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, Leo Zhang. All rights reserved. */
/* No RPMB from this process. The library would use it only to store a Gatekeeper credential, and the tablet's RPMB also has the record of
 * the stock system's lock screen. Enrolment on macOS goes without one (enrollment_token in piano-goodix.c); what the keymaster reads for
 * itself is served in the kernel. */
#include <errno.h>

#include "piano-goodix-rpmb.h"

int goodix_rpmb_open(struct goodix_rpmb **output)
{
    *output = NULL;
    return -EOPNOTSUPP;
}

int goodix_rpmb_dispatch(struct goodix_rpmb *rpmb, void *buffer, size_t size) { (void)rpmb; (void)buffer; (void)size; return -EOPNOTSUPP; }
void goodix_rpmb_close(struct goodix_rpmb *rpmb) { (void)rpmb; }
int goodix_rpmb_hosted_by_keyboard(const struct goodix_rpmb *rpmb) { (void)rpmb; return 0; }
void goodix_rpmb_set_write_allow(struct goodix_rpmb *rpmb, int allow) { (void)rpmb; (void)allow; }
