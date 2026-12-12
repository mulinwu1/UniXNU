/** @file
  UniXNURun() and logging.

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Internal.h"

#include <Library/MemoryAllocationLib.h>
#include <Library/SerialPortLib.h>
#include <Protocol/SerialIo.h>

STATIC EFI_SERIAL_IO_PROTOCOL  *mSerial;

//
// Bring-up: freeze the panel with the boot outcome.
//
// Paints the five stage bands, then the entry's status (low six bits, decimal,
// two digits) as large seven-segment digits, and then never returns. The panel
// is the only output this board has once the menu owns it, and the console
// clears the screen when it takes the panel back, so the picture has to be
// drawn last and stay.
//
#define UNIXNU_PANEL_BASE   0xFD619000ULL
#define UNIXNU_PANEL_WIDTH  2944U
#define UNIXNU_PANEL_ROWS   1840U

//
// Two frames, because the panel switches between them: LK leaves its logo in
// frame 0 (0xFC16F000, the base the GOP reports) and the firmware console
// writes frame 1 (0xFD619000). Measured 2026-12-12: the marks appeared and
// then the panel went back to the logo frame, so painting both keeps the
// evidence visible whichever frame is scanned.
//
STATIC CONST UINT64  mPanelBases[2] = { 0xFC16F000ULL, 0xFD619000ULL };

STATIC
VOID
UniXNUFillRect (
  IN UINTN   X,
  IN UINTN   Y,
  IN UINTN   Width,
  IN UINTN   Height,
  IN UINT32  Color
  )
{
  volatile UINT32  *Row;
  UINTN            Frame;
  UINTN            Line;
  UINTN            Column;

  if ((X >= UNIXNU_PANEL_WIDTH) || (Y >= UNIXNU_PANEL_ROWS)) {
    return;
  }

  for (Frame = 0; Frame < 2; Frame++) {
    for (Line = 0; (Line < Height) && ((Y + Line) < UNIXNU_PANEL_ROWS); Line++) {
      Row = (volatile UINT32 *)(UINTN)(mPanelBases[Frame] +
                                       (UINT64)(Y + Line) * UNIXNU_PANEL_WIDTH * sizeof (UINT32) +
                                       (UINT64)X * sizeof (UINT32));
      for (Column = 0; (Column < Width) && ((X + Column) < UNIXNU_PANEL_WIDTH); Column++) {
        Row[Column] = Color;
      }
    }
  }
}

//
// Seven-segment digit 0-9. Bits: 0 a (top), 1 b (top right), 2 c (bottom
// right), 3 d (bottom), 4 e (bottom left), 5 f (top left), 6 g (middle).
//
STATIC CONST UINT8  mSegments[10] = {
  0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F
};

STATIC
VOID
UniXNUSevenSegment (
  IN UINTN   X,
  IN UINTN   Y,
  IN UINTN   Width,
  IN UINTN   Height,
  IN UINTN   Thickness,
  IN UINT8   Segments,
  IN UINT32  Color
  )
{
  UINTN  Half;

  Half = Height / 2;
  if ((Segments & 0x01) != 0) {
    UniXNUFillRect (X + Thickness, Y, Width - 2 * Thickness, Thickness, Color);
  }
  if ((Segments & 0x20) != 0) {
    UniXNUFillRect (X, Y + Thickness, Thickness, Half - Thickness, Color);
  }
  if ((Segments & 0x02) != 0) {
    UniXNUFillRect (X + Width - Thickness, Y + Thickness, Thickness, Half - Thickness, Color);
  }
  if ((Segments & 0x40) != 0) {
    UniXNUFillRect (X + Thickness, Y + Half - Thickness / 2, Width - 2 * Thickness, Thickness, Color);
  }
  if ((Segments & 0x10) != 0) {
    UniXNUFillRect (X, Y + Half, Thickness, Half - Thickness, Color);
  }
  if ((Segments & 0x04) != 0) {
    UniXNUFillRect (X + Width - Thickness, Y + Half, Thickness, Half - Thickness, Color);
  }
  if ((Segments & 0x08) != 0) {
    UniXNUFillRect (X + Thickness, Y + Height - Thickness, Width - 2 * Thickness, Thickness, Color);
  }
}

STATIC
VOID
UniXNUHaltMarks (
  IN EFI_STATUS  Status
  )
{
  UINTN                Band;
  UINTN                Value;
  STATIC CONST UINT32  Colors[5] = { 0xFF0000FF, 0xFF00FFFF, 0xFF00FF00, 0xFFFF0000, 0xFFFFFFFF };

  for (Band = 0; Band < 5; Band++) {
    UniXNUFillRect (0, 1780 + Band * 12, 2944, 12, Colors[Band]);
  }

  //
  // EFI_STATUS low six bits; the high bit only says "error".
  //
  Value = (UINTN)(Status & 0x3F);
  UniXNUSevenSegment (300, 1250, 240, 400, 34, mSegments[Value / 10], 0xFFFF00FF);
  UniXNUSevenSegment (600, 1250, 240, 400, 34, mSegments[Value % 10], 0xFFFF00FF);

  for ( ; ;) {
    gBS->Stall (1000000);
  }
}

//
// Bring-up (2026-12-12, Plan B): the only record of an XNU run that never
// reaches panic() is the kernel console's copy in the ramoops PMSG ring at
// physical 0x480f0000 (u32 sig "DBGC", u32 start, u32 size, then the data; the
// kernel patch hakios-ramoops-console.patch writes it, the firmware log
// appends to the same ring). An exception that recurses inside the CPU-state
// dump leaves the panel scrolling that dump and nothing else, so: copy a window
// of the ring into RAM first (printing appends to the same ring), print it, and
// stop with the picture on the panel.
//
#define HK_RING_PA     0x480f0000ULL
#define HK_RING_BYTES  0x80000U
#define HK_RING_DATA   12U
#define HK_RING_SIG    0x43474244U   /* "DBGC" */
#define HK_RING_COPY   (64U * 1024U) /* window kept in RAM */
#define HK_DUMP_CTX    1400U

STATIC
VOID
UniXNUConsolePrint (
  IN CONST UINT8  *Text,
  IN UINTN        Len
  )
{
  CHAR8   Line[130];
  UINTN   Used;
  UINTN   Index;
  UINT8   Ch;

  Used = 0;
  for (Index = 0; Index < Len; Index++) {
    Ch = Text[Index];
    if (Ch == '\n') {
      Line[Used++] = '\r';
      Line[Used++] = '\n';
    } else if (Ch == '\t') {
      Line[Used++] = ' ';
    } else if ((Ch >= 32) && (Ch < 127)) {
      Line[Used++] = (CHAR8)Ch;
    } else {
      continue;
    }

    if (Used >= 126) {
      SerialPortWrite ((UINT8 *)Line, Used);
      Used = 0;
    }
  }

  if (Used != 0) {
    SerialPortWrite ((UINT8 *)Line, Used);
  }
}

//
// Copy [Offset, Offset + Len) of the ring into RAM, ring order.
//
STATIC
UINT8 *
UniXNURingCopy (
  IN UINT32  At,
  IN UINT32  Size,
  IN UINT32  Cap,
  IN UINT32  Offset,
  IN UINT32  Len
  )
{
  UINT8   *Copy;
  UINT32  Pos;
  UINT32  Index;

  if ((Offset >= Size) || (Len == 0)) {
    return NULL;
  }

  if ((Offset + Len) > Size) {
    Len = Size - Offset;
  }

  Copy = AllocatePool (Len);
  if (Copy == NULL) {
    return NULL;
  }

  Pos = (At + Cap - Size + Offset) % Cap;   /* oldest byte plus the offset */
  for (Index = 0; Index < Len; Index++) {
    Copy[Index] = *(volatile UINT8 *)(UINTN)(HK_RING_PA + HK_RING_DATA + Pos);
    Pos         = (Pos + 1 == Cap) ? 0 : Pos + 1;
  }

  return Copy;
}

STATIC
UINT32
UniXNURingFindLast (
  IN CONST UINT8  *Hay,
  IN UINT32       HayLen,
  IN CONST CHAR8  *Needle
  )
{
  UINT32  Len;
  UINT32  Index;
  UINT32  Hit;
  UINT32  Last;

  Len = (UINT32)AsciiStrLen (Needle);
  if ((Len == 0) || (HayLen < Len)) {
    return MAX_UINT32;
  }

  Last = MAX_UINT32;
  for (Index = 0; Index + Len <= HayLen; Index++) {
    for (Hit = 0; Hit < Len; Hit++) {
      if (Hay[Index + Hit] != (UINT8)Needle[Hit]) {
        break;
      }
    }

    if (Hit == Len) {
      Last = Index;
    }
  }

  return Last;
}

STATIC
VOID
UniXNUDumpKernelLog (
  VOID
  )
{
  volatile UINT32  *Hdr;
  UINT32           At;
  UINT32           Size;
  UINT32           Cap;
  UINT32           Window;
  UINT32           Offset;
  UINT32           Found;
  UINT32           Len;
  UINT8            *Copy;

  //
  // The colours are the only reliable channel: the firmware console text may
  // not reach this panel after the BDS hand-off. White = this code ran at all,
  // green = the ring gate matched below.
  //
  UniXNUFillRect (0, 1690, UNIXNU_PANEL_WIDTH, 20, 0xFFFFFFFF);

  Hdr  = (volatile UINT32 *)(UINTN)HK_RING_PA;
  At   = Hdr[1];
  Size = Hdr[2];
  Cap  = HK_RING_BYTES - HK_RING_DATA;
  if ((Hdr[0] != HK_RING_SIG) || (At >= Cap) || (Size > Cap) || (Size < 64)) {
    return;
  }

  Window = (Size < HK_RING_COPY) ? Size : HK_RING_COPY;
  Copy   = UniXNURingCopy (At, Size, Cap, Size - Window, Window);
  if (Copy == NULL) {
    return;
  }

  //
  // The kernel never reaches its panic funnel here: the ring only carries the
  // early markers (hakios_early_mark/hakios_mark, "[HAKIOS-XNU] K1.."), which is
  // exactly what we want to see - the last marker names the step the kernel did
  // not get past. An empty ring (no kernel text at all) booted normally.
  //
  Found = UniXNURingFindLast (Copy, Window, "[HAKIOS-XNU]");
  if (Found == MAX_UINT32) {
    FreePool (Copy);
    return;
  }

  UniXNUFillRect (0, 1716, UNIXNU_PANEL_WIDTH, 20, 0xFF00FF00);

  UniXNUConsolePrint (
    (CONST UINT8 *)"\r\n==== XNU ramoops ring, from the last kernel marker ====\r\n",
    sizeof ("\r\n==== XNU ramoops ring, from the last kernel marker ====\r\n") - 1
    );

  Offset = (Found < 40) ? 0 : (Found - 40);
  Len    = Window - Offset;
  if (Len > HK_DUMP_CTX) {
    Len = HK_DUMP_CTX;
  }

  UniXNUConsolePrint (Copy + Offset, Len);

  FreePool (Copy);

  for ( ; ;) {
    gBS->Stall (1000000);
  }
}

VOID
UniXNULogInit (
  VOID
  )
{
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiSerialIoProtocolGuid, NULL, (VOID **)&mSerial))) {
    mSerial = NULL;
  }
}

VOID
EFIAPI
UniXNULog (
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Args;
  CHAR8    Line[256];
  UINTN    Prefix;
  UINTN    Size;

  Prefix = AsciiSPrint (Line, sizeof (Line), "UNIXNU: ");
  VA_START (Args, Format);
  AsciiVSPrint (Line + Prefix, sizeof (Line) - Prefix - 2, Format, Args);
  VA_END (Args);
  AsciiStrCatS (Line, sizeof (Line), "\r\n");

  DEBUG ((PcdGet32 (PcdUniXNUDebugLevel), "%a", Line));
  if (mSerial != NULL) {
    Size = AsciiStrLen (Line);
    mSerial->Write (mSerial, &Size, Line);
  }
}

EFI_STATUS
EFIAPI
UniXNURun (
  IN EFI_HANDLE      ImageHandle,
  IN UNIXNU_HOST  Host
  )
{
  EFI_STATUS       Status;
  UNIXNU_CONFIG        Config;
  UNIXNU_UI            Ui;
  UNIXNU_INJECT_STATS  Stats;
  UINTN            Index;
  BOOLEAN          Countdown;
  UNIXNU_ENTRY         *Entry;
  UNIXNU_ENTRY         BootCopy;

  //
  // A boot manager waits for people; the 5 minute BDS watchdog does not.
  //
  gBS->SetWatchdogTimer (0, 0, 0, NULL);
  UniXNUDumpKernelLog ();
  UniXNULogInit ();
  UniXNULog (
    "UniXNU %a starting as %a, firmware %s rev 0x%x",
    UNIXNU_VERSION_STRING,
    (Host == UniXNUHostFirmware) ? "firmware boot option" : "application",
    (gST->FirmwareVendor != NULL) ? gST->FirmwareVendor : L"?",
    gST->FirmwareRevision
    );

  //
  // Storage may not be connected yet, whichever way UniXNU was entered. Started
  // from BDS it is because nothing has connected the controllers; started as a
  // DXE driver it is because the ramdisk BlockIo is dispatched before
  // UniXNURamDiskDxe installs it, so without this the initrd volume never gets a
  // SimpleFileSystem and payload discovery reports that no payload exists.
  //
  UniXNUConnectAll ();

  UniXNUConfigLoad (ImageHandle, &Config);
  UniXNULog (
    "config: %u entries, %u drivers, %u dt patches, %u acpi tables, %u slices, %u kits loaded, %u skipped",
    (UINT32)Config.EntryCount,
    (UINT32)Config.DriverCount,
    (UINT32)Config.PatchCount,
    (UINT32)Config.AcpiCount,
    (UINT32)Config.SliceCount,
    (UINT32)Config.KitsLoaded,
    (UINT32)Config.KitsSkipped
    );

  UniXNUPublishSlices (&Config);

  //
  // Drivers before the UI: an injected driver may provide the display or
  // the input device the menu needs.
  //
  ZeroMem (&Stats, sizeof (Stats));
  UniXNUInjectDrivers (ImageHandle, &Config, &Stats);
  UniXNUInjectAcpi (&Config, &Stats);

  UniXNUUiInit (&Config, &Ui);

  UnicodeSPrint (
    Ui.Info,
    sizeof (Ui.Info),
    L"drivers %u loaded / %u failed    kits %u    acpi %u",
    (UINT32)Stats.DriversLoaded,
    (UINT32)Stats.DriversFailed,
    (UINT32)Config.KitsLoaded,
    (UINT32)Stats.AcpiInstalled
    );

  Countdown = TRUE;
  for ( ; ;) {
    Index  = UniXNUMenuRun (&Ui, &Config, Countdown);
    Entry  = &Config.Entries[Index];
    BootCopy = *Entry;
    if (Entry->Confirm != NULL) {
      UINTN  Choice;

      if (!UniXNUMenuConfirm (&Ui, Entry, &Choice)) {
        UniXNULog ("menu: entry %u not confirmed", (UINT32)Index);
        UnicodeSPrint (Ui.Notice, sizeof (Ui.Notice), L"'%s' cancelled", Entry->Title);
        Countdown = FALSE;
        continue;
      }

      if (Entry->ConfirmCount > 0) {
        //
        // The chosen option's arguments follow the entry's own, on a copy: the entry itself stays as configured.
        //
        UINTN  Length = (Entry->Args != NULL ? StrLen (Entry->Args) : 0) + 1 + StrLen (Entry->ConfirmArgs[Choice]) + 1;

        BootCopy.Args = AllocateZeroPool (Length * sizeof (CHAR16));
        if (BootCopy.Args != NULL) {
          UnicodeSPrint (BootCopy.Args, Length * sizeof (CHAR16), L"%s %s", Entry->Args != NULL ? Entry->Args : L"", Entry->ConfirmArgs[Choice]);
        } else {
          BootCopy.Args = Entry->Args;
        }
      }
    }

    if ((Entry->Type == UniXNUEntryAction) && (Entry->Action == UniXNUActionTools)) {
      UniXNUMenuRunTools (&Ui, &Config);
      Countdown = FALSE;
      continue;
    }

    Status = UniXNUBootEntry (ImageHandle, &Config, &BootCopy);
    UniXNUHaltMarks (Status);
    if ((Entry->Type == UniXNUEntryAction) && (Entry->Action == UniXNUActionExit)) {
      return EFI_SUCCESS;
    }

    //
    // The payload returned or failed: back to the menu, without the
    // countdown so a broken default cannot loop on a machine with input.
    //
    UnicodeSPrint (Ui.Notice, sizeof (Ui.Notice), L"'%s' returned: %r", Entry->Title, Status);
    UniXNULog ("menu: entry %u returned %r", (UINT32)Index, Status);
    gBS->SetWatchdogTimer (0, 0, 0, NULL);
    Countdown = FALSE;
  }
}
