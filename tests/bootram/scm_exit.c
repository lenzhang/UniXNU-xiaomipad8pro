// SPDX-License-Identifier: BSD-2-Clause-Patent
// firmware/memory/PianoScmExit.h over a model of UEFI's events and of ScmDxeCompat: its function may run once per start, at
// TPL_CALLBACK at most, while boot services are there, and only when macOS really starts.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t UINT32;
typedef uintptr_t UINTN;
typedef UINTN EFI_STATUS, EFI_TPL;
typedef void *EFI_EVENT;
typedef struct { int id; } EFI_GUID;
#define VOID void
#define STATIC static
#define IN
#define EFIAPI
#define ERR(n) (((UINTN)1 << 63) | (n))
#define EFI_ERROR(s) ((intptr_t)(s) < 0)
#define EFI_SUCCESS 0
#define EFI_OUT_OF_RESOURCES ERR(9)
#define EFI_NOT_FOUND ERR(14)
#define EFI_NOT_STARTED ERR(19)
#define EVT_NOTIFY_SIGNAL 0x200u
#define TPL_CALLBACK 8

typedef struct QCOM_SCM_PROTOCOL QCOM_SCM_PROTOCOL;
struct QCOM_SCM_PROTOCOL { EFI_STATUS (*ScmExitBootServicesHandler)(QCOM_SCM_PROTOCOL *); };
static EFI_GUID gQcomScmProtocolGuid = {1}, gEfiEventExitBootServicesGuid = {2};
typedef void (*NOTIFY)(EFI_EVENT, void *);

static struct {
  int listeners, calls, no_protocol, no_event, live, tpl;
  EFI_STATUS answer;
  NOTIFY notify;
  void *context;
} world;

static EFI_STATUS release(QCOM_SCM_PROTOCOL *self) {
  assert(self && world.live && world.tpl <= TPL_CALLBACK);
  assert(++world.calls == 1);   // a second call would use what the first one freed
  world.listeners = 0;
  return world.answer;
}
static QCOM_SCM_PROTOCOL scm = {release};

static EFI_STATUS locate(EFI_GUID *guid, void *reg, void **out) {
  assert(guid == &gQcomScmProtocolGuid && !reg);
  if (world.no_protocol) { return EFI_NOT_FOUND; }   // *out stays as it was
  *out = &scm;
  return EFI_SUCCESS;
}
static EFI_STATUS create(UINT32 type, EFI_TPL tpl, NOTIFY notify, void *context, EFI_GUID *group, EFI_EVENT *event) {
  assert(type == EVT_NOTIFY_SIGNAL && group == &gEfiEventExitBootServicesGuid && !world.notify);
  if (world.no_event) { return EFI_OUT_OF_RESOURCES; }
  world.notify = notify, world.context = context, world.tpl = (int)tpl;
  *event = &world;
  return EFI_SUCCESS;
}
static EFI_STATUS close_event(EFI_EVENT event) {
  assert(event == &world && world.notify);
  world.notify = NULL;
  return EFI_SUCCESS;
}
static struct {
  EFI_STATUS (*LocateProtocol)(EFI_GUID *, void *, void **);
  EFI_STATUS (*CreateEventEx)(UINT32, EFI_TPL, NOTIFY, void *, EFI_GUID *, EFI_EVENT *);
  EFI_STATUS (*CloseEvent)(EFI_EVENT);
} services = {locate, create, close_event}, *gBS = &services;

#include "../../firmware/memory/PianoScmExit.h"

static void start(void) {
  memset(&world, 0, sizeof world);
  world.listeners = 2, world.live = 1;
  mPianoScmExitEvent = NULL, mPianoScmExit = NULL, mPianoScmExitStatus = EFI_NOT_STARTED;
}
// ExitBootServices with a stale map key returns before it signals anything (DxeMain.c).
static void exit_boot_services(int stale) {
  if (stale) { return; }
  if (world.notify) { world.notify(&world, world.context); }
  world.live = 0;
}

int main(void) {
  start();                                       // macOS, the first map key is stale
  PianoScmExitArm();
  PianoScmExitArm();
  assert(world.listeners == 2 && !world.calls && mPianoScmExitStatus == EFI_NOT_STARTED);
  exit_boot_services(1);
  assert(!world.calls);
  exit_boot_services(0);
  assert(!world.listeners && world.calls == 1 && mPianoScmExitStatus == EFI_SUCCESS);

  start();                                       // the answer of the call is kept for the log
  world.answer = ERR(7);
  PianoScmExitArm();
  exit_boot_services(0);
  assert(world.calls == 1 && mPianoScmExitStatus == ERR(7));

  start();                                       // refused start of macOS, then Android, which calls the function itself
  PianoScmExitArm();
  PianoScmExitDisarm();
  scm.ScmExitBootServicesHandler(&scm);
  exit_boot_services(0);
  assert(world.calls == 1);

  start();                                       // refused before it was armed, then a second try
  PianoScmExitDisarm();
  PianoScmExitArm();
  PianoScmExitDisarm();
  PianoScmExitArm();
  exit_boot_services(0);
  assert(world.calls == 1 && !world.listeners);

  start();                                       // no protocol, or no event: macOS starts all the same, the log says why
  world.no_protocol = 1;
  PianoScmExitArm();
  exit_boot_services(0);
  assert(!world.calls && mPianoScmExitStatus == EFI_NOT_FOUND);
  start();
  world.no_event = 1;
  PianoScmExitArm();
  exit_boot_services(0);
  PianoScmExitDisarm();
  assert(!world.calls && mPianoScmExitStatus == EFI_OUT_OF_RESOURCES);
  puts("PASS: TrustZone lets go of UEFI's listeners once, and only when macOS starts");
  return 0;
}
