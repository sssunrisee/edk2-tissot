/** @file
  Open-Source FocalTech FT5x06/FT5406 Touchscreen DXE Driver over Qualcomm
  MSM8953 BLSP1 QUP3 I2C v2.2.1 (0x078B7000) for Xiaomi Mi A1 (tissot).

  Hardware mapping verified directly from live msm8953-xiaomi-tissot.dtb:
    - I2C Controller : BLSP1 QUP3 @ 0x078B7000 (qcom,i2c-qup-v2.2.1)
    - I2C Clocks     : GCC_BLSP1_AHB (0x01845004 BIT10),
                       BLSP1_QUP3_I2C_APPS_RCGR (0x01804000, 19.2MHz XO),
                       GCC_BLSP1_QUP3_I2C_APPS_CBCR (0x01804020 BIT0)
    - I2C Pins       : TLMM GPIO 10 (SDA), GPIO 11 (SCL) -> func 2 (blsp_i2c3)
    - Touch IC       : FocalTech FT5406/FT5x06 @ 7-bit addr 0x38 (1080x1920)
    - Touch GPIOs    : GPIO 64 (Reset, active-low), GPIO 65 (IRQ, active-low)

  Exposes EFI_ABSOLUTE_POINTER_PROTOCOL for SimpleInit Touch GUI.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AbsolutePointer.h>
#include <Protocol/DevicePath.h>

// MSM8953 GCC BLSP1 QUP3 I2C clocks (verified from drivers/clk/qcom/gcc-msm8953.c)
#define GCC_BLSP1_AHB_VOTE        0x01845004ULL
#define GCC_BLSP1_AHB_CBCR        0x01801008ULL
#define GCC_BLSP1_QUP3_I2C_RCGR   0x01804000ULL
#define GCC_BLSP1_QUP3_I2C_CBCR   0x01804020ULL

// MSM8953 TLMM GPIOs (stride 0x1000)
#define TLMM_GPIO_CFG(n)          (0x01000000ULL + ((UINT64)(n) * 0x1000ULL))
#define TLMM_GPIO_IN_OUT(n)       (0x01000004ULL + ((UINT64)(n) * 0x1000ULL))
#define GPIO_I2C3_SDA             10U
#define GPIO_I2C3_SCL             11U
#define GPIO_TOUCH_RST            64U
#define GPIO_TOUCH_IRQ            65U

// MSM8953 BLSP1 QUP3 I2C v2.2.1 registers (0x078B7000)
#define QUP_BASE                  0x078B7000ULL
#define QUP_CONFIG                (QUP_BASE + 0x000ULL)
#define QUP_STATE                 (QUP_BASE + 0x004ULL)
#define QUP_IO_MODE               (QUP_BASE + 0x008ULL)
#define QUP_SW_RESET              (QUP_BASE + 0x00CULL)
#define QUP_OPERATIONAL           (QUP_BASE + 0x018ULL)
#define QUP_ERROR_FLAGS           (QUP_BASE + 0x01CULL)
#define QUP_ERROR_FLAGS_EN        (QUP_BASE + 0x020ULL)
#define QUP_MX_OUTPUT_CNT         (QUP_BASE + 0x100ULL)
#define QUP_OUT_FIFO_BASE         (QUP_BASE + 0x110ULL)
#define QUP_MX_WRITE_CNT          (QUP_BASE + 0x150ULL)
#define QUP_MX_INPUT_CNT          (QUP_BASE + 0x200ULL)
#define QUP_MX_READ_CNT           (QUP_BASE + 0x208ULL)
#define QUP_IN_FIFO_BASE          (QUP_BASE + 0x218ULL)
#define QUP_I2C_CLK_CTL           (QUP_BASE + 0x400ULL)
#define QUP_I2C_STATUS            (QUP_BASE + 0x404ULL)
#define QUP_I2C_MASTER_GEN        (QUP_BASE + 0x408ULL)

#define QUP_STATE_RESET           0U
#define QUP_STATE_RUN             1U
#define QUP_STATE_PAUSE           3U
#define QUP_STATE_VALID           (1U << 2)
#define QUP_IN_NOT_EMPTY          (1U << 5)
#define QUP_OUT_NOT_EMPTY         (1U << 4)
#define QUP_OUT_SVC_FLAG          (1U << 8)
#define QUP_IN_SVC_FLAG           (1U << 9)
#define QUP_I2C_NACK_FLAG         (1U << 3)

#define QUP_TAG_V2_START          0x81U
#define QUP_TAG_V2_DATAWR         0x82U
#define QUP_TAG_V2_DATAWR_STOP    0x83U
#define QUP_TAG_V2_DATARD_STOP    0x87U

// FocalTech FT5x06 / FT5406
#define FT5X06_I2C_ADDR           0x38U
#define TOUCH_MAX_X               1080U
#define TOUCH_MAX_Y               1920U

typedef struct {
  VENDOR_DEVICE_PATH        VendorDp;
  EFI_DEVICE_PATH_PROTOCOL  EndDp;
} TOUCH_DEVICE_PATH;

STATIC TOUCH_DEVICE_PATH mTouchDevicePath = {
  {
    {
      HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
        (UINT8)(sizeof (VENDOR_DEVICE_PATH)),
        (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8)
      }
    },
    { 0x4D9E2F10, 0x7A83, 0x4C2B, { 0x9E, 0x15, 0x8B, 0x6A, 0x3D, 0x21, 0xF0, 0x48 } }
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

STATIC EFI_ABSOLUTE_POINTER_MODE   mTouchMode = {
  0, 0, 0,
  TOUCH_MAX_X, TOUCH_MAX_Y, 0,
  EFI_ABSP_SupportsAltActive
};

STATIC EFI_ABSOLUTE_POINTER_STATE  mTouchState;
STATIC BOOLEAN                     mStateChanged = FALSE;
STATIC BOOLEAN                     mWasTouched   = FALSE;
STATIC EFI_EVENT                   mPollTimer    = NULL;
STATIC EFI_EVENT                   mExitEvent    = NULL;

STATIC
BOOLEAN
QupSetState (
  IN UINT32  State
  )
{
  UINT32  Cur;
  UINTN   Timeout;

  for (Timeout = 0; Timeout < 10000U; Timeout++) {
    Cur = MmioRead32 (QUP_STATE);
    if ((Cur & QUP_STATE_VALID) != 0U) {
      break;
    }
  }
  MmioWrite32 (QUP_STATE, State);
  for (Timeout = 0; Timeout < 10000U; Timeout++) {
    Cur = MmioRead32 (QUP_STATE);
    if (((Cur & QUP_STATE_VALID) != 0U) && ((Cur & 3U) == State)) {
      return TRUE;
    }
  }
  return FALSE;
}

STATIC
VOID
QupInitHardware (
  VOID
  )
{
  UINT32  Val;

  // 1. Enable GCC BLSP1 AHB + QUP3 I2C clocks (19.2 MHz XO source)
  Val = MmioRead32 (GCC_BLSP1_AHB_VOTE);
  MmioWrite32 (GCC_BLSP1_AHB_VOTE, Val | (1U << 10));
  MicroSecondDelay (50);

  MmioWrite32 (GCC_BLSP1_QUP3_I2C_RCGR + 4ULL, 0U); // CFG_RCGR: XO 19.2 MHz, div=1
  MmioWrite32 (GCC_BLSP1_QUP3_I2C_RCGR, 1U);        // CMD_RCGR: UPDATE
  for (UINTN i = 0; i < 1000U; i++) {
    if ((MmioRead32 (GCC_BLSP1_QUP3_I2C_RCGR) & 1U) == 0U) break;
  }
  Val = MmioRead32 (GCC_BLSP1_QUP3_I2C_CBCR);
  MmioWrite32 (GCC_BLSP1_QUP3_I2C_CBCR, Val | 1U);
  MicroSecondDelay (100);

  // 2. Configure TLMM GPIO 10 (SDA) & GPIO 11 (SCL) -> func 2 (blsp_i2c3), pull-up, 2mA
  // TLMM_GPIO_CFG: [1:0]=pull(3=UP), [5:2]=func(2), [8:6]=drv(0=2mA), [9]=OE(0)
  MmioWrite32 (TLMM_GPIO_CFG (GPIO_I2C3_SDA), (2U << 2) | 3U);
  MmioWrite32 (TLMM_GPIO_CFG (GPIO_I2C3_SCL), (2U << 2) | 3U);

  // 3. Configure Touch IRQ GPIO 65 (input, pull-up) and Reset GPIO 64 (active-low pulse)
  MmioWrite32 (TLMM_GPIO_CFG (GPIO_TOUCH_IRQ), 3U); // func=0, pull-up, input
  MmioWrite32 (TLMM_GPIO_CFG (GPIO_TOUCH_RST), (1U << 9) | (3U << 6)); // output, 8mA
  MmioWrite32 (TLMM_GPIO_IN_OUT (GPIO_TOUCH_RST), 0U); // Assert active-low reset
  MicroSecondDelay (10000);
  MmioWrite32 (TLMM_GPIO_IN_OUT (GPIO_TOUCH_RST), 2U); // Release reset (OUT bit = BIT1)
  MicroSecondDelay (150000);

  // 4. Reset QUP3 core
  MmioWrite32 (QUP_SW_RESET, 1U);
  MicroSecondDelay (100);
  QupSetState (QUP_STATE_RESET);
}

// Polled QUP v2.2.1 I2C combined write-reg + repeated-start read (1..8 bytes)
STATIC
BOOLEAN
QupI2cReadRegs (
  IN  UINT8   Addr7,
  IN  UINT8   RegAddr,
  OUT UINT8   *Buf,
  IN  UINT8   Len
  )
{
  UINT32  Status, Word;
  UINT8   Tx[8];
  UINT8   Rx[16];
  UINTN   RxCount = 0;
  UINTN   Timeout;

  if (Len == 0 || Len > 8) {
    return FALSE;
  }

  MmioWrite32 (QUP_SW_RESET, 1U);
  MicroSecondDelay (20);
  if (!QupSetState (QUP_STATE_RESET)) {
    return FALSE;
  }

  // QUP_CONFIG: N=7 (8-bit), I2C Master mode (2 << 8), APP_CLK_ON_EN (1<<12), CORE_CLK_ON_EN (1<<13)
  MmioWrite32 (QUP_CONFIG, (1U << 13) | (1U << 12) | (2U << 8) | 7U);
  // FIFO mode, pack/unpack enabled
  MmioWrite32 (QUP_IO_MODE, (1U << 15) | (1U << 14));
  // Enable v2 tags (BIT 1)
  MmioWrite32 (QUP_I2C_MASTER_GEN, (1U << 1));
  MmioWrite32 (QUP_ERROR_FLAGS, 0xFFFFFFFFU);
  MmioWrite32 (QUP_ERROR_FLAGS_EN, 0U);
  MmioWrite32 (QUP_OPERATIONAL, 0x000FF0U);

  // Build v2 tagged write (4 bytes) + tagged repeated-start read (4 bytes) = 8 bytes TX
  Tx[0] = QUP_TAG_V2_START;
  Tx[1] = (UINT8)(Addr7 << 1);         // Write address
  Tx[2] = QUP_TAG_V2_DATAWR;           // Write 1 byte (no stop -> repeated start)
  Tx[3] = 1U;
  Tx[4] = RegAddr;
  Tx[5] = QUP_TAG_V2_START;
  Tx[6] = (UINT8)((Addr7 << 1) | 1U);  // Read address
  Tx[7] = QUP_TAG_V2_DATARD_STOP;      // Read Len bytes + STOP

  // Total TX bytes = 9 (Tx[0..7] + Len byte), Total RX bytes = Len + 2 (tag+len header)
  MmioWrite32 (QUP_MX_WRITE_CNT, 9U);
  MmioWrite32 (QUP_MX_READ_CNT, (UINT32)Len + 2U);

  if (!QupSetState (QUP_STATE_RUN)) {
    return FALSE;
  }
  // 100 kHz I2C from 19.2 MHz XO: fs_div = (19200000/(2*100000))-3 = 93 (0x5D), hs_div = 3
  MmioWrite32 (QUP_I2C_CLK_CTL, (3U << 8) | 0x5DU);

  // Push 9 bytes as 3 x 32-bit packed words into OUT_FIFO
  MmioWrite32 (QUP_OUT_FIFO_BASE,
               (UINT32)Tx[0] | ((UINT32)Tx[1] << 8) | ((UINT32)Tx[2] << 16) | ((UINT32)Tx[3] << 24));
  MmioWrite32 (QUP_OUT_FIFO_BASE,
               (UINT32)Tx[4] | ((UINT32)Tx[5] << 8) | ((UINT32)Tx[6] << 16) | ((UINT32)Tx[7] << 24));
  MmioWrite32 (QUP_OUT_FIFO_BASE, (UINT32)Len);

  // Poll RX FIFO until Len + 2 bytes received or NACK/timeout
  for (Timeout = 0; Timeout < 15000U; Timeout++) {
    UINT32  I2cSts = MmioRead32 (QUP_I2C_STATUS);
    if ((I2cSts & QUP_I2C_NACK_FLAG) != 0U) {
      return FALSE;
    }
    Status = MmioRead32 (QUP_OPERATIONAL);
    if ((Status & QUP_IN_NOT_EMPTY) != 0U) {
      Word = MmioRead32 (QUP_IN_FIFO_BASE);
      for (UINTN b = 0; b < 4 && RxCount < sizeof (Rx); b++) {
        Rx[RxCount++] = (UINT8)((Word >> (b * 8)) & 0xFFU);
      }
      if (RxCount >= (UINTN)Len + 2U) {
        break;
      }
    }
    MicroSecondDelay (5);
  }

  QupSetState (QUP_STATE_RESET);

  if (RxCount < (UINTN)Len + 2U) {
    return FALSE;
  }
  // Skip 2-byte v2 read tag header (Rx[0], Rx[1])
  for (UINTN i = 0; i < Len; i++) {
    Buf[i] = Rx[i + 2];
  }
  return TRUE;
}

STATIC
VOID
EFIAPI
Ft5x06PollTimerCallback (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  UINT8    Data[5];
  UINT8    Points;
  UINT32   X, Y;
  BOOLEAN  Touched;

  if (!QupI2cReadRegs (FT5X06_I2C_ADDR, 0x02U, Data, 5U)) {
    return;
  }

  Points  = Data[0] & 0x0FU;
  Touched = (Points > 0 && Points <= 10);

  if (Touched) {
    X = (((UINT32)(Data[1] & 0x0FU)) << 8) | (UINT32)Data[2];
    Y = (((UINT32)(Data[3] & 0x0FU)) << 8) | (UINT32)Data[4];
    if (X > TOUCH_MAX_X) X = TOUCH_MAX_X;
    if (Y > TOUCH_MAX_Y) Y = TOUCH_MAX_Y;

    mTouchState.CurrentX      = X;
    mTouchState.CurrentY      = Y;
    mTouchState.CurrentZ      = 0;
    mTouchState.ActiveButtons = EFI_ABSP_TouchActive;
    mStateChanged             = TRUE;
    mWasTouched               = TRUE;
  } else if (mWasTouched) {
    mTouchState.ActiveButtons = 0;
    mStateChanged             = TRUE;
    mWasTouched               = FALSE;
  }
}

STATIC
EFI_STATUS
EFIAPI
TouchReset (
  IN EFI_ABSOLUTE_POINTER_PROTOCOL  *This,
  IN BOOLEAN                        ExtendedVerification
  )
{
  ZeroMem (&mTouchState, sizeof (mTouchState));
  mStateChanged = FALSE;
  mWasTouched   = FALSE;
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
TouchGetState (
  IN  EFI_ABSOLUTE_POINTER_PROTOCOL  *This,
  OUT EFI_ABSOLUTE_POINTER_STATE     *State
  )
{
  if (State == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (!mStateChanged) {
    return EFI_NOT_READY;
  }
  CopyMem (State, &mTouchState, sizeof (EFI_ABSOLUTE_POINTER_STATE));
  mStateChanged = FALSE;
  return EFI_SUCCESS;
}

STATIC
VOID
EFIAPI
TouchWaitForInput (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mStateChanged) {
    gBS->SignalEvent (Event);
  }
}

STATIC
VOID
EFIAPI
TouchExitBootServices (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  if (mPollTimer != NULL) {
    gBS->SetTimer (mPollTimer, TimerCancel, 0);
    gBS->CloseEvent (mPollTimer);
    mPollTimer = NULL;
  }
}

STATIC EFI_ABSOLUTE_POINTER_PROTOCOL mTouchProtocol = {
  TouchReset,
  TouchGetState,
  NULL,
  &mTouchMode
};

EFI_STATUS
EFIAPI
Ft5x06TouchDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  Handle = NULL;
  UINT8       ChipId[2] = { 0, 0 };

  QupInitHardware ();

  if (!QupI2cReadRegs (FT5X06_I2C_ADDR, 0xA3U, ChipId, 2U)) {
    DEBUG ((DEBUG_ERROR, "Ft5x06TouchDxe: FT5x06 @ I2C3 0x38 not responding (skipping)\n"));
    return EFI_SUCCESS;
  }

  DEBUG ((DEBUG_ERROR, "Ft5x06TouchDxe: FocalTech FT5x06 detected! ChipID=0x%02x 0x%02x (1080x1920)\n",
          ChipId[0], ChipId[1]));

  ZeroMem (&mTouchState, sizeof (mTouchState));

  Status = gBS->CreateEvent (
                  EVT_NOTIFY_WAIT,
                  TPL_NOTIFY,
                  TouchWaitForInput,
                  NULL,
                  &mTouchProtocol.WaitForInput
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &mTouchDevicePath,
                  &gEfiAbsolutePointerProtocolGuid,
                  &mTouchProtocol,
                  NULL
                  );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  Status = gBS->CreateEvent (
                  EVT_TIMER | EVT_NOTIFY_SIGNAL,
                  TPL_CALLBACK,
                  Ft5x06PollTimerCallback,
                  NULL,
                  &mPollTimer
                  );
  if (!EFI_ERROR (Status)) {
    // 60 Hz polling (~16.6 ms)
    gBS->SetTimer (mPollTimer, TimerPeriodic, 166000ULL);
  }

  gBS->CreateEventEx (
         EVT_NOTIFY_SIGNAL,
         TPL_NOTIFY,
         TouchExitBootServices,
         NULL,
         &gEfiEventExitBootServicesGuid,
         &mExitEvent
         );

  return EFI_SUCCESS;
}
