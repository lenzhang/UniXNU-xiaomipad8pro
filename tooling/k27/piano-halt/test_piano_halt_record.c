// SPDX-License-Identifier: GPL-2.0-or-later
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "piano_halt_record.h"

/* k27 0097: the record owns SDAM 0x7100[0xa4..0xbf] exactly — the free tail past the Android BT-FMD cells
 * (which stop at 0xa2), ending at the block's memory end 0xbf, with the slot layout never overlapping a
 * reserved byte: the reason 0x48, the selector 0x49/0x4a, the pre-XNU guard count 0x4b, the firmware's site
 * and stage 0x70/0x71, the RTC offset 0x72..0x75 and the alarm log 0x76..0x7b are all outside the window. */
#define PH_END (PH_FIRST + PH_BYTES)
_Static_assert(PH_FIRST == 0xA4, "the 0097 cell sits in the free tail");
_Static_assert(PH_BYTES == 28, "28 bytes: prefix, 23 event slots, cause, watchdog, reset site");
_Static_assert(PH_END == 0xC0, "the record ends at the SDAM block's memory end (0xbf is the last byte)");
_Static_assert(PH_FIRST >= 0xA3, "clear of the Android BT-FMD cells (through 0xa2)");
_Static_assert(PH_FIRST_EVENT == 2 && PH_LAST_EVENT == 24 && PH_CAUSE == 25 && PH_WDT == 26 && PH_SITE == 27, "the slot layout");
_Static_assert(PH_LAST_EVENT - PH_FIRST_EVENT + 1 == 23, "23 event slots between the prefix and the tail");

int main(void)
{
    uint8_t bank[256], *r = bank + PH_FIRST;
    memset(bank,0xa5,sizeof(bank));
    memset(r,0,PH_BYTES);
    assert(piano_record_kind(r)==0);
    r[PH_SITE]=63;
    assert(piano_record_kind(r)==-1);
    r[PH_SITE]=0;
    r[PH_FIRST_EVENT]=1;              /* a foreign byte in an event slot, no prefix */
    assert(piano_record_kind(r)==-1);
    r[PH_FIRST_EVENT]=0;
    r[0]=PH_CLEARING;
    assert(piano_record_kind(r)==2);
    r[1]=PH_VERSION;
    assert(piano_record_kind(r)==2);
    r[0]=PH_MAGIC;
    assert(piano_record_kind(r)==1);

    unsigned next=PH_FIRST_EVENT;
    const unsigned stages[]={PH_REBOOT,PH_GPU_SHUTDOWN,PH_PASS1,PH_PASS1_END,PH_PASS2,
                             PH_PASS2_END,PH_UFS_ISSUED,PH_UFS_DONE,PH_FINAL};
    char text[768];
    for (unsigned i=0;i<sizeof(stages)/sizeof(stages[0]);++i) {
        r[piano_event_slot(&next)]=(uint8_t)stages[i];
        for (unsigned site=PR_NONE;site<=PR_GPU_RESET+6;++site) {
            if (!strcmp(piano_site_name(site),"invalid")) continue;
            r[PH_SITE]=(uint8_t)site;
            piano_record_decode(r,text,sizeof(text));
            char expected[128];
            snprintf(expected,sizeof(expected),"last=%s resetter=%s ",piano_event_name(stages[i]),piano_site_name(site));
            assert(!strncmp(text,expected,strlen(expected)));
        }
    }
    assert(!strcmp(piano_event_name(PH_GPU_VETO+6),"A830-veto-raw125"));
    assert(!strcmp(piano_site_name(PR_GPU_OFF+6),"A830-off-raw125"));
    assert(!strcmp(piano_site_name(PR_GPU_RESET+6),"A830-reset-raw125"));
    r[PH_SITE]=PR_PE_RESET;
    piano_record_decode(r,text,sizeof(text));
    assert(!strcmp(text,"last=final-PEHaltRestart resetter=PE-reset watchdog=off trail=reboot>A830-shutdown>"
                        "pass1-start>pass1-end>pass2-start>pass2-end>ufs-sync-issued>ufs-sync-done>final-PEHaltRestart"));
    r[piano_event_slot(&next)]=PH_GPU_VETO+2;
    piano_record_decode(r,text,sizeof(text));
    assert(!strncmp(text,"last=final-PEHaltRestart ",25) && strstr(text,">A830-veto-deadline"));
    /* Wrap-around: fill every remaining slot, then walk far past it. The prefix and the 22 earlier slots
     * keep their contents; each later event lands in the last slot (PH_LAST_EVENT), never outside. */
    while (next<PH_LAST_EVENT) r[piano_event_slot(&next)]=PH_RAMBLOCK;
    for (unsigned i=0;i<1000;++i) r[piano_event_slot(&next)]=PH_FINAL;
    assert(next==PH_LAST_EVENT);
    assert(r[0]==PH_MAGIC && r[1]==PH_VERSION);
    for (unsigned i=0;i<sizeof(stages)/sizeof(stages[0]);++i)          /* slots 2..10: the nine stages */
        assert(r[PH_FIRST_EVENT+i]==stages[i]);
    assert(r[PH_FIRST_EVENT+sizeof(stages)/sizeof(stages[0])]==PH_GPU_VETO+2);   /* slot 11: the veto */
    for (unsigned i=PH_FIRST_EVENT+sizeof(stages)/sizeof(stages[0])+1;i<PH_LAST_EVENT;++i)
        assert(r[i]==PH_RAMBLOCK);                                     /* slots 12..23: the fill */
    assert(r[PH_LAST_EVENT]==PH_FINAL);                                /* the 1000 later events wrapped here */
    assert(r[PH_SITE]==PR_PE_RESET && r[PH_WDT]==0 && r[PH_CAUSE]==0);
    piano_record_decode(r,text,sizeof(text));
    assert(strstr(text,"trail=") && !strstr(text,"invalid"));
    /* No byte outside 0xa4..0xbf was ever written: the reason 0x48, selector 0x49/0x4a, the retry count 0x4b,
     * the firmware 0x70/0x71, the RTC 0x72..0x75, the alarm log 0x76..0x7b and the BT-FMD cells stay theirs. */
    for (unsigned i=0;i<sizeof(bank);++i)
        if (!(i>=PH_FIRST && i<PH_END)) assert(bank[i]==0xa5);
    unsigned owner=PH_IDLE;
    assert(piano_halt_try_claim(&owner, PH_ORDERLY) && !piano_halt_try_claim(&owner, PH_EMERGENCY));
    puts("PASS 0xa4..0xbf layout bounds, record initialization, nine stages x all reset sites, clean order, veto, "
         "23-slot wrap, protected cells and claim");
    return 0;
}
