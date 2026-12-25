/** @file
  Stage 0 Multi-Boot Guard DXE Driver for Xiaomi Pad 6 Pro (liuqin, SM8475).

  Installs a UNIXNU_MENU_PLUGIN_PROTOCOL instance for UniXNU's Tools menu:
    - Loads and self-heals the dual-copy 'LQBG' persistent record from UEFI
      Runtime Services NVRAM (LiuqinBootGuardA / LiuqinBootGuardB).
    - Renders the 4-target Stage 0 selector, A/B slot health, 3-strike
      counter, last-known-good target, and boot flags (Safe Mode, Verbose,
      platform-sleep=1, touch-fw=0|1) strictly inside Content via Gop->Blt
      (EfiBltVideoFill) and a self-contained 8x8 ASCII bitmap font.
    - Polls both EFI_ABSOLUTE_POINTER_PROTOCOL (touchscreen) and
      gST->ConIn->ReadKeyStroke (Volume Up/Down, Power/Enter, Esc, hotkeys),
      persists updated dual-copy 'LQBG' NVRAM records, updates the UniXNU
      status footer via DrawStatus, and returns cleanly with EFI_SUCCESS.

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#ifndef LIUQIN_BOOT_GUARD_EDK2
#define LIUQIN_BOOT_GUARD_EDK2  1
#endif

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Protocol/AbsolutePointer.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/UniXNUMenuPlugin.h>

#include "../../../liuqin_boot_guard.h"

#ifndef SCAN_SUSPEND
#define SCAN_SUSPEND  0x0102
#endif

#ifndef EFI_ABSP_TouchActive
#define EFI_ABSP_TouchActive  0x00000001u
#endif

#if defined (LIUQIN_DXE_HOST_TEST)
#define LQ_TESTABLE
#else
#define LQ_TESTABLE  STATIC
#endif

#define LIUQIN_BOOT_GUARD_VAR_ATTR \
  (EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS)

#define LIUQIN_POLL_INTERVAL_MS  50u
#define LIUQIN_FONT_WIDTH        8u
#define LIUQIN_FONT_HEIGHT       8u
#define LIUQIN_FONT_FIRST_ASCII  0x20u
#define LIUQIN_FONT_LAST_ASCII   0x7Eu
#define LIUQIN_PILL_COUNT        4u

#define LQ_PIXEL(r, g, b)  { (b), (g), (r), 0 }

//
// Vendor GUID for dual-copy persistent 'LQBG' NVRAM variables
// (L"LiuqinBootGuardA" and L"LiuqinBootGuardB").
//
extern EFI_GUID  gLiuqinBootGuardVarGuid;
EFI_GUID         gLiuqinBootGuardVarGuid = {
  0x4C514247, 0x6C69, 0x4755, { 0x8A, 0x31, 0x71, 0x69, 0x6E, 0x42, 0x47, 0x01 }
};

STATIC CHAR16  mBootGuardVarA[] = L"LiuqinBootGuardA";
STATIC CHAR16  mBootGuardVarB[] = L"LiuqinBootGuardB";

STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorBg      = LQ_PIXEL (0x0B, 0x0C, 0x0F);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorPanel   = LQ_PIXEL (0x14, 0x18, 0x21);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorCard    = LQ_PIXEL (0x17, 0x1A, 0x20);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorAccent  = LQ_PIXEL (0x2A, 0x5B, 0xD7);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorBadge   = LQ_PIXEL (0x26, 0x2A, 0x31);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorBadgeOn = LQ_PIXEL (0x1B, 0x44, 0xA6);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorRule    = LQ_PIXEL (0x2E, 0x34, 0x40);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorText    = LQ_PIXEL (0xF2, 0xF3, 0xF5);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorDim     = LQ_PIXEL (0x9A, 0xA2, 0xAE);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorMarker  = LQ_PIXEL (0xFF, 0xFF, 0xFF);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorOk      = LQ_PIXEL (0x2E, 0xCC, 0x71);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorWarn    = LQ_PIXEL (0xF5, 0xB0, 0x41);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorErr     = LQ_PIXEL (0xFF, 0x6B, 0x6B);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorPillOff = LQ_PIXEL (0x1E, 0x23, 0x2C);
STATIC CONST EFI_GRAPHICS_OUTPUT_BLT_PIXEL  mColorPillOn  = LQ_PIXEL (0x1D, 0x6F, 0x42);

typedef enum {
  LiuqinNvramFresh = 0,
  LiuqinNvramHealthy,
  LiuqinNvramRecoveredA,
  LiuqinNvramRecoveredB,
  LiuqinNvramCorruptReset
} LIUQIN_NVRAM_LOAD_STATE;

typedef struct {
  UINT32  X;
  UINT32  Y;
  UINT32  Width;
  UINT32  Height;
} LIUQIN_LOCAL_RECT;

//
// Self-contained 8x8 ASCII bitmap font (0x20..0x7E, MSB = leftmost pixel).
// Zero external font dependencies.
//
STATIC CONST UINT8  mFont8x8[95][LIUQIN_FONT_HEIGHT] = {
  { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, // ' ' 0x20
  { 0x18, 0x18, 0x18, 0x18, 0x18, 0x00, 0x18, 0x00 }, // '!' 0x21
  { 0x6C, 0x6C, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00 }, // '"' 0x22
  { 0x28, 0x7C, 0x28, 0x28, 0x7C, 0x28, 0x00, 0x00 }, // '#' 0x23
  { 0x18, 0x3E, 0x58, 0x3C, 0x1A, 0x7C, 0x18, 0x00 }, // '$' 0x24
  { 0x62, 0x64, 0x08, 0x10, 0x26, 0x46, 0x00, 0x00 }, // '%' 0x25
  { 0x38, 0x44, 0x38, 0x54, 0x48, 0x34, 0x00, 0x00 }, // '&' 0x26
  { 0x18, 0x18, 0x10, 0x00, 0x00, 0x00, 0x00, 0x00 }, // ''' 0x27
  { 0x0C, 0x18, 0x30, 0x30, 0x30, 0x18, 0x0C, 0x00 }, // '(' 0x28
  { 0x30, 0x18, 0x0C, 0x0C, 0x0C, 0x18, 0x30, 0x00 }, // ')' 0x29
  { 0x00, 0x24, 0x18, 0x7E, 0x18, 0x24, 0x00, 0x00 }, // '*' 0x2A
  { 0x00, 0x18, 0x18, 0x7E, 0x18, 0x18, 0x00, 0x00 }, // '+' 0x2B
  { 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x30 }, // ',' 0x2C
  { 0x00, 0x00, 0x00, 0x7E, 0x00, 0x00, 0x00, 0x00 }, // '-' 0x2D
  { 0x00, 0x00, 0x00, 0x00, 0x00, 0x18, 0x18, 0x00 }, // '.' 0x2E
  { 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x00, 0x00 }, // '/' 0x2F
  { 0x3C, 0x66, 0x6E, 0x76, 0x66, 0x66, 0x3C, 0x00 }, // '0' 0x30
  { 0x18, 0x38, 0x18, 0x18, 0x18, 0x18, 0x7E, 0x00 }, // '1' 0x31
  { 0x3C, 0x66, 0x06, 0x1C, 0x30, 0x60, 0x7E, 0x00 }, // '2' 0x32
  { 0x3C, 0x66, 0x06, 0x1C, 0x06, 0x66, 0x3C, 0x00 }, // '3' 0x33
  { 0x0C, 0x1C, 0x3C, 0x6C, 0x7E, 0x0C, 0x0C, 0x00 }, // '4' 0x34
  { 0x7E, 0x60, 0x7C, 0x06, 0x06, 0x66, 0x3C, 0x00 }, // '5' 0x35
  { 0x3C, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x3C, 0x00 }, // '6' 0x36
  { 0x7E, 0x06, 0x0C, 0x18, 0x30, 0x30, 0x30, 0x00 }, // '7' 0x37
  { 0x3C, 0x66, 0x66, 0x3C, 0x66, 0x66, 0x3C, 0x00 }, // '8' 0x38
  { 0x3C, 0x66, 0x66, 0x3E, 0x06, 0x0C, 0x38, 0x00 }, // '9' 0x39
  { 0x00, 0x18, 0x18, 0x00, 0x18, 0x18, 0x00, 0x00 }, // ':' 0x3A
  { 0x00, 0x18, 0x18, 0x00, 0x18, 0x18, 0x30, 0x00 }, // ';' 0x3B
  { 0x0C, 0x18, 0x30, 0x60, 0x30, 0x18, 0x0C, 0x00 }, // '<' 0x3C
  { 0x00, 0x00, 0x7E, 0x00, 0x7E, 0x00, 0x00, 0x00 }, // '=' 0x3D
  { 0x30, 0x18, 0x0C, 0x06, 0x0C, 0x18, 0x30, 0x00 }, // '>' 0x3E
  { 0x3C, 0x66, 0x06, 0x1C, 0x18, 0x00, 0x18, 0x00 }, // '?' 0x3F
  { 0x3C, 0x66, 0x6E, 0x6E, 0x60, 0x62, 0x3C, 0x00 }, // '@' 0x40
  { 0x18, 0x3C, 0x66, 0x66, 0x7E, 0x66, 0x66, 0x00 }, // 'A' 0x41
  { 0x7C, 0x66, 0x66, 0x7C, 0x66, 0x66, 0x7C, 0x00 }, // 'B' 0x42
  { 0x3C, 0x66, 0x60, 0x60, 0x60, 0x66, 0x3C, 0x00 }, // 'C' 0x43
  { 0x78, 0x6C, 0x66, 0x66, 0x66, 0x6C, 0x78, 0x00 }, // 'D' 0x44
  { 0x7E, 0x60, 0x60, 0x78, 0x60, 0x60, 0x7E, 0x00 }, // 'E' 0x45
  { 0x7E, 0x60, 0x60, 0x78, 0x60, 0x60, 0x60, 0x00 }, // 'F' 0x46
  { 0x3C, 0x66, 0x60, 0x6E, 0x66, 0x66, 0x3E, 0x00 }, // 'G' 0x47
  { 0x66, 0x66, 0x66, 0x7E, 0x66, 0x66, 0x66, 0x00 }, // 'H' 0x48
  { 0x3C, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3C, 0x00 }, // 'I' 0x49
  { 0x1E, 0x0C, 0x0C, 0x0C, 0x6C, 0x6C, 0x38, 0x00 }, // 'J' 0x4A
  { 0x66, 0x6C, 0x78, 0x70, 0x78, 0x6C, 0x66, 0x00 }, // 'K' 0x4B
  { 0x60, 0x60, 0x60, 0x60, 0x60, 0x60, 0x7E, 0x00 }, // 'L' 0x4C
  { 0x63, 0x77, 0x7F, 0x6B, 0x63, 0x63, 0x63, 0x00 }, // 'M' 0x4D
  { 0x66, 0x76, 0x7E, 0x7E, 0x6E, 0x66, 0x66, 0x00 }, // 'N' 0x4E
  { 0x3C, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00 }, // 'O' 0x4F
  { 0x7C, 0x66, 0x66, 0x7C, 0x60, 0x60, 0x60, 0x00 }, // 'P' 0x50
  { 0x3C, 0x66, 0x66, 0x66, 0x6A, 0x6C, 0x36, 0x00 }, // 'Q' 0x51
  { 0x7C, 0x66, 0x66, 0x7C, 0x6C, 0x66, 0x66, 0x00 }, // 'R' 0x52
  { 0x3C, 0x66, 0x60, 0x3C, 0x06, 0x66, 0x3C, 0x00 }, // 'S' 0x53
  { 0x7E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00 }, // 'T' 0x54
  { 0x66, 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x00 }, // 'U' 0x55
  { 0x66, 0x66, 0x66, 0x66, 0x66, 0x3C, 0x18, 0x00 }, // 'V' 0x56
  { 0x63, 0x63, 0x63, 0x6B, 0x7F, 0x77, 0x63, 0x00 }, // 'W' 0x57
  { 0x66, 0x66, 0x3C, 0x18, 0x3C, 0x66, 0x66, 0x00 }, // 'X' 0x58
  { 0x66, 0x66, 0x66, 0x3C, 0x18, 0x18, 0x18, 0x00 }, // 'Y' 0x59
  { 0x7E, 0x06, 0x0C, 0x18, 0x30, 0x60, 0x7E, 0x00 }, // 'Z' 0x5A
  { 0x3C, 0x30, 0x30, 0x30, 0x30, 0x30, 0x3C, 0x00 }, // '[' 0x5B
  { 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x00, 0x00 }, // '\' 0x5C
  { 0x3C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x3C, 0x00 }, // ']' 0x5D
  { 0x18, 0x3C, 0x66, 0x00, 0x00, 0x00, 0x00, 0x00 }, // '^' 0x5E
  { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7E }, // '_' 0x5F
  { 0x30, 0x18, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00 }, // '`' 0x60
  { 0x00, 0x00, 0x3C, 0x06, 0x3E, 0x66, 0x3E, 0x00 }, // 'a' 0x61
  { 0x60, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x7C, 0x00 }, // 'b' 0x62
  { 0x00, 0x00, 0x3C, 0x60, 0x60, 0x60, 0x3C, 0x00 }, // 'c' 0x63
  { 0x06, 0x06, 0x3E, 0x66, 0x66, 0x66, 0x3E, 0x00 }, // 'd' 0x64
  { 0x00, 0x00, 0x3C, 0x66, 0x7E, 0x60, 0x3C, 0x00 }, // 'e' 0x65
  { 0x1C, 0x30, 0x7C, 0x30, 0x30, 0x30, 0x30, 0x00 }, // 'f' 0x66
  { 0x00, 0x00, 0x3E, 0x66, 0x66, 0x3E, 0x06, 0x3C }, // 'g' 0x67
  { 0x60, 0x60, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x00 }, // 'h' 0x68
  { 0x18, 0x00, 0x38, 0x18, 0x18, 0x18, 0x3C, 0x00 }, // 'i' 0x69
  { 0x0C, 0x00, 0x1C, 0x0C, 0x0C, 0x0C, 0x6C, 0x38 }, // 'j' 0x6A
  { 0x60, 0x60, 0x66, 0x6C, 0x78, 0x6C, 0x66, 0x00 }, // 'k' 0x6B
  { 0x38, 0x18, 0x18, 0x18, 0x18, 0x18, 0x3C, 0x00 }, // 'l' 0x6C
  { 0x00, 0x00, 0x66, 0x7F, 0x7F, 0x6B, 0x63, 0x00 }, // 'm' 0x6D
  { 0x00, 0x00, 0x7C, 0x66, 0x66, 0x66, 0x66, 0x00 }, // 'n' 0x6E
  { 0x00, 0x00, 0x3C, 0x66, 0x66, 0x66, 0x3C, 0x00 }, // 'o' 0x6F
  { 0x00, 0x00, 0x7C, 0x66, 0x66, 0x7C, 0x60, 0x60 }, // 'p' 0x70
  { 0x00, 0x00, 0x3E, 0x66, 0x66, 0x3E, 0x06, 0x06 }, // 'q' 0x71
  { 0x00, 0x00, 0x5C, 0x66, 0x60, 0x60, 0x60, 0x00 }, // 'r' 0x72
  { 0x00, 0x00, 0x3E, 0x60, 0x3C, 0x06, 0x7C, 0x00 }, // 's' 0x73
  { 0x30, 0x30, 0x7C, 0x30, 0x30, 0x34, 0x18, 0x00 }, // 't' 0x74
  { 0x00, 0x00, 0x66, 0x66, 0x66, 0x66, 0x3E, 0x00 }, // 'u' 0x75
  { 0x00, 0x00, 0x66, 0x66, 0x66, 0x3C, 0x18, 0x00 }, // 'v' 0x76
  { 0x00, 0x00, 0x63, 0x6B, 0x7F, 0x7F, 0x36, 0x00 }, // 'w' 0x77
  { 0x00, 0x00, 0x66, 0x3C, 0x18, 0x3C, 0x66, 0x00 }, // 'x' 0x78
  { 0x00, 0x00, 0x66, 0x66, 0x66, 0x3E, 0x06, 0x3C }, // 'y' 0x79
  { 0x00, 0x00, 0x7E, 0x0C, 0x18, 0x30, 0x7E, 0x00 }, // 'z' 0x7A
  { 0x0E, 0x18, 0x18, 0x70, 0x18, 0x18, 0x0E, 0x00 }, // '{' 0x7B
  { 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x18, 0x00 }, // '|' 0x7C
  { 0x70, 0x18, 0x18, 0x0E, 0x18, 0x18, 0x70, 0x00 }, // '}' 0x7D
  { 0x32, 0x4C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }  // '~' 0x7E
};

// ---------------------------------------------------------------------------
// Clipped EfiBltVideoFill GOP drawing primitives
// ---------------------------------------------------------------------------

STATIC
VOID
FillRectClipped (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL   *Gop,
  IN CONST UNIXNU_PLUGIN_RECT       *Content,
  IN UINT32                         X,
  IN UINT32                         Y,
  IN UINT32                         Width,
  IN UINT32                         Height,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Color
  )
{
  UINT64  CLeft;
  UINT64  CTop;
  UINT64  CRight;
  UINT64  CBottom;
  UINT64  X0;
  UINT64  Y0;
  UINT64  X1;
  UINT64  Y1;

  if ((Gop == NULL) || (Content == NULL) || (Width == 0u) || (Height == 0u)) {
    return;
  }

  CLeft   = (UINT64)Content->X;
  CTop    = (UINT64)Content->Y;
  CRight  = CLeft + (UINT64)Content->Width;
  CBottom = CTop + (UINT64)Content->Height;

  X0 = ((UINT64)X > CLeft) ? (UINT64)X : CLeft;
  Y0 = ((UINT64)Y > CTop) ? (UINT64)Y : CTop;
  X1 = ((UINT64)X + (UINT64)Width < CRight) ? ((UINT64)X + (UINT64)Width) : CRight;
  Y1 = ((UINT64)Y + (UINT64)Height < CBottom) ? ((UINT64)Y + (UINT64)Height) : CBottom;

  if ((X1 <= X0) || (Y1 <= Y0)) {
    return;
  }

  Gop->Blt (
         Gop,
         &Color,
         EfiBltVideoFill,
         0,
         0,
         (UINTN)X0,
         (UINTN)Y0,
         (UINTN)(X1 - X0),
         (UINTN)(Y1 - Y0),
         0
         );
}

STATIC
VOID
DrawBorderClipped (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL   *Gop,
  IN CONST UNIXNU_PLUGIN_RECT       *Content,
  IN UINT32                         X,
  IN UINT32                         Y,
  IN UINT32                         Width,
  IN UINT32                         Height,
  IN UINT32                         Thickness,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Color
  )
{
  if ((Width == 0u) || (Height == 0u) || (Thickness == 0u)) {
    return;
  }

  FillRectClipped (Gop, Content, X, Y, Width, Thickness, Color);
  if (Height > Thickness) {
    FillRectClipped (Gop, Content, X, Y + Height - Thickness, Width, Thickness, Color);
  }

  FillRectClipped (Gop, Content, X, Y, Thickness, Height, Color);
  if (Width > Thickness) {
    FillRectClipped (Gop, Content, X + Width - Thickness, Y, Thickness, Height, Color);
  }
}

STATIC
VOID
DrawGlyph8x8 (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL   *Gop,
  IN CONST UNIXNU_PLUGIN_RECT       *Content,
  IN UINT32                         X,
  IN UINT32                         Y,
  IN CHAR8                          Character,
  IN UINT32                         Scale,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Color
  )
{
  UINT8   Code;
  UINT32  GlyphIndex;
  UINT32  Row;
  UINT32  Col;
  UINT8   Bits;

  if (Scale == 0u) {
    return;
  }

  Code = (UINT8)Character;
  if ((Code >= LIUQIN_FONT_FIRST_ASCII) && (Code <= LIUQIN_FONT_LAST_ASCII)) {
    GlyphIndex = (UINT32)(Code - LIUQIN_FONT_FIRST_ASCII);
  } else {
    GlyphIndex = (UINT32)((UINT8)'?' - LIUQIN_FONT_FIRST_ASCII);
  }

  for (Row = 0u; Row < LIUQIN_FONT_HEIGHT; Row++) {
    Bits = mFont8x8[GlyphIndex][Row];
    if (Bits == 0u) {
      continue;
    }

    Col = 0u;
    while (Col < LIUQIN_FONT_WIDTH) {
      UINT32  RunStart;

      while ((Col < LIUQIN_FONT_WIDTH) && ((Bits & (UINT8)(0x80u >> Col)) == 0u)) {
        Col++;
      }

      if (Col >= LIUQIN_FONT_WIDTH) {
        break;
      }

      RunStart = Col;
      while ((Col < LIUQIN_FONT_WIDTH) && ((Bits & (UINT8)(0x80u >> Col)) != 0u)) {
        Col++;
      }

      FillRectClipped (
        Gop,
        Content,
        X + RunStart * Scale,
        Y + Row * Scale,
        (Col - RunStart) * Scale,
        Scale,
        Color
        );
    }
  }
}

STATIC
VOID
DrawAsciiTextClipped (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL   *Gop,
  IN CONST UNIXNU_PLUGIN_RECT       *Content,
  IN UINT32                         X,
  IN UINT32                         Y,
  IN UINT32                         MaxWidth,
  IN CONST CHAR8                    *Text,
  IN UINT32                         Scale,
  IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL  Color
  )
{
  UINT32  CharW;
  UINT32  Idx;
  UINT32  OffsetX;

  if ((Text == NULL) || (Scale == 0u) || (MaxWidth == 0u)) {
    return;
  }

  CharW   = LIUQIN_FONT_WIDTH * Scale;
  OffsetX = 0u;
  for (Idx = 0u; Text[Idx] != '\0'; Idx++) {
    if ((OffsetX + CharW) > MaxWidth) {
      break;
    }

    DrawGlyph8x8 (Gop, Content, X + OffsetX, Y, Text[Idx], Scale, Color);
    OffsetX += CharW;
  }
}

// ---------------------------------------------------------------------------
// Dual-copy persistent 'LQBG' NVRAM helpers
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
WriteSingleNvramCopy (
  IN CHAR16       *VariableName,
  IN CONST UINT8  Raw[LIUQIN_BOOT_GUARD_RECORD_BYTES]
  )
{
  UINT8  CopyBuf[LIUQIN_BOOT_GUARD_RECORD_BYTES];

  if (gRT == NULL) {
    return EFI_NOT_READY;
  }

  CopyMem (CopyBuf, Raw, sizeof (CopyBuf));
  return gRT->SetVariable (
                VariableName,
                &gLiuqinBootGuardVarGuid,
                LIUQIN_BOOT_GUARD_VAR_ATTR,
                sizeof (CopyBuf),
                CopyBuf
                );
}

STATIC
EFI_STATUS
WriteDualNvramRaw (
  IN CONST UINT8  Raw[LIUQIN_BOOT_GUARD_RECORD_BYTES],
  IN BOOLEAN      WriteBFirst
  )
{
  EFI_STATUS  StatusFirst;
  EFI_STATUS  StatusSecond;

  if (WriteBFirst) {
    StatusFirst  = WriteSingleNvramCopy (mBootGuardVarB, Raw);
    StatusSecond = WriteSingleNvramCopy (mBootGuardVarA, Raw);
  } else {
    StatusFirst  = WriteSingleNvramCopy (mBootGuardVarA, Raw);
    StatusSecond = WriteSingleNvramCopy (mBootGuardVarB, Raw);
  }

  return EFI_ERROR (StatusFirst) ? StatusFirst : StatusSecond;
}

#if defined (LIUQIN_DXE_HOST_TEST)
EFI_STATUS
LiuqinLoadBootGuardRecord (
  OUT LiuqinBootGuardRecord    *OutRec,
  OUT LIUQIN_NVRAM_LOAD_STATE  *OutLoadState,
  OUT BOOLEAN                  *OutWriteBFirst
  );

EFI_STATUS
LiuqinSaveBootGuardRecord (
  IN OUT LiuqinBootGuardRecord  *Rec,
  IN OUT BOOLEAN                *WriteBFirst
  );

VOID
LiuqinComputeMenuGeometry (
  IN  CONST UNIXNU_PLUGIN_RECT  *Content,
  OUT LiuqinStage0Layout        *OutLayout,
  OUT LIUQIN_LOCAL_RECT         OutPills[LIUQIN_PILL_COUNT]
  );

BOOLEAN
LiuqinMapTouchToScreen (
  IN  CONST EFI_ABSOLUTE_POINTER_PROTOCOL  *AbsPtr,
  IN  CONST EFI_ABSOLUTE_POINTER_STATE     *State,
  IN  UINT32                               ScreenW,
  IN  UINT32                               ScreenH,
  OUT UINT32                               *OutScreenX,
  OUT UINT32                               *OutScreenY
  );
#endif

LQ_TESTABLE
EFI_STATUS
LiuqinLoadBootGuardRecord (
  OUT LiuqinBootGuardRecord    *OutRec,
  OUT LIUQIN_NVRAM_LOAD_STATE  *OutLoadState,
  OUT BOOLEAN                  *OutWriteBFirst
  )
{
  UINT8                  BufA[LIUQIN_BOOT_GUARD_RECORD_BYTES];
  UINT8                  BufB[LIUQIN_BOOT_GUARD_RECORD_BYTES];
  UINT8                  HealBuf[LIUQIN_BOOT_GUARD_RECORD_BYTES];
  UINTN                  SizeA;
  UINTN                  SizeB;
  EFI_STATUS             StatusA;
  EFI_STATUS             StatusB;
  BOOLEAN                HaveA;
  BOOLEAN                HaveB;
  BOOLEAN                ValidA;
  BOOLEAN                ValidB;
  LiuqinBootGuardRecord  RecA;
  LiuqinBootGuardRecord  RecB;
  LiuqinGuardStatus      GuardStatus;

  if ((OutRec == NULL) || (OutLoadState == NULL) || (OutWriteBFirst == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (BufA, sizeof (BufA));
  ZeroMem (BufB, sizeof (BufB));
  ZeroMem (&RecA, sizeof (RecA));
  ZeroMem (&RecB, sizeof (RecB));

  *OutWriteBFirst = TRUE;

  if (gRT == NULL) {
    liuqin_boot_guard_init (OutRec);
    *OutLoadState = LiuqinNvramFresh;
    return EFI_NOT_READY;
  }

  SizeA   = sizeof (BufA);
  StatusA = gRT->GetVariable (mBootGuardVarA, &gLiuqinBootGuardVarGuid, NULL, &SizeA, BufA);
  SizeB   = sizeof (BufB);
  StatusB = gRT->GetVariable (mBootGuardVarB, &gLiuqinBootGuardVarGuid, NULL, &SizeB, BufB);

  HaveA  = (!EFI_ERROR (StatusA)) && (SizeA == LIUQIN_BOOT_GUARD_RECORD_BYTES);
  HaveB  = (!EFI_ERROR (StatusB)) && (SizeB == LIUQIN_BOOT_GUARD_RECORD_BYTES);
  ValidA = HaveA && (liuqin_boot_guard_deserialize (BufA, SizeA, &RecA) == LIUQIN_GUARD_OK);
  ValidB = HaveB && (liuqin_boot_guard_deserialize (BufB, SizeB, &RecB) == LIUQIN_GUARD_OK);

  GuardStatus = liuqin_boot_guard_load_dual (
                  HaveA ? BufA : NULL,
                  HaveA ? SizeA : 0u,
                  HaveB ? BufB : NULL,
                  HaveB ? SizeB : 0u,
                  OutRec
                  );

  if (GuardStatus == LIUQIN_GUARD_OK) {
    if (ValidA && !ValidB) {
      *OutLoadState   = LiuqinNvramRecoveredA;
      *OutWriteBFirst = TRUE;
      if (liuqin_boot_guard_serialize (OutRec, HealBuf, sizeof (HealBuf)) == LIUQIN_GUARD_OK) {
        (VOID)WriteSingleNvramCopy (mBootGuardVarB, HealBuf);
      }
    } else if (!ValidA && ValidB) {
      *OutLoadState   = LiuqinNvramRecoveredB;
      *OutWriteBFirst = FALSE;
      if (liuqin_boot_guard_serialize (OutRec, HealBuf, sizeof (HealBuf)) == LIUQIN_GUARD_OK) {
        (VOID)WriteSingleNvramCopy (mBootGuardVarA, HealBuf);
      }
    } else {
      *OutLoadState   = LiuqinNvramHealthy;
      *OutWriteBFirst = (RecA.boot_sequence >= RecB.boot_sequence) ? TRUE : FALSE;
      if (RecA.boot_sequence != RecB.boot_sequence) {
        if (liuqin_boot_guard_serialize (OutRec, HealBuf, sizeof (HealBuf)) == LIUQIN_GUARD_OK) {
          (VOID)WriteSingleNvramCopy (
                  (RecA.boot_sequence > RecB.boot_sequence) ? mBootGuardVarB : mBootGuardVarA,
                  HealBuf
                  );
        }
      }
    }

    return EFI_SUCCESS;
  }

  liuqin_boot_guard_init (OutRec);
  if ((StatusA != EFI_NOT_FOUND) || (StatusB != EFI_NOT_FOUND)) {
    OutRec->fallback_reason = (lq_u8_t)LIUQIN_FALLBACK_RECORD_CORRUPT;
    OutRec->flags          |= LIUQIN_BOOT_FLAG_FORCE_MENU;
    *OutLoadState           = LiuqinNvramCorruptReset;
    if (liuqin_boot_guard_serialize (OutRec, HealBuf, sizeof (HealBuf)) == LIUQIN_GUARD_OK) {
      OutRec->crc32 = lq_bg_rd32_le (HealBuf + (LIUQIN_BOOT_GUARD_RECORD_BYTES - 4u));
      (VOID)WriteDualNvramRaw (HealBuf, FALSE);
    }
  } else {
    *OutLoadState = LiuqinNvramFresh;
  }

  return EFI_SUCCESS;
}

LQ_TESTABLE
EFI_STATUS
LiuqinSaveBootGuardRecord (
  IN OUT LiuqinBootGuardRecord  *Rec,
  IN OUT BOOLEAN                *WriteBFirst
  )
{
  UINT8              Raw[LIUQIN_BOOT_GUARD_RECORD_BYTES];
  LiuqinGuardStatus  GuardStatus;
  EFI_STATUS         Status;
  BOOLEAN            BFirst;

  if ((Rec == NULL) || (WriteBFirst == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (gRT == NULL) {
    return EFI_NOT_READY;
  }

  Rec->boot_sequence++;
  GuardStatus = liuqin_boot_guard_serialize (Rec, Raw, sizeof (Raw));
  if (GuardStatus != LIUQIN_GUARD_OK) {
    return EFI_INVALID_PARAMETER;
  }

  Rec->crc32 = lq_bg_rd32_le (Raw + (LIUQIN_BOOT_GUARD_RECORD_BYTES - 4u));
  BFirst     = *WriteBFirst;
  Status     = WriteDualNvramRaw (Raw, BFirst);
  *WriteBFirst = !BFirst;
  return Status;
}

// ---------------------------------------------------------------------------
// Geometry & touchscreen coordinate mapping
// ---------------------------------------------------------------------------

LQ_TESTABLE
VOID
LiuqinComputeMenuGeometry (
  IN  CONST UNIXNU_PLUGIN_RECT  *Content,
  OUT LiuqinStage0Layout        *OutLayout,
  OUT LIUQIN_LOCAL_RECT         OutPills[LIUQIN_PILL_COUNT]
  )
{
  UINT32  Idx;
  UINT32  ButtonsBottom;
  UINT32  Gap;
  UINT32  PillTop;
  UINT32  PillH;
  UINT32  MarginX;
  UINT32  TotalW;
  UINT32  PillGap;
  UINT32  PillW;

  ZeroMem (OutLayout, sizeof (*OutLayout));
  ZeroMem (OutPills, sizeof (LIUQIN_LOCAL_RECT) * LIUQIN_PILL_COUNT);

  if ((Content == NULL) || (Content->Width == 0u) || (Content->Height == 0u)) {
    return;
  }

  if (liuqin_stage0_compute_layout (Content->Width, Content->Height, OutLayout) != LIUQIN_GUARD_OK) {
    //
    // Proportional fallback when Content is smaller than 640x480 so every
    // card and pill still fits strictly inside Content without overlap.
    //
    UINT32  TopY;
    UINT32  AvailH;
    UINT32  CardW;
    UINT32  CardH;
    UINT32  GapX;
    UINT32  GapY;

    OutLayout->screen_width  = Content->Width;
    OutLayout->screen_height = Content->Height;
    OutLayout->is_landscape  = (Content->Width > Content->Height) ? LQ_TRUE : LQ_FALSE;

    MarginX = Content->Width / 16u;
    TopY    = Content->Height / 4u;
    AvailH  = (Content->Height * 55u) / 100u;

    if (!OutLayout->is_landscape) {
      GapY  = MAX (4u, AvailH / 20u);
      CardW = (Content->Width > 2u * MarginX) ? (Content->Width - 2u * MarginX) : Content->Width;
      CardH = (AvailH > 3u * GapY) ? ((AvailH - 3u * GapY) / 4u) : (AvailH / 4u);
      for (Idx = 0u; Idx < LIUQIN_STAGE0_TARGET_COUNT; Idx++) {
        OutLayout->buttons[Idx].x      = MarginX;
        OutLayout->buttons[Idx].y      = TopY + Idx * (CardH + GapY);
        OutLayout->buttons[Idx].width  = CardW;
        OutLayout->buttons[Idx].height = CardH;
        OutLayout->buttons[Idx].target = (LiuqinBootTarget)Idx;
        OutLayout->buttons[Idx].title  = liuqin_boot_target_title ((LiuqinBootTarget)Idx);
      }
    } else {
      GapX  = MAX (6u, Content->Width / 24u);
      GapY  = MAX (6u, AvailH / 12u);
      CardW = (Content->Width > (2u * MarginX + GapX)) ? ((Content->Width - 2u * MarginX - GapX) / 2u) : (Content->Width / 2u);
      CardH = (AvailH > GapY) ? ((AvailH - GapY) / 2u) : (AvailH / 2u);
      for (Idx = 0u; Idx < LIUQIN_STAGE0_TARGET_COUNT; Idx++) {
        UINT32  Col = Idx & 1u;
        UINT32  Row = Idx >> 1u;
        OutLayout->buttons[Idx].x      = MarginX + Col * (CardW + GapX);
        OutLayout->buttons[Idx].y      = TopY + Row * (CardH + GapY);
        OutLayout->buttons[Idx].width  = CardW;
        OutLayout->buttons[Idx].height = CardH;
        OutLayout->buttons[Idx].target = (LiuqinBootTarget)Idx;
        OutLayout->buttons[Idx].title  = liuqin_boot_target_title ((LiuqinBootTarget)Idx);
      }
    }
  }

  ButtonsBottom = 0u;
  for (Idx = 0u; Idx < LIUQIN_STAGE0_TARGET_COUNT; Idx++) {
    UINT32  Bottom = OutLayout->buttons[Idx].y + OutLayout->buttons[Idx].height;
    if (Bottom > ButtonsBottom) {
      ButtonsBottom = Bottom;
    }
  }

  Gap     = MAX (8u, Content->Height / 48u);
  PillTop = ButtonsBottom + Gap;
  if (Content->Height <= (PillTop + Gap + 12u)) {
    return;
  }

  PillH   = MIN (Content->Height - PillTop - Gap, MAX (24u, Content->Height / 14u));
  MarginX = OutLayout->buttons[0].x;
  TotalW  = (Content->Width > 2u * MarginX) ? (Content->Width - 2u * MarginX) : Content->Width;
  PillGap = MAX (6u, TotalW / 48u);
  if (TotalW <= (3u * PillGap + 4u)) {
    return;
  }

  PillW = (TotalW - 3u * PillGap) / LIUQIN_PILL_COUNT;
  for (Idx = 0u; Idx < LIUQIN_PILL_COUNT; Idx++) {
    OutPills[Idx].X      = MarginX + Idx * (PillW + PillGap);
    OutPills[Idx].Y      = PillTop;
    OutPills[Idx].Width  = PillW;
    OutPills[Idx].Height = PillH;
  }
}

STATIC
UINT32
ScaleAxisToPixels (
  IN UINT64  Value,
  IN UINT64  MinVal,
  IN UINT64  MaxVal,
  IN UINT32  Pixels
  )
{
  UINT64  Range;
  UINT64  Delta;
  UINT64  Scaled;

  if (Pixels == 0u) {
    return 0u;
  }

  if (MaxVal <= MinVal) {
    return (Value >= (UINT64)Pixels) ? (Pixels - 1u) : (UINT32)Value;
  }

  if (Value <= MinVal) {
    return 0u;
  }

  if (Value >= MaxVal) {
    return Pixels - 1u;
  }

  Range = MaxVal - MinVal;
  Delta = Value - MinVal;
  if (Range > 0xFFFFFFFFULL) {
    UINT64  ReducedRange = Range >> 16u;
    if (ReducedRange == 0u) {
      return 0u;
    }

    Scaled = ((Delta >> 16u) * (UINT64)Pixels) / ReducedRange;
  } else {
    Scaled = (Delta * (UINT64)Pixels) / Range;
  }

  if (Scaled >= (UINT64)Pixels) {
    return Pixels - 1u;
  }

  return (UINT32)Scaled;
}

LQ_TESTABLE
BOOLEAN
LiuqinMapTouchToScreen (
  IN  CONST EFI_ABSOLUTE_POINTER_PROTOCOL  *AbsPtr,
  IN  CONST EFI_ABSOLUTE_POINTER_STATE     *State,
  IN  UINT32                               ScreenW,
  IN  UINT32                               ScreenH,
  OUT UINT32                               *OutScreenX,
  OUT UINT32                               *OutScreenY
  )
{
  if ((AbsPtr == NULL) || (State == NULL) || (OutScreenX == NULL) || (OutScreenY == NULL) ||
      (ScreenW == 0u) || (ScreenH == 0u))
  {
    return FALSE;
  }

  if (AbsPtr->Mode == NULL) {
    *OutScreenX = (State->CurrentX >= (UINT64)ScreenW) ? (ScreenW - 1u) : (UINT32)State->CurrentX;
    *OutScreenY = (State->CurrentY >= (UINT64)ScreenH) ? (ScreenH - 1u) : (UINT32)State->CurrentY;
    return TRUE;
  }

  *OutScreenX = ScaleAxisToPixels (
                  State->CurrentX,
                  AbsPtr->Mode->AbsoluteMinX,
                  AbsPtr->Mode->AbsoluteMaxX,
                  ScreenW
                  );
  *OutScreenY = ScaleAxisToPixels (
                  State->CurrentY,
                  AbsPtr->Mode->AbsoluteMinY,
                  AbsPtr->Mode->AbsoluteMaxY,
                  ScreenH
                  );
  return TRUE;
}

STATIC
BOOLEAN
HitTestFlagPills (
  IN  CONST LIUQIN_LOCAL_RECT  Pills[LIUQIN_PILL_COUNT],
  IN  UINT32                   LocalX,
  IN  UINT32                   LocalY,
  OUT UINT32                   *OutPillIndex
  )
{
  UINT32  Idx;

  for (Idx = 0u; Idx < LIUQIN_PILL_COUNT; Idx++) {
    CONST LIUQIN_LOCAL_RECT  *P = &Pills[Idx];
    if ((P->Width == 0u) || (P->Height == 0u)) {
      continue;
    }

    if ((LocalX >= P->X) && (LocalX < (P->X + P->Width)) &&
        (LocalY >= P->Y) && (LocalY < (P->Y + P->Height)))
    {
      if (OutPillIndex != NULL) {
        *OutPillIndex = Idx;
      }

      return TRUE;
    }
  }

  return FALSE;
}

// ---------------------------------------------------------------------------
// Text formatting & GOP rendering
// ---------------------------------------------------------------------------

STATIC
CONST CHAR8 *
SlotChar (
  IN lq_u8_t  Slot
  )
{
  return (Slot == (lq_u8_t)LIUQIN_BOOT_SLOT_B) ? "B" : "A";
}

STATIC
CONST CHAR8 *
ShortTargetName (
  IN lq_u8_t  Target
  )
{
  switch ((LiuqinBootTarget)Target) {
    case LIUQIN_BOOT_TARGET_MACOS:
      return "macOS 27.3";
    case LIUQIN_BOOT_TARGET_ANDROID_HYPEROS:
      return "Android HyperOS 3";
    case LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE:
      return "macOS Safe Mode";
    case LIUQIN_BOOT_TARGET_UEFI_RECOVERY:
      return "Reset 3-Strike Counter / Back";
    default:
      return "Unknown";
  }
}

STATIC
CONST CHAR8 *
ButtonLabel (
  IN UINT32  Index
  )
{
  switch (Index) {
    case 0u:
      return "1. macOS 27.3";
    case 1u:
      return "2. Android HyperOS 3";
    case 2u:
      return "3. macOS Safe Mode";
    case 3u:
    default:
      return "4. Reset 3-Strike Counter / Back";
  }
}

STATIC
VOID
RenderBootGuardUi (
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop,
  IN CONST UNIXNU_PLUGIN_RECT      *Content,
  IN CONST LiuqinStage0Layout      *Layout,
  IN CONST LIUQIN_LOCAL_RECT       Pills[LIUQIN_PILL_COUNT],
  IN CONST LiuqinBootGuardRecord   *Rec,
  IN CONST LiuqinStage0MenuState   *Menu,
  IN LIUQIN_NVRAM_LOAD_STATE       LoadState
  )
{
  UINT32                         Scale;
  UINT32                         SmallScale;
  UINT32                         LineH;
  UINT32                         SmallLineH;
  UINT32                         Pad;
  UINT32                         HeaderX;
  UINT32                         HeaderY;
  UINT32                         HeaderW;
  UINT32                         HeaderH;
  UINT32                         Idx;
  EFI_GRAPHICS_OUTPUT_BLT_PIXEL  StrikeColor;
  CHAR8                          Line[128];

  Scale = Content->Width / 480u;
  if (Scale < 1u) {
    Scale = 1u;
  } else if (Scale > 4u) {
    Scale = 4u;
  }

  SmallScale = (Scale > 1u) ? (Scale - 1u) : 1u;
  LineH      = LIUQIN_FONT_HEIGHT * Scale;
  SmallLineH = LIUQIN_FONT_HEIGHT * SmallScale;
  Pad        = MAX (8u, Scale * 6u);

  //
  // 1. Clear the plugin content rectangle.
  //
  FillRectClipped (Gop, Content, Content->X, Content->Y, Content->Width, Content->Height, mColorBg);

  //
  // 2. Top telemetry banner: slot A/B, boot_attempts/max_attempts, LKG, flags.
  //
  HeaderX = Content->X + Layout->buttons[0].x;
  HeaderW = (Content->Width > 2u * Layout->buttons[0].x)
              ? (Content->Width - 2u * Layout->buttons[0].x)
              : Content->Width;
  HeaderY = Content->Y + Pad;
  if (Layout->buttons[0].y > (2u * Pad + 16u)) {
    CONST CHAR8  *StateBadge;
    UINT32       TextX;
    UINT32       TextW;
    UINT32       TextY;

    HeaderH = Layout->buttons[0].y - 2u * Pad;
    FillRectClipped (Gop, Content, HeaderX, HeaderY, HeaderW, HeaderH, mColorPanel);
    DrawBorderClipped (Gop, Content, HeaderX, HeaderY, HeaderW, HeaderH, MAX (1u, Scale / 2u), mColorRule);
    FillRectClipped (Gop, Content, HeaderX, HeaderY, HeaderW, MAX (2u, Scale), mColorAccent);

    if (Rec->boot_attempts >= Rec->max_attempts) {
      StrikeColor = mColorErr;
    } else if (Rec->boot_attempts > 0u) {
      StrikeColor = mColorWarn;
    } else {
      StrikeColor = mColorOk;
    }

    switch (LoadState) {
      case LiuqinNvramRecoveredA:
        StateBadge = "RECOVERED COPY-A";
        break;
      case LiuqinNvramRecoveredB:
        StateBadge = "RECOVERED COPY-B";
        break;
      case LiuqinNvramCorruptReset:
        StateBadge = "CORRUPT RESET";
        break;
      case LiuqinNvramFresh:
        StateBadge = "FRESH DEFAULT";
        break;
      case LiuqinNvramHealthy:
      default:
        StateBadge = "DUAL-COPY OK";
        break;
    }

    TextX = HeaderX + Pad;
    TextW = (HeaderW > 2u * Pad) ? (HeaderW - 2u * Pad) : HeaderW;
    TextY = HeaderY + Pad;

    AsciiSPrint (Line, sizeof (Line), "LIUQIN STAGE 0 BOOT GUARD [LQBG v%u | %a]", (UINT32)Rec->version, StateBadge);
    if ((TextY + LineH) <= (HeaderY + HeaderH)) {
      DrawAsciiTextClipped (Gop, Content, TextX, TextY, TextW, Line, Scale, mColorText);
    }

    TextY += LineH + MAX (4u, SmallLineH / 2u);
    AsciiSPrint (
      Line,
      sizeof (Line),
      "SLOT:%a  ATTEMPTS:%u/%u  LKG:%a(%a)  SEQ:%u",
      SlotChar (Rec->active_slot),
      (UINT32)Rec->boot_attempts,
      (UINT32)Rec->max_attempts,
      ShortTargetName (Rec->last_known_good_target),
      SlotChar (Rec->last_known_good_slot),
      (UINT32)(Rec->boot_sequence & 0xFFFFFFFFULL)
      );
    if ((TextY + SmallLineH) <= (HeaderY + HeaderH)) {
      DrawAsciiTextClipped (Gop, Content, TextX, TextY, TextW, Line, SmallScale, StrikeColor);
    }

    TextY += SmallLineH + MAX (4u, SmallLineH / 2u);
    AsciiSPrint (
      Line,
      sizeof (Line),
      "SAFE:%a  VERB:%a  PLATFORM-SLEEP=%u  TOUCH-FW=%u(%a)",
      ((Rec->flags & LIUQIN_BOOT_FLAG_SAFE_MODE) != 0u) ? "ON" : "OFF",
      ((Rec->flags & LIUQIN_BOOT_FLAG_VERBOSE) != 0u) ? "ON" : "OFF",
      ((Rec->flags & LIUQIN_BOOT_FLAG_PLATFORM_SLEEP) != 0u) ? 1u : 0u,
      ((Rec->flags & LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA) != 0u) ? 1u : 0u,
      ((Rec->flags & LIUQIN_BOOT_FLAG_TOUCH_FW_VALID) == 0u)
        ? "AUTO"
        : (((Rec->flags & LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA) != 0u) ? "TIANMA" : "CSOT")
      );
    if ((TextY + SmallLineH) <= (HeaderY + HeaderH)) {
      DrawAsciiTextClipped (Gop, Content, TextX, TextY, TextW, Line, SmallScale, mColorDim);
    }
  }

  //
  // 3. Four selectable Stage 0 target cards.
  //
  for (Idx = 0u; Idx < LIUQIN_STAGE0_TARGET_COUNT; Idx++) {
    CONST LiuqinTouchRect          *Btn     = &Layout->buttons[Idx];
    BOOLEAN                        Selected = (Menu->selected_index == Idx);
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL  CardBg   = Selected ? mColorAccent : mColorCard;
    UINT32                         CardX    = Content->X + Btn->x;
    UINT32                         CardY    = Content->Y + Btn->y;
    UINT32                         InnerX;
    UINT32                         InnerW;
    UINT32                         TitleY;
    UINT32                         SubY;

    FillRectClipped (Gop, Content, CardX, CardY, Btn->width, Btn->height, CardBg);
    if (Selected) {
      FillRectClipped (Gop, Content, CardX, CardY, MAX (4u, Scale * 3u), Btn->height, mColorMarker);
    } else {
      DrawBorderClipped (Gop, Content, CardX, CardY, Btn->width, Btn->height, MAX (1u, Scale / 2u), mColorRule);
    }

    InnerX = CardX + Pad + MAX (6u, Scale * 4u);
    InnerW = (Btn->width > (Pad * 2u + MAX (6u, Scale * 4u)))
               ? (Btn->width - Pad * 2u - MAX (6u, Scale * 4u))
               : Btn->width;
    TitleY = CardY + ((Btn->height > (LineH + SmallLineH + Pad)) ? ((Btn->height - LineH - SmallLineH - Pad / 2u) / 2u) : Pad / 2u);
    SubY   = TitleY + LineH + MAX (4u, Pad / 2u);

    DrawAsciiTextClipped (Gop, Content, InnerX, TitleY, InnerW, ButtonLabel (Idx), Scale, mColorText);

    switch (Idx) {
      case 0u:
        AsciiSPrint (
          Line,
          sizeof (Line),
          "%aGuarded boot on Slot %a (%u/%u strikes)",
          (Rec->default_target == (lq_u8_t)LIUQIN_BOOT_TARGET_MACOS) ? "[DEFAULT] " : "",
          SlotChar (Rec->active_slot),
          (UINT32)Rec->boot_attempts,
          (UINT32)Rec->max_attempts
          );
        break;
      case 1u:
        AsciiSPrint (
          Line,
          sizeof (Line),
          "%aStock Xiaomi ABL / HyperOS 3 fallback",
          (Rec->default_target == (lq_u8_t)LIUQIN_BOOT_TARGET_ANDROID_HYPEROS) ? "[DEFAULT] " : ""
          );
        break;
      case 2u:
        AsciiSPrint (
          Line,
          sizeof (Line),
          "%aSafe Mode (-x -v, platform-sleep=0)",
          (Rec->default_target == (lq_u8_t)LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE) ? "[DEFAULT] " : ""
          );
        break;
      case 3u:
      default:
        AsciiSPrint (
          Line,
          sizeof (Line),
          "Reset strikes (%u/%u -> 0/%u), heal slot & return",
          (UINT32)Rec->boot_attempts,
          (UINT32)Rec->max_attempts,
          (UINT32)Rec->max_attempts
          );
        break;
    }

    if ((SubY + SmallLineH) <= (CardY + Btn->height)) {
      DrawAsciiTextClipped (Gop, Content, InnerX, SubY, InnerW, Line, SmallScale, Selected ? mColorText : mColorDim);
    }
  }

  //
  // 4. Bottom touchable flag toggle pills: SAFE, VERB, SLEEP, TOUCH-FW.
  //
  for (Idx = 0u; Idx < LIUQIN_PILL_COUNT; Idx++) {
    CONST LIUQIN_LOCAL_RECT        *P = &Pills[Idx];
    BOOLEAN                        IsOn;
    EFI_GRAPHICS_OUTPUT_BLT_PIXEL  PillBg;
    UINT32                         PillX;
    UINT32                         PillY;
    UINT32                         TextY;

    if ((P->Width == 0u) || (P->Height == 0u)) {
      continue;
    }

    switch (Idx) {
      case 0u:
        IsOn = ((Rec->flags & LIUQIN_BOOT_FLAG_SAFE_MODE) != 0u);
        AsciiSPrint (Line, sizeof (Line), "[S] SAFE:%a", IsOn ? "ON" : "OFF");
        break;
      case 1u:
        IsOn = ((Rec->flags & LIUQIN_BOOT_FLAG_VERBOSE) != 0u);
        AsciiSPrint (Line, sizeof (Line), "[V] VERB:%a", IsOn ? "ON" : "OFF");
        break;
      case 2u:
        IsOn = ((Rec->flags & LIUQIN_BOOT_FLAG_PLATFORM_SLEEP) != 0u);
        AsciiSPrint (Line, sizeof (Line), "[P] SLEEP=%u", IsOn ? 1u : 0u);
        break;
      case 3u:
      default:
        IsOn = ((Rec->flags & LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA) != 0u);
        AsciiSPrint (Line, sizeof (Line), "[T] TOUCH=%u", IsOn ? 1u : 0u);
        break;
    }

    PillBg = IsOn ? mColorPillOn : mColorPillOff;
    PillX  = Content->X + P->X;
    PillY  = Content->Y + P->Y;
    FillRectClipped (Gop, Content, PillX, PillY, P->Width, P->Height, PillBg);
    DrawBorderClipped (Gop, Content, PillX, PillY, P->Width, P->Height, 1u, IsOn ? mColorBadgeOn : mColorBadge);

    TextY = PillY + ((P->Height > SmallLineH) ? ((P->Height - SmallLineH) / 2u) : 0u);
    DrawAsciiTextClipped (
      Gop,
      Content,
      PillX + MAX (4u, Pad / 2u),
      TextY,
      (P->Width > Pad) ? (P->Width - Pad) : P->Width,
      Line,
      SmallScale,
      mColorText
      );
  }
}

STATIC
VOID
PushStatusLine (
  IN UNIXNU_MENU_PLUGIN_PROTOCOL     *This,
  IN UNIXNU_MENU_PLUGIN_DRAW_STATUS  DrawStatus,
  IN UINTN                           Line,
  IN CONST CHAR16                    *Text
  )
{
  if ((DrawStatus != NULL) && (Text != NULL) && (Line <= 1u)) {
    DrawStatus (This, Line, Text);
  }
}

// ---------------------------------------------------------------------------
// State mutations & action handlers
// ---------------------------------------------------------------------------

STATIC
VOID
ResetThreeStrikeCounter (
  IN OUT LiuqinBootGuardRecord  *Rec
  )
{
  Rec->boot_attempts     = 0u;
  Rec->slot_health_mask |= (lq_u8_t)(1u << Rec->active_slot);
  Rec->fallback_reason   = (lq_u8_t)LIUQIN_FALLBACK_NONE;
  Rec->flags            &= ~LIUQIN_BOOT_FLAG_FORCE_MENU;
}

STATIC
VOID
ToggleFlagPill (
  IN     UINT32                  PillIndex,
  IN OUT LiuqinBootGuardRecord   *Rec,
  IN OUT BOOLEAN                 *WriteBFirst,
  OUT    CHAR16                  *StatusText,
  IN     UINTN                   StatusBytes
  )
{
  EFI_STATUS  Status;

  switch (PillIndex) {
    case 0u:
      Rec->flags ^= LIUQIN_BOOT_FLAG_SAFE_MODE;
      Status      = LiuqinSaveBootGuardRecord (Rec, WriteBFirst);
      UnicodeSPrint (
        StatusText,
        StatusBytes,
        L"Safe Mode %s (NVRAM %a)",
        ((Rec->flags & LIUQIN_BOOT_FLAG_SAFE_MODE) != 0u) ? L"ON" : L"OFF",
        EFI_ERROR (Status) ? "err" : "saved"
        );
      break;
    case 1u:
      Rec->flags ^= LIUQIN_BOOT_FLAG_VERBOSE;
      Status      = LiuqinSaveBootGuardRecord (Rec, WriteBFirst);
      UnicodeSPrint (
        StatusText,
        StatusBytes,
        L"Verbose %s (NVRAM %a)",
        ((Rec->flags & LIUQIN_BOOT_FLAG_VERBOSE) != 0u) ? L"ON" : L"OFF",
        EFI_ERROR (Status) ? "err" : "saved"
        );
      break;
    case 2u:
      Rec->flags ^= LIUQIN_BOOT_FLAG_PLATFORM_SLEEP;
      Status      = LiuqinSaveBootGuardRecord (Rec, WriteBFirst);
      UnicodeSPrint (
        StatusText,
        StatusBytes,
        L"platform-sleep=%u (NVRAM %a)",
        ((Rec->flags & LIUQIN_BOOT_FLAG_PLATFORM_SLEEP) != 0u) ? 1u : 0u,
        EFI_ERROR (Status) ? "err" : "saved"
        );
      break;
    case 3u:
    default:
      Rec->flags |= LIUQIN_BOOT_FLAG_TOUCH_FW_VALID;
      Rec->flags ^= LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA;
      Status      = LiuqinSaveBootGuardRecord (Rec, WriteBFirst);
      UnicodeSPrint (
        StatusText,
        StatusBytes,
        L"touch-fw=%u (%s, NVRAM %a)",
        ((Rec->flags & LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA) != 0u) ? 1u : 0u,
        ((Rec->flags & LIUQIN_BOOT_FLAG_TOUCH_FW_TIANMA) != 0u) ? L"Tianma" : L"CSOT",
        EFI_ERROR (Status) ? "err" : "saved"
        );
      break;
  }
}

STATIC
VOID
ApplyTargetSelection (
  IN     LiuqinBootTarget       Target,
  IN OUT LiuqinBootGuardRecord  *Rec,
  IN OUT BOOLEAN                *WriteBFirst,
  OUT    CHAR16                 *StatusText,
  IN     UINTN                  StatusBytes
  )
{
  EFI_STATUS  Status;

  switch (Target) {
    case LIUQIN_BOOT_TARGET_MACOS:
      Rec->default_target = (lq_u8_t)LIUQIN_BOOT_TARGET_MACOS;
      Rec->flags         &= ~(LIUQIN_BOOT_FLAG_SAFE_MODE | LIUQIN_BOOT_FLAG_FORCE_MENU);
      Status              = LiuqinSaveBootGuardRecord (Rec, WriteBFirst);
      UnicodeSPrint (
        StatusText,
        StatusBytes,
        L"Default set: macOS 27.3 Slot %a (NVRAM %a)",
        SlotChar (Rec->active_slot),
        EFI_ERROR (Status) ? "err" : "saved"
        );
      break;

    case LIUQIN_BOOT_TARGET_ANDROID_HYPEROS:
      Rec->default_target = (lq_u8_t)LIUQIN_BOOT_TARGET_ANDROID_HYPEROS;
      Rec->flags         &= ~LIUQIN_BOOT_FLAG_FORCE_MENU;
      Status              = LiuqinSaveBootGuardRecord (Rec, WriteBFirst);
      UnicodeSPrint (
        StatusText,
        StatusBytes,
        L"Default set: Android HyperOS 3 (NVRAM %a)",
        EFI_ERROR (Status) ? "err" : "saved"
        );
      break;

    case LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE:
      Rec->default_target  = (lq_u8_t)LIUQIN_BOOT_TARGET_MACOS_SAFE_MODE;
      Rec->flags          |= (LIUQIN_BOOT_FLAG_SAFE_MODE | LIUQIN_BOOT_FLAG_VERBOSE);
      Rec->flags          &= ~(LIUQIN_BOOT_FLAG_PLATFORM_SLEEP | LIUQIN_BOOT_FLAG_FORCE_MENU);
      Rec->fallback_reason = (lq_u8_t)LIUQIN_FALLBACK_USER_SAFE_MODE;
      Status               = LiuqinSaveBootGuardRecord (Rec, WriteBFirst);
      UnicodeSPrint (
        StatusText,
        StatusBytes,
        L"Default set: macOS Safe Mode (-x -v, NVRAM %a)",
        EFI_ERROR (Status) ? "err" : "saved"
        );
      break;

    case LIUQIN_BOOT_TARGET_UEFI_RECOVERY:
    default:
      ResetThreeStrikeCounter (Rec);
      Status = LiuqinSaveBootGuardRecord (Rec, WriteBFirst);
      UnicodeSPrint (
        StatusText,
        StatusBytes,
        L"3-strike counter reset (0/%u, NVRAM %a)",
        (UINT32)Rec->max_attempts,
        EFI_ERROR (Status) ? "err" : "saved"
        );
      break;
  }
}

STATIC
LiuqinStage0Key
TranslateKeyToStage0 (
  IN CONST EFI_INPUT_KEY  *Key
  )
{
  if ((Key->ScanCode == SCAN_UP) || (Key->ScanCode == SCAN_LEFT) ||
      (Key->UnicodeChar == L'k') || (Key->UnicodeChar == L'K'))
  {
    return LIUQIN_KEY_VOL_UP;
  }

  if ((Key->ScanCode == SCAN_DOWN) || (Key->ScanCode == SCAN_RIGHT) ||
      (Key->UnicodeChar == L'j') || (Key->UnicodeChar == L'J'))
  {
    return LIUQIN_KEY_VOL_DOWN;
  }

  if ((Key->UnicodeChar == CHAR_CARRIAGE_RETURN) || (Key->UnicodeChar == CHAR_LINEFEED) ||
      (Key->UnicodeChar == L' ') || (Key->ScanCode == SCAN_SUSPEND))
  {
    return LIUQIN_KEY_POWER_CONFIRM;
  }

  if ((Key->ScanCode == SCAN_ESC) || (Key->UnicodeChar == L'q') || (Key->UnicodeChar == L'Q')) {
    return LIUQIN_KEY_ESC_PAUSE;
  }

  return LIUQIN_KEY_NONE;
}

// ---------------------------------------------------------------------------
// UNIXNU_MENU_PLUGIN_PROTOCOL implementation
// ---------------------------------------------------------------------------

STATIC
EFI_STATUS
EFIAPI
LiuqinBootGuardPluginRun (
  IN UNIXNU_MENU_PLUGIN_PROTOCOL     *This,
  IN EFI_GRAPHICS_OUTPUT_PROTOCOL    *Gop,
  IN CONST UNIXNU_PLUGIN_RECT        *Content,
  IN UNIXNU_MENU_PLUGIN_DRAW_STATUS  DrawStatus
  )
{
  EFI_STATUS                     Status;
  EFI_EVENT                      Timer;
  EFI_EVENT                      Events[3];
  UINTN                          EventCount;
  UINTN                          Signaled;
  EFI_ABSOLUTE_POINTER_PROTOCOL  *AbsPtr;
  EFI_ABSOLUTE_POINTER_STATE     TouchState;
  EFI_INPUT_KEY                  Key;
  LiuqinBootGuardRecord          Rec;
  LIUQIN_NVRAM_LOAD_STATE        LoadState;
  BOOLEAN                        WriteBFirst;
  LiuqinStage0Layout             Layout;
  LIUQIN_LOCAL_RECT              Pills[LIUQIN_PILL_COUNT];
  LiuqinStage0MenuState          Menu;
  UINT32                         ScreenW;
  UINT32                         ScreenH;
  BOOLEAN                        WasTouchDown;
  BOOLEAN                        NeedRedraw;
  BOOLEAN                        ExitLoop;
  CHAR16                         StatusLine[128];

  if ((This == NULL) || (Gop == NULL) || (Content == NULL) ||
      (Content->Width == 0u) || (Content->Height == 0u))
  {
    return EFI_INVALID_PARAMETER;
  }

  if (gBS == NULL) {
    return EFI_NOT_READY;
  }

  ZeroMem (&Rec, sizeof (Rec));
  LoadState   = LiuqinNvramFresh;
  WriteBFirst = TRUE;
  (VOID)LiuqinLoadBootGuardRecord (&Rec, &LoadState, &WriteBFirst);

  LiuqinComputeMenuGeometry (Content, &Layout, Pills);
  liuqin_stage0_menu_init (&Menu, (LiuqinBootTarget)Rec.default_target, 0u, LQ_TRUE);

  ScreenW = ((Gop->Mode != NULL) && (Gop->Mode->Info != NULL) && (Gop->Mode->Info->HorizontalResolution > 0u))
              ? Gop->Mode->Info->HorizontalResolution
              : (Content->X + Content->Width);
  ScreenH = ((Gop->Mode != NULL) && (Gop->Mode->Info != NULL) && (Gop->Mode->Info->VerticalResolution > 0u))
              ? Gop->Mode->Info->VerticalResolution
              : (Content->Y + Content->Height);

  AbsPtr = NULL;
  Status = gBS->LocateProtocol (&gEfiAbsolutePointerProtocolGuid, NULL, (VOID **)&AbsPtr);
  if (EFI_ERROR (Status)) {
    AbsPtr = NULL;
  }

  Timer  = NULL;
  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Timer);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  /* UEFI SetTimer trigger time is in 100 ns units (1 ms = 10,000 ticks). */
  gBS->SetTimer (Timer, TimerPeriodic, ((UINT64)LIUQIN_POLL_INTERVAL_MS * 10000ULL));

  EventCount           = 0u;
  Events[EventCount++] = Timer;
  if ((gST != NULL) && (gST->ConIn != NULL) && (gST->ConIn->WaitForKey != NULL)) {
    Events[EventCount++] = gST->ConIn->WaitForKey;
  }

  if ((AbsPtr != NULL) && (AbsPtr->WaitForInput != NULL)) {
    Events[EventCount++] = AbsPtr->WaitForInput;
  }

  switch (LoadState) {
    case LiuqinNvramRecoveredA:
      UnicodeSPrint (StatusLine, sizeof (StatusLine), L"Boot Guard: recovered from Copy A (Slot %a, %u/%u)", SlotChar (Rec.active_slot), (UINT32)Rec.boot_attempts, (UINT32)Rec.max_attempts);
      break;
    case LiuqinNvramRecoveredB:
      UnicodeSPrint (StatusLine, sizeof (StatusLine), L"Boot Guard: recovered from Copy B (Slot %a, %u/%u)", SlotChar (Rec.active_slot), (UINT32)Rec.boot_attempts, (UINT32)Rec.max_attempts);
      break;
    case LiuqinNvramCorruptReset:
      UnicodeSPrint (StatusLine, sizeof (StatusLine), L"Boot Guard: NVRAM corrupt, reset to defaults");
      break;
    case LiuqinNvramFresh:
      UnicodeSPrint (StatusLine, sizeof (StatusLine), L"Boot Guard: fresh defaults (Slot %a, 0/%u)", SlotChar (Rec.active_slot), (UINT32)Rec.max_attempts);
      break;
    case LiuqinNvramHealthy:
    default:
      UnicodeSPrint (StatusLine, sizeof (StatusLine), L"Boot Guard: Slot %a | Strikes %u/%u | Ready", SlotChar (Rec.active_slot), (UINT32)Rec.boot_attempts, (UINT32)Rec.max_attempts);
      break;
  }

  RenderBootGuardUi (Gop, Content, &Layout, Pills, &Rec, &Menu, LoadState);
  PushStatusLine (This, DrawStatus, 0u, StatusLine);
  PushStatusLine (This, DrawStatus, 1u, L"Vol/Arrows: Select | Power/Enter/Tap: Confirm | S/V/P/T: Flags | R: Reset | Esc: Back");

  WasTouchDown = FALSE;
  ExitLoop     = FALSE;

  while (!ExitLoop) {
    NeedRedraw = FALSE;
    Signaled   = 0u;

    Status = gBS->WaitForEvent (EventCount, Events, &Signaled);
    if (EFI_ERROR (Status)) {
      break;
    }

    //
    // Poll keyboard / volume / power keys from SimpleTextIn.
    //
    if ((gST != NULL) && (gST->ConIn != NULL)) {
      while (!ExitLoop && !EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
        LiuqinStage0Key  Stage0Key;

        if ((Key.UnicodeChar == L's') || (Key.UnicodeChar == L'S')) {
          ToggleFlagPill (0u, &Rec, &WriteBFirst, StatusLine, sizeof (StatusLine));
          NeedRedraw = TRUE;
          continue;
        }

        if ((Key.UnicodeChar == L'v') || (Key.UnicodeChar == L'V')) {
          ToggleFlagPill (1u, &Rec, &WriteBFirst, StatusLine, sizeof (StatusLine));
          NeedRedraw = TRUE;
          continue;
        }

        if ((Key.UnicodeChar == L'p') || (Key.UnicodeChar == L'P')) {
          ToggleFlagPill (2u, &Rec, &WriteBFirst, StatusLine, sizeof (StatusLine));
          NeedRedraw = TRUE;
          continue;
        }

        if ((Key.UnicodeChar == L't') || (Key.UnicodeChar == L'T')) {
          ToggleFlagPill (3u, &Rec, &WriteBFirst, StatusLine, sizeof (StatusLine));
          NeedRedraw = TRUE;
          continue;
        }

        if ((Key.UnicodeChar == L'r') || (Key.UnicodeChar == L'R')) {
          EFI_STATUS  SaveSt;

          ResetThreeStrikeCounter (&Rec);
          SaveSt = LiuqinSaveBootGuardRecord (&Rec, &WriteBFirst);
          UnicodeSPrint (
            StatusLine,
            sizeof (StatusLine),
            L"3-strike counter reset (0/%u, NVRAM %a)",
            (UINT32)Rec.max_attempts,
            EFI_ERROR (SaveSt) ? "err" : "saved"
            );
          NeedRedraw = TRUE;
          continue;
        }

        if ((Key.UnicodeChar == L'a') || (Key.UnicodeChar == L'A') ||
            (Key.UnicodeChar == L'b') || (Key.UnicodeChar == L'B'))
        {
          EFI_STATUS  SaveSt;

          Rec.active_slot = (Rec.active_slot == (lq_u8_t)LIUQIN_BOOT_SLOT_A)
                              ? (lq_u8_t)LIUQIN_BOOT_SLOT_B
                              : (lq_u8_t)LIUQIN_BOOT_SLOT_A;
          SaveSt = LiuqinSaveBootGuardRecord (&Rec, &WriteBFirst);
          UnicodeSPrint (
            StatusLine,
            sizeof (StatusLine),
            L"Active slot switched to %a (NVRAM %a)",
            SlotChar (Rec.active_slot),
            EFI_ERROR (SaveSt) ? "err" : "saved"
            );
          NeedRedraw = TRUE;
          continue;
        }

        if ((Key.UnicodeChar >= L'1') && (Key.UnicodeChar <= L'4')) {
          UINT32  DirectIdx = (UINT32)(Key.UnicodeChar - L'1');

          Menu.selected_index  = DirectIdx;
          Menu.selected_target = (LiuqinBootTarget)DirectIdx;
          Menu.confirmed       = LQ_TRUE;
          ApplyTargetSelection (Menu.selected_target, &Rec, &WriteBFirst, StatusLine, sizeof (StatusLine));
          NeedRedraw = TRUE;
          ExitLoop   = TRUE;
          break;
        }

        Stage0Key = TranslateKeyToStage0 (&Key);
        if (Stage0Key == LIUQIN_KEY_ESC_PAUSE) {
          (VOID)liuqin_stage0_menu_handle_key (&Menu, LIUQIN_KEY_ESC_PAUSE);
          UnicodeSPrint (StatusLine, sizeof (StatusLine), L"Returning to UniXNU menu");
          ExitLoop = TRUE;
          break;
        }

        if (Stage0Key != LIUQIN_KEY_NONE) {
          if (liuqin_stage0_menu_handle_key (&Menu, Stage0Key)) {
            ApplyTargetSelection (Menu.selected_target, &Rec, &WriteBFirst, StatusLine, sizeof (StatusLine));
            ExitLoop = TRUE;
          } else {
            UnicodeSPrint (StatusLine, sizeof (StatusLine), L"Highlighted: %a", ShortTargetName ((lq_u8_t)Menu.selected_target));
          }

          NeedRedraw = TRUE;
        }
      }
    }

    //
    // Poll touchscreen events from EFI_ABSOLUTE_POINTER_PROTOCOL.
    //
    if (!ExitLoop && (AbsPtr != NULL)) {
      ZeroMem (&TouchState, sizeof (TouchState));
      if (!EFI_ERROR (AbsPtr->GetState (AbsPtr, &TouchState))) {
        BOOLEAN  IsTouchDown = ((TouchState.ActiveButtons & EFI_ABSP_TouchActive) != 0u);

        if (IsTouchDown && !WasTouchDown) {
          UINT32  ScreenX = 0u;
          UINT32  ScreenY = 0u;

          if (LiuqinMapTouchToScreen (AbsPtr, &TouchState, ScreenW, ScreenH, &ScreenX, &ScreenY) &&
              (ScreenX >= Content->X) && (ScreenX < (Content->X + Content->Width)) &&
              (ScreenY >= Content->Y) && (ScreenY < (Content->Y + Content->Height)))
          {
            UINT32            LocalX = ScreenX - Content->X;
            UINT32            LocalY = ScreenY - Content->Y;
            UINT32            PillIdx = 0u;
            LiuqinBootTarget  HitTarget = LIUQIN_BOOT_TARGET_MACOS;

            if (HitTestFlagPills (Pills, LocalX, LocalY, &PillIdx)) {
              ToggleFlagPill (PillIdx, &Rec, &WriteBFirst, StatusLine, sizeof (StatusLine));
              NeedRedraw = TRUE;
            } else if (liuqin_stage0_hit_test (&Layout, LocalX, LocalY, &HitTarget)) {
              if (liuqin_stage0_menu_handle_touch (&Menu, &Layout, LocalX, LocalY, LQ_FALSE)) {
                ApplyTargetSelection (Menu.selected_target, &Rec, &WriteBFirst, StatusLine, sizeof (StatusLine));
                ExitLoop = TRUE;
              }

              NeedRedraw = TRUE;
            } else {
              (VOID)liuqin_stage0_menu_handle_touch (&Menu, &Layout, LocalX, LocalY, LQ_FALSE);
              UnicodeSPrint (StatusLine, sizeof (StatusLine), L"Tap a target card or flag pill (Esc to exit)");
              NeedRedraw = TRUE;
            }
          }
        }

        WasTouchDown = IsTouchDown;
      }
    }

    if (Signaled == 0u) {
      (VOID)liuqin_stage0_menu_tick (&Menu, LIUQIN_POLL_INTERVAL_MS);
    }

    if (NeedRedraw) {
      RenderBootGuardUi (Gop, Content, &Layout, Pills, &Rec, &Menu, LoadState);
      PushStatusLine (This, DrawStatus, 0u, StatusLine);
    } else if (ExitLoop) {
      PushStatusLine (This, DrawStatus, 0u, StatusLine);
    }
  }

  gBS->SetTimer (Timer, TimerCancel, 0);
  gBS->CloseEvent (Timer);
  return EFI_SUCCESS;
}

STATIC UNIXNU_MENU_PLUGIN_PROTOCOL  mLiuqinBootGuardPlugin = {
  UNIXNU_MENU_PLUGIN_PROTOCOL_SIGNATURE,
  UNIXNU_MENU_PLUGIN_PROTOCOL_VERSION,
  L"Liuqin Boot Guard & Multi-Boot",
  LiuqinBootGuardPluginRun
};

EFI_STATUS
EFIAPI
LiuqinBootGuardDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  );

EFI_STATUS
EFIAPI
LiuqinBootGuardDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  (VOID)SystemTable;

  if (gBS == NULL) {
    return EFI_NOT_READY;
  }

  Status = gBS->InstallProtocolInterface (
                  &ImageHandle,
                  &gUniXNUMenuPluginProtocolGuid,
                  EFI_NATIVE_INTERFACE,
                  &mLiuqinBootGuardPlugin
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "LiuqinBootGuardDxe: failed to install menu plugin: %r\n", Status));
  } else {
    DEBUG ((DEBUG_INFO, "LiuqinBootGuardDxe: installed Stage 0 Boot Guard menu plugin\n"));
  }

  return Status;
}
