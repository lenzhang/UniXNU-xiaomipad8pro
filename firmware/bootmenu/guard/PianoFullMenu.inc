/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Full list, tools and headless waits use the same monotonic deadline.
 * No timer event can keep a stalled loader alive. */
#include "PianoEntries.h"
#include "GuardText.h"

UINTN
UniXNUMenuRun (
  IN UNIXNU_UI *Ui,
  IN UNIXNU_CONFIG *Config,
  IN BOOLEAN Countdown
  )
{
  BOOLEAN OwnPogo = !mPogoActive;
  UINTN Selected = Config->DefaultIndex;
  UINTN Count = Config->EntryCount;
  UINTN Auto = mInToolsMenu ? 0 : PianoIdleTarget(Config);
  BOOLEAN Timing = !mInToolsMenu && Countdown && Config->Timeout >= 0 && Auto < Count;
  UINTN Seconds = Timing ? (UINTN)Config->Timeout : PianoIdleSeconds();
  UINT64 Start = GetPerformanceCounter();
  INTN Shown = -1;
  if (!Count) return 0;
  if (UniXNUPogoFailed() || (OwnPogo && !UniXNUToolsPreparePogo(Config->Volume))) {
    UniXNUPogoTeardownNotice(Ui->Notice, sizeof(Ui->Notice));
    return Count;
  }
  UniXNUUiDrawFrame(Ui, Config);
  for (;;) {
    UINT64 Now = GetPerformanceCounter();
    UINT64 Elapsed = GetTimeInNanoSecond(Now - Start) / PIANO_SECOND_NS;
    if (Elapsed >= Seconds) {
      if (!Timing && !mInToolsMenu && Auto < Count && PianoResumeSeconds()) {
        Selected = Auto;
        Timing = TRUE;
        Seconds = PianoResumeSeconds();
        Start = Now;
        Shown = -1;
        continue;
      }
      Selected = Auto;
      break;
    }
    if (Shown != (INTN)(Seconds - Elapsed)) {
      Shown = (INTN)(Seconds - Elapsed);
      UniXNUUiDrawEntry(Ui, Config, Selected, TRUE);
      DrawCountdown(Ui, Config, Shown * 1000, CountInputDevices() > 0 || mPogoActive);
      if (Ui->Notice[0]) UniXNUUiDrawStatus(Ui, 2, Ui->Notice);
      if (!mInToolsMenu) PianoCaption(Ui, &Config->Entries[Selected], FALSE);
    }
    EFI_INPUT_KEY Key;
    if (UniXNUToolsPollKey(&Key, NULL)) {
      unsigned Digit = 0;
      enum piano_tools_key Action = piano_tools_map_key(Key.ScanCode, Key.UnicodeChar, &Digit);
      UINTN Old = Selected;
      if (Key.UnicodeChar == L'l' || Key.UnicodeChar == L'L') mLang ^= 1;
      else if (Action == PIANO_TKEY_UP) Selected = (Selected + Count - 1) % Count;
      else if (Action == PIANO_TKEY_DOWN) Selected = (Selected + 1) % Count;
      else if (Action == PIANO_TKEY_HOME) Selected = 0;
      else if (Action == PIANO_TKEY_END) Selected = Count - 1;
      else if ((Action == PIANO_TKEY_DIGIT && Digit && Digit <= Count) || Action == PIANO_TKEY_SELECT) {
        if (Action == PIANO_TKEY_DIGIT) Selected = Digit - 1;
        if (mInToolsMenu || Config->Entries[Selected].Type != UniXNUEntryAction ||
            Config->Entries[Selected].Action != UniXNUActionLanguage) break;
        mLang ^= 1;
        Shown = -1;
      }
      else if (Action == PIANO_TKEY_BACK && mInToolsMenu) { Selected = 0; break; }
      if (Shown < 0 || Old != Selected || Action == PIANO_TKEY_BACK || Key.UnicodeChar == L'l' || Key.UnicodeChar == L'L') {
        UniXNUUiDrawEntry(Ui, Config, Old, FALSE);
        Start = Now;
        Timing = FALSE;
        Seconds = PianoIdleSeconds();
        Shown = -1;
      }
    }
    if (UniXNUPogoFailed() || PianoMenuWait(PIANO_MENU_POLL_US) != EFI_SUCCESS) {
      Selected = Auto;
      break;
    }
  }
  if (UniXNUPogoFailed() || (OwnPogo && !UniXNUToolsStopPogo())) {
    UniXNUPogoTeardownNotice(Ui->Notice, sizeof(Ui->Notice));
    return Count;
  }
  return Selected;
}
