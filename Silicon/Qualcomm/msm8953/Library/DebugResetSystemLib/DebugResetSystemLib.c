/** @file
  Debug Anti-Reboot ResetSystemLib for Xiaomi Mi A1 (MSM8953).

  Instead of issuing PSCI SYSTEM_RESET / SYSTEM_OFF and losing on-screen
  diagnostics, this library logs the reset request (type, status, caller PC),
  paints an unmistakable orange status bar at the bottom of the display, and
  halts indefinitely while keeping the APCS hardware watchdog disabled.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/Dwc3UsbSerialLib.h>
#include <Library/PcdLib.h>
#include <Library/PrintLib.h>
#include <Library/ResetSystemLib.h>
#include <Library/SerialPortLib.h>

#define APCS_WDOG_RST_REG       0x0B017004ULL
#define APCS_WDOG_EN_REG        0x0B017008ULL
#define APCS_WDOG_BARK_VAL_REG  0x0B017010ULL
#define APCS_WDOG_BITE_VAL_REG  0x0B017014ULL

STATIC
VOID
KeepWatchdogDisabled (
  VOID
  )
{
  *(volatile UINT32 *)(UINTN)APCS_WDOG_EN_REG       = 0;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_BARK_VAL_REG = 0xFFFFFFFF;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_BITE_VAL_REG = 0xFFFFFFFF;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_RST_REG      = 1;
  MemoryFence ();
}

STATIC
VOID
PaintResetBanner (
  IN UINT32  Color
  )
{
  UINT32           FbBase;
  UINT32           Width;
  UINT32           Height;
  UINTN            StartRow;
  UINTN            NumRows;
  volatile UINT32  *Fb;
  UINTN            Row;
  UINTN            Col;

  FbBase = FixedPcdGet32 (PcdMipiFrameBufferAddress);
  Width  = FixedPcdGet32 (PcdMipiFrameBufferWidth);
  Height = FixedPcdGet32 (PcdMipiFrameBufferHeight);
  if (FbBase == 0 || Width == 0 || Height < 40) {
    return;
  }

  NumRows  = 32;
  StartRow = Height - NumRows;
  Fb       = (volatile UINT32 *)(UINTN)FbBase;

  for (Row = StartRow; Row < Height; Row++) {
    for (Col = 0; Col < Width; Col++) {
      Fb[Row * Width + Col] = Color;
    }
  }

  WriteBackInvalidateDataCacheRange (
    (VOID *)((UINTN)Fb + StartRow * Width * 4),
    NumRows * Width * 4
    );
}

STATIC
VOID
TrapAndHoldReset (
  IN CONST CHAR8     *ResetKind,
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData,
  IN VOID            *CallerAddr
  )
{
  CHAR8  Buf[256];
  UINTN  Len;

  KeepWatchdogDisabled ();

  Len = AsciiSPrint (
          Buf,
          sizeof (Buf),
          "\n========================================\n"
          "*** AUTO-REBOOT BLOCKED (%a) ***\n"
          "Type=%d Status=%r DataSize=%u\n"
          "Caller=0x%016lx Data=%p\n"
          "Hold POWER 10s to reboot to Android\n"
          "========================================\n",
          ResetKind,
          (UINT32)ResetType,
          ResetStatus,
          (UINT32)DataSize,
          (UINT64)(UINTN)CallerAddr,
          ResetData
          );
  SerialPortWrite ((UINT8 *)Buf, Len);

  // Orange banner at the bottom of the display indicates blocked reset
  PaintResetBanner (0x00FF8000);

  // Drop into interactive live USB debug monitor (never auto-reboots)
  Dwc3UsbDebugMonitor (ResetKind, FALSE);
}

VOID
EFIAPI
ResetCold (
  VOID
  )
{
  TrapAndHoldReset ("ResetCold", EfiResetCold, EFI_SUCCESS, 0, NULL, RETURN_ADDRESS (0));
}

VOID
EFIAPI
ResetWarm (
  VOID
  )
{
  TrapAndHoldReset ("ResetWarm", EfiResetWarm, EFI_SUCCESS, 0, NULL, RETURN_ADDRESS (0));
}

VOID
EFIAPI
ResetShutdown (
  VOID
  )
{
  TrapAndHoldReset ("ResetShutdown", EfiResetShutdown, EFI_SUCCESS, 0, NULL, RETURN_ADDRESS (0));
}

VOID
EFIAPI
ResetPlatformSpecific (
  IN UINTN  DataSize,
  IN VOID   *ResetData
  )
{
  TrapAndHoldReset ("ResetPlatformSpecific", EfiResetPlatformSpecific, EFI_SUCCESS, DataSize, ResetData, RETURN_ADDRESS (0));
}

VOID
EFIAPI
ResetSystem (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  TrapAndHoldReset ("ResetSystem", ResetType, ResetStatus, DataSize, ResetData, RETURN_ADDRESS (0));
}
