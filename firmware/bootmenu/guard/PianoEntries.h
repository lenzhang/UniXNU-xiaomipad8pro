/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Included after Internal.h and uefi_picker_disk_detect.h. */
#ifndef PIANO_ENTRIES_H
#define PIANO_ENTRIES_H
#include "PianoInventory.h"
#include "../apple_picker.h"

#define PIANO_ANDROID_MENU_SECONDS 3   /* tooling/installer/menu_config.py MULTI_TIMEOUT; any menu that must count down */

static inline int PianoPrevious(const UNIXNU_ENTRY *e)
{
    return e->Type == UniXNUEntryXnu &&
        (bh_str_eq(e->Id, "macos-prev") || bh_str_eq(e->Id, "macos-rollback"));
}

static inline int PianoUbuntu(const UNIXNU_ENTRY *e)
{
    return (e->Type == UniXNUEntryLinux || e->Type == UniXNUEntryEfi) &&
        (bh_str_eq(e->Id, "ubuntu") || bh_str_eq(e->Id, "linux"));
}

static inline int PianoMaintenance(const UNIXNU_ENTRY *e)
{
    return e->Type == UniXNUEntryLinux &&
        (bh_str_eq(e->Id, BOOT_INSTALLER_ENTRY) || bh_str_eq(e->Id, "maint-linux"));
}

/* "macos" or "macos-VERSION". A diagnostic start ("macos-...-diag") counts as no system: nothing falls back from it. */
static inline int PianoMacosId(const char *id)
{
    static const char name[] = "macos", diag[] = "-diag";
    unsigned n = 0, tail = 0;
    if (!id) return 0;
    for (; n < sizeof name - 1; ++n)
        if (id[n] != name[n]) return 0;
    if (!id[n]) return 1;
    if (id[n] != '-') return 0;
    while (id[n]) ++n;
    while (tail < sizeof diag - 1 && id[n - 1 - tail] == diag[sizeof diag - 2 - tail]) ++tail;
    return tail < sizeof diag - 1;
}

static inline const char *PianoPolicyId(const UNIXNU_ENTRY *e)
{
    if (PianoUbuntu(e)) return "linux";
    if (PianoMaintenance(e)) return BOOT_INSTALLER_ENTRY;
    if (e->Type == UniXNUEntryAction && e->Action == UniXNUActionAndroid) return "android";
    if (e->Type == UniXNUEntryXnu && !PianoPrevious(e) && PianoMacosId(e->Id)) return "macos";
    return "";
}

/* The tile or option of the start menu an entry has, or none: PianoDiscover has already dropped what is not installed. The
 * previous macOS has the macOS tile only while it is what starts (`automatic`), and keeps its own way in otherwise:
 * PianoStart falls back to it. */
static inline enum picker_action PianoPickerAction(const UNIXNU_ENTRY *e, int automatic)
{
    if (e->Type == UniXNUEntryAction) {
        switch (e->Action) {
        case UniXNUActionFastboot: return PICKER_FASTBOOT;
        case UniXNUActionAndroid: return PICKER_BOOT_ANDROID;
        case UniXNUActionShutdown: return PICKER_SHUTDOWN;
        case UniXNUActionReset: return PICKER_RESTART;
        default: return PICKER_NO_ACTION;
        }
    }
    if (PianoUbuntu(e)) return PICKER_BOOT_UBUNTU;
    if (PianoMaintenance(e)) return PICKER_INSTALL;
    /* Windows chainloads bootmgfw.efi like any other EFI entry (Boot.c). Its loader may be gone: probe it here. */
    if (e->Type == UniXNUEntryEfi && bh_str_eq(e->Id, "windows"))
        return uefi_picker_has_file(e->Volume, e->Path) ? PICKER_BOOT_WINDOWS : PICKER_NO_ACTION;
    if (bh_str_eq(PianoPolicyId(e), "macos") || (automatic && PianoPrevious(e))) return PICKER_BOOT_MACOS;
    return PICKER_NO_ACTION;
}

#define PIANO_NOT_STARTED "the chosen entry came back"

/* The line of the start menu for a notice of the boot policy (BootHandoff.h). */
static inline enum picker_notice PianoNotice(const char *notice)
{
    static const struct { const char *text; enum picker_notice line; } lines[] = {
        {"macOS failed twice in a row; Install and update selected", PICKER_NOTICE_MACOS_INSTALL},
        {"macOS failed twice in a row; automatic boot paused", PICKER_NOTICE_MACOS_PAUSED},
        {"macOS failed twice; loading previous macOS", PICKER_NOTICE_MACOS_PREVIOUS},
        {"Linux failed twice in a row; automatic boot paused", PICKER_NOTICE_UBUNTU_PAUSED},
        {"Requested system is not installed", PICKER_NOTICE_NOT_INSTALLED},
        {"One-shot request could not be cleared", PICKER_NOTICE_REQUEST},
        {"Fastboot request failed", PICKER_NOTICE_FASTBOOT}
    };
    if (!notice) return PICKER_NOTICE_NONE;
    for (unsigned i = 0; i < sizeof lines / sizeof lines[0]; ++i)
        if (bh_str_eq(notice, lines[i].text)) return lines[i].line;
    return PICKER_NOTICE_NOT_STARTED;
}

/* Probe each concrete entry once. A bare GPT label or path is insufficient.
 * Keep the existing EFI GRUB/shim route, which has its own boot config. */
static inline int PianoEntryPresent(const UNIXNU_ENTRY *e, struct boot_os_probe *probe, int ram)
{
    if (e->Type == UniXNUEntryAction) return 1;
    if (e->Type == UniXNUEntryXnu) {
        if (!uefi_picker_has_macos(e->Volume, e->Path) ||
            (e->Initrd && !uefi_picker_has_file(e->Volume, e->Initrd))) return 0;
        if (PianoPrevious(e)) {
            if (ram || !PianoHasTrustCache(e->Volume, e->Path)) return 0;
            probe->has_macos_prev = 1;
        }
        else if (ram) probe->has_macos_ram = 1;
        else if (bh_str_eq(PianoPolicyId(e), "macos")) probe->has_macos_bin = 1;
        return 1;
    }
    if (!PianoUbuntu(e) && !PianoMaintenance(e)) return 1;
    if (!uefi_picker_has_file(e->Volume, e->Path)) return 0;
    if (e->Type == UniXNUEntryLinux &&
        ((e->Initrd && !uefi_picker_has_file(e->Volume, e->Initrd)) ||
         (e->Dtb && !uefi_picker_has_file(e->Volume, e->Dtb)) ||
         (e->ArgsFile && !uefi_picker_has_file(e->Volume, e->ArgsFile)))) return 0;
    if (PianoMaintenance(e)) return 1;
    if (ram) return 0;
    if (e->Type == UniXNUEntryLinux &&
        (!e->Initrd || !e->Dtb || (!e->ArgsFile && (!e->Args || !*e->Args)))) return 0;
    probe->has_linux_part = probe->has_linux_kernel = probe->has_linux_initrd =
        probe->has_linux_dtb = probe->has_linux_cmdline = 1;
    return 1;
}

static inline int PianoKeepAction(const UNIXNU_ENTRY *e, const struct piano_session *s)
{
    if (e->Type != UniXNUEntryAction) return 1;
    unsigned id;
    switch (e->Action) {
    case UniXNUActionAndroid: case UniXNUActionAndroidDefault: id = STAGE0_ID_ANDROID; break;
    case UniXNUActionUbuntu: case UniXNUActionUbuntuDefault: id = STAGE0_ID_LINUX; break;
    case UniXNUActionMacosDefault: id = STAGE0_ID_MACOS; break;
    default: return 1;
    }
    return !s->temporary && stage0_os_installed(s->installed, id);
}

struct piano_menu {
    struct piano_session session;
    struct piano_inventory inventory;
    UNIXNU_ENTRY *previous;
    const char *notice;
    UINTN idle_seconds;
    INTN resume_seconds;
    int no_auto;
};

static inline int PianoDiscover(struct piano_menu *m, UNIXNU_CONFIG *c, int ram,
                                volatile void *page, const struct boot_guard_io *io)
{
    struct boot_os_probe p = {0};
    UINTN count = 0, def = 0;
    int staged_linux = 0;
    m->previous = NULL;
    m->notice = NULL;
    m->resume_seconds = c->Timeout;
    m->idle_seconds = c->FallbackTimeout ? c->FallbackTimeout : 15 /* menu/config.py */;
    for (UINTN i = 0; i < c->EntryCount; ++i) {
        UNIXNU_ENTRY *e = &c->Entries[i];
        // Installed 27.3 menus also use an XNU reset helper named
        // fastboot. Resolve it to the board action before probing any files.
        if (e->Type == UniXNUEntryXnu && bh_str_eq(e->Id, "fastboot")) {
            e->Type = UniXNUEntryAction;
            e->Action = UniXNUActionFastboot;
        }
        if ((ram && e->Type != UniXNUEntryAction && e->Volume != c->Volume) ||
            !PianoEntryPresent(e, &p, ram)) continue;
        if (PianoUbuntu(e) && bh_str_eq(e->Id, "linux")) staged_linux = 1;
        if (i == c->DefaultIndex) def = count;
        c->Entries[count++] = *e;
    }
    int rc = piano_session_begin(&m->session, ram, page, io, &p);
    m->inventory.installed = m->session.installed;
    m->inventory.temporary = ram;
    c->EntryCount = c->DefaultIndex = 0;
    for (UINTN i = 0; i < count; ++i) {
        UNIXNU_ENTRY *e = &c->Entries[i];
        // An offline upgrade publishes the new kernel and cmdline together.
        // It supersedes the ESP's inline Ubuntu set, never a second tile.
        if (staged_linux && PianoUbuntu(e) && bh_str_eq(e->Id, "ubuntu")) continue;
        if (!PianoKeepAction(e, &m->session)) continue;
        UINTN out = c->EntryCount++;
        if (def == i) c->DefaultIndex = out;
        c->Entries[out] = *e;
        c->Entries[out].PianoFailed = FALSE;
        if (PianoPrevious(e)) m->previous = &c->Entries[out];
    }
    return rc;
}

/* Whether E starts the previous macOS: its own entry does, and the macOS entry too while the guard says so. */
static inline int PianoStartsPrevious(const struct piano_menu *m, const UNIXNU_ENTRY *e)
{
    return PianoPrevious(e) || (bh_str_eq(PianoPolicyId(e), "macos") && piano_use_previous(&m->session));
}

static inline const char *PianoAutomaticId(const struct piano_menu *m, const UNIXNU_ENTRY *e)
{
    if (e->Confirm || e->PianoFailed) return "";
    if (!m->session.primary && e == m->previous) return "macos";
    return PianoPolicyId(e);
}

/* No arbitrary entry limit. Only the failed entry is excluded this pass. */
static inline UINTN PianoAuto(struct piano_menu *m, UNIXNU_CONFIG *c)
{
    for (UINTN n = 0; n <= c->EntryCount && c->EntryCount; ++n) {
        UINTN i = n ? n - 1 : c->DefaultIndex;
        const char *id = PianoAutomaticId(m, &c->Entries[i]);
        if (boot_entry_is_bootable_os(id, 0, 0, &m->session.guard, m->session.has_prev,
                                      m->session.installed)) return i;
    }
    return c->EntryCount;
}

static inline void PianoChoose(struct piano_menu *m, UNIXNU_CONFIG *c, const char **ids)
{
    for (UINTN i = 0; i < c->EntryCount; ++i) {
        UNIXNU_ENTRY *e = &c->Entries[i];
        ids[i] = !m->session.primary && e == m->previous ? "macos" : PianoPolicyId(e);
    }
    struct boot_menu_decision d = boot_apply_handoff_policy_ex(ids, (unsigned)c->EntryCount,
        (unsigned)c->DefaultIndex, (int)c->Timeout, &m->session.handoff, &m->session.guard,
        m->session.has_prev);
    c->DefaultIndex = d.default_index;
    // Piano encodes a persistent Ubuntu or Android preference in the same
    // target field as a one-shot. Only the latter requests immediate handoff.
    int preference = !m->session.handoff.request_target && d.menu_countdown_sec == 0;
    if (preference && m->session.handoff.target == STAGE0_ID_ANDROID) {
        // HyperOS cannot change the flag back: this menu is the only way to
        // another system, so a menu without a countdown still gets one.
        if (!c->Timeout) c->Timeout = PIANO_ANDROID_MENU_SECONDS;
    } else if (!(preference && m->session.handoff.target == STAGE0_ID_LINUX)) {
        c->Timeout = d.menu_countdown_sec;
    }
    if (d.notice) m->notice = d.notice;
    UINTN automatic = PianoAuto(m, c);
    m->no_auto = automatic == c->EntryCount;
    if (m->no_auto) c->Timeout = -1;
    else c->DefaultIndex = automatic;
}
#endif
