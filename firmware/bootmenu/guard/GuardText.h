/* SPDX-License-Identifier: BSD-2-Clause-Patent */

#include "GuardFont.h"
#define PIX(r,g,b) { (b), (g), (r), 0 }
STATIC struct { UINTN w, h; } mLay;
STATIC UINT8 mLang;
enum { C_BG, C_IDLE, C_SEL, C_BDR, C_BDR_SEL, C_WELL, C_FG, C_MUTED, C_AMBER };
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mPal[] = {
  PIX (0x0A, 0x0B, 0x0E), PIX (0x14, 0x16, 0x1B), PIX (0x20, 0x24, 0x2D),
  PIX (0x26, 0x2A, 0x33), PIX (0xE8, 0xEC, 0xF4), PIX (0x1B, 0x1E, 0x26),
  PIX (0xF2, 0xF4, 0xF8), PIX (0x8E, 0x94, 0xA0), PIX (0xF5, 0xB9, 0x71),
};
STATIC EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mBuf[PICKER_FONT_HEIGHT * PICKER_FONT_HEIGHT];

STATIC EFI_GRAPHICS_OUTPUT_BLT_PIXEL Blend2 (
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL Fg, EFI_GRAPHICS_OUTPUT_BLT_PIXEL Bg, UINT8 A)
{
  if (A == 0 || A >= 3)
    return (A == 0) ? Bg : Fg;
  return (EFI_GRAPHICS_OUTPUT_BLT_PIXEL){
    (UINT8)((Fg.Blue * A + Bg.Blue * (3 - A) + 1) / 3),
    (UINT8)((Fg.Green * A + Bg.Green * (3 - A) + 1) / 3),
    (UINT8)((Fg.Red * A + Bg.Red * (3 - A) + 1) / 3), 0
  };
}

STATIC VOID FillRect (EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop, UINTN X, UINTN Y, UINTN W, UINTN H,
                      EFI_GRAPHICS_OUTPUT_BLT_PIXEL C)
{
  if (X >= mLay.w || Y >= mLay.h || W == 0 || H == 0)
    return;
  W = (W > mLay.w - X) ? (mLay.w - X) : W;
  H = (H > mLay.h - Y) ? (mLay.h - Y) : H;
  Gop->Blt (Gop, &C, EfiBltVideoFill, 0, 0, X, Y, W, H, 0);
}

STATIC VOID BlitRle (EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop, UINTN X, UINTN Y, UINTN W, UINTN H,
                     CONST UINT8 *Rle, EFI_GRAPHICS_OUTPUT_BLT_PIXEL Fg, EFI_GRAPHICS_OUTPUT_BLT_PIXEL Bg)
{
  UINTN  Total = W * H;
  if (Total == 0 || Total > ARRAY_SIZE (mBuf) || X + W > mLay.w || Y + H > mLay.h)
    return;
  for (UINTN i = 0; i < Total; ) {
    UINT8                          b = *Rle++;
    UINTN                          n = (UINTN)(b >> 2) + 1U;
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL  c = Blend2 (Fg, Bg, b & 3U);
    while (n-- > 0 && i < Total)
      mBuf[i++] = c;
  }
  Gop->Blt (Gop, mBuf, EfiBltBufferToVideo, 0, 0, X, Y, W, H, W * sizeof (mBuf[0]));
}

STATIC CONST PICKER_GLYPH *FindGlyph (UINT16 Cp)
{
  UINTN  Lo = 0, Hi = PICKER_GLYPH_COUNT;
  while (Lo < Hi) {
    UINTN  Mid = Lo + (Hi - Lo) / 2;
    if (gPickerGlyphs[Mid].Cp == Cp)
      return &gPickerGlyphs[Mid];
    if (gPickerGlyphs[Mid].Cp < Cp)
      Lo = Mid + 1;
    else
      Hi = Mid;
  }
  return &gPickerGlyphs[0];
}

STATIC VOID DrawText (EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop, UINTN X, UINTN Y, UINTN MaxX, CONST CHAR16 *S,
                      EFI_GRAPHICS_OUTPUT_BLT_PIXEL Fg, EFI_GRAPHICS_OUTPUT_BLT_PIXEL Bg)
{
  for (; S != NULL && *S != 0; ++S) {
    CONST PICKER_GLYPH  *G = FindGlyph (*S);
    INTN                Gx = (INTN)X + G->Dx, Gy = (INTN)Y + G->Dy;
    if (G->W > 0 && G->H > 0 && Gx >= 0 && Gy >= 0 &&
        (UINTN)Gx + G->W <= MaxX && (UINTN)Gy + G->H <= mLay.h)
      BlitRle (Gop, (UINTN)Gx, (UINTN)Gy, G->W, G->H, &gPickerGlyphRle[G->Off], Fg, Bg);
    X += G->Adv;
  }
}

STATIC VOID DrawBand (EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop, UINTN Y, CONST CHAR16 *S,
                      EFI_GRAPHICS_OUTPUT_BLT_PIXEL Fg)
{
  FillRect (Gop, 0, Y, mLay.w, PICKER_FONT_HEIGHT + 8, mPal[C_BG]);
  if (S != NULL && *S != 0) {
    UINTN  W = 0;
    for (CONST CHAR16 *p = S; *p != 0; ++p)
      W += FindGlyph (*p)->Adv;
    DrawText (Gop, (W < mLay.w) ? (mLay.w - W) / 2 : 0, Y + 4, mLay.w, S, Fg, mPal[C_BG]);
  }
}

STATIC CONST CHAR16 *TrNotice (CONST CHAR16 *N)
{
  if (mLang != 0 && N != NULL)
    for (UINTN i = 0; i < PICKER_NOTICE_COUNT; ++i)
      if (StrCmp (N, gPickerNotices[i].En) == 0)
        return gPickerNotices[i].Zh;
  return N;
}

/* Reserve two existing font lines for the selection and the last notice.
 * Draw the translated strings with their own glyphs. Firmware's console
 * font may have no Chinese glyphs. Leave the Piano OS artwork intact. */
STATIC VOID PianoCaption(UNIXNU_UI *Ui, CONST UNIXNU_ENTRY *Entry, BOOLEAN Confirm)
{
    if (Ui->Mode != UniXNUUiGraphics || !Ui->Gop || !Ui->Gop->Blt) return;
    mLay.w = Ui->Gop->Mode->Info->HorizontalResolution;
    mLay.h = Ui->Gop->Mode->Info->VerticalResolution;
    UINTN line = PICKER_FONT_HEIGHT + 8;
    if (mLay.h < 2 * line) return;
    CONST CHAR16 *choice = Entry->Title;
    if (Confirm) choice = gPickerStr[mLang][PICKER_STR_CANCEL];
    else if (PianoMaintenance(Entry)) choice = gPickerStr[mLang][PICKER_STR_ENTRY_INSTALLER];
    else if (Entry->Type == UniXNUEntryAction) {
        if (Entry->Action == UniXNUActionLanguage) choice = gPickerStr[mLang][PICKER_STR_SELECT_OS];
        if (Entry->Action == UniXNUActionFastboot) choice = gPickerStr[mLang][PICKER_STR_ACT_FASTBOOT];
        if (Entry->Action == UniXNUActionReset) choice = gPickerStr[mLang][PICKER_STR_ACT_RESET];
        if (Entry->Action == UniXNUActionShutdown) choice = gPickerStr[mLang][PICKER_STR_ACT_SHUTDOWN];
    }
    CHAR16 label[160];
    UnicodeSPrint(label, sizeof(label), L"%s    [L] %s", choice, gPickerStr[mLang][PICKER_STR_LANG_LABEL]);
    DrawBand(Ui->Gop, 0, label, mPal[C_FG]);
    if (Ui->Notice[0])
        DrawBand(Ui->Gop, line, TrNotice(Ui->Notice), mPal[C_AMBER]);
}
