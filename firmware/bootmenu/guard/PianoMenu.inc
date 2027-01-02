/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The start menu over UniXNULib's entries: which entry a tile or an option starts, what starts by itself, and what the
 * user is told. It is the only menu of the firmware. Each way out of it is an entry to start, or EntryCount: nothing left
 * to start, and Main.c ends in PianoTerminal (fastboot with a cable, else power off). Included by Menu.c. */

/* No picture to draw on: the same wait, then the entry that starts by itself. */
STATIC
UINTN
PianoUnattended (
  IN UNIXNU_CONFIG  *Config,
  IN UINTN          Seconds
  )
{
  UINT64  Start = GetPerformanceCounter ();

  while (GetTimeInNanoSecond (GetPerformanceCounter () - Start) / PIANO_SECOND_NS < Seconds) {
    if (PianoMenuWait (PIANO_MENU_POLL_US) != EFI_SUCCESS) {
      break;
    }
  }
  return PianoIdleTarget (Config);
}

UINTN
UniXNUPickerMenuRun (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config,
  IN BOOLEAN        Countdown
  )
{
  UINTN               Targets[PICKER_RESTART + 1];
  unsigned            Bound     = 0;
  enum picker_item    Preferred = PICKER_OPTIONS;
  enum picker_action  Action    = PICKER_NO_ACTION;
  UINTN               Auto      = PianoIdleTarget (Config);
  BOOLEAN             Starts    = Auto < Config->EntryCount;
  UINTN               Default   = Starts ? Auto : Config->DefaultIndex;
  INTN                Seconds   = Countdown && Starts ? Config->Timeout : -1;
  UINTN               Resume    = PianoResumeSeconds ();
  EFI_STATUS          Status;

  /* Two entries for one place: the one that starts by itself has it, otherwise the first. */
  for (UINTN Index = 0; Index < Config->EntryCount; ++Index) {
    Action = PianoPickerAction (&Config->Entries[Index], Index == Default);
    if (Action != PICKER_NO_ACTION && (!(Bound & (1u << Action)) || Index == Default)) {
      Targets[Action] = Index;
      Bound          |= 1u << Action;
      if (Index == Default) {
        Preferred = Action == PICKER_INSTALL ? PICKER_INSTALLER :
                    Action <= PICKER_BOOT_WINDOWS ? (enum picker_item)(Action - PICKER_BOOT_MACOS) : PICKER_OPTIONS;
      }
    }
  }

  /* The selector consumed a once-maintenance request (the updater's restart). Its entry starts on the first pass only: the
   * record stays fresh when the image comes back to the menu. */
  if (Countdown && (Bound & (1u << PICKER_INSTALL))) {
    volatile UINT64  *Record = (volatile UINT64 *)(UINTN)UEFI_PICKER_RECORD_ADDRESS;
    UINT64           Fields[UEFI_PICKER_RECORD_FIELDS];
    UINT8            Live = 0;
    BOOLEAN          Read = PianoBootFlagRead (&Live) == EFI_SUCCESS;

    for (UINTN Field = 0; Field < UEFI_PICKER_RECORD_FIELDS; ++Field) {
      Fields[Field] = Record[Field];
    }
    if (uefi_picker_record_wants_maint (Fields, sizeof (Fields), Live, Read)) {
      UniXNULog ("picker: once-maintenance, starting %a", Config->Entries[Targets[PICKER_INSTALL]].Id);
      return Targets[PICKER_INSTALL];
    }
  }

  if (Seconds == 0) {
    return Auto;
  }
  if (Ui->Mode != UniXNUUiGraphics) {
    return PianoUnattended (Config, Seconds > 0 ? (UINTN)Seconds : PianoIdleSeconds ());
  }
  if (!BeginPickerPogo (Config->Volume)) {
    return Config->EntryCount;
  }

  /* Without a key or a touch for a while the menu goes back to how it opened and counts down to Auto: a tablet left alone
   * must not run its battery empty here. A menu set to have no countdown still shows one then. */
  uefi_picker_set_idle (PianoIdleSeconds (),
                        Starts ? 1000 * (UINT32)(Resume ? MIN (Resume, PICKER_MAX_COUNTDOWN_MS / 1000) : PIANO_ANDROID_MENU_SECONDS) : 0);
  uefi_picker_set_notice (PianoMenuNotice (Config));
  uefi_picker_set_version (PICKER_VERSION_INSTALLER, (Bound & (1u << PICKER_INSTALL)) ? Config->Entries[Targets[PICKER_INSTALL]].Path : 0);
  uefi_picker_set_version (PICKER_VERSION_MACOS, 0);
  uefi_picker_set_version (PICKER_VERSION_FAILED, 0);
  if (Bound & (1u << PICKER_BOOT_MACOS)) {
    CONST UNIXNU_ENTRY  *Entry    = &Config->Entries[Targets[PICKER_BOOT_MACOS]];
    CONST UNIXNU_ENTRY  *Starting = PianoStarting (Entry);

    uefi_picker_set_version (PICKER_VERSION_MACOS, Starting->Path);
    if (Starting != Entry) {
      uefi_picker_set_version (PICKER_VERSION_FAILED, Entry->Path);
    }
  }
  UniXNULog ("picker: detected OS mask 0x%x", (Bound >> PICKER_BOOT_MACOS) & PICKER_AVAIL_ALL);
#ifdef PICKER_PRIVATE_SPRITES
  UniXNULog ("picker: private sprites");
#else
  UniXNULog ("picker: bundled sprites");
#endif
  Status = uefi_picker_run_with_sm8750 (
             Ui->Gop,
             Preferred,
             (Bound >> PICKER_BOOT_MACOS) & PICKER_AVAIL_ALL,
             Bound & PICKER_ALL_OPTIONS,
             (UINT32)(Seconds > 0 ? MIN (Seconds, PICKER_MAX_COUNTDOWN_MS / 1000) * 1000 : 0),
             &Action,
             mPogoActive ? &mPogoSession.backend : NULL
             );
  RecordMenuInput ();
  mPogoActive = FALSE;
  if (UniXNUPogoFailed ()) {
    PogoLogStopTerms (FALSE);
    UniXNULog ("picker: pogo teardown failed; nothing starts");
    return Config->EntryCount;
  }
  if (mPogoSession.backend.degraded) {
    PogoLogStopTerms (TRUE);    // contained but not fully verified (soft terms only): the start goes on
  }

  if (Status == EFI_SUCCESS && (Bound & (1u << Action))) {
    return Targets[Action];
  }
  if (Status == EFI_TIMEOUT) {
    return Config->EntryCount;
  }
  UniXNULog ("picker: no menu (%r)", Status);
  return PianoUnattended (Config, PianoIdleSeconds ());
}
