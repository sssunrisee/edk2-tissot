/** @file
  Hardware Side-Button Input Driver (Volume Up / Volume Down / Power) for
  Xiaomi Mi A1 (tissot / Qualcomm MSM8953 + PM8953).

  Verified hardware mapping from live Xiaomi Mi A1 Device Tree:
    - Volume Up   : TLMM GPIO 85 (0x01055004 bit 0, active low) -> SCAN_UP
    - Volume Down : PM8953 PON INT_RT_STS (0x0810 bit 1 via SPMI Arbiter v2) -> SCAN_DOWN
    - Power short : PM8953 PON INT_RT_STS (0x0810 bit 0 via SPMI Arbiter v2) -> ENTER (\r)
    - Power long (>=650ms) or VolUp+VolDown -> SCAN_ESC (Back)

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/DevicePath.h>
#include <Protocol/SimpleTextIn.h>
#include <Protocol/SimpleTextInEx.h>

// MSM8953 TLMM GPIO 85 (Volume Up, active low)
#define TISSOT_VOLUP_GPIO_CFG     0x01055000ULL
#define TISSOT_VOLUP_GPIO_IN_OUT  0x01055004ULL

// MSM8953 SPMI PMIC Arbiter v2 (EE = 0, verified from /proc/iomem & DT)
#define SPMI_ARB_CORE_BASE        0x0200F000ULL
#define SPMI_ARB_OBSRVR_BASE      0x02C00000ULL
#define SPMI_ARB_APID_MAP_OFF(n)  (0x0800ULL + 4ULL * (n))
#define SPMI_ARB_OBS_CHNL_OFF(n)  (0x8000ULL * (n))
#define SPMI_ARB_CMD_OFF          0x00ULL
#define SPMI_ARB_STATUS_OFF       0x08ULL
#define SPMI_ARB_RDATA0_OFF       0x18ULL
#define SPMI_OP_EXT_READL         1U

// PM8953 PON peripheral (SID = 0, Base = 0x0800 -> PPID = 0x008)
#define PM8953_PON_PPID           0x008U
#define PM8953_PON_INT_RT_STS_OFF 0x10U
#define PON_RT_KPDPWR_BIT         (1U << 0) // Power button
#define PON_RT_RESIN_BIT          (1U << 1) // Volume Down button

#define POLL_INTERVAL_MS          10U
#define KEY_QUEUE_SIZE            32U
#define MAX_KEY_NOTIFIES          16U

#define DEBOUNCE_TICKS            1U   // 10 ms instant response
#define REPEAT_DELAY_TICKS        28U  // 280 ms
#define REPEAT_RATE_TICKS         7U   // 70 ms smooth scroll
#define POWER_LONG_TICKS          55U  // 550 ms -> SCAN_ESC

typedef struct {
  VENDOR_DEVICE_PATH        VendorDp;
  EFI_DEVICE_PATH_PROTOCOL  EndDp;
} TISSOT_BUTTONS_DEVICE_PATH;

typedef struct {
  BOOLEAN                   Used;
  EFI_KEY_DATA              KeyData;
  EFI_KEY_NOTIFY_FUNCTION   NotifyFunc;
} KEY_NOTIFY_ENTRY;

STATIC TISSOT_BUTTONS_DEVICE_PATH mButtonsDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8)
      }
    },
    { 0x8F2C4D10, 0x7B3A, 0x4E91, { 0x9A, 0x5C, 0x3E, 0x8F, 0x12, 0xB8, 0x95, 0x30 } }
  },
  {
    END_DEVICE_PATH_TYPE,
    END_ENTIRE_DEVICE_PATH_SUBTYPE,
    {
      (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL)),
      (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL) >> 8)
    }
  }
};

STATIC INT32              mPonApid = -1;
STATIC EFI_EVENT          mPollTimerEvent = NULL;
STATIC EFI_EVENT          mExitBootServicesEvent = NULL;

STATIC EFI_INPUT_KEY      mKeyQueue[KEY_QUEUE_SIZE];
STATIC UINTN              mQueueHead = 0;
STATIC UINTN              mQueueTail = 0;
STATIC KEY_NOTIFY_ENTRY   mNotifies[MAX_KEY_NOTIFIES];

// Debounce / hold state (in 20ms ticks)
STATIC UINT32             mVolUpHeld   = 0;
STATIC UINT32             mVolDownHeld = 0;
STATIC UINT32             mPowerHeld   = 0;
STATIC BOOLEAN            mPowerEscSent = FALSE;
STATIC BOOLEAN            mComboEscSent = FALSE;

STATIC
INT32
SpmiFindApid (
  IN UINT16  TargetPpid
  )
{
  UINT32  Apid;

  for (Apid = 0; Apid < 256U; Apid++) {
    UINT32 RegVal = MmioRead32 (SPMI_ARB_CORE_BASE + SPMI_ARB_APID_MAP_OFF (Apid));
    UINT16 Ppid   = (UINT16)((RegVal >> 8) & 0xFFFU);
    if (Ppid == TargetPpid) {
      return (INT32)Apid;
    }
  }
  return -1;
}

STATIC
BOOLEAN
SpmiReadPonRtSts (
  OUT UINT8  *RtSts
  )
{
  UINT64  ObsBase;
  UINT32  Cmd;
  UINT32  Status;
  UINTN   Timeout;

  if (mPonApid < 0 || RtSts == NULL) {
    return FALSE;
  }

  ObsBase = SPMI_ARB_OBSRVR_BASE + SPMI_ARB_OBS_CHNL_OFF ((UINT64)mPonApid);
  Cmd     = (SPMI_OP_EXT_READL << 27) | ((PM8953_PON_INT_RT_STS_OFF & 0xFFU) << 4) | 0U;

  MmioWrite32 (ObsBase + SPMI_ARB_CMD_OFF, Cmd);
  MemoryFence ();

  for (Timeout = 0; Timeout < 5000; Timeout++) {
    Status = MmioRead32 (ObsBase + SPMI_ARB_STATUS_OFF);
    if ((Status & 1U) != 0) {
      if ((Status & 0x0EU) != 0) {
        return FALSE; // FAILURE / DENIED / DROPPED
      }
      *RtSts = (UINT8)(MmioRead32 (ObsBase + SPMI_ARB_RDATA0_OFF) & 0xFFU);
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
BOOLEAN
IsVolUpPressed (
  VOID
  )
{
  return ((MmioRead32 (TISSOT_VOLUP_GPIO_IN_OUT) & 1U) == 0);
}

STATIC
VOID
EnqueueKey (
  IN UINT16  ScanCode,
  IN CHAR16  UnicodeChar
  )
{
  UINTN         NextHead;
  EFI_KEY_DATA  KeyData;
  UINTN         Idx;

  NextHead = (mQueueHead + 1U) % KEY_QUEUE_SIZE;
  if (NextHead != mQueueTail) {
    mKeyQueue[mQueueHead].ScanCode    = ScanCode;
    mKeyQueue[mQueueHead].UnicodeChar = UnicodeChar;
    mQueueHead = NextHead;
  }

  ZeroMem (&KeyData, sizeof (KeyData));
  KeyData.Key.ScanCode               = ScanCode;
  KeyData.Key.UnicodeChar            = UnicodeChar;
  KeyData.KeyState.KeyShiftState     = EFI_SHIFT_STATE_VALID;
  KeyData.KeyState.KeyToggleState    = EFI_TOGGLE_STATE_VALID;

  for (Idx = 0; Idx < MAX_KEY_NOTIFIES; Idx++) {
    if (!mNotifies[Idx].Used || mNotifies[Idx].NotifyFunc == NULL) {
      continue;
    }
    BOOLEAN ScanMatch = (mNotifies[Idx].KeyData.Key.ScanCode == 0 &&
                         mNotifies[Idx].KeyData.Key.UnicodeChar == 0) ||
                        (mNotifies[Idx].KeyData.Key.ScanCode == ScanCode &&
                         mNotifies[Idx].KeyData.Key.UnicodeChar == UnicodeChar);
    if (ScanMatch) {
      mNotifies[Idx].NotifyFunc (&KeyData);
    }
  }
}

STATIC
VOID
EFIAPI
ButtonsPollCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  BOOLEAN  VolUp;
  BOOLEAN  VolDown = FALSE;
  BOOLEAN  Power   = FALSE;
  UINT8    RtSts   = 0;

  VolUp = IsVolUpPressed ();
  if (SpmiReadPonRtSts (&RtSts)) {
    Power   = ((RtSts & PON_RT_KPDPWR_BIT) != 0);
    VolDown = ((RtSts & PON_RT_RESIN_BIT) != 0);
  }

  // Combo: VolUp + VolDown together -> SCAN_ESC (Back)
  if (VolUp && VolDown) {
    if (!mComboEscSent) {
      mComboEscSent = TRUE;
      EnqueueKey (SCAN_ESC, CHAR_NULL);
    }
    mVolUpHeld   = 0;
    mVolDownHeld = 0;
    return;
  }
  mComboEscSent = FALSE;

  // Volume Up -> SCAN_UP (with debounce + auto-repeat)
  if (VolUp) {
    mVolUpHeld++;
    if (mVolUpHeld == DEBOUNCE_TICKS ||
        (mVolUpHeld >= REPEAT_DELAY_TICKS &&
         ((mVolUpHeld - REPEAT_DELAY_TICKS) % REPEAT_RATE_TICKS) == 0))
    {
      EnqueueKey (SCAN_UP, CHAR_NULL);
    }
  } else {
    mVolUpHeld = 0;
  }

  // Volume Down -> SCAN_DOWN (with debounce + auto-repeat)
  if (VolDown) {
    mVolDownHeld++;
    if (mVolDownHeld == DEBOUNCE_TICKS ||
        (mVolDownHeld >= REPEAT_DELAY_TICKS &&
         ((mVolDownHeld - REPEAT_DELAY_TICKS) % REPEAT_RATE_TICKS) == 0))
    {
      EnqueueKey (SCAN_DOWN, CHAR_NULL);
    }
  } else {
    mVolDownHeld = 0;
  }

  // Power -> short press (< 640ms) = ENTER, long press (>= 640ms) = SCAN_ESC (Back)
  if (Power) {
    mPowerHeld++;
    if (mPowerHeld >= POWER_LONG_TICKS && !mPowerEscSent) {
      mPowerEscSent = TRUE;
      EnqueueKey (SCAN_ESC, CHAR_NULL);
    }
  } else {
    if (mPowerHeld >= DEBOUNCE_TICKS && !mPowerEscSent) {
      EnqueueKey (SCAN_NULL, CHAR_CARRIAGE_RETURN);
    }
    mPowerHeld    = 0;
    mPowerEscSent = FALSE;
  }
}

STATIC
EFI_STATUS
PopKey (
  OUT EFI_INPUT_KEY  *Key
  )
{
  EFI_TPL  OldTpl;

  if (Key == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  if (mQueueHead == mQueueTail) {
    gBS->RestoreTPL (OldTpl);
    return EFI_NOT_READY;
  }

  *Key       = mKeyQueue[mQueueTail];
  mQueueTail = (mQueueTail + 1U) % KEY_QUEUE_SIZE;
  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
ButtonsWaitForKeyNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mQueueHead != mQueueTail) {
    gBS->SignalEvent (Event);
  }
}

STATIC
EFI_STATUS
EFIAPI
ButtonsReset (
  IN EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  IN BOOLEAN                         ExtendedVerification
  )
{
  EFI_TPL OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  mQueueHead = 0;
  mQueueTail = 0;
  gBS->RestoreTPL (OldTpl);
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ButtonsReadKeyStroke (
  IN  EFI_SIMPLE_TEXT_INPUT_PROTOCOL  *This,
  OUT EFI_INPUT_KEY                   *Key
  )
{
  return PopKey (Key);
}

STATIC
EFI_STATUS
EFIAPI
ButtonsResetEx (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN BOOLEAN                            ExtendedVerification
  )
{
  return ButtonsReset (NULL, ExtendedVerification);
}

STATIC
EFI_STATUS
EFIAPI
ButtonsReadKeyStrokeEx (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  OUT EFI_KEY_DATA                       *KeyData
  )
{
  EFI_STATUS  Status;

  if (KeyData == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  ZeroMem (KeyData, sizeof (*KeyData));
  Status = PopKey (&KeyData->Key);
  if (!EFI_ERROR (Status)) {
    KeyData->KeyState.KeyShiftState  = EFI_SHIFT_STATE_VALID;
    KeyData->KeyState.KeyToggleState = EFI_TOGGLE_STATE_VALID;
  }
  return Status;
}

STATIC
EFI_STATUS
EFIAPI
ButtonsSetState (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN EFI_KEY_TOGGLE_STATE               *KeyToggleState
  )
{
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
ButtonsRegisterKeyNotify (
  IN  EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN  EFI_KEY_DATA                       *KeyData,
  IN  EFI_KEY_NOTIFY_FUNCTION            KeyNotificationFunction,
  OUT VOID                               **NotifyHandle
  )
{
  UINTN    Idx;
  EFI_TPL  OldTpl;

  if (KeyData == NULL || KeyNotificationFunction == NULL || NotifyHandle == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  for (Idx = 0; Idx < MAX_KEY_NOTIFIES; Idx++) {
    if (!mNotifies[Idx].Used) {
      mNotifies[Idx].Used       = TRUE;
      mNotifies[Idx].KeyData    = *KeyData;
      mNotifies[Idx].NotifyFunc = KeyNotificationFunction;
      *NotifyHandle             = &mNotifies[Idx];
      gBS->RestoreTPL (OldTpl);
      return EFI_SUCCESS;
    }
  }
  gBS->RestoreTPL (OldTpl);
  return EFI_OUT_OF_RESOURCES;
}

STATIC
EFI_STATUS
EFIAPI
ButtonsUnregisterKeyNotify (
  IN EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL  *This,
  IN VOID                               *NotificationHandle
  )
{
  UINTN    Idx;
  EFI_TPL  OldTpl;

  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  for (Idx = 0; Idx < MAX_KEY_NOTIFIES; Idx++) {
    if (mNotifies[Idx].Used && (&mNotifies[Idx] == NotificationHandle)) {
      mNotifies[Idx].Used       = FALSE;
      mNotifies[Idx].NotifyFunc = NULL;
      gBS->RestoreTPL (OldTpl);
      return EFI_SUCCESS;
    }
  }
  gBS->RestoreTPL (OldTpl);
  return EFI_INVALID_PARAMETER;
}

STATIC EFI_SIMPLE_TEXT_INPUT_PROTOCOL mSimpleTextIn = {
  ButtonsReset,
  ButtonsReadKeyStroke,
  NULL
};

STATIC EFI_SIMPLE_TEXT_INPUT_EX_PROTOCOL mSimpleTextInEx = {
  ButtonsResetEx,
  ButtonsReadKeyStrokeEx,
  NULL,
  ButtonsSetState,
  ButtonsRegisterKeyNotify,
  ButtonsUnregisterKeyNotify
};

STATIC
VOID
EFIAPI
ButtonsExitBootServicesCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mPollTimerEvent != NULL) {
    gBS->SetTimer (mPollTimerEvent, TimerCancel, 0);
    gBS->CloseEvent (mPollTimerEvent);
    mPollTimerEvent = NULL;
  }
}

EFI_STATUS
EFIAPI
TissotButtonsDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  Handle = NULL;
  UINT32      SpmiVer;
  UINT8       RtSts = 0;
  BOOLEAN     PonOk;

  // Ensure TLMM GPIO 85 (VolUp) is configured as GPIO input with pull-up
  MmioWrite32 (TISSOT_VOLUP_GPIO_CFG, (MmioRead32 (TISSOT_VOLUP_GPIO_CFG) & ~0x3FFU) | 0x0003U);
  MemoryFence ();

  // Locate PM8953 PON (PPID 0x008) APID in MSM8953 SPMI Arbiter v2
  SpmiVer  = MmioRead32 (SPMI_ARB_CORE_BASE);
  mPonApid = SpmiFindApid (PM8953_PON_PPID);
  PonOk    = SpmiReadPonRtSts (&RtSts);

  DEBUG ((DEBUG_ERROR,
          "TissotButtonsDxe: VolUp(GPIO85)=%u, SPMI=0x%08x, PM8953 PON APID=%d, PonOk=%u RT_STS=0x%02x\n",
          IsVolUpPressed () ? 1U : 0U,
          SpmiVer,
          mPonApid,
          PonOk ? 1U : 0U,
          RtSts));

  Status = gBS->CreateEvent (
                  EVT_NOTIFY_WAIT,
                  TPL_NOTIFY,
                  ButtonsWaitForKeyNotify,
                  NULL,
                  &mSimpleTextIn.WaitForKey
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (
                  EVT_NOTIFY_WAIT,
                  TPL_NOTIFY,
                  ButtonsWaitForKeyNotify,
                  NULL,
                  &mSimpleTextInEx.WaitForKeyEx
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mButtonsDevicePath,
                  &gEfiSimpleTextInProtocolGuid,
                  &mSimpleTextIn,
                  &gEfiSimpleTextInputExProtocolGuid,
                  &mSimpleTextInEx,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "TissotButtonsDxe: InstallMultipleProtocolInterfaces failed: %r\n", Status));
    return Status;
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_NOTIFY,
                  ButtonsPollCallback,
                  NULL,
                  &mPollTimerEvent
                  );
  if (!EFI_ERROR (Status)) {
    // 20 ms periodic polling (50 Hz)
    gBS->SetTimer (mPollTimerEvent, TimerPeriodic, (UINT64)POLL_INTERVAL_MS * 10000ULL);
  }

  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_NOTIFY,
         ButtonsExitBootServicesCallback,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &mExitBootServicesEvent
         );

  DEBUG ((DEBUG_ERROR, "TissotButtonsDxe: Side buttons active (VolUp=UP, VolDown=DOWN, Power=ENTER, PowerHold/Combo=ESC)\n"));
  return EFI_SUCCESS;
}
