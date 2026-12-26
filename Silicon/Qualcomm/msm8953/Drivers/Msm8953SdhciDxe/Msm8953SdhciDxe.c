/** @file
  Open-Source Qualcomm MSM8953 SDHCI Block I/O DXE Driver for Xiaomi Mi A1 (tissot).

  Supports:
    - SDCC1 Internal eMMC (0x07824900, core 0x07824000):
        Reuses aboot's already-tuned high-speed eMMC link when active.
        Mounted READ-ONLY by default as anti-brick protection so UEFI/OS loaders
        can read GPT/ESP/boot partitions safely without ever corrupting Android.
    - SDCC2 External microSD (0x07864900, core 0x07864000):
        Full Read/Write support for installing & booting Ubuntu ARM64 / Windows ARM64
        safely from microSD without touching internal eMMC.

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

// Qualcomm SDCC vendor core registers
#define CORE_HC_MODE             0x078ULL
#define CORE_PWRCTL_STATUS       0x0DCULL
#define CORE_PWRCTL_CLEAR        0x0E0ULL
#define CORE_PWRCTL_CTL          0x0E8ULL

// Standard SDHCI v3/v4 registers (offsets from HC base)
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
#define SDHCI_HOST_VERSION       0xFEULL

// PRESENT_STATE bits
#define PRST_CMD_INHIBIT         (1U << 0)
#define PRST_DAT_INHIBIT         (1U << 1)
#define PRST_BUF_WR_EN           (1U << 10)
#define PRST_BUF_RD_EN           (1U << 11)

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

STATIC
BOOLEAN
ConfigureSdccRcgXo (
  IN UINT64  CmdRcgrReg
  )
{
  // Select XO (19.2 MHz, SRC_SEL=0, HID_DIV=0, bypass mode) in CFG_RCGR (+4) and trigger UPDATE (bit 0)
  MmioWrite32 (CmdRcgrReg + 4ULL, 0);
  MemoryFence ();
  MmioWrite32 (CmdRcgrReg, MmioRead32 (CmdRcgrReg) | 1U);
  MemoryFence ();
  for (UINTN t = 0; t < 1000; t++) {
    if ((MmioRead32 (CmdRcgrReg) & 1U) == 0) {
      return TRUE;
    }
    MicroSecondDelay (10);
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
  IN UINT64  CoreBase
  )
{
  UINT32  Sts = MmioRead32 (CoreBase + CORE_PWRCTL_STATUS);
  if (Sts != 0) {
    MmioWrite32 (CoreBase + CORE_PWRCTL_CLEAR, Sts);
    MmioWrite32 (CoreBase + CORE_PWRCTL_CTL, 1U); // PWRCTL_SUCCESS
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
  OUT UINT32   *Resp OPTIONAL
  )
{
  UINTN   Timeout;
  UINT32  InhibitMask = PRST_CMD_INHIBIT;

  if ((CmdFlags & CMD_DATA_PRESENT) != 0 || (CmdFlags & 0x03) == CMD_RESP_48_BUSY) {
    InhibitMask |= PRST_DAT_INHIBIT;
  }

  for (Timeout = 0; Timeout < 50000; Timeout++) {
    if ((MmioRead32 (HcBase + SDHCI_PRESENT_STATE) & InhibitMask) == 0) {
      break;
    }
    MicroSecondDelay (10);
  }
  if (Timeout >= 50000) {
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

  for (Timeout = 0; Timeout < 50000; Timeout++) {
    UINT16 IntSts = MmioRead16 (HcBase + SDHCI_INT_STATUS);
    if ((IntSts & INT_ERROR) != 0) {
      UINT16 Err = MmioRead16 (HcBase + SDHCI_ERR_INT_STATUS);
      SdhciResetCmdDat (HcBase);
      (VOID)Err;
      return EFI_DEVICE_ERROR;
    }
    if ((IntSts & INT_CMD_COMPLETE) != 0) {
      MmioWrite16 (HcBase + SDHCI_INT_STATUS, INT_CMD_COMPLETE);
      break;
    }
    MicroSecondDelay (5);
  }
  if (Timeout >= 50000) {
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
             NULL
             );
  if (EFI_ERROR (Status)) {
    return Status;
  }

  UINT16 ReadyBit = IsWrite ? INT_BUF_WR_READY : INT_BUF_RD_READY;

  for (Blk = 0; Blk < BlockCount; Blk++) {
    for (Timeout = 0; Timeout < 200000; Timeout++) {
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
    if (Timeout >= 200000) {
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

  for (Timeout = 0; Timeout < 200000; Timeout++) {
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
  if (Timeout >= 200000) {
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
      // Retry once with single-block CMD17 fallback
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

STATIC
VOID
ProbeEmmcSdcc1 (
  VOID
  )
{
  EFI_STATUS  Status;
  UINT32      Resp[4];
  UINT16      Rca = 0;
  UINT8       ExtCsd[512];
  UINT64      Sectors = 0;
  UINT16      HostVer;
  UINT16      ClkCtl;

  if (!EnableGccClock (GCC_SDCC1_AHB_CBCR) || !EnableGccClock (GCC_SDCC1_APPS_CBCR)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1(eMMC) clocks OFF (AHB=0x%08x APPS=0x%08x), skipping safely\n",
            MmioRead32 (GCC_SDCC1_AHB_CBCR), MmioRead32 (GCC_SDCC1_APPS_CBCR)));
    return;
  }
  HandleQcomPwrCtlIrq (SDCC1_CORE_BASE);

  HostVer = MmioRead16 (SDCC1_HC_BASE + SDHCI_HOST_VERSION);
  ClkCtl  = MmioRead16 (SDCC1_HC_BASE + SDHCI_CLOCK_CONTROL);
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1(eMMC) Ver=0x%04x Clk=0x%04x Prst=0x%08x\n",
          HostVer, ClkCtl, MmioRead32 (SDCC1_HC_BASE + SDHCI_PRESENT_STATE)));

  // Enable polled interrupt status bits (no IRQ signals) and max data timeout
  MmioWrite8 (SDCC1_HC_BASE + SDHCI_TIMEOUT_CONTROL, 0x0E);
  MmioWrite16 (SDCC1_HC_BASE + SDHCI_INT_STATUS_EN, 0xFFFF);
  MmioWrite16 (SDCC1_HC_BASE + SDHCI_ERR_INT_STATUS_EN, 0xFFFF);
  MmioWrite16 (SDCC1_HC_BASE + SDHCI_INT_SIGNAL_EN, 0);
  MmioWrite16 (SDCC1_HC_BASE + SDHCI_ERR_INT_SIGNAL_EN, 0);
  SdhciResetCmdDat (SDCC1_HC_BASE);

  // First try reusing aboot's already-initialized eMMC card (aboot uses RCA=2 or RCA=1)
  CONST UINT16 CandidateRcas[] = { 2, 1 };
  for (UINTN i = 0; i < ARRAY_SIZE (CandidateRcas); i++) {
    Status = SdhciSendCmd (
               SDCC1_HC_BASE,
               13,
               ((UINT32)CandidateRcas[i]) << 16,
               CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN,
               0,
               0,
               Resp
               );
    if (!EFI_ERROR (Status)) {
      UINT32 State = (Resp[0] >> 9) & 0x0FU;
      Rca = CandidateRcas[i];
      DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1(eMMC) live from aboot! RCA=%u State=%u R1=0x%08x\n",
              Rca, State, Resp[0]));
      if (State == 3) { // STBY -> select card into TRAN
        SdhciSendCmd (SDCC1_HC_BASE, 7, ((UINT32)Rca) << 16, CMD_RESP_48_BUSY | CMD_CRC_EN | CMD_IDX_EN, 0, 0, NULL);
      }
      break;
    }
  }

  if (Rca == 0) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1(eMMC) not pre-selected, probing CMD0/CMD1...\n"));
    SdhciSendCmd (SDCC1_HC_BASE, 0, 0, CMD_RESP_NONE, 0, 0, NULL);
    MicroSecondDelay (5000);
    for (UINTN t = 0; t < 200; t++) {
      Status = SdhciSendCmd (SDCC1_HC_BASE, 1, 0x40FF8080U, CMD_RESP_48, 0, 0, Resp);
      if (!EFI_ERROR (Status) && (Resp[0] & (1U << 31)) != 0) {
        break;
      }
      MicroSecondDelay (5000);
    }
    if (EFI_ERROR (Status) || (Resp[0] & (1U << 31)) == 0) {
      DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1(eMMC) CMD1 failed: %r\n", Status));
      return;
    }
    if (EFI_ERROR (SdhciSendCmd (SDCC1_HC_BASE, 2, 0, CMD_RESP_136 | CMD_CRC_EN, 0, 0, Resp))) {
      return;
    }
    Rca = 2;
    if (EFI_ERROR (SdhciSendCmd (SDCC1_HC_BASE, 3, ((UINT32)Rca) << 16, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp))) {
      return;
    }
    if (EFI_ERROR (SdhciSendCmd (SDCC1_HC_BASE, 7, ((UINT32)Rca) << 16, CMD_RESP_48_BUSY | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp))) {
      return;
    }
  }

  // Read EXT_CSD via CMD8 to get exact sector count
  ZeroMem (ExtCsd, sizeof (ExtCsd));
  Status = SdhciPioTransfer (SDCC1_HC_BASE, 8, 0, 1, FALSE, ExtCsd);
  if (!EFI_ERROR (Status)) {
    Sectors = (UINT64)ExtCsd[212] |
              ((UINT64)ExtCsd[213] << 8) |
              ((UINT64)ExtCsd[214] << 16) |
              ((UINT64)ExtCsd[215] << 24);
  }
  if (Sectors == 0) {
    // Fallback safe default (32 GiB) if EXT_CSD unavailable
    Sectors = 61071360ULL;
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 EXT_CSD read returned %r, using fallback Sectors=%lu\n", Status, Sectors));
  }

  // Verify sector 0 (MBR/GPT) is readable cleanly before exposing BlockIo
  Status = SdhciPioTransfer (SDCC1_HC_BASE, 17, 0, 1, FALSE, ExtCsd);
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC1 LBA0 read test: %r (sig=%02x %02x)\n",
          Status, ExtCsd[510], ExtCsd[511]));
  if (EFI_ERROR (Status)) {
    return;
  }

  // Install eMMC strictly READ-ONLY to protect Android/aboot/persist from accidental bricking
  InstallSdhciBlockIo (
    SDCC1_HC_BASE,
    SDCC1_CORE_BASE,
    Rca,
    TRUE,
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
  UINT16      Rca = 0;
  UINT64      Sectors = 0;
  BOOLEAN     HighCap = FALSE;
  UINT8       TestBuf[512];

  ConfigureSdccRcgXo (GCC_SDCC2_APPS_CMD_RCGR);
  if (!EnableGccClock (GCC_SDCC2_AHB_CBCR) || !EnableGccClock (GCC_SDCC2_APPS_CBCR)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2(microSD) clocks OFF (AHB=0x%08x APPS=0x%08x), skipping safely\n",
            MmioRead32 (GCC_SDCC2_AHB_CBCR), MmioRead32 (GCC_SDCC2_APPS_CBCR)));
    return;
  }

  // Enable Qualcomm SDHCI HC mode & handle PWRCTL handshake
  MmioWrite32 (SDCC2_CORE_BASE + CORE_HC_MODE, MmioRead32 (SDCC2_CORE_BASE + CORE_HC_MODE) | 0x05U);
  HandleQcomPwrCtlIrq (SDCC2_CORE_BASE);

  // Software reset all on SDCC2
  MmioWrite8 (SDCC2_HC_BASE + SDHCI_SW_RESET, 0x01);
  for (UINTN t = 0; t < 1000; t++) {
    if ((MmioRead8 (SDCC2_HC_BASE + SDHCI_SW_RESET) & 0x01) == 0) {
      break;
    }
    MicroSecondDelay (10);
  }
  HandleQcomPwrCtlIrq (SDCC2_CORE_BASE);

  // Power on 3.3V bus & enable 400kHz identification clock (divider 0x80)
  MmioWrite8 (SDCC2_HC_BASE + SDHCI_POWER_CONTROL, 0x0F);
  HandleQcomPwrCtlIrq (SDCC2_CORE_BASE);
  MmioWrite16 (SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL, 0x8001); // IntClkEn + div
  for (UINTN t = 0; t < 1000; t++) {
    if ((MmioRead16 (SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL) & 0x02) != 0) {
      break;
    }
    MicroSecondDelay (10);
  }
  MmioWrite16 (SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL, 0x8007); // SDClkEn
  MmioWrite8 (SDCC2_HC_BASE + SDHCI_TIMEOUT_CONTROL, 0x0E);
  MmioWrite16 (SDCC2_HC_BASE + SDHCI_INT_STATUS_EN, 0xFFFF);
  MmioWrite16 (SDCC2_HC_BASE + SDHCI_ERR_INT_STATUS_EN, 0xFFFF);
  MmioWrite16 (SDCC2_HC_BASE + SDHCI_INT_SIGNAL_EN, 0);
  MmioWrite16 (SDCC2_HC_BASE + SDHCI_ERR_INT_SIGNAL_EN, 0);
  MicroSecondDelay (2000);

  // CMD0 -> CMD8 (voltage check)
  SdhciSendCmd (SDCC2_HC_BASE, 0, 0, CMD_RESP_NONE, 0, 0, NULL);
  MicroSecondDelay (2000);
  Status = SdhciSendCmd (SDCC2_HC_BASE, 8, 0x000001AAU, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2(microSD) no card detected (CMD8=%r)\n", Status));
    return;
  }

  // ACMD41 loop (up to ~500 ms)
  for (UINTN t = 0; t < 100; t++) {
    Status = SdhciSendCmd (SDCC2_HC_BASE, 55, 0, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp);
    if (EFI_ERROR (Status)) {
      return;
    }
    Status = SdhciSendCmd (SDCC2_HC_BASE, 41, 0x40FF8000U, CMD_RESP_48, 0, 0, Resp);
    if (!EFI_ERROR (Status) && (Resp[0] & (1U << 31)) != 0) {
      HighCap = ((Resp[0] & (1U << 30)) != 0);
      break;
    }
    MicroSecondDelay (5000);
  }
  if (EFI_ERROR (Status) || (Resp[0] & (1U << 31)) == 0) {
    DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2(microSD) ACMD41 timeout\n"));
    return;
  }

  // CMD2 (ALL_SEND_CID) -> CMD3 (SEND_RELATIVE_ADDR)
  if (EFI_ERROR (SdhciSendCmd (SDCC2_HC_BASE, 2, 0, CMD_RESP_136 | CMD_CRC_EN, 0, 0, Resp))) {
    return;
  }
  if (EFI_ERROR (SdhciSendCmd (SDCC2_HC_BASE, 3, 0, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp))) {
    return;
  }
  Rca = (UINT16)(Resp[0] >> 16);

  // CMD9 (SEND_CSD) -> decode SD v2.0 C_SIZE
  if (!EFI_ERROR (SdhciSendCmd (SDCC2_HC_BASE, 9, ((UINT32)Rca) << 16, CMD_RESP_136 | CMD_CRC_EN, 0, 0, Resp))) {
    // SDHCI shifts 136-bit response right by 8 bits (no CRC byte)
    UINT32 CsdStruct = (Resp[3] >> 22) & 0x3U;
    if (CsdStruct == 1) {
      UINT64 CSize = (((UINT64)(Resp[2] & 0x3FU)) << 16) | ((UINT64)(Resp[1] >> 16) & 0xFFFFU);
      Sectors = (CSize + 1ULL) * 1024ULL;
    }
  }
  if (Sectors == 0) {
    Sectors = 31116288ULL; // Fallback 16 GB
  }

  // CMD7 (SELECT_CARD) -> CMD16 (SET_BLOCKLEN = 512)
  if (EFI_ERROR (SdhciSendCmd (SDCC2_HC_BASE, 7, ((UINT32)Rca) << 16, CMD_RESP_48_BUSY | CMD_CRC_EN | CMD_IDX_EN, 0, 0, Resp))) {
    return;
  }
  SdhciSendCmd (SDCC2_HC_BASE, 16, SDHCI_BLOCK_LEN, CMD_RESP_48 | CMD_CRC_EN | CMD_IDX_EN, 0, 0, NULL);

  // Bump SDCC2 clock to fast data rate (divider 2)
  MmioWrite16 (SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL, 0x0201);
  for (UINTN t = 0; t < 1000; t++) {
    if ((MmioRead16 (SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL) & 0x02) != 0) {
      break;
    }
    MicroSecondDelay (10);
  }
  MmioWrite16 (SDCC2_HC_BASE + SDHCI_CLOCK_CONTROL, 0x0207);

  // Test reading LBA 0
  Status = SdhciPioTransfer (SDCC2_HC_BASE, 17, 0, 1, FALSE, TestBuf);
  DEBUG ((DEBUG_ERROR, "Msm8953SdhciDxe: SDCC2(microSD) LBA0 read test: %r (sig=%02x %02x)\n",
          Status, TestBuf[510], TestBuf[511]));
  if (EFI_ERROR (Status)) {
    return;
  }

  InstallSdhciBlockIo (
    SDCC2_HC_BASE,
    SDCC2_CORE_BASE,
    Rca,
    HighCap,
    FALSE,
    FALSE, // Read/Write enabled on removable microSD!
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
  ProbeEmmcSdcc1 ();
  ProbeMicroSdSdcc2 ();
  return EFI_SUCCESS;
}
