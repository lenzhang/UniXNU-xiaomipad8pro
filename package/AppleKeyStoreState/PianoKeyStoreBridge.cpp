// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano kernel bridge for AppleKeyStoreState:
//   - inert by default (piano-aks=1 opts in before publishing AppleKeyStore)
//   - keys software wrapping with /chosen/unique-chip-id
//   - exports read-only runtime sysctl machdep.piano_aks_diag when enabled
#include "PianoKeyStorePolicy.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <string.h>

SYSCTL_DECL(_machdep);

extern "C" {
bool native_aks_state_enabled(void);
uint32_t native_aks_lock_state(void);
}

namespace {

volatile uint32_t gAksRefusedOpens = 0;
volatile uint32_t gAksOpens = 0;
volatile uint32_t gAksCalls = 0;
volatile uint32_t gAksLastSel = 0;
volatile int32_t gAksLastRc = 0;

static struct sysctl_oid gAksDiagOid;
static volatile uint32_t gAksDiagRegistered = 0;

int aksDiagSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char text[pianoaks::kAksDiagCapacity];
  const size_t length = pianoaks::formatAksDiag(
      native_aks_state_enabled(),
      native_aks_lock_state(),
      __atomic_load_n(&gAksOpens, __ATOMIC_RELAXED),
      __atomic_load_n(&gAksCalls, __ATOMIC_RELAXED),
      __atomic_load_n(&gAksRefusedOpens, __ATOMIC_RELAXED),
      __atomic_load_n(&gAksLastSel, __ATOMIC_RELAXED),
      __atomic_load_n(&gAksLastRc, __ATOMIC_RELAXED),
      text, sizeof(text));
  return SYSCTL_OUT(req, text, length + 1);
}

void registerAksDiagSysctl()
{
  if (__atomic_exchange_n(&gAksDiagRegistered, 1u, __ATOMIC_ACQ_REL) != 0u) return;
  bzero(&gAksDiagOid, sizeof(gAksDiagOid));
  gAksDiagOid.oid_parent = &sysctl__machdep_children;
  gAksDiagOid.oid_number = OID_AUTO;
  gAksDiagOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gAksDiagOid.oid_name = "piano_aks_diag";
  gAksDiagOid.oid_handler = aksDiagSysctl;
  gAksDiagOid.oid_fmt = "A";
  gAksDiagOid.oid_descr = "AppleKeyStoreState counters and last selector result";
  gAksDiagOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gAksDiagOid);
}

}  // namespace

extern "C" {

bool native_aks_state_enabled(void)
{
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  if (v < 0) {
    uint32_t arg = 0;
    v = (PE_parse_boot_argn("piano-aks", &arg, sizeof(arg)) && arg == 1u) ? 1 : 0;
    __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
  }
  return v == 1;
}

bool native_aks_publish_enabled(void)
{
  if (!native_aks_state_enabled()) return false;
  registerAksDiagSysctl();
  static volatile uint32_t logged = 0;
  if (__atomic_exchange_n(&logged, 1u, __ATOMIC_RELAXED) == 0u) {
    IOLog("AppleKeyStoreState: AppleKeyStore enabled via piano-aks=1 (software wrapping, lock_state=%u)\n",
          native_aks_lock_state());
  }
  return true;
}

uint32_t native_aks_lock_state(void)
{
  static int cached = -1;
  int v = __atomic_load_n(&cached, __ATOMIC_RELAXED);
  if (v < 0) {
    uint32_t arg = 0;
    if (!PE_parse_boot_argn("piano-aks-sls", &arg, sizeof(arg))) arg = 0;
    v = static_cast<int>(pianoaks::clampLockState(arg));
    __atomic_store_n(&cached, v, __ATOMIC_RELAXED);
  }
  return static_cast<uint32_t>(v);
}

void native_keyevents_open_refused(void)
{
  __atomic_fetch_add(&gAksRefusedOpens, 1u, __ATOMIC_RELAXED);
}

void native_aks_opened(void)
{
  __atomic_fetch_add(&gAksOpens, 1u, __ATOMIC_RELAXED);
}

void native_aks_call(uint32_t selector, int32_t result)
{
  __atomic_fetch_add(&gAksCalls, 1u, __ATOMIC_RELAXED);
  __atomic_store_n(&gAksLastSel, selector, __ATOMIC_RELAXED);
  __atomic_store_n(&gAksLastRc, result, __ATOMIC_RELAXED);
}

size_t native_aks_device_id(uint8_t *out, size_t capacity)
{
  if (!out || capacity < pianoaks::kMinDeviceIdBytes) return 0;
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
  size_t len = 0;
  if (id) {
    const size_t rawLen = id->getLength();
    const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
    if (rawLen <= capacity && pianoaks::isValidDeviceId(bytes, rawLen)) {
      memcpy(out, bytes, rawLen);
      len = rawLen;
    }
  }
  if (chosen) chosen->release();
  return len;
}

}
