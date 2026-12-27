// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
// PianoXhciHost: the smallest subclass of this kernel collection's generic Apple xHCI driver that a Qualcomm DWC3 controller needs
// (path **A2** of docs/drivers/usb-host.md §5.4; the owner approved the binary analysis behind it on 2026-11-14). It adds no
// instance field and exactly five behavioural overrides of the 427 virtual slots:
//
//   slot 260  the highest power state a power domain allows: off, once, when the domain comes back from a system sleep. The
//             controller's saved state does not survive one (the event ring's restored write pointer has a wrong upper half),
//             and this is how AppleUSBXHCIPCI starts a controller afresh that cannot sleep: the slots of the old session are
//             discarded, reset() follows, and the ports enumerate their devices again. From yzddmr6/onepluspad-2pro-macos
//             4a07c1b1899f38cb93f9311ac9164a3a344c4fc9 (BSD-2-Clause-Patent; UPSTREAM), as is interruptsOn() below.
//   slot 292  the desired/default power state: always on (3) for a bounded host session. Once the root ports exist, Apple's family
//             leaves the controller's power to them, and an idle port would let it fall to off; what wakes it on Apple's hardware
//             is the Type-C transport's cable report, which this provider does not have. Our role manager only creates this
//             controller while a peripheral is on the cable (docs/drivers/usb-host.md §6.1).
//   slot 395  the primary interrupt: the original, then the isochronous drain. Only interrupter 0 is wired on this SoC, so the
//             isochronous transfer events arrive there (xhci-abi.py route-ir0), and the original primary handler only marks their
//             requests complete. Adapted from yzddmr6/onepluspad-2pro-macos 8a23d1c1 (BSD-2-Clause-Patent; UPSTREAM).
//   slot 419  the 64-bit register read: two 32-bit loads, low half first.
//   slot 421  the 64-bit register write: the high half first, then the low half, each followed by a store barrier - Linux's
//             `write-64-hi-lo-quirk`, which every DWC3 host carries. The base class of this collection reaches a **4-byte** write
//             helper for 64-bit registers (private evidence notes §1), so a ring above 4 GiB would be latched
//             with half an address without this override; the read/modify/write accessors dispatch through slots 419 and 421, so
//             they are fixed by the same two.
//
// Everything else - the register window, the interrupt, the DWC3 role switch, the PHY, VBUS, clocks, the SMMU route and the
// halted/reset controller Apple's start() finds - stays outside this class, in PianoUsbHost's nub and host switch. Apple's generic
// ARM layer (AppleUSBXHCIARM) and its SoC leaves are deliberately **not** the base class: they want AppleARMIODevice resources,
// Apple's Type-C PHY, mapper and clock sessions, and they do not override the 64-bit accessors anyway.
//
// Sleep: the class has no power registration of its own; Apple's family has one, below PianoUsbHostNub. The session lasts through a
// system sleep and slot 260 starts the controller afresh after it.
//
// The base-class declarations come from OriginalUsbXhciABI.h, generated at build time by tooling/k27/xhci-abi.py from
// data/usb-xhci/abi-26C5035r-mac17j.json (slot numbers, PAC diversities and names; no Apple code). The build refuses to link
// unless the collection is the one that data file was made from and the compiled vtable is slot for slot the original's with only
// these five entries ours (tooling/k27/build-native-piano-xhcihost.sh).
//
// Linked only with PIANO_USBHOST_A2=1 (tooling/k27/build-native-image.sh); it matches nothing until PianoUsbHost makes
// the nub, because its only personality's provider class is PianoUsbHostNub.
#include "OriginalUsbXhciABI.h"
#include "Reg64.h"
#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>

namespace {

// The register file behind the 64-bit accessors. The collection's own signature takes the base as an integer
// (`regRead64(unsigned long long, unsigned int)`), which arrives in the same register as a pointer; it is **inferred** - from
// QcomDwc3 doing exactly this on the same class, and from the 32-bit accessors next to it - that the value is the mapped virtual
// address of the controller's register window. The first eight accesses of each kind log that base, so the first tablet log says
// whether the assumption holds (an implausible value, or a fault at the first access, means it does not).
struct Window {
  volatile uint32_t *at;
  uint32_t load(uint64_t offset) { return at[offset / 4]; }
  void store(uint64_t offset, uint32_t value) { at[offset / 4] = value; }
  void barrier() { __asm__ volatile("dmb ishst" ::: "memory"); }
};

// Evidence for the first tablet boot at no cost in the steady state: the first few accesses of each kind only. Those are the ones
// that matter (the rings are programmed once: DCBAAP, CRCR, ERSTBA, ERDP, in Apple's start() on its work loop). Start may make
// fewer than eight of a kind, so an access is logged only with interrupts unmasked (interruptsOn below); later accesses (an ERDP
// update per event batch) log nothing. The totals go out in the module's stop line.
uint64_t gReads, gWrites;
constexpr uint64_t kLogFirst = 8;

// Never with interrupts masked: Apple's interrupt filter reaches these accessors in primary interrupt context (and from the nub's
// poll thread with interrupts off), where IOLog must not run. DAIF.I read directly: this kext imports no machine routine.
bool interruptsOn()
{
  uint64_t daif;
  __asm__ volatile("mrs %0, daif" : "=r"(daif));
  return !(daif & (1u << 7));
}
bool logging(uint64_t count) { return count <= kLogFirst && interruptsOn(); }

}   // namespace

class PianoXhciHost : public AppleUSBXHCI {
  OSDeclareDefaultStructors(PianoXhciHost)

public:
  // Slot 260: a controller still in its sleep state (1) while the domain has power again has lost its state.
  unsigned long maxCapabilityForDomainState(IOPMPowerFlags domain) override
  {
    if ((domain & kIOPMPowerOn) && getPowerState() == 1) return 0;
    return AppleUSBXHCI::maxCapabilityForDomainState(domain);
  }

  // Slot 292: the power state this controller asks for while it exists.
  uint32_t XHCI_DESIRED_POWER() override { return 3; }

  // Slot 395, on the controller's work loop with its gate closed: isochronousInterrupt hands completed isochronous requests back
  // once bit 0 asks for it. On a Mac interrupter 2's filter asks; here their events come in on interrupter 0.
  void XHCI_PRIMARY_INTERRUPT(IOInterruptEventSource *source, int count) override
  {
    AppleUSBXHCI::XHCI_PRIMARY_INTERRUPT(source, count);
    OSBitOrAtomic(1, isochronousWork());
    isochronousInterrupt(nullptr, 0);
  }

  // Slot 419: a 64-bit register as two 32-bit loads, low half first.
  uint64_t XHCI_READ64(void *base, uint32_t offset) override
  {
    Window w = {static_cast<volatile uint32_t *>(base)};
    const uint64_t value = pianoxhci::read64(w, offset);
    const uint64_t count = ++gReads;
    if (logging(count))
      IOLog("PianoXhciHost: read64 #%llu base %#llx +%#x = %#llx (low %#x, high %#x)\n", (unsigned long long)count,
            (unsigned long long)base, offset, (unsigned long long)value, uint32_t(value), uint32_t(value >> 32));
    return value;
  }

  // Slot 421: a 64-bit register as two 32-bit stores, the high half first (the DWC3 write-64-hi-lo quirk).
  void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override
  {
    Window w = {static_cast<volatile uint32_t *>(base)};
    pianoxhci::write64(w, offset, value);
    const uint64_t count = ++gWrites;
    if (logging(count))
      IOLog("PianoXhciHost: write64 #%llu base %#llx +%#x = %#llx (high %#x first, then low %#x)\n", (unsigned long long)count,
            (unsigned long long)base, offset, (unsigned long long)value, uint32_t(value >> 32), uint32_t(value));
  }
};
OSDefineMetaClassAndStructors(PianoXhciHost, AppleUSBXHCI)

extern "C" {

// The kext's module start/stop (tooling/k27/kext/PianoXhciHost.json). Nothing is driven from here: the class starts through IOKit
// matching on PianoUsbHost's nub. The line is the boot-time evidence that the A2 subclass is in this collection and that its
// instance size is the original's (a size the static_assert of the generated header already proved at compile time).
kern_return_t piano_xhcihost_start(kmod_info_t *, void *)
{
  IOLog("PianoXhciHost: linked (AppleUSBXHCI subclass, 5 overrides: power after a sleep, desired power, primary interrupt, read64, write64; "
        "instance size %u bytes, the original's); it matches only PianoUsbHostNub\n", unsigned(sizeof(PianoXhciHost)));
  return KERN_SUCCESS;
}

kern_return_t piano_xhcihost_stop(kmod_info_t *, void *)
{
  IOLog("PianoXhciHost: stop (%llu read64, %llu write64)\n", (unsigned long long)gReads, (unsigned long long)gWrites);
  return KERN_SUCCESS;
}

}   // extern "C"
