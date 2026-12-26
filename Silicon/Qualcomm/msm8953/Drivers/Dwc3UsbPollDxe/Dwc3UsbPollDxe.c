#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/Dwc3UsbSerialLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/ResetNotification.h>

#define MSM8953_IMEM_RESTART_REG  0x0860065CULL
#define RESTART_REASON_BOOTLOADER 0x77665500U
#define RESTART_REASON_NORMAL     0x77665501U
#define RESTART_REASON_RECOVERY   0x77665502U
#define RESTART_REASON_EDL        0x77665508U

STATIC EFI_EVENT  mUsbPollTimerEvent = NULL;
STATIC EFI_EVENT  mExitBootServicesEvent = NULL;
STATIC BOOLEAN    mInMonitor = FALSE;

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

  Dwc3UsbSerialPoll ();

  if (!mInMonitor && Dwc3UsbSerialConsumeBreak ()) {
    mInMonitor = TRUE;
    Dwc3UsbDebugMonitor ("Live DXE Break (Ctrl+])", TRUE);
    mInMonitor = FALSE;
  }
}

STATIC
VOID
EFIAPI
Dwc3UsbExitBootServicesCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT32  Reg;

  if (mUsbPollTimerEvent != NULL) {
    gBS->SetTimer (mUsbPollTimerEvent, TimerCancel, 0);
    gBS->CloseEvent (mUsbPollTimerEvent);
    mUsbPollTimerEvent = NULL;
  }

  DEBUG ((DEBUG_ERROR, "Dwc3UsbPollDxe: ExitBootServices -> switching DWC3 to xHCI Host\n"));
  Dwc3UsbSerialPoll ();

  // Cleanly disconnect UEFI CDC-ACM gadget and switch DWC3 GCTL.PRTCAPDIR to Host (1)
  // so Windows ARM64 usbxhci.sys (PNP0D10 @ 0x07000000) can immediately drive USB OTG Host.
  // Linux dwc3-qcom reinitializes GCTL on probe regardless.
  Reg = *(volatile UINT32 *)(UINTN)0x0700C704ULL; // DWC3_DCTL
  Reg &= ~(1U << 31);                             // Clear RUN_STOP
  *(volatile UINT32 *)(UINTN)0x0700C704ULL = Reg;
  MemoryFence ();

  Reg = *(volatile UINT32 *)(UINTN)0x0700C110ULL; // DWC3_GCTL
  Reg = (Reg & ~(3U << 12)) | (1U << 12);         // PRTCAPDIR = Host (1)
  *(volatile UINT32 *)(UINTN)0x0700C110ULL = Reg;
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

  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_NOTIFY,
         Dwc3UsbExitBootServicesCallback,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &mExitBootServicesEvent
         );

  // Capture ResetData from SimpleInit/UEFI apps BEFORE ResetSystemRuntimeDxe strips it on Warm/Cold resets
  {
    EFI_RESET_NOTIFICATION_PROTOCOL  *ResetNotify = NULL;
    if (!EFI_ERROR (gBS->LocateProtocol (&gEfiResetNotificationProtocolGuid, NULL, (VOID **)&ResetNotify)) &&
        ResetNotify != NULL)
    {
      ResetNotify->RegisterResetNotify (ResetNotify, TissotResetNotifyCallback);
    }
  }

  // Clear any stale IMEM restart cookie so default reboot is clean
  *(volatile UINT32 *)(UINTN)MSM8953_IMEM_RESTART_REG = RESTART_REASON_NORMAL;
  MemoryFence ();

  DEBUG ((DEBUG_ERROR, "Dwc3UsbPollDxe: Live USB CDC-ACM 100Hz polling + ResetNotify active (send Ctrl+] for debug monitor)\n"));
  return EFI_SUCCESS;
}
