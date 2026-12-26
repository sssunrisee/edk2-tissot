/** @file
  MSM8953 Hardware ResetSystemLib (with Watchdog Auto-Reboot Protection)
  for Xiaomi Mi A1 (tissot).

  - Blocks accidental WatchdogTimerDxe auto-reboots (ResetStatus == EFI_TIMEOUT).
  - Executes all explicit user/UEFI reboot & shutdown commands cleanly on real
    MSM8953 hardware:
      * Reboot / ResetCold / ResetWarm   -> IMEM 0x77665501 + APCS WDT + PS_HOLD
      * Reboot to Bootloader / Fastboot  -> IMEM 0x77665500 + APCS WDT + PS_HOLD
      * Reboot to Recovery               -> IMEM 0x77665502 + APCS WDT + PS_HOLD
      * Reboot to EDL                    -> IMEM 0x77665508 + APCS WDT + PS_HOLD
      * Shutdown                         -> PSCI SYSTEM_OFF + PS_HOLD

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <PiDxe.h>
#include <Library/ArmSmcLib.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/Dwc3UsbSerialLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>
#include <Library/ResetSystemLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>

#define APCS_WDOG_RST_REG         0x0B017004ULL
#define APCS_WDOG_EN_REG          0x0B017008ULL
#define APCS_WDOG_BARK_VAL_REG    0x0B017010ULL
#define APCS_WDOG_BITE_VAL_REG    0x0B017014ULL

#define MPM2_PS_HOLD_REG          0x004AB000ULL
#define MSM8953_IMEM_RESTART_REG  0x0860065CULL

#define RESTART_REASON_BOOTLOADER 0x77665500U
#define RESTART_REASON_NORMAL     0x77665501U
#define RESTART_REASON_RECOVERY   0x77665502U
#define RESTART_REASON_EDL        0x77665508U

#define PSCI_SYSTEM_OFF           0x84000008ULL
#define PSCI_SYSTEM_RESET         0x84000009ULL

STATIC
VOID
KeepWatchdogDisabled (
  VOID
  )
{
  MmioWrite32 (APCS_WDOG_EN_REG, 0);
  MmioWrite32 (APCS_WDOG_BARK_VAL_REG, 0xFFFFFFFF);
  MmioWrite32 (APCS_WDOG_BITE_VAL_REG, 0xFFFFFFFF);
  MmioWrite32 (APCS_WDOG_RST_REG, 1);
  MemoryFence ();
}

STATIC
BOOLEAN
AsciiContainsInsensitive (
  IN CONST CHAR8  *Haystack,
  IN CONST CHAR8  *Needle
  )
{
  UINTN  i;
  UINTN  j;

  if (Haystack == NULL || Needle == NULL || Needle[0] == '\0') {
    return FALSE;
  }

  for (i = 0; Haystack[i] != '\0'; i++) {
    for (j = 0; Needle[j] != '\0'; j++) {
      CHAR8 c1 = Haystack[i + j];
      CHAR8 c2 = Needle[j];
      if (c1 == '\0') {
        return FALSE;
      }
      if (c1 >= 'A' && c1 <= 'Z') c1 = (CHAR8)(c1 + 32);
      if (c2 >= 'A' && c2 <= 'Z') c2 = (CHAR8)(c2 + 32);
      if (c1 != c2) {
        break;
      }
    }
    if (Needle[j] == '\0') {
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
UINT32
ParseRestartReason (
  IN UINTN  DataSize,
  IN VOID   *ResetData OPTIONAL
  )
{
  CHAR8   AsciiBuf[64];
  UINTN   OutLen = 0;
  UINTN   i;

  if (ResetData == NULL || DataSize == 0) {
    return RESTART_REASON_NORMAL;
  }

  // Extract ASCII characters cleanly whether ResetData is UTF-16 (CHAR16*) or ASCII (CHAR8*)
  // Also skip leading null-terminated prefix if UEFI ResetPlatformSpecific prepended a description.
  CONST UINT8 *Bytes = (CONST UINT8 *)ResetData;
  UINTN        Limit = (DataSize > 128) ? 128 : DataSize;
  for (i = 0; i < Limit && OutLen < (sizeof (AsciiBuf) - 1); i++) {
    UINT8 b = Bytes[i];
    if (b >= 32 && b < 127) {
      AsciiBuf[OutLen++] = (CHAR8)b;
    } else if (b == 0 && OutLen > 0 && AsciiBuf[OutLen - 1] != ' ') {
      AsciiBuf[OutLen++] = ' ';
    }
  }
  AsciiBuf[OutLen] = '\0';

  DEBUG ((DEBUG_ERROR, "Msm8953Reset: ResetData parsed='%a'\n", AsciiBuf));

  if (AsciiContainsInsensitive (AsciiBuf, "bootloader") ||
      AsciiContainsInsensitive (AsciiBuf, "fastboot"))
  {
    return RESTART_REASON_BOOTLOADER;
  }
  if (AsciiContainsInsensitive (AsciiBuf, "recovery")) {
    return RESTART_REASON_RECOVERY;
  }
  if (AsciiContainsInsensitive (AsciiBuf, "edl") ||
      AsciiContainsInsensitive (AsciiBuf, "download"))
  {
    return RESTART_REASON_EDL;
  }
  return RESTART_REASON_NORMAL;
}

STATIC
VOID
FlushUsbBeforeReset (
  VOID
  )
{
  for (UINTN i = 0; i < 300; i++) {
    Dwc3UsbSerialPoll ();
    MicroSecondDelay (100);
  }
}

STATIC
VOID
DoHardwareReboot (
  IN UINT32  RestartReason
  )
{
  CHAR8  Buf[128];
  UINTN  Len;

  Len = AsciiSPrint (
          Buf,
          sizeof (Buf),
          "\r\n[Msm8953Reset] Rebooting hardware (IMEM 0x%08x = 0x%08x)...\r\n",
          (UINT32)MSM8953_IMEM_RESTART_REG,
          RestartReason
          );
  SerialPortWrite ((UINT8 *)Buf, Len);
  FlushUsbBeforeReset ();

  // 1. Write Qualcomm MSM8953 IMEM restart reason
  MmioWrite32 (MSM8953_IMEM_RESTART_REG, RestartReason);
  MemoryFence ();

  // 2. Trigger immediate APCS Watchdog bite (~1 ms @ 32.768 kHz)
  MmioWrite32 (APCS_WDOG_EN_REG, 0);
  MmioWrite32 (APCS_WDOG_RST_REG, 1);
  MmioWrite32 (APCS_WDOG_BARK_VAL_REG, 64);
  MmioWrite32 (APCS_WDOG_BITE_VAL_REG, 32);
  MmioWrite32 (APCS_WDOG_RST_REG, 1);
  MmioWrite32 (APCS_WDOG_EN_REG, 1);
  MemoryFence ();

  // 3. Also pull MPM2 PS_HOLD low and fall back to PSCI SYSTEM_RESET
  MmioWrite32 (MPM2_PS_HOLD_REG, 0);
  MemoryFence ();
  ArmCallSmc0 (PSCI_SYSTEM_RESET, NULL, NULL, NULL);

  for (;;) {
    CpuPause ();
  }
}

STATIC
VOID
DoHardwareShutdown (
  VOID
  )
{
  CHAR8  Buf[96];
  UINTN  Len;

  Len = AsciiSPrint (Buf, sizeof (Buf), "\r\n[Msm8953Reset] Shutting down hardware...\r\n");
  SerialPortWrite ((UINT8 *)Buf, Len);
  FlushUsbBeforeReset ();

  KeepWatchdogDisabled ();
  MmioWrite32 (MSM8953_IMEM_RESTART_REG, 0);
  MemoryFence ();

  ArmCallSmc0 (PSCI_SYSTEM_OFF, NULL, NULL, NULL);
  MmioWrite32 (MPM2_PS_HOLD_REG, 0);
  MemoryFence ();

  for (;;) {
    CpuPause ();
  }
}

VOID
EFIAPI
ResetCold (
  VOID
  )
{
  DoHardwareReboot (RESTART_REASON_NORMAL);
}

VOID
EFIAPI
ResetWarm (
  VOID
  )
{
  DoHardwareReboot (RESTART_REASON_NORMAL);
}

VOID
EFIAPI
ResetShutdown (
  VOID
  )
{
  DoHardwareShutdown ();
}

VOID
EFIAPI
ResetPlatformSpecific (
  IN UINTN  DataSize,
  IN VOID   *ResetData
  )
{
  UINT32  Reason = ParseRestartReason (DataSize, ResetData);
  DoHardwareReboot (Reason);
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
  // Block accidental WatchdogTimerDxe auto-reboots so debugging stays alive
  if (ResetStatus == EFI_TIMEOUT) {
    DEBUG ((DEBUG_ERROR, "[Msm8953Reset] Blocked WatchdogTimerDxe EFI_TIMEOUT auto-reboot!\n"));
    KeepWatchdogDisabled ();
    return;
  }

  switch (ResetType) {
    case EfiResetShutdown:
      DoHardwareShutdown ();
      break;

    case EfiResetPlatformSpecific:
      DoHardwareReboot (ParseRestartReason (DataSize, ResetData));
      break;

    case EfiResetWarm:
    case EfiResetCold:
    default:
      DoHardwareReboot (ParseRestartReason (DataSize, ResetData));
      break;
  }
}
