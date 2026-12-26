/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <stdint.h>

/* H4 header length including the packet indicator. */
static inline unsigned bt_h4_prefix(uint8_t type)
{
    switch(type) {
    case 4: return 3;           /* event */
    case 1: case 3: return 4;   /* command, SCO */
    case 2: case 5: return 5;   /* ACL, ISO */
    default: return 0;
    }
}
static inline unsigned bt_h4_body(const uint8_t *h)
{
    if(h[0]==4)return h[2];
    if(h[0]==2)return h[3]+256u*h[4];
    if(h[0]==5)return h[3]+256u*(h[4]&63u);
    return h[3];
}

/* Track the file's position independently of the worker and both FIFOs.
 * Only a header and byte count survive between calls. No payload copies. */
typedef struct {
    uint8_t header[5],have;
    unsigned left;
} BtH4Boundary;

static inline void bt_h4_track(BtH4Boundary *b,const uint8_t *data,unsigned n)
{
    while(n) {
        if(b->left) {
            unsigned part=b->left<n?b->left:n;
            b->left-=part;
            data+=part;
            n-=part;
            continue;
        }
        b->header[b->have++]=*data++;
        --n;
        unsigned size=bt_h4_prefix(b->header[0]);
        if(b->have>=size) {
            if(size)b->left=bt_h4_body(b->header);
            b->have=0;
        }
    }
}
