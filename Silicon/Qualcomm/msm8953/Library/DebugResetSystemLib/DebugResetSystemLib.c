/** @file
  MSM8953 + PM8953 Hardware ResetSystemLib (with Watchdog Auto-Reboot Protection)
  for Xiaomi Mi A1 (tissot).

  Verified directly from msm8953-xiaomi-tissot.dtb, Linux qcom-pon.c & pm8941-pwrkey.c:
    - Blocks accidental WatchdogTimerDxe auto-reboots (ResetStatus == EFI_TIMEOUT).
    - Properly decodes UEFI UTF-16 (CHAR16*) and ASCII (CHAR8*) ResetData strings.
    - Writes reboot reason to BOTH PM8953 PON_SOFT_RB_SPARE (0x088F, bits [7:2]) via SPMI
      AND MSM8953 IMEM (0x0860065C):
        * Normal Reboot      -> PON=0x00, IMEM=0x77665501, PS_HOLD=WARM_RESET
        * Recovery           -> PON=0x01, IMEM=0x77665502, PS_HOLD=WARM_RESET
        * Bootloader/Fastboot-> PON=0x02, IMEM=0x77665500, PS_HOLD=WARM_RESET
        * EDL (9008)         -> PON=0x04, IMEM=0x77665508, PS_HOLD=WARM_RESET
        * Shutdown (PowerOff)-> PON=0x00, IMEM=0x00000000, PS_HOLD=SHUTDOWN (0x04)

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

// MSM8953 SPMI PMIC Arbiter v2 (verified from msm8953-xiaomi-tissot.dtb)
#define SPMI_ARB_CORE_BASE        0x0200F000ULL
#define SPMI_ARB_CHNLS_BASE       0x02400000ULL
#define SPMI_ARB_OBSRVR_BASE      0x02C00000ULL
#define SPMI_ARB_APID_MAP_OFF(n)  (0x0800ULL + 4ULL * (n))
#define SPMI_ARB_CHNL_OFF(n)      (0x8000ULL * (n))
#define SPMI_ARB_CMD_OFF          0x00ULL
#define SPMI_ARB_STATUS_OFF       0x08ULL
#define SPMI_ARB_WDATA0_OFF       0x10ULL
#define SPMI_ARB_RDATA0_OFF       0x18ULL
#define SPMI_OP_EXT_WRITEL        0U
#define SPMI_OP_EXT_READL         1U

// PM8953 PON peripheral (SID=0, Base=0x0800 -> PPID=0x008, compatible="qcom,pm8916-pon")
#define PM8953_PON_PPID           0x008U
#define PON_PS_HOLD_RST_CTL       0x5AU
#define PON_PS_HOLD_RST_CTL2      0x5BU
#define PON_PS_HOLD_ENABLE        0x80U
#define PON_PS_HOLD_WARM_RESET    0x01U
#define PON_PS_HOLD_SHUTDOWN      0x04U
#define PON_PS_HOLD_HARD_RESET    0x07U
#define PON_SOFT_RB_SPARE         0x8FU
#define PON_REASON_SHIFT          2U  // GEN1_REASON_SHIFT (bits [7:2])

// Verified from msm8953-xiaomi-tissot.dtb (/soc@0/spmi@200f000/pmic@0/pon@800)
#define PON_MODE_NORMAL           0x00U
#define PON_MODE_RECOVERY         0x01U
#define PON_MODE_BOOTLOADER       0x02U
#define PON_MODE_EDL              0x04U

#define RESTART_REASON_BOOTLOADER 0x77665500U
#define RESTART_REASON_NORMAL     0x77665501U
#define RESTART_REASON_RECOVERY   0x77665502U
#define RESTART_REASON_EDL        0x77665508U

#define PSCI_SYSTEM_OFF           0x84000008ULL
#define PSCI_SYSTEM_RESET         0x84000009ULL

typedef struct {
  UINT8   PonMode;
  UINT32  ImemReason;
} MSM_REBOOT_MODE;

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
INT32
SpmiFindPonApid (
  VOID
  )
{
  for (UINT32 Apid = 0; Apid < 256U; Apid++) {
    UINT32 Val = MmioRead32 (SPMI_ARB_CORE_BASE + SPMI_ARB_APID_MAP_OFF (Apid));
    if (((Val >> 8) & 0xFFFU) == PM8953_PON_PPID) {
      return (INT32)Apid;
    }
  }
  return -1;
}

STATIC
BOOLEAN
SpmiPonRead8 (
  IN  INT32  Apid,
  IN  UINT8  RegOff,
  OUT UINT8  *OutVal
  )
{
  if (Apid < 0 || OutVal == NULL) {
    return FALSE;
  }
  UINT64 Base = SPMI_ARB_OBSRVR_BASE + SPMI_ARB_CHNL_OFF ((UINT64)Apid);
  UINT32 Cmd  = (SPMI_OP_EXT_READL << 27) | ((UINT32)RegOff << 4) | 0U;
  MmioWrite32 (Base + SPMI_ARB_CMD_OFF, Cmd);
  MemoryFence ();
  for (UINTN t = 0; t < 10000; t++) {
    UINT32 Sts = MmioRead32 (Base + SPMI_ARB_STATUS_OFF);
    if ((Sts & 1U) != 0) {
      if ((Sts & 0x0EU) != 0) {
        return FALSE;
      }
      *OutVal = (UINT8)(MmioRead32 (Base + SPMI_ARB_RDATA0_OFF) & 0xFFU);
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
BOOLEAN
SpmiPonWrite8 (
  IN INT32  Apid,
  IN UINT8  RegOff,
  IN UINT8  Val
  )
{
  if (Apid < 0) {
    return FALSE;
  }
  UINT64 Base = SPMI_ARB_CHNLS_BASE + SPMI_ARB_CHNL_OFF ((UINT64)Apid);
  UINT32 Cmd  = (SPMI_OP_EXT_WRITEL << 27) | ((UINT32)RegOff << 4) | 0U;
  MmioWrite32 (Base + SPMI_ARB_WDATA0_OFF, (UINT32)Val);
  MemoryFence ();
  MmioWrite32 (Base + SPMI_ARB_CMD_OFF, Cmd);
  MemoryFence ();
  for (UINTN t = 0; t < 10000; t++) {
    UINT32 Sts = MmioRead32 (Base + SPMI_ARB_STATUS_OFF);
    if ((Sts & 1U) != 0) {
      return ((Sts & 0x0EU) == 0);
    }
  }
  return FALSE;
}

STATIC
VOID
ProgramPm8953PonMode (
  IN UINT8  PonReasonMode,
  IN UINT8  PsHoldResetType
  )
{
  INT32  Apid = SpmiFindPonApid ();
  UINT8  OldSpare = 0;
  UINT8  NewSpare;

  if (Apid < 0) {
    return;
  }

  // 1. Write reboot reason into PM8953 PON_SOFT_RB_SPARE (0x088F, bits [7:2])
  SpmiPonRead8 (Apid, PON_SOFT_RB_SPARE, &OldSpare);
  NewSpare = (UINT8)((OldSpare & 0x03U) | ((PonReasonMode << PON_REASON_SHIFT) & 0xFCU));
  SpmiPonWrite8 (Apid, PON_SOFT_RB_SPARE, NewSpare);

  // 2. Configure PM8953 PS_HOLD_RST_CTL (0x5A/0x5B) per Linux pm8941-pwrkey.c
  //    Updates to PON_PS_HOLD_ENABLE require >= 3 sleep clock cycles (~100 us) delay.
  SpmiPonWrite8 (Apid, PON_PS_HOLD_RST_CTL2, 0x00U);
  MicroSecondDelay (400);
  SpmiPonWrite8 (Apid, PON_PS_HOLD_RST_CTL, PsHoldResetType & 0x0FU);
  MicroSecondDelay (400);
  SpmiPonWrite8 (Apid, PON_PS_HOLD_RST_CTL2, PON_PS_HOLD_ENABLE);
  MicroSecondDelay (400);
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
MSM_REBOOT_MODE
ParseRestartReason (
  IN UINTN  DataSize,
  IN VOID   *ResetData OPTIONAL
  )
{
  MSM_REBOOT_MODE  Mode = { PON_MODE_NORMAL, RESTART_REASON_NORMAL };
  CHAR8            AsciiBuf[96];
  UINTN            OutLen = 0;
  UINTN            i;

  if (ResetData == NULL || DataSize == 0) {
    return Mode;
  }

  // Properly decode UEFI UTF-16 (CHAR16*) OR ASCII (CHAR8*) ResetData without inserting
  // spaces between UTF-16 characters!
  CONST UINT8 *Bytes = (CONST UINT8 *)ResetData;
  UINTN        Limit = (DataSize > 192) ? 192 : DataSize;
  BOOLEAN      IsUtf16 = (Limit >= 2 && Bytes[0] >= 32 && Bytes[0] < 127 && Bytes[1] == 0);

  if (IsUtf16) {
    for (i = 0; (i + 1) < Limit && OutLen < (sizeof (AsciiBuf) - 1); i += 2) {
      UINT16 ch = (UINT16)Bytes[i] | ((UINT16)Bytes[i + 1] << 8);
      if (ch >= 32 && ch < 127) {
        AsciiBuf[OutLen++] = (CHAR8)ch;
      } else if (ch == 0 && OutLen > 0 && AsciiBuf[OutLen - 1] != ' ') {
        AsciiBuf[OutLen++] = ' ';
      }
    }
  } else {
    for (i = 0; i < Limit && OutLen < (sizeof (AsciiBuf) - 1); i++) {
      UINT8 b = Bytes[i];
      if (b >= 32 && b < 127) {
        AsciiBuf[OutLen++] = (CHAR8)b;
      } else if (b == 0 && OutLen > 0 && AsciiBuf[OutLen - 1] != ' ') {
        AsciiBuf[OutLen++] = ' ';
      }
    }
  }
  AsciiBuf[OutLen] = '\0';

  DEBUG ((DEBUG_ERROR, "Msm8953Reset: ResetData(%a, len=%u)='%a'\n",
          IsUtf16 ? "UTF16" : "ASCII", (UINT32)DataSize, AsciiBuf));

  if (AsciiContainsInsensitive (AsciiBuf, "bootloader") ||
      AsciiContainsInsensitive (AsciiBuf, "fastboot"))
  {
    Mode.PonMode    = PON_MODE_BOOTLOADER;
    Mode.ImemReason = RESTART_REASON_BOOTLOADER;
  } else if (AsciiContainsInsensitive (AsciiBuf, "recovery")) {
    Mode.PonMode    = PON_MODE_RECOVERY;
    Mode.ImemReason = RESTART_REASON_RECOVERY;
  } else if (AsciiContainsInsensitive (AsciiBuf, "edl") ||
             AsciiContainsInsensitive (AsciiBuf, "dload") ||
             AsciiContainsInsensitive (AsciiBuf, "download") ||
             AsciiContainsInsensitive (AsciiBuf, "9008"))
  {
    Mode.PonMode    = PON_MODE_EDL;
    Mode.ImemReason = RESTART_REASON_EDL;
  }

  return Mode;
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
  IN MSM_REBOOT_MODE  Mode
  )
{
  CHAR8  Buf[144];
  UINTN  Len;

  Len = AsciiSPrint (
          Buf,
          sizeof (Buf),
          "\r\n[Msm8953Reset] Rebooting hardware (PM8953 PON=0x%02x, IMEM=0x%08x)...\r\n",
          (UINT32)Mode.PonMode,
          Mode.ImemReason
          );
  SerialPortWrite ((UINT8 *)Buf, Len);
  FlushUsbBeforeReset ();

  // 1. Disable APCS Watchdog so a WDT reset cannot override our PON reboot reason
  KeepWatchdogDisabled ();

  // 2. Program BOTH PM8953 PON_SOFT_RB_SPARE (0x088F) + PS_HOLD=WARM_RESET AND IMEM restart reason
  ProgramPm8953PonMode (Mode.PonMode, PON_PS_HOLD_WARM_RESET);
  MmioWrite32 (MSM8953_IMEM_RESTART_REG, Mode.ImemReason);
  MemoryFence ();

  // 3. Pull MPM2 PS_HOLD low -> clean PM8953 WARM_RESET preserving PON_SOFT_RB_SPARE & ramoops!
  MmioWrite32 (MPM2_PS_HOLD_REG, 0);
  MemoryFence ();
  MicroSecondDelay (50000);

  // 4. Fallbacks ONLY if PS_HOLD did not reset within 50ms
  ArmCallSmc0 (PSCI_SYSTEM_RESET, NULL, NULL, NULL);
  MmioWrite32 (APCS_WDOG_RST_REG, 1);
  MmioWrite32 (APCS_WDOG_BARK_VAL_REG, 64);
  MmioWrite32 (APCS_WDOG_BITE_VAL_REG, 32);
  MmioWrite32 (APCS_WDOG_RST_REG, 1);
  MmioWrite32 (APCS_WDOG_EN_REG, 1);
  MemoryFence ();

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
  CHAR8  Buf[112];
  UINTN  Len;

  Len = AsciiSPrint (Buf, sizeof (Buf), "\r\n[Msm8953Reset] Shutting down hardware (PM8953 PS_HOLD=SHUTDOWN)...\r\n");
  SerialPortWrite ((UINT8 *)Buf, Len);
  FlushUsbBeforeReset ();

  KeepWatchdogDisabled ();
  MmioWrite32 (MSM8953_IMEM_RESTART_REG, 0);
  MemoryFence ();

  // Program PM8953 PON PS_HOLD_RST_CTL = SHUTDOWN (0x04), then pull PS_HOLD low!
  ProgramPm8953PonMode (PON_MODE_NORMAL, PON_PS_HOLD_SHUTDOWN);
  MmioWrite32 (MPM2_PS_HOLD_REG, 0);
  MemoryFence ();
  MicroSecondDelay (50000);

  ArmCallSmc0 (PSCI_SYSTEM_OFF, NULL, NULL, NULL);

  for (;;) {
    CpuPause ();
  }
}

STATIC
MSM_REBOOT_MODE
ReadPendingImemMode (
  VOID
  )
{
  UINT32           Cur  = MmioRead32 (MSM8953_IMEM_RESTART_REG);
  MSM_REBOOT_MODE  Mode = { PON_MODE_NORMAL, RESTART_REASON_NORMAL };

  if (Cur == RESTART_REASON_BOOTLOADER) {
    Mode.PonMode    = PON_MODE_BOOTLOADER;
    Mode.ImemReason = RESTART_REASON_BOOTLOADER;
  } else if (Cur == RESTART_REASON_RECOVERY) {
    Mode.PonMode    = PON_MODE_RECOVERY;
    Mode.ImemReason = RESTART_REASON_RECOVERY;
  } else if (Cur == RESTART_REASON_EDL) {
    Mode.PonMode    = PON_MODE_EDL;
    Mode.ImemReason = RESTART_REASON_EDL;
  }
  return Mode;
}

VOID
EFIAPI
ResetCold (
  VOID
  )
{
  DoHardwareReboot (ReadPendingImemMode ());
}

VOID
EFIAPI
ResetWarm (
  VOID
  )
{
  DoHardwareReboot (ReadPendingImemMode ());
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
  DoHardwareReboot (ParseRestartReason (DataSize, ResetData));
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
