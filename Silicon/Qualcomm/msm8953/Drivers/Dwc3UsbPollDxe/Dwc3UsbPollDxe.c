#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/Dwc3UsbSerialLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/ResetNotification.h>

#define MSM8953_IMEM_RESTART_REG  0x0860065CULL
#define RESTART_REASON_BOOTLOADER 0x77665500U
#define RESTART_REASON_NORMAL     0x77665501U
#define RESTART_REASON_RECOVERY   0x77665502U
#define RESTART_REASON_EDL        0x77665508U

// MSM8953 SPMI PMIC Arbiter v2 + PMI8950 SMBCHG OTG 5V VBUS (SID=2, Base=0x1000, BAT_IF_CMD_CHG=0x1242)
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
#define PMI8950_SMBCHG_BATIF_PPID 0x212U  // SID=2, Periph=0x12 (0x1200)
#define SMBCHG_BAT_IF_CMD_CHG_OFF 0x42U   // 0x1242: BIT(0) = OTG_EN_BIT (5V VBUS boost)

// MSM8953 Synopsys DWC3 + QSCRATCH registers
#define DWC3_BASE                 0x07000000ULL
#define QSCRATCH_HS_PHY_CTRL      0x070F8810ULL
#define DWC3_GCTL                 (DWC3_BASE + 0xC110ULL)
#define DWC3_GUSB2PHYCFG0         (DWC3_BASE + 0xC200ULL)
#define DWC3_GUSB3PIPECTL0        (DWC3_BASE + 0xC2C0ULL)
#define DWC3_GFLADJ               (DWC3_BASE + 0xC630ULL)
#define DWC3_DCTL                 (DWC3_BASE + 0xC704ULL)

STATIC EFI_EVENT                   mUsbPollTimerEvent = NULL;
STATIC EFI_EVENT                   mExitBootServicesEvent = NULL;
STATIC EFI_RESET_NOTIFICATION_PROTOCOL *mResetNotify = NULL;
STATIC BOOLEAN                     mInMonitor = FALSE;

STATIC
BOOLEAN
HasWordI (
  IN CONST CHAR8  *Str,
  IN CONST CHAR8  *Word
  )
{
  for (UINTN i = 0; Str[i] != '\0'; i++) {
    UINTN j;
    for (j = 0; Word[j] != '\0'; j++) {
      CHAR8 c1 = Str[i + j];
      CHAR8 c2 = Word[j];
      if (c1 == '\0') return FALSE;
      if (c1 >= 'A' && c1 <= 'Z') c1 = (CHAR8)(c1 + 32);
      if (c2 >= 'A' && c2 <= 'Z') c2 = (CHAR8)(c2 + 32);
      if (c1 != c2) break;
    }
    if (Word[j] == '\0') return TRUE;
  }
  return FALSE;
}

STATIC
VOID
EFIAPI
TissotResetNotifyCallback (
  IN EFI_RESET_TYPE  ResetType,
  IN EFI_STATUS      ResetStatus,
  IN UINTN           DataSize,
  IN VOID            *ResetData OPTIONAL
  )
{
  CHAR8        Ascii[96];
  UINTN        Out = 0;
  UINT32       Reason = RESTART_REASON_NORMAL;

  if (ResetType == EfiResetShutdown) {
    *(volatile UINT32 *)(UINTN)MSM8953_IMEM_RESTART_REG = 0;
    return;
  }

  if (ResetData != NULL && DataSize > 0) {
    CONST UINT8 *B = (CONST UINT8 *)ResetData;
    UINTN        Lim = (DataSize > 192) ? 192 : DataSize;
    BOOLEAN      Utf16 = (Lim >= 2 && B[0] >= 32 && B[0] < 127 && B[1] == 0);
    if (Utf16) {
      for (UINTN i = 0; (i + 1) < Lim && Out < (sizeof (Ascii) - 1); i += 2) {
        UINT16 ch = (UINT16)B[i] | ((UINT16)B[i + 1] << 8);
        if (ch >= 32 && ch < 127) Ascii[Out++] = (CHAR8)ch;
        else if (ch == 0 && Out > 0 && Ascii[Out - 1] != ' ') Ascii[Out++] = ' ';
      }
    } else {
      for (UINTN i = 0; i < Lim && Out < (sizeof (Ascii) - 1); i++) {
        if (B[i] >= 32 && B[i] < 127) Ascii[Out++] = (CHAR8)B[i];
        else if (B[i] == 0 && Out > 0 && Ascii[Out - 1] != ' ') Ascii[Out++] = ' ';
      }
    }
  }
  Ascii[Out] = '\0';

  if (HasWordI (Ascii, "bootloader") || HasWordI (Ascii, "fastboot")) {
    Reason = RESTART_REASON_BOOTLOADER;
  } else if (HasWordI (Ascii, "recovery")) {
    Reason = RESTART_REASON_RECOVERY;
  } else if (HasWordI (Ascii, "edl") || HasWordI (Ascii, "dload") || HasWordI (Ascii, "download") || HasWordI (Ascii, "9008")) {
    Reason = RESTART_REASON_EDL;
  }

  DEBUG ((DEBUG_ERROR, "TissotResetNotify: Type=%u DataSize=%u Text='%a' -> IMEM=0x%08x\n",
          (UINT32)ResetType, (UINT32)DataSize, Ascii, Reason));
  *(volatile UINT32 *)(UINTN)MSM8953_IMEM_RESTART_REG = Reason;
  MemoryFence ();
}

STATIC
VOID
EFIAPI
Dwc3UsbPollTimerCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  // Keep APCS hardware watchdog disabled
  *(volatile UINT32 *)(UINTN)0x0B017008 = 0;
  *(volatile UINT32 *)(UINTN)0x0B017004 = 1;

  // If Msm8953XhciDxe switched DWC3 to Host mode (PRTCAPDIR == 1), skip Device CDC-ACM polling
  if (((MmioRead32 (DWC3_GCTL) >> 12) & 3U) == 1U) {
    return;
  }

  Dwc3UsbSerialPoll ();

  if (!mInMonitor && Dwc3UsbSerialConsumeBreak ()) {
    mInMonitor = TRUE;
    Dwc3UsbDebugMonitor ("Live DXE Break (Ctrl+])", TRUE);
    mInMonitor = FALSE;
  }
}

STATIC
INT32
FindSpmiApid (
  IN UINT32  Ppid
  )
{
  for (UINT32 Apid = 0; Apid < 512U; Apid++) {
    UINT32 Val = MmioRead32 (SPMI_ARB_CORE_BASE + SPMI_ARB_APID_MAP_OFF (Apid));
    if (((Val >> 8) & 0xFFFU) == Ppid) {
      return (INT32)Apid;
    }
  }
  return -1;
}

STATIC
BOOLEAN
EnablePmi8950OtgVbus (
  VOID
  )
{
  INT32   Apid = FindSpmiApid (PMI8950_SMBCHG_BATIF_PPID);
  UINT64  ObsCh, WrCh;
  UINT32  Cmd, Sts, Val = 0;
  UINTN   Timeout;

  if (Apid < 0) {
    return FALSE;
  }

  // Read current SMBCHG_BAT_IF_CMD_CHG (SID=2, 0x1242)
  ObsCh = SPMI_ARB_OBSRVR_BASE + SPMI_ARB_CHNL_OFF ((UINT32)Apid);
  Cmd   = (SPMI_OP_EXT_READL << 27) | ((UINT32)SMBCHG_BAT_IF_CMD_CHG_OFF << 4);
  MmioWrite32 (ObsCh + SPMI_ARB_CMD_OFF, Cmd);
  for (Timeout = 0; Timeout < 20000U; Timeout++) {
    Sts = MmioRead32 (ObsCh + SPMI_ARB_STATUS_OFF);
    if (Sts != 0U) {
      if ((Sts & 1U) != 0U) {
        Val = MmioRead32 (ObsCh + SPMI_ARB_RDATA0_OFF) & 0xFFU;
      }
      break;
    }
  }

  // Set OTG_EN_BIT (BIT 0) to turn ON 5V VBUS boost on USB-C OTG port!
  Val |= 0x01U;
  WrCh = SPMI_ARB_CHNLS_BASE + SPMI_ARB_CHNL_OFF ((UINT32)Apid);
  MmioWrite32 (WrCh + SPMI_ARB_WDATA0_OFF, Val);
  Cmd = (SPMI_OP_EXT_WRITEL << 27) | ((UINT32)SMBCHG_BAT_IF_CMD_CHG_OFF << 4);
  MmioWrite32 (WrCh + SPMI_ARB_CMD_OFF, Cmd);
  for (Timeout = 0; Timeout < 20000U; Timeout++) {
    Sts = MmioRead32 (WrCh + SPMI_ARB_STATUS_OFF);
    if (Sts != 0U) {
      return ((Sts & 1U) != 0U);
    }
  }
  return FALSE;
}

STATIC
VOID
EFIAPI
Dwc3UsbExitBootServicesCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT32   Reg;
  BOOLEAN  OtgOk;

  if (mUsbPollTimerEvent != NULL) {
    gBS->SetTimer (mUsbPollTimerEvent, TimerCancel, 0);
    gBS->CloseEvent (mUsbPollTimerEvent);
    mUsbPollTimerEvent = NULL;
  }

  // CRITICAL: Unregister Boot-Services ResetNotify callback BEFORE Windows frees DXE memory!
  // Leaving it registered causes ResetSystemRuntimeDxe to jump into freed RAM -> MEMORY_MANAGEMENT BSOD on every shutdown/reboot!
  if (mResetNotify != NULL) {
    mResetNotify->UnregisterResetNotify (mResetNotify, TissotResetNotifyCallback);
    mResetNotify = NULL;
  }

  // 1. Enable 5V OTG VBUS boost on PMI8950 (SID=2, 0x1242 |= BIT0) so USB OTG mice/keyboards get 5V!
  OtgOk = EnablePmi8950OtgVbus ();
  if (((MmioRead32 (DWC3_GCTL) >> 12) & 3U) != 1U) {
    DEBUG ((DEBUG_ERROR, "Dwc3UsbPollDxe: ExitBootServices -> PMI8950 5V OTG VBUS=%u, resetting DWC3 to xHCI Host\n",
            OtgOk ? 1U : 0U));
    Dwc3UsbSerialPoll ();
  }

  // 2. Cleanly stop either UEFI xHCI Host (if XhciDxe ran) OR UEFI CDC-ACM Device gadget
  if (((MmioRead32 (DWC3_GCTL) >> 12) & 3U) == 1U) {
    UINT8   CapLen = MmioRead8 (DWC3_BASE);
    UINT64  UsbCmd = DWC3_BASE + (UINT64)CapLen + 0x00ULL;
    UINT64  UsbSts = DWC3_BASE + (UINT64)CapLen + 0x04ULL;
    UINTN   Wait;

    // Halt running xHCI controller (USBCMD.RUN=0, INTE=0) and wait for USBSTS.HCH=1
    MmioWrite32 (UsbCmd, MmioRead32 (UsbCmd) & ~((1U << 0) | (1U << 2)));
    MemoryFence ();
    for (Wait = 0; Wait < 5000U; Wait++) {
      if ((MmioRead32 (UsbSts) & (1U << 0)) != 0U) {
        break;
      }
      MicroSecondDelay (10);
    }

    // Issue xHCI Host Controller Reset (HCRST=1) and wait for completion
    MmioWrite32 (UsbCmd, MmioRead32 (UsbCmd) | (1U << 1));
    MemoryFence ();
    for (Wait = 0; Wait < 5000U; Wait++) {
      if (((MmioRead32 (UsbCmd) & (1U << 1)) == 0U) &&
          ((MmioRead32 (UsbSts) & (1U << 11)) == 0U))
      {
        break;
      }
      MicroSecondDelay (10);
    }
  } else {
    Reg = MmioRead32 (DWC3_DCTL);
    Reg &= ~(1U << 31); // Clear RUN_STOP
    MmioWrite32 (DWC3_DCTL, Reg);
    MemoryFence ();
  }

  // 3. Clear Device-mode forced VBUS/SESSVLD bits in QSCRATCH_HS_PHY_CTRL (exact dwc3-qcom Host sequence)
  Reg = MmioRead32 (QSCRATCH_HS_PHY_CTRL);
  Reg &= ~((1U << 20) | (1U << 10) | (1U << 28));
  MmioWrite32 (QSCRATCH_HS_PHY_CTRL, Reg);
  MemoryFence ();

  // 4. Full DWC3 core + PHY soft reset so Windows usbxhci.sys (PNP0D10 @ 0x07000000) starts fresh in Host mode
  Reg = MmioRead32 (DWC3_GCTL);
  Reg |= (1U << 11); // CORESOFTRESET
  MmioWrite32 (DWC3_GCTL, Reg);

  Reg = MmioRead32 (DWC3_GUSB2PHYCFG0);
  Reg |= (1U << 31); // PHYSOFTRST
  MmioWrite32 (DWC3_GUSB2PHYCFG0, Reg);

  Reg = MmioRead32 (DWC3_GUSB3PIPECTL0);
  Reg |= (1U << 31); // PHYSOFTRST
  MmioWrite32 (DWC3_GUSB3PIPECTL0, Reg);
  MemoryFence ();

  MicroSecondDelay (5000);

  MmioWrite32 (DWC3_GUSB2PHYCFG0, MmioRead32 (DWC3_GUSB2PHYCFG0) & ~((1U << 31) | (1U << 6)));
  MmioWrite32 (DWC3_GUSB3PIPECTL0, MmioRead32 (DWC3_GUSB3PIPECTL0) & ~((1U << 31) | (1U << 17)));
  MemoryFence ();

  MicroSecondDelay (2000);

  // Clear CORESOFTRESET, disable clock gating, force Host mode (PRTCAPDIR = 1)
  Reg = MmioRead32 (DWC3_GCTL);
  Reg &= ~((1U << 11) | (3U << 12) | (3U << 4)); // Clear CORESOFTRESET, PRTCAPDIR, SCALEDOWN
  Reg |= (1U << 12) | (1U << 0);                 // PRTCAPDIR=Host(1) | DSBLCLKGTNG
  MmioWrite32 (DWC3_GCTL, Reg);

  // Standard 30MHz SOF adjustment for Qualcomm DWC3 xHCI
  MmioWrite32 (DWC3_GFLADJ, (1U << 7) | 0x20U);
  MemoryFence ();
}

EFI_STATUS
EFIAPI
Dwc3UsbPollDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  Dwc3UsbSerialInit ();
  Dwc3UsbSerialPoll ();

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  Dwc3UsbPollTimerCallback,
                  NULL,
                  &mUsbPollTimerEvent
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Dwc3UsbPollDxe: CreateEvent(timer) failed: %r\n", Status));
    return Status;
  }

  // 10 ms periodic polling (100 Hz)
  Status = gBS->SetTimer (mUsbPollTimerEvent, TimerPeriodic, 100000ULL);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Dwc3UsbPollDxe: SetTimer failed: %r\n", Status));
    gBS->CloseEvent (mUsbPollTimerEvent);
    mUsbPollTimerEvent = NULL;
    return Status;
  }

  // CRITICAL: Use TPL_CALLBACK (8) < TPL_NOTIFY (16) so EDK2 XhciDxe's ExitBootServices
  // callback (which runs at TPL_NOTIFY) finishes shutting down UEFI xHCI FIRST, and ONLY
  // AFTER XhciDxe is completely done do we reset DWC3 + PHYs cleanly for Windows usbxhci.sys!
  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_CALLBACK,
         Dwc3UsbExitBootServicesCallback,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &mExitBootServicesEvent
         );

  // Capture ResetData from SimpleInit/UEFI apps BEFORE ResetSystemRuntimeDxe strips it on Warm/Cold resets
  {
    if (!EFI_ERROR (gBS->LocateProtocol (&gEfiResetNotificationProtocolGuid, NULL, (VOID **)&mResetNotify)) &&
        mResetNotify != NULL)
    {
      mResetNotify->RegisterResetNotify (mResetNotify, TissotResetNotifyCallback);
    }
  }

  // Clear any stale IMEM restart cookie so default reboot is clean
  *(volatile UINT32 *)(UINTN)MSM8953_IMEM_RESTART_REG = RESTART_REASON_NORMAL;
  MemoryFence ();

  DEBUG ((DEBUG_ERROR, "Dwc3UsbPollDxe: Live USB CDC-ACM 100Hz polling + ResetNotify active (send Ctrl+] for debug monitor)\n"));
  return EFI_SUCCESS;
}
