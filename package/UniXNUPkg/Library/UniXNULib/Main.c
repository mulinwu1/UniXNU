/** @file
  UniXNURun() and logging.

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Internal.h"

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
  UINTN            Line;
  UINTN            Column;

  if ((X >= UNIXNU_PANEL_WIDTH) || (Y >= UNIXNU_PANEL_ROWS)) {
    return;
  }

  for (Line = 0; (Line < Height) && ((Y + Line) < UNIXNU_PANEL_ROWS); Line++) {
    Row = (volatile UINT32 *)(UINTN)(UNIXNU_PANEL_BASE +
                                     (UINT64)(Y + Line) * UNIXNU_PANEL_WIDTH * sizeof (UINT32) +
                                     (UINT64)X * sizeof (UINT32));
    for (Column = 0; (Column < Width) && ((X + Column) < UNIXNU_PANEL_WIDTH); Column++) {
      Row[Column] = Color;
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
