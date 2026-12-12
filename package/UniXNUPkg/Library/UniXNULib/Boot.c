/** @file
  Entry execution.

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Internal.h"

#include <Library/SerialPortLib.h>

#include <Guid/Fdt.h>
#include <Protocol/UniXNULoader.h>

//
// Panel progress beacons (bring-up only).
//
// The UniXNU UI draws into the GOP framebuffer the vendor LK reports
// (0xFC16F000), but this panel scans frame 1 at 0xFD619000 - the buffer the
// firmware console (FrameBufferSerialPortLib) writes. So the menu is invisible
// and every log line after the panel is yielded is lost. A coloured band in
// that scanned frame is the only progress channel left:
//
//   stage 0  UniXNUBootEntry entered          red
//   stage 1  device tree prepared             yellow
//   stage 2  loader protocol found            green
//   stage 3  about to call Loader->Boot       blue
//   stage 4  Loader->Boot returned            white
//
#define UNIXNU_MARK_BASE    0xFD619000ULL
#define UNIXNU_MARK_WIDTH   2944U
#define UNIXNU_MARK_ROWS    12U
#define UNIXNU_MARK_TOP     1780U   /* bottom 60 rows of 1840: away from the console */
#define UNIXNU_MARK_STAGES  5U

//
// Hardware watchdog armed just before the hand-off (see RunXnu): TOPRGU at
// 0x1C00A000, the MT6897 address the kernel patch and the preloader use.
//
#define TB375FC_TOPRGU_BASE  0x1C00A000ULL
#define TB375FC_WDT_SECONDS  20U

//
// The Linux ramoops PMSG ring the firmware log and Entry.S's K0a/K0b markers go
// to (DBGC header: sig, start, size, then data).
//
#define TB375FC_RING_PA     0x480f0000ULL
#define TB375FC_RING_BYTES  0x80000U
#define TB375FC_RING_SIG    0x43474244U

STATIC CONST UINT32  mMarkColors[UNIXNU_MARK_STAGES] = {
  0xFF0000FF,   /* stage 0: entry               red    */
  0xFF00FFFF,   /* stage 1: device tree ready   yellow */
  0xFF00FF00,   /* stage 2: loader protocol     green  */
  0xFFFF0000,   /* stage 3: before Loader->Boot blue   */
  0xFFFFFFFF    /* stage 4: Loader->Boot back   white  */
};

//
// Repaint every band up to Stage, not just the new one: the firmware console
// clears the panel when it takes the screen back, which wipes the bands drawn
// before that point.
//
STATIC
VOID
UniXNUMark (
  IN UINTN  Stage
  )
{
  volatile UINT32  *Pixel;
  UINTN            Band;
  UINTN            Index;
  UINTN            Count;

  for (Band = 0; (Band <= Stage) && (Band < UNIXNU_MARK_STAGES); Band++) {
    Pixel = (volatile UINT32 *)(UINTN)(UNIXNU_MARK_BASE +
                                       (UINT64)(UNIXNU_MARK_TOP + Band * UNIXNU_MARK_ROWS) *
                                       UNIXNU_MARK_WIDTH * sizeof (UINT32));
    Count = (UINTN)UNIXNU_MARK_ROWS * UNIXNU_MARK_WIDTH;
    for (Index = 0; Index < Count; Index++) {
      Pixel[Index] = mMarkColors[Band];
    }
  }
}

STATIC
EFI_STATUS
RunAction (
  IN UNIXNU_ENTRY  *Entry
  )
{
  switch (Entry->Action) {
    case UniXNUActionReset:
      UniXNULog ("action: reset");
      gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
      break;
    case UniXNUActionShutdown:
      UniXNULog ("action: shutdown");
      gRT->ResetSystem (EfiResetShutdown, EFI_SUCCESS, 0, NULL);
      break;
    case UniXNUActionExit:
      UniXNULog ("action: exit");
      return EFI_SUCCESS;
    default:
      break;
  }

  return EFI_UNSUPPORTED;
}

//
// Seam for Darwin-style payloads; see Docs/Boundaries.md.
//
STATIC
EFI_STATUS
RunXnu (
  IN UNIXNU_CONFIG *Config,
  IN UNIXNU_ENTRY  *Entry,
  IN VOID      *Fdt,
  IN UINTN     FdtSize,
  IN VOID      *Ramdisk,
  IN UINTN     RamdiskSize
  )
{
  EFI_STATUS                     Status;
  UNIXNU_LOADER_PROTOCOL  *Loader;
  UNIXNU_LOADER_BOOT_REQUEST     Request;
  UNIXNU_LOADER_KEXT             *Kexts;
  UINTN                         KextCount;

  Status = gBS->LocateProtocol (&gUniXNULoaderProtocolGuid, NULL, (VOID **)&Loader);
  if (EFI_ERROR (Status)) {
    UniXNULog ("xnu: no loader protocol installed; UniXNU does not provide one");
    return EFI_UNSUPPORTED;
  }

  UniXNUMark (2);

  if (((Loader->Revision != UNIXNU_LOADER_REVISION_1) &&
       (Loader->Revision != UNIXNU_LOADER_REVISION)) || (Loader->Boot == NULL))
  {
    UniXNULog ("xnu: unsupported loader revision or missing Boot callback");
    return EFI_UNSUPPORTED;
  }

  Status = UniXNUStageKexts (Config, Entry, &Kexts, &KextCount);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if ((KextCount != 0) && (Loader->Revision == UNIXNU_LOADER_REVISION_1)) {
    UniXNULog ("xnu: loader revision 1 cannot accept kexts");
    UniXNUFreeKexts (Kexts, KextCount);
    return EFI_UNSUPPORTED;
  }

  ZeroMem (&Request, sizeof (Request));
  Request.Volume         = Entry->Volume;
  Request.KernelPath     = Entry->Path;
  Request.BootArgs       = Entry->Args;
  Request.DeviceTree     = Fdt;
  Request.DeviceTreeSize = FdtSize;
  Request.Ramdisk        = Ramdisk;
  Request.RamdiskSize    = RamdiskSize;
  Request.Kexts          = Kexts;
  Request.KextCount      = KextCount;
  UniXNULog ("xnu: handing off %u staged kext(s) to loader", (UINT32)KextCount);

  //
  // Bring-up (2026-12-12, Plan B): arm TOPRGU before the hand-off.
  //
  // XNU can end in a fault that is taken by the firmware's own exception
  // vectors, and their CPU-state dump then faults again: the guard prints one
  // line and deadloops. Nothing in software ever resets the SoC from there (the
  // kernel's panic funnel is never reached), so the ramoops ring with the log
  // dies with the next cold boot. A hardware watchdog armed here keeps counting
  // across the jump - the kernel runs with hakios-wdt=0 and therefore never
  // kicks it - so a hang still ends in a WARM reset, DRAM keeps the ring, and
  // UniXNUDumpKernelLog prints it on the next start.
  //
  // Register values are the kernel patch's (hakios-ramoops-console.patch
  // hk_kick/hk_backstop) and the preloader's: MODE key|0x7d, LENGTH 64 ticks
  // per second, RESTART 0x1971.
  //
  {
    volatile UINT32  *Wdt;

    Wdt    = (volatile UINT32 *)(UINTN)TB375FC_TOPRGU_BASE;
    Wdt[1] = ((TB375FC_WDT_SECONDS * 64U) << 5) | 0x8U;
    Wdt[2] = 0x1971U;
    Wdt[0] = 0x2200007DU;
    UniXNULog ("boot: TOPRGU armed for %u s, never kicked", TB375FC_WDT_SECONDS);
  }

  //
  // Bring-up (2026-12-13): the ring's state and its tail, on the last lines before
  // the hand-off, where they stay on the panel.
  //
  // Entry.S writes "[HAKIOS-DB] K0a" right before the MMU goes off and
  // "[HAKIOS-DB] K0b" right before `br x1`, so the tail of the previous boot's
  // ring says how far the hand-off got: K0b present = the kernel entry was
  // branched to; only K0a = the MMU-off tail never ran.
  //
  {
    volatile UINT32  *Ring;
    CHAR8            Probe[300];
    UINTN            ProbeLength;
    CHAR8            Tail[240];
    UINT32           At;
    UINT32           Size;
    UINT32           Cap;
    UINT32           Length;
    UINT32           Position;
    UINT32           Index;
    UINT8            Byte;

    Ring         = (volatile UINT32 *)(UINTN)TB375FC_RING_PA;
    ProbeLength  = AsciiSPrint (
                     Probe,
                     sizeof (Probe),
                     "UNIXNU-RING sig=%08x at=%08x size=%08x\r\n",
                     Ring[0],
                     Ring[1],
                     Ring[2]
                     );
    SerialPortWrite ((UINT8 *)Probe, ProbeLength);

    At  = Ring[1];
    Size = Ring[2];
    Cap = (UINT32)TB375FC_RING_BYTES - 12U;
    if ((Ring[0] == TB375FC_RING_SIG) && (At < Cap) && (Size <= Cap) && (Size > 0)) {
      Length   = (Size < 220U) ? Size : 220U;
      Position = (At + Cap - Length) % Cap;
      for (Index = 0; Index < Length; Index++) {
        Byte         = *(volatile UINT8 *)(UINTN)(TB375FC_RING_PA + 12U + Position);
        Tail[Index] = ((Byte >= 32) && (Byte < 127)) ? (CHAR8)Byte : '.';
        Position    = (Position + 1U == Cap) ? 0U : Position + 1U;
      }

      Tail[Length] = 0;
      SerialPortWrite ((UINT8 *)"UNIXNU-RING tail: ", 18);
      SerialPortWrite ((UINT8 *)Tail, Length);
      SerialPortWrite ((UINT8 *)"\r\n", 2);
    }
  }

  UniXNUMark (3);
  Status = Loader->Boot (Loader, &Request);
  UniXNUMark (4);
  UniXNUFreeKexts (Kexts, KextCount);
  return Status;
}

EFI_STATUS
UniXNUBootEntry (
  IN EFI_HANDLE  ImageHandle,
  IN UNIXNU_CONFIG   *Config,
  IN UNIXNU_ENTRY    *Entry
  )
{
  EFI_STATUS                 Status;
  VOID                       *Fdt;
  UINTN                      FdtSize;
  VOID                       *Initrd;
  UINTN                      InitrdSize;
  EFI_HANDLE                 InitrdHandle;
  EFI_DEVICE_PATH_PROTOCOL   *Path;
  EFI_HANDLE                 Image;
  EFI_LOADED_IMAGE_PROTOCOL  *Loaded;
  UINTN                      ExitDataSize;
  CHAR16                     *ExitData;
  VOID                       *FirmwareFdt;

  UniXNULog ("boot: entry '%a' (%s)", (Entry->Id != NULL) ? Entry->Id : "?", Entry->Title);
  UniXNUMark (0);

  if (Entry->KextConfigError) {
    UniXNULog ("kext: invalid entry configuration; boot refused");
    return EFI_INVALID_PARAMETER;
  }

  if (Entry->Type == UniXNUEntryAction) {
    return RunAction (Entry);
  }

  Fdt          = NULL;
  FdtSize      = 0;
  Initrd       = NULL;
  InitrdSize   = 0;
  InitrdHandle = NULL;

  UniXNUSetEntryVariables (Entry);

  if (EFI_ERROR (EfiGetSystemConfigurationTable (&gFdtTableGuid, &FirmwareFdt))) {
    FirmwareFdt = NULL;
  }

  Status = UniXNUPrepareDeviceTree (Config, Entry, &Fdt, &FdtSize);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  UniXNUMark (1);

  if (Entry->Initrd != NULL) {
    Status = UniXNUReadFile (Entry->Volume, Entry->Initrd, &Initrd, &InitrdSize);
    if (EFI_ERROR (Status)) {
      UniXNULog ("boot: cannot read initrd %s: %r", Entry->Initrd, Status);
      goto Done;
    }

    if (Entry->Type != UniXNUEntryXnu) {
      Status = UniXNUInstallInitrd (Initrd, InitrdSize, &InitrdHandle);
      if (EFI_ERROR (Status)) {
        UniXNULog ("boot: cannot publish initrd: %r", Status);
        goto Done;
      }

      UniXNULog ("boot: initrd %s, %u bytes on LoadFile2 initrd media", Entry->Initrd, (UINT32)InitrdSize);
    }
  }

  if (Entry->Type == UniXNUEntryXnu) {
    Status = RunXnu (Config, Entry, Fdt, FdtSize, Initrd, InitrdSize);
    goto Done;
  }

  //
  // efi and linux: a Linux kernel with the EFI stub is an EFI image whose
  // command line is its LoadOptions; initrd and DTB are published above.
  //
  Path = UniXNUResolveImagePath (Entry->Volume, Entry->Path);
  if (Path == NULL) {
    UniXNULog ("boot: cannot resolve %s", Entry->Path);
    Status = EFI_NOT_FOUND;
    goto Done;
  }

  Image  = NULL;
  Status = gBS->LoadImage (FALSE, ImageHandle, Path, NULL, 0, &Image);
  FreePool (Path);
  if (EFI_ERROR (Status)) {
    if ((Status == EFI_SECURITY_VIOLATION) && (Image != NULL)) {
      gBS->UnloadImage (Image);
    }

    UniXNULog ("boot: LoadImage %s: %r", Entry->Path, Status);
    goto Done;
  }

  if ((Entry->Args != NULL) &&
      !EFI_ERROR (gBS->HandleProtocol (Image, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded)))
  {
    Loaded->LoadOptions     = Entry->Args;
    Loaded->LoadOptionsSize = (UINT32)StrSize (Entry->Args);
  }

  UniXNULog ("boot: starting %s", Entry->Path);
  ExitData     = NULL;
  ExitDataSize = 0;
  Status       = gBS->StartImage (Image, &ExitDataSize, &ExitData);
  UniXNULog ("boot: %s returned %r", Entry->Path, Status);
  if (ExitData != NULL) {
    FreePool (ExitData);
  }

Done:
  //
  // The payload came back: put the firmware's own tree back so the next
  // entry starts from the same state.
  //
  if (Fdt != NULL) {
    gBS->InstallConfigurationTable (&gFdtTableGuid, FirmwareFdt);
  }

  UniXNUUninstallInitrd (InitrdHandle);
  if (Initrd != NULL) {
    FreePool (Initrd);
  }

  return Status;
}
