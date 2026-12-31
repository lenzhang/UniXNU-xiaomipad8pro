// SPDX-License-Identifier: BSD-2-Clause-Patent
// TrustZone lets go of UEFI's listeners when macOS starts.
//
// Qualcomm's UFSDxe registers two listeners with QTEE at every start: 0x2000 (RPMB) and 0x2001 (GPT), each with a shared buffer in
// boot services memory. ScmDxeCompat has the function that takes them back (SMC 0x32000202 for each), but ties it to an event group
// of Qualcomm's (c1e2200d-ef9d-448b-b646-cd6e5d2783e9) that nothing in this firmware signals. Without this file both stay
// registered under macOS: nobody else can serve 0x2000 (QTEE answers -99, busy), and QTEE keeps the address of memory that XNU uses.
//
// So call that function from ExitBootServices, as Mu-Silicium does since 44f6c98f76 ("Call SCM EBS Callback on EBS", 2026-11-08) and
// as AndroidBoot.c does before Android. It must run once only (it frees what it used), hence here, on the way to XNU, and not for
// every ExitBootServices: AndroidBoot has already made the call by then.
#ifndef PIANO_SCM_EXIT_H
#define PIANO_SCM_EXIT_H

STATIC EFI_EVENT          mPianoScmExitEvent;
STATIC QCOM_SCM_PROTOCOL  *mPianoScmExit;
STATIC EFI_STATUS         mPianoScmExitStatus = EFI_NOT_STARTED;   // for the log, after ExitBootServices

STATIC
VOID
EFIAPI
PianoScmExitNotify (IN EFI_EVENT Event, IN VOID *Context)
{
  QCOM_SCM_PROTOCOL *Scm = mPianoScmExit;
  (VOID)Event; (VOID)Context;
  if (Scm == NULL) { return; }
  mPianoScmExit = NULL;
  mPianoScmExitStatus = Scm->ScmExitBootServicesHandler (Scm);
}

// Before the memory map for ExitBootServices is taken. No boot fails for this: without it macOS lacks the keyboard cover's token.
STATIC
VOID
PianoScmExitArm (VOID)
{
  if (mPianoScmExitEvent != NULL) { return; }
  mPianoScmExitStatus = gBS->LocateProtocol (&gQcomScmProtocolGuid, NULL, (VOID **)&mPianoScmExit);
  if (EFI_ERROR (mPianoScmExitStatus)) { mPianoScmExit = NULL; return; }
  // The function raises to TPL_CALLBACK itself, so the notification may not run above it.
  mPianoScmExitStatus = gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, PianoScmExitNotify, NULL,
                                            &gEfiEventExitBootServicesGuid, &mPianoScmExitEvent);
  if (EFI_ERROR (mPianoScmExitStatus)) { mPianoScmExit = NULL; mPianoScmExitEvent = NULL; return; }
  mPianoScmExitStatus = EFI_NOT_STARTED;
}

// The boot was refused and the menu goes on: Android may be started next, with its own call.
STATIC
VOID
PianoScmExitDisarm (VOID)
{
  if (mPianoScmExitEvent != NULL) { gBS->CloseEvent (mPianoScmExitEvent); }
  mPianoScmExitEvent = NULL;
  mPianoScmExit = NULL;
}

#endif
