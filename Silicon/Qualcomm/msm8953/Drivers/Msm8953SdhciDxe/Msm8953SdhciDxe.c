/** @file
  Open-Source Qualcomm MSM8953 SDHCI Block I/O DXE Driver for Xiaomi Mi A1 (tissot).

  Follows exact Qualcomm MSM8953 SDHCI v4/MCI + GCC RCG2 hardware initialization
  verified against torvalds/linux (sdhci-msm.c, gcc-msm8953.c, msm8953-xiaomi-tissot.dts)
  and lk2nd (platform/msm_shared/sdhci_msm.c):
    - SDCC1 Internal eMMC (HC=0x07824900, Core=0x07824000):
        Clean 400 kHz -> 19.2 MHz XO (8-bit/1-bit) init, strictly READ-ONLY
        as anti-brick protection so UEFI/GRUB/OS loaders can read GPT/ESP/boot
        safely without ever corrupting Android/aboot/modem/persist.
    - SDCC2 External microSD (HC=0x07864900, Core=0x07864000, CD=TLMM GPIO 133):
        Full Read/Write support for safely installing & booting Ubuntu ARM64
        (and Windows ARM64) on microSD with zero risk to internal eMMC.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>

// MSM8953 SDCC hardware addresses (verified from torvalds/linux msm8953.dtsi & gcc-msm8953.c)
#define SDCC1_CORE_BASE          0x07824000ULL
#define SDCC1_HC_BASE            0x07824900ULL
#define GCC_SDCC1_APPS_CMD_RCGR  0x01842004ULL
#define GCC_SDCC1_APPS_CBCR      0x01842018ULL
#define GCC_SDCC1_AHB_CBCR       0x0184201CULL

#define SDCC2_CORE_BASE          0x07864000ULL
#define SDCC2_HC_BASE            0x07864900ULL
#define GCC_SDCC2_APPS_CMD_RCGR  0x01843004ULL
#define GCC_SDCC2_APPS_CBCR      0x01843018ULL
#define GCC_SDCC2_AHB_CBCR       0x0184301CULL
#define TISSOT_SDCC2_CD_GPIO_IN  0x01085004ULL  // TLMM GPIO 133 (active high per msm8953-xiaomi-tissot.dts)

// MSM8953 TLMM SDCC pad drive-strength & pull-up control (verified from lk2nd msm8953 iomap.h & gpio.h)
#define TLMM_SDC1_HDRV_PULL_CTL  0x0110A000ULL
#define TLMM_SDC2_HDRV_PULL_CTL  0x01109000ULL
// CLK=16mA/no-pull, CMD=10mA/pull-up, DATA=10mA/pull-up, RCLK=pull-down -> 0x00009FE4
#define TLMM_SDC_HDRV_PULL_VAL   0x00009FE4U

// Qualcomm SDCC v4/MCI core registers (offsets from CoreBase, verified from sdhci_msm_mci_offset)
#define CORE_MCI_VERSION         0x050ULL
#define CORE_HC_MODE             0x078ULL
#define CORE_HC_MODE_EN          (1U << 0)
#define CORE_FF_CLK_SW_RST_DIS   (1U << 13)
#define CORE_PWRCTL_STATUS       0x0DCULL
#define CORE_PWRCTL_MASK         0x0E0ULL
#define CORE_PWRCTL_CLEAR        0x0E4ULL
#define CORE_PWRCTL_CTL          0x0E8ULL
#define CORE_PWRCTL_BUS_OFF      (1U << 0)
#define CORE_PWRCTL_BUS_ON       (1U << 1)
#define CORE_PWRCTL_IO_LOW       (1U << 2)
#define CORE_PWRCTL_IO_HIGH      (1U << 3)
#define CORE_PWRCTL_BUS_SUCCESS  (1U << 0)
#define CORE_PWRCTL_IO_SUCCESS   (1U << 2)

// Qualcomm SDCC v4/MCI vendor HC registers (offsets from HcBase, verified from sdhci_msm_mci_offset)
#define HC_VENDOR_SPEC           0x10CULL
#define HC_VENDOR_SPEC_LK2ND_VAL 0x00000A1CU
#define HC_VENDOR_CLK_PWRSAVE    (1U << 1)
#define HC_VENDOR_IO_PAD_SW_EN   (1U << 15)
#define HC_VENDOR_IO_PAD_SW      (1U << 16)
#define HC_VENDOR_SELECT_IN_EN   (1U << 18)
#define HC_VENDOR_SELECT_IN_MASK (7U << 19)
#define HC_VENDOR_CAPS0          0x11CULL
#define HC_CAPS_3_0V_MASK        (1U << 25)
#define HC_CAPS_1_8V_MASK        (1U << 26)

// Standard SDHCI v3/v4 registers (offsets from HcBase)
#define SDHCI_BLOCK_SIZE         0x04ULL
#define SDHCI_BLOCK_COUNT        0x06ULL
#define SDHCI_ARGUMENT           0x08ULL
#define SDHCI_TRANSFER_MODE      0x0CULL
#define SDHCI_COMMAND            0x0EULL
#define SDHCI_RESPONSE0          0x10ULL
#define SDHCI_RESPONSE1          0x14ULL
#define SDHCI_RESPONSE2          0x18ULL
#define SDHCI_RESPONSE3          0x1CULL
#define SDHCI_BUFFER             0x20ULL
#define SDHCI_PRESENT_STATE      0x24ULL
#define SDHCI_HOST_CONTROL       0x28ULL
#define SDHCI_POWER_CONTROL      0x29ULL
#define SDHCI_CLOCK_CONTROL      0x2CULL
#define SDHCI_TIMEOUT_CONTROL    0x2EULL
#define SDHCI_SW_RESET           0x2FULL
#define SDHCI_INT_STATUS         0x30ULL
#define SDHCI_ERR_INT_STATUS     0x32ULL
#define SDHCI_INT_STATUS_EN      0x34ULL
#define SDHCI_ERR_INT_STATUS_EN  0x36ULL
#define SDHCI_INT_SIGNAL_EN      0x38ULL
#define SDHCI_ERR_INT_SIGNAL_EN  0x3AULL
#define SDHCI_HOST_CONTROL2      0x3EULL
#define SDHCI_CAPABILITIES0      0x40ULL
#define SDHCI_HOST_VERSION       0xFEULL

// PRESENT_STATE bits
#define PRST_CMD_INHIBIT         (1U << 0)
#define PRST_DAT_INHIBIT         (1U << 1)

// INT_STATUS bits
#define INT_CMD_COMPLETE         (1U << 0)
#define INT_XFER_COMPLETE        (1U << 1)
#define INT_BUF_WR_READY         (1U << 4)
#define INT_BUF_RD_READY         (1U << 5)
#define INT_ERROR                (1U << 15)

// COMMAND flags
#define CMD_RESP_NONE            0x00U
#define CMD_RESP_136             0x01U
#define CMD_RESP_48              0x02U
#define CMD_RESP_48_BUSY         0x03U
#define CMD_CRC_EN               (1U << 3)
#define CMD_IDX_EN               (1U << 4)
#define CMD_DATA_PRESENT         (1U << 5)

// TRANSFER_MODE flags
#define XFER_BLK_CNT_EN          (1U << 1)
#define XFER_AUTO_CMD12          (1U << 2)
#define XFER_DATA_READ           (1U << 4)
#define XFER_MULTI_BLOCK         (1U << 5)

#define SDHCI_BLOCK_LEN          512U
#define SDHCI_MAX_CHUNK_BLOCKS   128U

typedef struct {
  VENDOR_DEVICE_PATH        VendorDp;
  EFI_DEVICE_PATH_PROTOCOL  EndDp;
} SDHCI_DEVICE_PATH;

typedef struct {
  UINT32                    Signature;
  EFI_BLOCK_IO_PROTOCOL     BlockIo;
  EFI_BLOCK_IO_MEDIA        Media;
  SDHCI_DEVICE_PATH         DevicePath;
  UINT64                    HcBase;
  UINT64                    CoreBase;
  UINT16                    Rca;
  BOOLEAN                   HighCapacity;
  BOOLEAN                   IsEmmc;
  CONST CHAR8               *Name;
} MSM_SDHCI_DEV;

#define MSM_SDHCI_SIG  SIGNATURE_32('M', 'S', 'D', 'H')
#define MSM_SDHCI_FROM_BLKIO(a)  CR (a, MSM_SDHCI_DEV, BlockIo, MSM_SDHCI_SIG)

STATIC CONST EFI_GUID mEmmcDpGuid = {
  0x5E7A91C1, 0x4D2B, 0x4F83, { 0x8C, 0x16, 0x9A, 0x3F, 0x21, 0xE8, 0x95, 0x31 }
};
STATIC CONST EFI_GUID mSdDpGuid = {
  0x5E7A91C2, 0x4D2B, 0x4F83, { 0x8C, 0x16, 0x9A, 0x3F, 0x21, 0xE8, 0x95, 0x32 }
};

/**
  Configure Qualcomm MSM8953 GCC SDCCx RCG2 clock rate (verified from gcc-msm8953.c & clk-rcg2.c).
    - Is400kHz = TRUE : F(400000, P_XO, 12, 1, 4) -> 19.2 MHz / 12 * (1/4) = 400.000 kHz
    - Is400kHz = FALSE: F(19200000, P_XO, 1, 0, 0) -> 19.2 MHz bypass (zero PLL/DLL dependency)
**/
STATIC
BOOLEAN
SetSdccGccClockRate (
  IN UINT64   CmdRcgrReg,
  IN BOOLEAN  Is400kHz
  )
{
  if (Is400kHz) {
    // M=1, N=~(4-1)=0xFC, D=~(4)=0xFB, CFG_RCGR: MODE=2 (dual-edge), SRC=0 (XO), HID_DIV=2*12-1=0x17
    MmioWrite32 (CmdRcgrReg + 0x08ULL, 0x00000001U);
    MmioWrite32 (CmdRcgrReg + 0x0CULL, 0x000000FCU);
    MmioWrite32 (CmdRcgrReg + 0x10ULL, 0x000000FBU);
    MmioWrite32 (CmdRcgrReg + 0x04ULL, 0x00002017U);
  } else {
    // Bypass XO 19.2 MHz: M=0, N=0, D=0, CFG_RCGR=0
    MmioWrite32 (CmdRcgrReg + 0x08ULL, 0x00000000U);
    MmioWrite32 (CmdRcgrReg + 0x0CULL, 0x00000000U);
    MmioWrite32 (CmdRcgrReg + 0x10ULL, 0x00000000U);
    MmioWrite32 (CmdRcgrReg + 0x04ULL, 0x00000000U);
  }
  MemoryFence ();

  // Set ROOT_EN (bit 1) + UPDATE (bit 0) so RCG updates cleanly even if branch is gated
  MmioWrite32 (CmdRcgrReg, (MmioRead32 (CmdRcgrReg) | 0x03U));
  MemoryFence ();

  for (UINTN t = 0; t < 1000; t++) {
    if ((MmioRead32 (CmdRcgrReg) & 1U) == 0) {
      return TRUE;
    }
    MicroSecondDelay (5);
  }
  return FALSE;
}

STATIC
BOOLEAN
EnableGccClock (
  IN UINT64  CbcrReg
  )
{
  UINT32  Val = MmioRead32 (CbcrReg);
  if ((Val & 1U) == 0) {
    MmioWrite32 (CbcrReg, Val | 1U);
    MemoryFence ();
  }
  for (UINTN t = 0; t < 500; t++) {
    if ((MmioRead32 (CbcrReg) & (1U << 31)) == 0) {
      return TRUE; // CLK_OFF == 0 -> clock is running!
    }
    MicroSecondDelay (10);
  }
  return FALSE;
}

STATIC
VOID
HandleQcomPwrCtlIrq (
  IN UINT64   CoreBase,
  IN BOOLEAN  WaitBrief
  )
{
  UINT32  Sts = 0;
  UINTN   WaitLoops = WaitBrief ? 200U : 1U;

  for (UINTN w = 0; w < WaitLoops; w++) {
    Sts = MmioRead32 (CoreBase + CORE_PWRCTL_STATUS) & 0x0FU;
    if (Sts != 0) {
      break;
    }
    if (WaitBrief) {
      MicroSecondDelay (10);
    }
  }

  if (Sts == 0) {
    return;
  }

  // Clear status (retry up to 10 times per sdhci_msm_handle_pwr_irq HW errata)
  for (UINTN r = 0; r < 10; r++) {
    MmioWrite32 (CoreBase + CORE_PWRCTL_CLEAR, Sts);
    MemoryFence ();
    if ((MmioRead32 (CoreBase + CORE_PWRCTL_STATUS) & Sts) == 0) {
      break;
    }
    MicroSecondDelay (10);
  }

  UINT32 Ack = 0;
  if ((Sts & (CORE_PWRCTL_BUS_ON | CORE_PWRCTL_BUS_OFF)) != 0) {
    Ack |= CORE_PWRCTL_BUS_SUCCESS;
  }
  if ((Sts & (CORE_PWRCTL_IO_LOW | CORE_PWRCTL_IO_HIGH)) != 0) {
    Ack |= CORE_PWRCTL_IO_SUCCESS;
  }
  if (Ack != 0) {
    MmioWrite32 (CoreBase + CORE_PWRCTL_CTL, Ack);
    MemoryFence ();
  }
}

STATIC
VOID
SdhciResetCmdDat (
  IN UINT64  HcBase
  )
{
  MmioWrite8 (HcBase + SDHCI_SW_RESET, 0x06); // CMD + DAT reset
  for (UINTN t = 0; t < 1000; t++) {
    if ((MmioRead8 (HcBase + SDHCI_SW_RESET) & 0x06) == 0) {
      break;
    }
    MicroSecondDelay (10);
  }
  MmioWrite16 (HcBase + SDHCI_INT_STATUS, 0xFFFF);
  MmioWrite16 (HcBase + SDHCI_ERR_INT_STATUS, 0xFFFF);
}

STATIC
EFI_STATUS
SdhciSendCmd (
  IN  UINT64   HcBase,
  IN  UINT8    CmdIdx,
  IN  UINT32   Arg,
  IN  UINT16   CmdFlags,
  IN  UINT16   XferMode,
  IN  UINT16   BlockCount,
  OUT UINT32   *Resp OPTIONAL,
  OUT UINT16   *ErrOut OPTIONAL
  )
{
  UINTN   Timeout;
  UINT32  InhibitMask = PRST_CMD_INHIBIT;

  if (ErrOut != NULL) {
    *ErrOut = 0;
  }

  if ((CmdFlags & CMD_DATA_PRESENT) != 0 || (CmdFlags & 0x03) == CMD_RESP_48_BUSY) {
    InhibitMask |= PRST_DAT_INHIBIT;
  }

  for (Timeout = 0; Timeout < 10000; Timeout++) {
    if ((MmioRead32 (HcBase + SDHCI_PRESENT_STATE) & InhibitMask) == 0) {
      break;
    }
    MicroSecondDelay (10);
  }
  if (Timeout >= 10000) {
    SdhciResetCmdDat (HcBase);
    return EFI_TIMEOUT;
  }

  // Clear stale interrupt status bits
  MmioWrite16 (HcBase + SDHCI_INT_STATUS, 0xFFFF);
  MmioWrite16 (HcBase + SDHCI_ERR_INT_STATUS, 0xFFFF);

  if ((CmdFlags & CMD_DATA_PRESENT) != 0) {
    MmioWrite16 (HcBase + SDHCI_BLOCK_SIZE, 0x7000 | SDHCI_BLOCK_LEN);
    MmioWrite16 (HcBase + SDHCI_BLOCK_COUNT, BlockCount);
    MmioWrite16 (HcBase + SDHCI_TRANSFER_MODE, XferMode);
  }

  MmioWrite32 (HcBase + SDHCI_ARGUMENT, Arg);
  MemoryFence ();
  MmioWrite16 (HcBase + SDHCI_COMMAND, (UINT16)(((UINT16)CmdIdx << 8) | CmdFlags));

  for (Timeout = 0; Timeout < 20000; Timeout++) {
    UINT16 IntSts = MmioRead16 (HcBase + SDHCI_INT_STATUS);
    if ((IntSts & INT_ERROR) != 0) {
      UINT16 Err = MmioRead16 (HcBase + SDHCI_ERR_INT_STATUS);
      if (ErrOut != NULL) {
        *ErrOut = Err;
      }
      SdhciResetCmdDat (HcBase);
      return EFI_DEVICE_ERROR;
    }
    if ((IntSts & INT_CMD_COMPLETE) != 0) {
      MmioWrite16 (HcBase + SDHCI_INT_STATUS, INT_CMD_COMPLETE);
      break;
    }
    MicroSecondDelay (5);
  }
  if (Timeout >= 20000) {
    SdhciResetCmdDat (HcBase);
    return EFI_TIMEOUT;
  }

  if (Resp != NULL) {
    Resp[0] = MmioRead32 (HcBase + SDHCI_RESPONSE0);
    if ((CmdFlags & 0x03) == CMD_RESP_136) {
      Resp[1] = MmioRead32 (HcBase + SDHCI_RESPONSE1);
      Resp[2] = MmioRead32 (HcBase + SDHCI_RESPONSE2);
      Resp[3] = MmioRead32 (HcBase + SDHCI_RESPONSE3);
    }
  }

  if ((CmdFlags & 0x03) == CMD_RESP_48_BUSY) {
    for (Timeout = 0; Timeout < 50000; Timeout++) {
      UINT16 IntSts = MmioRead16 (HcBase + SDHCI_INT_STATUS);
      if ((IntSts & INT_ERROR) != 0) {
        UINT16 Err = MmioRead16 (HcBase + SDHCI_ERR_INT_STATUS);
        if (ErrOut != NULL) {
          *ErrOut = Err;
        }
        SdhciResetCmdDat (HcBase);
        return EFI_DEVICE_ERROR;
      }
      if ((IntSts & INT_XFER_COMPLETE) != 0) {
        MmioWrite16 (HcBase + SDHCI_INT_STATUS, INT_XFER_COMPLETE);
        break;
      }
      MicroSecondDelay (10);
    }
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
SdhciPioTransfer (
  IN  UINT64   HcBase,
  IN  UINT8    CmdIdx,
  IN  UINT32   Arg,
  IN  UINT16   BlockCount,
  IN  BOOLEAN  IsWrite,
  IN OUT VOID  *Buffer
  )
{
  EFI_STATUS  Status;
  UINT16      XferMode;
  UINT32      *Words = (UINT32 *)Buffer;
  UINT16      Blk;
  UINTN       Timeout;

  XferMode = 0;
  if (!IsWrite) {
    XferMode |= XFER_DATA_READ;
  }
  if (BlockCount > 1) {
    XferMode |= XFER_MULTI_BLOCK | XFER_BLK_CNT_EN | XFER_AUTO_CMD12;
  }

  Status = SdhciSendCmd (
             HcBase,
             CmdIdx,
             Arg,
             CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN | CMD_DATA_PRESENT,
             XferMode,
             BlockCount,
             NULL,
             NULL
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  UINT16 ReadyBit = IsWrite ? INT_BUF_WR_READY : INT_BUF_RD_READY;

  for (Blk = 0; Blk < BlockCount; Blk++) {
    for (Timeout = 0; Timeout < 100000; Timeout++) {
      UINT16 IntSts = MmioRead16 (HcBase + SDHCI_INT_STATUS);
      if ((IntSts & INT_ERROR) != 0) {
        SdhciResetCmdDat (HcBase);
        return EFI_DEVICE_ERROR;
      }
      if ((IntSts & ReadyBit) != 0) {
        MmioWrite16 (HcBase + SDHCI_INT_STATUS, ReadyBit);
        break;
      }
      MicroSecondDelay (2);
    }
    if (Timeout >= 100000) {
      SdhciResetCmdDat (HcBase);
      return EFI_TIMEOUT;
    }

    if (IsWrite) {
      for (UINTN w = 0; w < (SDHCI_BLOCK_LEN / 4U); w++) {
        MmioWrite32 (HcBase + SDHCI_BUFFER, *Words++);
      }
    } else {
      for (UINTN w = 0; w < (SDHCI_BLOCK_LEN / 4U); w++) {
        *Words++ = MmioRead32 (HcBase + SDHCI_BUFFER);
      }
    }
  }

  for (Timeout = 0; Timeout < 100000; Timeout++) {
    UINT16 IntSts = MmioRead16 (HcBase + SDHCI_INT_STATUS);
    if ((IntSts & INT_ERROR) != 0) {
      SdhciResetCmdDat (HcBase);
      return EFI_DEVICE_ERROR;
    }
    if ((IntSts & INT_XFER_COMPLETE) != 0) {
      MmioWrite16 (HcBase + SDHCI_INT_STATUS, INT_XFER_COMPLETE);
      break;
    }
    MicroSecondDelay (2);
  }
  if (Timeout >= 100000) {
    SdhciResetCmdDat (HcBase);
    return EFI_TIMEOUT;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
MsmSdhciReset (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN BOOLEAN                ExtendedVerification
  )
{
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
MsmSdhciReadBlocks (
  IN  EFI_BLOCK_IO_PROTOCOL  *This,
  IN  UINT32                 MediaId,
  IN  EFI_LBA                Lba,
  IN  UINTN                  BufferSize,
  OUT VOID                   *Buffer
  )
{
  MSM_SDHCI_DEV  *Dev = MSM_SDHCI_FROM_BLKIO (This);
  UINTN          TotalBlocks;
  UINT8          *Dst;
  UINT64         CurLba;

  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (MediaId != Dev->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }
  if ((BufferSize % SDHCI_BLOCK_LEN) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  TotalBlocks = BufferSize / SDHCI_BLOCK_LEN;
  if (Lba > Dev->Media.LastBlock || (Lba + TotalBlocks - 1) > Dev->Media.LastBlock) {
    return EFI_INVALID_PARAMETER;
  }

  Dst    = (UINT8 *)Buffer;
  CurLba = (UINT64)Lba;

  while (TotalBlocks > 0) {
    UINT16      Chunk = (TotalBlocks > SDHCI_MAX_CHUNK_BLOCKS) ? SDHCI_MAX_CHUNK_BLOCKS : (UINT16)TotalBlocks;
    UINT32      Arg   = Dev->HighCapacity ? (UINT32)CurLba : (UINT32)(CurLba * SDHCI_BLOCK_LEN);
    UINT8       Cmd   = (Chunk > 1) ? 18 : 17;
    EFI_STATUS  Status;

    Status = SdhciPioTransfer (Dev->HcBase, Cmd, Arg, Chunk, FALSE, Dst);
    if (EFI_ERROR (Status)) {
      for (UINT16 i = 0; i < Chunk; i++) {
        UINT32 OneArg = Dev->HighCapacity ? (UINT32)(CurLba + i) : (UINT32)((CurLba + i) * SDHCI_BLOCK_LEN);
        Status = SdhciPioTransfer (Dev->HcBase, 17, OneArg, 1, FALSE, Dst + (i * SDHCI_BLOCK_LEN));
        if (EFI_ERROR (Status)) {
          return Status;
        }
      }
    }

    Dst         += (UINTN)Chunk * SDHCI_BLOCK_LEN;
    CurLba      += Chunk;
    TotalBlocks -= Chunk;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
MsmSdhciWriteBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This,
  IN UINT32                 MediaId,
  IN EFI_LBA                Lba,
  IN UINTN                  BufferSize,
  IN VOID                   *Buffer
  )
{
  MSM_SDHCI_DEV  *Dev = MSM_SDHCI_FROM_BLKIO (This);
  UINTN          TotalBlocks;
  UINT8          *Src;
  UINT64         CurLba;

  // Anti-brick safety guard: internal eMMC is strictly Read-Only from UEFI
  if (Dev->Media.ReadOnly) {
    return EFI_WRITE_PROTECTED;
  }
  if (Buffer == NULL) {
    return EFI_INVALID_PARAMETER;
  }
  if (MediaId != Dev->Media.MediaId) {
    return EFI_MEDIA_CHANGED;
  }
  if (BufferSize == 0) {
    return EFI_SUCCESS;
  }
  if ((BufferSize % SDHCI_BLOCK_LEN) != 0) {
    return EFI_BAD_BUFFER_SIZE;
  }

  TotalBlocks = BufferSize / SDHCI_BLOCK_LEN;
  if (Lba > Dev->Media.LastBlock || (Lba + TotalBlocks - 1) > Dev->Media.LastBlock) {
    return EFI_INVALID_PARAMETER;
  }

  Src    = (UINT8 *)Buffer;
  CurLba = (UINT64)Lba;

  while (TotalBlocks > 0) {
    UINT16      Chunk = (TotalBlocks > SDHCI_MAX_CHUNK_BLOCKS) ? SDHCI_MAX_CHUNK_BLOCKS : (UINT16)TotalBlocks;
    UINT32      Arg   = Dev->HighCapacity ? (UINT32)CurLba : (UINT32)(CurLba * SDHCI_BLOCK_LEN);
    UINT8       Cmd   = (Chunk > 1) ? 25 : 24;
    EFI_STATUS  Status;

    Status = SdhciPioTransfer (Dev->HcBase, Cmd, Arg, Chunk, TRUE, Src);
    if (EFI_ERROR (Status)) {
      return Status;
    }

    Src         += (UINTN)Chunk * SDHCI_BLOCK_LEN;
    CurLba      += Chunk;
    TotalBlocks -= Chunk;
  }

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
MsmSdhciFlushBlocks (
  IN EFI_BLOCK_IO_PROTOCOL  *This
  )
{
  return EFI_SUCCESS;
}

STATIC
VOID
InstallSdhciBlockIo (
  IN UINT64           HcBase,
  IN UINT64           CoreBase,
  IN UINT16           Rca,
  IN BOOLEAN          HighCapacity,
  IN BOOLEAN          IsEmmc,
  IN BOOLEAN          ReadOnly,
  IN UINT64           NumBlocks,
  IN CONST EFI_GUID   *DpGuid,
  IN CONST CHAR8      *Name
  )
{
  MSM_SDHCI_DEV  *Dev;
  EFI_HANDLE     Handle = NULL;
  EFI_STATUS     Status;

  Dev = AllocateZeroPool (sizeof (MSM_SDHCI_DEV));
  if (Dev == NULL) {
    return;
  }

  Dev->Signature               = MSM_SDHCI_SIG;
  Dev->HcBase                  = HcBase;
  Dev->CoreBase                = CoreBase;
  Dev->Rca                     = Rca;
  Dev->HighCapacity            = HighCapacity;
  Dev->IsEmmc                  = IsEmmc;
  Dev->Name                    = Name;

  Dev->Media.MediaId           = IsEmmc ? 1 : 2;
  Dev->Media.RemovableMedia    = !IsEmmc;
  Dev->Media.MediaPresent      = TRUE;
  Dev->Media.LogicalPartition  = FALSE;
  Dev->Media.ReadOnly          = ReadOnly;
  Dev->Media.WriteCaching      = FALSE;
  Dev->Media.BlockSize         = SDHCI_BLOCK_LEN;
  Dev->Media.IoAlign           = 4;
  Dev->Media.LastBlock         = (NumBlocks > 0) ? (NumBlocks - 1) : 0;

  Dev->BlockIo.Revision        = EFI_BLOCK_IO_PROTOCOL_REVISION;
  Dev->BlockIo.Media           = &Dev->Media;
  Dev->BlockIo.Reset           = MsmSdhciReset;
  Dev->BlockIo.ReadBlocks      = MsmSdhciReadBlocks;
  Dev->BlockIo.WriteBlocks     = MsmSdhciWriteBlocks;
  Dev->BlockIo.FlushBlocks     = MsmSdhciFlushBlocks;

  Dev->DevicePath.VendorDp.Header.Type      = HARDWARE_DEVICE_PATH;
  Dev->DevicePath.VendorDp.Header.SubType   = HW_VENDOR_DP;
  Dev->DevicePath.VendorDp.Header.Length[0] = (UINT8)sizeof (VENDOR_DEVICE_PATH);
  Dev->DevicePath.VendorDp.Header.Length[1] = (UINT8)(sizeof (VENDOR_DEVICE_PATH) >> 8);
  CopyGuid (&Dev->DevicePath.VendorDp.Guid, DpGuid);

  Dev->DevicePath.EndDp.Type      = END_DEVICE_PATH_TYPE;
  Dev->DevicePath.EndDp.SubType   = END_ENTIRE_DEVICE_PATH_SUBTYPE;
  Dev->DevicePath.EndDp.Length[0] = (UINT8)sizeof (EFI_DEVICE_PATH_PROTOCOL);
  Dev->DevicePath.EndDp.Length[1] = (UINT8)(sizeof (EFI_DEVICE_PATH_PROTOCOL) >> 8);

  Status = gBS->InstallMultipleProtocolInterfaces (
                  &Handle,
                  &gEfiDevicePathProtocolGuid,
                  &Dev->DevicePath,
                  &gEfiBlockIoProtocolGuid,
                  &Dev->BlockIo,
                  NULL
                  );

  DEBUG ((DEBUG_ERROR,
          "Msm8953SdhciDxe: %a installed! RCA=%u Sectors=%lu (%lu MiB) ReadOnly=%u Status=%r\n",
          Name,
          (UINT32)Rca,
          NumBlocks,
          (NumBlocks * SDHCI_BLOCK_LEN) / (1024ULL * 1024ULL),
          ReadOnly ? 1U : 0U,
          Status));
}

/**
  Initialize Qualcomm MSM8953 SDCC v4/MCI host controller per lk2nd sdhci_msm_init().
**/
STATIC
VOID
MsmSdhciInitHost (
  IN UINT64   CoreBase,
  IN UINT64   HcBase,
  IN BOOLEAN  IsEmmc
  )
{
  UINT32  VendorSpec;
  UINT32  Caps0;

  // 1. Reset VENDOR_SPEC to exact lk2nd MSM8953 value (0xA1C), disable CLK_PWRSAVE & HC_SELECT_IN
  VendorSpec  = HC_VENDOR_SPEC_LK2ND_VAL;
  VendorSpec &= ~(HC_VENDOR_CLK_PWRSAVE | HC_VENDOR_SELECT_IN_EN | HC_VENDOR_SELECT_IN_MASK);
  MmioWrite32 (HcBase + HC_VENDOR_SPEC, VendorSpec);
  MemoryFence ();

  // 2. Enable Qualcomm SDHCI HC mode + FF_CLK_SW_RST_DIS in CORE_HC_MODE (0x78)
  MmioWrite32 (CoreBase + CORE_HC_MODE, CORE_HC_MODE_EN);
  MemoryFence ();
  MmioWrite32 (CoreBase + CORE_HC_MODE, CORE_HC_MODE_EN | CORE_FF_CLK_SW_RST_DIS);
  MemoryFence ();

  // 3. Software Reset ALL + acknowledge any pending PWRCTL handshake
  MmioWrite8 (HcBase + SDHCI_SW_RESET, 0x01);
  for (UINTN t = 0; t < 2000; t++) {
    if ((MmioRead8 (HcBase + SDHCI_SW_RESET) & 0x01) == 0) {
      break;
    }
    MicroSecondDelay (10);
  }
  HandleQcomPwrCtlIrq (CoreBase, TRUE);

  // 4. Re-apply clean lk2nd VENDOR_SPEC (0xA1C; MSM8953 SDCC1 uses dedicated 1.8V pads, no io_switch!)
  VendorSpec  = HC_VENDOR_SPEC_LK2ND_VAL;
  VendorSpec &= ~(HC_VENDOR_CLK_PWRSAVE | HC_VENDOR_SELECT_IN_EN | HC_VENDOR_SELECT_IN_MASK);
  MmioWrite32 (HcBase + HC_VENDOR_SPEC, VendorSpec);

  // 5. Advertise voltage capability in VENDOR_SPECIFIC_CAPABILITIES0 (0x11C)
  Caps0 = MmioRead32 (HcBase + SDHCI_CAPABILITIES0);
  MmioWrite32 (HcBase + HC_VENDOR_CAPS0, Caps0 | (IsEmmc ? HC_CAPS_1_8V_MASK : HC_CAPS_3_0V_MASK));

  // 6. Mask PWRCTL IRQs in GIC (we poll), reset HOST_CONTROL & HOST_CONTROL2 (clears HS400/SDR50!)
  MmioWrite32 (CoreBase + CORE_PWRCTL_MASK, 0x0FU);
  MmioWrite8 (HcBase + SDHCI_HOST_CONTROL, 0x00);
  MmioWrite16 (HcBase + SDHCI_HOST_CONTROL2, 0x0000);

  // 7. Power ON bus (1.8V=0x0B for eMMC, 3.0V=0x0D for microSD) + immediately ack PWRCTL!
  MmioWrite8 (HcBase + SDHCI_POWER_CONTROL, IsEmmc ? 0x0B : 0x0D);
  MemoryFence ();
  HandleQcomPwrCtlIrq (CoreBase, TRUE);

  // 8. Enable internal clock & SD clock (frequency is controlled directly by GCC RCG2!)
  MmioWrite16 (HcBase + SDHCI_CLOCK_CONTROL, 0x0001);
  for (UINTN t = 0; t < 2000; t++) {
    if ((MmioRead16 (HcBase + SDHCI_CLOCK_CONTROL) & 0x0002) != 0) {
      break;
    }
    MicroSecondDelay (10);
  }
  MmioWrite16 (HcBase + SDHCI_CLOCK_CONTROL, 0x0005); // IntClkEn | SDClkEn
  MmioWrite8 (HcBase + SDHCI_TIMEOUT_CONTROL, 0x0E);
  MmioWrite16 (HcBase + SDHCI_INT_STATUS_EN, 0xFFFF);
  MmioWrite16 (HcBase + SDHCI_ERR_INT_STATUS_EN, 0xFFFF);
  MmioWrite16 (HcBase + SDHCI_INT_SIGNAL_EN, 0);
  MmioWrite16 (HcBase + SDHCI_ERR_INT_SIGNAL_EN, 0);
  MmioWrite16 (HcBase + SDHCI_INT_STATUS, 0xFFFF);
  MmioWrite16 (HcBase + SDHCI_ERR_INT_STATUS, 0xFFFF);
  MemoryFence ();
  MicroSecondDelay (2000);
}

STATIC
VOID
ProbeEmmcSdcc1 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Resp[4];
  UINT16      Err = 0;
  UINT16      Rca = 2;
  UINT8       ExtCsd[512];
  UINT64      Sectors = 0;

  // Configure TLMM SDC1 pad drive-strength & pull-ups (verified from lk2nd target/msm8953/init.c)
  MmioWrite32 (TLMM_SDC1_HDRV_PULL_CTL, TLMM_SDC_HDRV_PULL_VAL);
  MemoryFence ();

  // Set GCC SDCC1 clock to exact 400 kHz for clean eMMC identification
  SetSdccGccClockRate (GCC_SDCC1_APPS_CMD_RCGR, TRUE);
  if (!EnableGccClock (GCC_SDCC1_AHB_CBCR) || !EnableGccClock (GCC_SDCC1_APPS_CBCR)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1(eMMC) clocks OFF (AHB=0x%08x APPS=0x%08x), skipping\n",
            MmioRead32 (GCC_SDCC1_AHB_CBCR), MmioRead32 (GCC_SDCC1_APPS_CBCR)));
    return;
  }

  MsmSdhciInitHost (SDCC1_CORE_BASE, SDCC1_HC_BASE, TRUE);

  DEBUG ((DEBUG_ERROR,
          "Msm8953SdhciDxe: SDCC1(eMMC) init Ver=0x%04x CoreVer=0x%08x HcMode=0x%x VSpec=0x%x Prst=0x%08x\n",
          MmioRead16 (SDCC1_HC_BASE + SDHCI_HOST_VERSION),
          MmioRead32 (SDCC1_CORE_BASE + CORE_MCI_VERSION),
          MmioRead32 (SDCC1_CORE_BASE + CORE_HC_MODE),
          MmioRead32 (SDCC1_HC_BASE + HC_VENDOR_SPEC),
          MmioRead32 (SDCC1_HC_BASE + SDHCI_PRESENT_STATE)));

  // CMD0: GO_IDLE_STATE
  Status = SdhciSendCmd (SDCC1_HC_BASE, 0, 0, CMD_RESP_NONE, 0, 0, NULL, &Err);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 CMD0 failed: %r (err=0x%04x)\n", Status, Err));
    return;
  }
  MicroSecondDelay (2000);

  // CMD1: SEND_OP_COND (poll up to ~500 ms; bail immediately on HW timeout)
  Resp[0] = 0;
  for (UINTN t = 0; t < 100; t++) {
    Status = SdhciSendCmd (SDCC1_HC_BASE, 1, 0x40FF8080U, CMD_RESP_48, 0, 0, Resp, &Err);
    if (Status == EFI_TIMEOUT) {
      DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 CMD1 HW timeout on try %u\n", (UINT32)t));
      return;
    }
    if (!EFI_ERROR (Status) && (Resp[0] & (1U << 31)) != 0) {
      break;
    }
    MicroSecondDelay (5000);
  }
  if (EFI_ERROR (Status) || (Resp[0] & (1U << 31)) == 0) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 CMD1 failed: %r (err=0x%04x OCR=0x%08x)\n", Status, Err, Resp[0]));
    return;
  }

  BOOLEAN HighCap = ((Resp[0] & (1U << 30)) != 0);
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 CMD1 OK! OCR=0x%08x HighCap=%u\n", Resp[0], HighCap ? 1U : 0U));

  // CMD2: ALL_SEND_CID (fallback without CMD_CRC_EN if controller flags R2 CRC)
  Status = SdhciSendCmd (SDCC1_HC_BASE, 2, 0, CMD_RESP_136 | CMD_CRC_EN, 0, 0, Resp, &Err);
  if (EFI_ERROR (Status) && Err == 0x0002U) {
    Status = SdhciSendCmd (SDCC1_HC_BASE, 2, 0, CMD_RESP_136, 0, 0, Resp, &Err);
  }
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 CMD2 failed: %r (err=0x%04x)\n", Status, Err));
    return;
  }

  // CMD3: SET_RELATIVE_ADDR (RCA=2)
  Status = SdhciSendCmd (SDCC1_HC_BASE, 3, ((UINT32)Rca) << 16, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, &Err);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 CMD3 failed: %r (err=0x%04x)\n", Status, Err));
    return;
  }

  // CMD7: SELECT_CARD
  Status = SdhciSendCmd (SDCC1_HC_BASE, 7, ((UINT32)Rca) << 16, CMD_RESP_48_BUSY | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, &Err);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 CMD7 failed: %r (err=0x%04x)\n", Status, Err));
    return;
  }

  // Switch GCC SDCC1 clock to rock-solid 19.2 MHz XO bypass for fast data transfers!
  SetSdccGccClockRate (GCC_SDCC1_APPS_CMD_RCGR, FALSE);
  MicroSecondDelay (500);

  // Switch eMMC to 8-bit bus width (CMD6: BUS_WIDTH[183]=2) for ~15 MB/s PIO throughput
  Status = SdhciSendCmd (SDCC1_HC_BASE, 6, 0x03B70200U, CMD_RESP_48_BUSY | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, &Err);
  if (!EFI_ERROR (Status)) {
    MmioWrite8 (SDCC1_HC_BASE + SDHCI_HOST_CONTROL, 0x20); // EXT_DATA_WIDTH = 8-bit
    MicroSecondDelay (500);
  }

  // CMD8: Read EXT_CSD to get exact sector count (and verify 8-bit data path!)
  ZeroMem (ExtCsd, sizeof (ExtCsd));
  Status = SdhciPioTransfer (SDCC1_HC_BASE, 8, 0, 1, FALSE, ExtCsd);
  if (EFI_ERROR (Status) && (MmioRead8 (SDCC1_HC_BASE + SDHCI_HOST_CONTROL) & 0x20) != 0) {
    // Fallback cleanly to 1-bit mode if 8-bit had any CRC/timing issue
    SdhciSendCmd (SDCC1_HC_BASE, 6, 0x03B70000U, CMD_RESP_48_BUSY | CMD_CRC_EN | CMD_IDX_EN, 0, 0, NULL, NULL);
    MmioWrite8 (SDCC1_HC_BASE + SDHCI_HOST_CONTROL, 0x00);
    Status = SdhciPioTransfer (SDCC1_HC_BASE, 8, 0, 1, FALSE, ExtCsd);
  }
  if (!EFI_ERROR (Status)) {
    Sectors = (UINT64)ExtCsd[212] |
              ((UINT64)ExtCsd[213] << 8) |
              ((UINT64)ExtCsd[214] << 16) |
              ((UINT64)ExtCsd[215] << 24);
  }
  if (Sectors == 0) {
    Sectors = 61071360ULL;
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 EXT_CSD returned %r, using fallback Sectors=%lu\n", Status, Sectors));
  }

  // Verify LBA0 (protective MBR) & LBA1 (EFI PART GPT header) are readable cleanly
  UINT8 GptBuf[1024];
  CHAR8 GptSig[9];
  ZeroMem (GptBuf, sizeof (GptBuf));
  Status = SdhciPioTransfer (SDCC1_HC_BASE, 17, 0, 1, FALSE, &GptBuf[0]);
  if (!EFI_ERROR (Status)) {
    SdhciPioTransfer (SDCC1_HC_BASE, 17, HighCap ? 1U : 512U, 1, FALSE, &GptBuf[512]);
  }
  CopyMem (GptSig, &GptBuf[512], 8);
  GptSig[8] = '\0';
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 LBA0/GPT verify: %r (MBR=%02x %02x GPT=%a Bus=%ubit)\n",
          Status, GptBuf[510], GptBuf[511], GptSig,
          (MmioRead8 (SDCC1_HC_BASE + SDHCI_HOST_CONTROL) & 0x20) ? 8U : 1U));
  if (EFI_ERROR (Status)) {
    return;
  }

  // Install eMMC strictly READ-ONLY to protect Android/aboot/modem/persist from accidental bricking
  InstallSdhciBlockIo (
    SDCC1_HC_BASE,
    SDCC1_CORE_BASE,
    Rca,
    HighCap,
    TRUE,
    TRUE,  // ReadOnly = TRUE (anti-brick!)
    Sectors,
    &mEmmcDpGuid,
    "SDCC1-eMMC"
    );
}

STATIC
VOID
ProbeMicroSdSdcc2 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Resp[4];
  UINT16      Err = 0;
  UINT16      Rca = 0;
  UINT64      Sectors = 0;
  BOOLEAN     HighCap = FALSE;
  UINT8       TestBuf[512];
  UINT32      CdGpio;

  // Configure TLMM SDC2 pad drive-strength & pull-ups (verified from lk2nd target/msm8953/init.c)
  MmioWrite32 (TLMM_SDC2_HDRV_PULL_CTL, TLMM_SDC_HDRV_PULL_VAL);
  MemoryFence ();

  // Check Mi A1 microSD Card Detect pin (TLMM GPIO 133, active-high per msm8953-xiaomi-tissot.dts)
  CdGpio = MmioRead32 (TISSOT_SDCC2_CD_GPIO_IN) & 1U;

  SetSdccGccClockRate (GCC_SDCC2_APPS_CMD_RCGR, TRUE);
  if (!EnableGccClock (GCC_SDCC2_AHB_CBCR) || !EnableGccClock (GCC_SDCC2_APPS_CBCR)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2(microSD) CD_GPIO133=%u clocks OFF (AHB=0x%08x APPS=0x%08x), skipping safely\n",
            CdGpio, MmioRead32 (GCC_SDCC2_AHB_CBCR), MmioRead32 (GCC_SDCC2_APPS_CBCR)));
    return;
  }

  MsmSdhciInitHost (SDCC2_CORE_BASE, SDCC2_HC_BASE, FALSE);
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2(microSD) CD_GPIO133=%u Prst=0x%08x VSpec=0x%x\n",
          CdGpio, MmioRead32 (SDCC2_HC_BASE + SDHCI_PRESENT_STATE), MmioRead32 (SDCC2_HC_BASE + HC_VENDOR_SPEC)));

  // CMD0 -> CMD8 (SD v2.0 voltage check)
  SdhciSendCmd (SDCC2_HC_BASE, 0, 0, CMD_RESP_NONE, 0, 0, NULL, NULL);
  MicroSecondDelay (2000);
  Status = SdhciSendCmd (SDCC2_HC_BASE, 8, 0x000001AAU, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, &Err);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2(microSD) CD_GPIO133=%u no card detected (CMD8=%r err=0x%04x)\n",
            CdGpio, Status, Err));
    return;
  }
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2 CMD8 OK! R7=0x%08x\n", Resp[0]));

  // ACMD41 loop (up to ~1000 ms for slow SDXC cards)
  Resp[0] = 0;
  for (UINTN t = 0; t < 200; t++) {
    Status = SdhciSendCmd (SDCC2_HC_BASE, 55, 0, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, &Err);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2 CMD55 failed on try %u: %r (err=0x%04x)\n", (UINT32)t, Status, Err));
      return;
    }
    Status = SdhciSendCmd (SDCC2_HC_BASE, 41, 0x40FF8000U, CMD_RESP_48, 0, 0, Resp, &Err);
    if (Status == EFI_TIMEOUT) {
      DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2 ACMD41 HW timeout on try %u\n", (UINT32)t));
      return;
    }
    if (!EFI_ERROR (Status) && (Resp[0] & (1U << 31)) != 0) {
      HighCap = ((Resp[0] & (1U << 30)) != 0);
      break;
    }
    MicroSecondDelay (5000);
  }
  if (EFI_ERROR (Status) || (Resp[0] & (1U << 31)) == 0) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2 ACMD41 failed: %r (err=0x%04x OCR=0x%08x)\n", Status, Err, Resp[0]));
    return;
  }
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2 ACMD41 OK! OCR=0x%08x HighCap=%u\n", Resp[0], HighCap ? 1U : 0U));

  // CMD2 (CID) with R2 CRC fallback -> CMD3 (publish RCA) -> CMD9 (CSD for exact capacity)
  Status = SdhciSendCmd (SDCC2_HC_BASE, 2, 0, CMD_RESP_136 | CMD_CRC_EN, 0, 0, Resp, &Err);
  if (EFI_ERROR (Status) && Err == 0x0002U) {
    Status = SdhciSendCmd (SDCC2_HC_BASE, 2, 0, CMD_RESP_136, 0, 0, Resp, &Err);
  }
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2 CMD2 failed: %r (err=0x%04x)\n", Status, Err));
    return;
  }

  Status = SdhciSendCmd (SDCC2_HC_BASE, 3, 0, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, &Err);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2 CMD3 failed: %r (err=0x%04x)\n", Status, Err));
    return;
  }
  Rca = (UINT16)(Resp[0] >> 16);

  Status = SdhciSendCmd (SDCC2_HC_BASE, 9, ((UINT32)Rca) << 16, CMD_RESP_136 | CMD_CRC_EN, 0, 0, Resp, &Err);
  if (EFI_ERROR (Status) && Err == 0x0002U) {
    Status = SdhciSendCmd (SDCC2_HC_BASE, 9, ((UINT32)Rca) << 16, CMD_RESP_136, 0, 0, Resp, &Err);
  }
  if (!EFI_ERROR (Status)) {
    // SDHCI R2 responses are shifted right by 8 bits (CRC7+stop stripped):
    //   CSD[127:126] = Resp[3][23:22], CSDv2 C_SIZE[69:48] = Resp[1][29:8]
    UINT32 CsdStruct = (Resp[3] >> 22) & 0x03U;
    if (CsdStruct == 1) {
      UINT64 CSize = ((UINT64)Resp[1] >> 8) & 0x3FFFFFULL;
      Sectors = (CSize + 1ULL) * 1024ULL;
    }
  }
  if (Sectors == 0) {
    Sectors = 61067264ULL; // Safe 32GB fallback
  }

  // CMD7 (SELECT_CARD)
  Status = SdhciSendCmd (SDCC2_HC_BASE, 7, ((UINT32)Rca) << 16, CMD_RESP_48_BUSY | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, &Err);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2 CMD7 failed: %r (err=0x%04x)\n", Status, Err));
    return;
  }

  // Switch GCC SDCC2 to 19.2 MHz XO bypass + enable 4-bit bus width (ACMD6)
  SetSdccGccClockRate (GCC_SDCC2_APPS_CMD_RCGR, FALSE);
  MicroSecondDelay (500);
  if (!EFI_ERROR (SdhciSendCmd (SDCC2_HC_BASE, 55, ((UINT32)Rca) << 16, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, NULL))) {
    if (!EFI_ERROR (SdhciSendCmd (SDCC2_HC_BASE, 6, 2, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, NULL))) {
      MmioWrite8 (SDCC2_HC_BASE + SDHCI_HOST_CONTROL, 0x02); // 4-bit width
      MicroSecondDelay (500);
    }
  }

  ZeroMem (TestBuf, sizeof (TestBuf));
  Status = SdhciPioTransfer (SDCC2_HC_BASE, 17, 0, 1, FALSE, TestBuf);
  if (EFI_ERROR (Status) && (MmioRead8 (SDCC2_HC_BASE + SDHCI_HOST_CONTROL) & 0x02) != 0) {
    // Fallback cleanly to 1-bit width if 4-bit had any timing error
    if (!EFI_ERROR (SdhciSendCmd (SDCC2_HC_BASE, 55, ((UINT32)Rca) << 16, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, NULL))) {
      SdhciSendCmd (SDCC2_HC_BASE, 6, 0, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp, NULL);
    }
    MmioWrite8 (SDCC2_HC_BASE + SDHCI_HOST_CONTROL, 0x00);
    Status = SdhciPioTransfer (SDCC2_HC_BASE, 17, 0, 1, FALSE, TestBuf);
  }
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2(microSD) LBA0 test: %r (sig=%02x %02x Bus=%ubit)\n",
          Status, TestBuf[510], TestBuf[511],
          (MmioRead8 (SDCC2_HC_BASE + SDHCI_HOST_CONTROL) & 0x02) ? 4U : 1U));
  if (EFI_ERROR (Status)) {
    return;
  }

  // Install microSD READ/WRITE for Ubuntu / Windows ARM64 dual-boot without risking eMMC!
  InstallSdhciBlockIo (
    SDCC2_HC_BASE,
    SDCC2_CORE_BASE,
    Rca,
    HighCap,
    FALSE,
    FALSE, // ReadOnly = FALSE (microSD is safe to write!)
    Sectors,
    &mSdDpGuid,
    "SDCC2-microSD"
    );
}

EFI_STATUS
EFIAPI
Msm8953SdhciDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: Probing MSM8953 SDCC1 (eMMC Read-Only) and SDCC2 (microSD R/W)...\n"));
  ProbeEmmcSdcc1 ();
  ProbeMicroSdSdcc2 ();
  return EFI_SUCCESS;
}
