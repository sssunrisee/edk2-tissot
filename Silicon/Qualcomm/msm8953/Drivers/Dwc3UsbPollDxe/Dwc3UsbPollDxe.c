#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/Dwc3UsbSerialLib.h>
#include <Library/UefiBootServicesTableLib.h>

STATIC EFI_EVENT  mUsbPollTimerEvent = NULL;
STATIC EFI_EVENT  mExitBootServicesEvent = NULL;
STATIC BOOLEAN    mInMonitor = FALSE;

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
  if (mUsbPollTimerEvent != NULL) {
    gBS->SetTimer (mUsbPollTimerEvent, TimerCancel, 0);
    gBS->CloseEvent (mUsbPollTimerEvent);
    mUsbPollTimerEvent = NULL;
  }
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

  DEBUG ((DEBUG_ERROR, "Dwc3UsbPollDxe: Live USB CDC-ACM 100Hz polling active (send Ctrl+] for debug monitor)\n"));
  return EFI_SUCCESS;
}
