// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cerrno>
#include <cstring>
#include "../../../selector/bootflag.h"
#include "../PianoMailbox.h"

static unsigned char data[2][64];
static int rd(void *,unsigned n,unsigned char *b) { memcpy(b,data[n],64);return 0; }
static int wr(void *,unsigned n,const unsigned char *b) { memcpy(data[n],b,64);return 0; }
int main()
{
    boot_guard_io io{rd,wr,nullptr};
    boot_guard_state state{};
    auto store = [&](int op) { return piano_guard_operation(&io,op); };
    unsigned byte=0;
    auto write = [&](int r) { return piano_bootflag_apply(byte,r,&byte); };
    PianoMailbox m{STAGE0_OS_MACOS|STAGE0_OS_ANDROID,0,false};
    assert(!store(PianoMarkXnu));
    assert(m.next(STAGE0_ID_LINUX,store,write)==ENOENT && byte==0);
    assert(m.apply(PIANO_REQ_DEFAULT_UBUNTU,0,store,write)==ENOENT);
    assert(m.next(STAGE0_ID_FASTBOOT,store,[](int){return EIO;})==EIO);
    boot_guard_load(&io,&state);
    assert(!state.request && state.current==STAGE0_BOOT_STAGE_XNU);
    assert(!m.next(STAGE0_ID_FASTBOOT,store,write));
    assert(!m.apply(PIANO_REQ_DEFAULT_ANDROID,0,store,write));
    boot_guard_load(&io,&state);
    assert(state.request==STAGE0_ID_FASTBOOT && erhai_boot_clear_on_poweroff(m.pending));
    assert(!m.next(0,store,write) && byte==piano_bootflag_encode(0,1));
    boot_guard_load(&io,&state);
    assert(!state.request);
    unsigned seq=state.sequence;
    m.temporary=true;
    assert(m.next(STAGE0_ID_MENU,store,write)==EROFS && m.next(-1,store,write)==EROFS);
    boot_guard_load(&io,&state);
    assert(seq==state.sequence && byte==piano_bootflag_encode(0,1));

    // A device tree without the inventory (older than this kernel): no journal, installed 0. The OS, menu and fastboot
    // requests are refused, so no shutdown writes the flag either. Clear and the updater's once-maintenance work as before N16.
    PianoMailbox old;
    unsigned written=0, flag=0;
    auto none = [](int) { return ENODEV; };
    auto count = [&](int r) { ++written; return piano_bootflag_apply(flag,r,&flag); };
    for (int id = STAGE0_ID_MACOS; id <= STAGE0_ID_FASTBOOT; ++id)
        assert(old.next(int(id),none,count));
    assert(!written && !erhai_boot_clear_on_poweroff(old.pending));
    assert(!old.apply(PIANO_REQ_ONCE_MAINT,0,none,count) && flag==piano_bootflag_encode(PIANO_ONCE_F_MAINT,0));
    assert(!old.apply(PIANO_REQ_ONCE_CLEAR,0,none,count) && !(flag & 0xfu));
}
