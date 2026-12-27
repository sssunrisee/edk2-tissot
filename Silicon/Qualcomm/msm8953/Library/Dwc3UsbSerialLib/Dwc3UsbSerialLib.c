/** @file
  Polled-mode Synopsys DWC3 USB 2.0 High-Speed CDC-ACM Virtual COM Port
  and Interactive Live Debug Monitor for Qualcomm MSM8953 (Xiaomi Mi A1).

  All DMA buffers and shared state reside in a fixed 64 KB non-cacheable
  region (0x9FE70000 - 0x9FE7FFFF) so the USB connection stays live and
  continuous across PrePi -> MMU enable -> DXE Core -> DXE Drivers -> BDS.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Base.h>
#include <Library/ArmLib.h>
#include <Library/ArmSmcLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/Dwc3UsbSerialLib.h>
#include <Library/IoLib.h>
#include <Library/PrintLib.h>
#include <Library/TimerLib.h>

// MSM8953 APCS Watchdog
#define APCS_WDOG_RST_REG         0x0B017004ULL
#define APCS_WDOG_EN_REG          0x0B017008ULL
#define APCS_WDOG_BARK_VAL_REG    0x0B017010ULL
#define APCS_WDOG_BITE_VAL_REG    0x0B017014ULL

// MSM8953 GCC USB30 Clocks & GDSC (from Linux drivers/clk/qcom/gcc-msm8953.c)
#define GCC_BASE                  0x01800000ULL
#define GCC_USB30_MASTER_CBCR     (GCC_BASE + 0x3F000ULL)
#define GCC_USB30_SLEEP_CBCR      (GCC_BASE + 0x3F004ULL)
#define GCC_USB30_MOCK_UTMI_CBCR  (GCC_BASE + 0x3F008ULL)
#define GCC_PCNOC_USB3_AXI_CBCR   (GCC_BASE + 0x3F038ULL)
#define GCC_USB3_PIPE_CBCR        (GCC_BASE + 0x3F040ULL)
#define GCC_USB3_AUX_CBCR         (GCC_BASE + 0x3F044ULL)
#define GCC_USB30_GDSCR           (GCC_BASE + 0x3F078ULL)
#define GCC_USB_SS_REF_CBCR       (GCC_BASE + 0x3F07CULL)
#define GCC_USB_PHY_CFG_AHB_CBCR  (GCC_BASE + 0x3F080ULL)
#define GCC_QUSB_REF_CBCR         (GCC_BASE + 0x41030ULL)

// MSM8953 Synopsys DWC3 & QSCRATCH
#define DWC3_BASE                 0x07000000ULL
#define QSCRATCH_BASE             0x070F8800ULL
#define QSCRATCH_HS_PHY_CTRL      (QSCRATCH_BASE + 0x10ULL)

#define DWC3_GCTL                 (DWC3_BASE + 0xC110ULL)
#define DWC3_GSTS                 (DWC3_BASE + 0xC118ULL)
#define DWC3_GSNPSID              (DWC3_BASE + 0xC120ULL)
#define DWC3_GUSB2PHYCFG0         (DWC3_BASE + 0xC200ULL)
#define DWC3_GUSB3PIPECTL0        (DWC3_BASE + 0xC2C0ULL)
#define DWC3_GEVNTADRLO0          (DWC3_BASE + 0xC400ULL)
#define DWC3_GEVNTADRHI0          (DWC3_BASE + 0xC404ULL)
#define DWC3_GEVNTSIZ0            (DWC3_BASE + 0xC408ULL)
#define DWC3_GEVNTCOUNT0          (DWC3_BASE + 0xC40CULL)

#define DWC3_DCFG                 (DWC3_BASE + 0xC700ULL)
#define DWC3_DCTL                 (DWC3_BASE + 0xC704ULL)
#define DWC3_DEVTEN               (DWC3_BASE + 0xC708ULL)
#define DWC3_DSTS                 (DWC3_BASE + 0xC70CULL)
#define DWC3_DALEPENA             (DWC3_BASE + 0xC720ULL)

#define DWC3_DEPCMDPAR2(n)        (DWC3_BASE + 0xC800ULL + ((UINT64)(n) * 0x10ULL))
#define DWC3_DEPCMDPAR1(n)        (DWC3_BASE + 0xC804ULL + ((UINT64)(n) * 0x10ULL))
#define DWC3_DEPCMDPAR0(n)        (DWC3_BASE + 0xC808ULL + ((UINT64)(n) * 0x10ULL))
#define DWC3_DEPCMD(n)            (DWC3_BASE + 0xC80CULL + ((UINT64)(n) * 0x10ULL))

// DWC3 Endpoint Commands
#define DEPCMD_SETEPCONFIG        0x01U
#define DEPCMD_SETTRANSFRESOURCE  0x02U
#define DEPCMD_SETSTALL           0x04U
#define DEPCMD_CLEARSTALL         0x05U
#define DEPCMD_STARTTRANSFER      0x06U
#define DEPCMD_ENDTRANSFER        0x08U
#define DEPCMD_STARTCFG           0x09U
#define DEPCMD_CMDACT             (1U << 10)
#define DEPCMD_FORCE_RM           (1U << 11)

// DWC3 Physical Endpoints
#define PHY_EP0_OUT               0U
#define PHY_EP0_IN                1U
#define PHY_EP1_OUT               2U  // Bulk OUT 0x01
#define PHY_EP1_IN                3U  // Bulk IN  0x81
#define PHY_EP2_IN                5U  // Intr IN  0x82 (CDC Notify)

// DWC3 TRB Flags
#define TRB_HWO                   (1U << 0)
#define TRB_LST                   (1U << 1)
#define TRB_IOC                   (1U << 10)
#define TRB_ISP_IMI               (1U << 11)
#define TRBCTL_NORMAL             (1U << 4)
#define TRBCTL_CONTROL_SETUP      (2U << 4)
#define TRBCTL_CONTROL_STATUS2    (3U << 4)
#define TRBCTL_CONTROL_STATUS3    (4U << 4)
#define TRBCTL_CONTROL_DATA       (5U << 4)

// Fixed 64KB Non-Cacheable DMA Block (0x9FE70000 - 0x9FE7FFFF)
#define DWC3_DMA_BASE             0x9FE70000ULL
#define DWC3_SHARED_MAGIC         0x4457433355534231ULL /* "DWC3USB1" */
#define DWC3_EVNT_BUF_SIZE        4096U
#define DWC3_BULK_BUF_SIZE        512U
#define DWC3_TX_RING_SIZE         8192U
#define DWC3_RX_RING_SIZE         4096U

// Linux ramoops console buffer for 'log' command
#define RAMOOPS_CONSOLE_BASE      0x9FF77000ULL
#define RAMOOPS_CONSOLE_SIZE      0x00080000UL
#define RAMOOPS_DATA_MAX          (RAMOOPS_CONSOLE_SIZE - 12UL)
#define PERSISTENT_RAM_SIG        0x43474244U

// EP0 States
#define EP0_STATE_SETUP           0U
#define EP0_STATE_DATA_IN         1U
#define EP0_STATE_DATA_OUT        2U
#define EP0_STATE_STATUS_IN       3U
#define EP0_STATE_STATUS_OUT      4U

#pragma pack(1)
typedef struct {
  UINT32  Bpl;
  UINT32  Bph;
  UINT32  Size;
  UINT32  Ctrl;
} DWC3_TRB;

typedef struct {
  UINT8   bmRequestType;
  UINT8   bRequest;
  UINT16  wValue;
  UINT16  wIndex;
  UINT16  wLength;
} USB_SETUP_PKT;

typedef struct {
  UINT32  DteRate;
  UINT8   CharFormat;
  UINT8   ParityType;
  UINT8   DataBits;
} CDC_LINE_CODING;
#pragma pack()

typedef struct {
  volatile UINT64  Magic;
  volatile UINT32  Initialized;
  volatile UINT32  HardwareOk;
  volatile UINT32  Configured;
  volatile UINT32  DtrActive;
  volatile UINT32  Speed;          // 0=HS, 1=FS
  volatile UINT32  EvntIdx;
  volatile UINT32  Ep0State;
  volatile UINT32  Ep0ThreeStage;
  volatile UINT32  Ep0DataIsIn;
  volatile UINT32  BulkInBusy;
  volatile UINT32  BulkOutArmed;
  volatile UINT32  BulkInRscIdx;
  volatile UINT32  BulkOutRscIdx;
  volatile UINT32  ConfigValue;
  volatile UINT32  TxHead;
  volatile UINT32  TxTail;
  volatile UINT32  RxHead;
  volatile UINT32  RxTail;
  volatile UINT32  GsnpsId;
  volatile UINT32  ResetCount;
  volatile UINT32  InPoll;
  CDC_LINE_CODING  LineCoding;
  UINT8            Pad0[1];
  UINT8            TxRing[DWC3_TX_RING_SIZE];
  UINT8            RxRing[DWC3_RX_RING_SIZE];
} DWC3_SHARED_STATE;

// DMA memory layout inside 0x9FE70000 - 0x9FE7FFFF (64 KB total):
//   0x9FE70000: EvntBuf   (4 KB, 4KB-aligned)
//   0x9FE71000: TRBs      (4 KB, 16B-aligned: [0]=Ep0Setup, [1]=Ep0Data, [2]=Ep0Status, [3]=BulkIn, [4]=BulkOut)
//   0x9FE72000: Ep0Buf    (4 KB: SetupPkt at +0, CtrlData at +0x100)
//   0x9FE73000: BulkInBuf (4 KB)
//   0x9FE74000: BulkOutBuf(4 KB)
//   0x9FE75000: SharedState (~13 KB, fits easily up to 0x9FE7FFFF)
#define DMA_EVNT_BUF_ADDR         (DWC3_DMA_BASE + 0x0000ULL)
#define DMA_TRB_ARRAY_ADDR        (DWC3_DMA_BASE + 0x1000ULL)
#define DMA_EP0_SETUP_ADDR        (DWC3_DMA_BASE + 0x2000ULL)
#define DMA_EP0_DATA_ADDR         (DWC3_DMA_BASE + 0x2100ULL)
#define DMA_BULK_IN_ADDR          (DWC3_DMA_BASE + 0x3000ULL)
#define DMA_BULK_OUT_ADDR         (DWC3_DMA_BASE + 0x4000ULL)
#define DMA_SHARED_STATE_ADDR     (DWC3_DMA_BASE + 0x5000ULL)

#define TRB_IDX_EP0_SETUP         0U
#define TRB_IDX_EP0_DATA          1U
#define TRB_IDX_EP0_STATUS        2U
#define TRB_IDX_BULK_IN           3U
#define TRB_IDX_BULK_OUT          4U

// Standard USB 2.0 CDC-ACM Descriptors (auto-binds Windows usbser.sys -> COMx!)
STATIC CONST UINT8 mUsbDeviceDesc[18] = {
  18, 0x01,                   // bLength, DEVICE
  0x00, 0x02,                 // bcdUSB 2.00
  0x02, 0x00, 0x00,           // Class=CDC (0x02), SubClass=0, Protocol=0
  64,                         // bMaxPacketSize0
  0x09, 0x12,                 // idVendor  = 0x1209 (pid.codes)
  0x53, 0x89,                 // idProduct = 0x8953 (MSM8953 UEFI Debug)
  0x00, 0x01,                 // bcdDevice 1.00
  1, 2, 3,                    // iManufacturer, iProduct, iSerialNumber
  1                           // bNumConfigurations
};

STATIC CONST UINT8 mUsbDevQualDesc[10] = {
  10, 0x06,                   // bLength, DEVICE_QUALIFIER
  0x00, 0x02,                 // bcdUSB 2.00
  0x02, 0x00, 0x00,           // Class=CDC
  64,                         // bMaxPacketSize0
  1, 0                        // bNumConfigurations, bReserved
};

STATIC CONST UINT8 mUsbConfigDescHS[67] = {
  // Configuration Descriptor (9)
  9, 0x02, 67, 0,             // wTotalLength = 67
  2,                          // bNumInterfaces = 2
  1,                          // bConfigurationValue = 1
  0,                          // iConfiguration
  0xC0,                       // Self-powered
  250,                        // 500 mA

  // Interface 0: CDC Control (9)
  9, 0x04, 0, 0, 1,           // bInterfaceNumber=0, bNumEndpoints=1
  0x02, 0x02, 0x01,           // CDC, ACM, AT commands
  0,

  // CDC Header Functional Descriptor (5)
  5, 0x24, 0x00, 0x10, 0x01,

  // CDC Call Management Functional Descriptor (5)
  5, 0x24, 0x01, 0x00, 0x01,

  // CDC ACM Functional Descriptor (4)
  4, 0x24, 0x02, 0x02,

  // CDC Union Functional Descriptor (5)
  5, 0x24, 0x06, 0x00, 0x01,

  // Endpoint 2 IN (Interrupt, 16B) (7)
  7, 0x05, 0x82, 0x03, 16, 0, 9,

  // Interface 1: CDC Data (9)
  9, 0x04, 1, 0, 2,           // bInterfaceNumber=1, bNumEndpoints=2
  0x0A, 0x00, 0x00,           // CDC Data
  0,

  // Endpoint 1 IN (Bulk, 512B HS) (7)
  7, 0x05, 0x81, 0x02, 0x00, 0x02, 0,

  // Endpoint 1 OUT (Bulk, 512B HS) (7)
  7, 0x05, 0x01, 0x02, 0x00, 0x02, 0
};

STATIC CONST UINT8 mUsbConfigDescFS[67] = {
  9, 0x02, 67, 0, 2, 1, 0, 0xC0, 250,
  9, 0x04, 0, 0, 1, 0x02, 0x02, 0x01, 0,
  5, 0x24, 0x00, 0x10, 0x01,
  5, 0x24, 0x01, 0x00, 0x01,
  4, 0x24, 0x02, 0x02,
  5, 0x24, 0x06, 0x00, 0x01,
  7, 0x05, 0x82, 0x03, 16, 0, 16,
  9, 0x04, 1, 0, 2, 0x0A, 0x00, 0x00, 0,
  7, 0x05, 0x81, 0x02, 64, 0, 0,
  7, 0x05, 0x01, 0x02, 64, 0, 0
};

STATIC inline DWC3_SHARED_STATE *
GetState (
  VOID
  )
{
  return (DWC3_SHARED_STATE *)(UINTN)DMA_SHARED_STATE_ADDR;
}

STATIC inline DWC3_TRB *
GetTrb (
  IN UINT32  Idx
  )
{
  return &((DWC3_TRB *)(UINTN)DMA_TRB_ARRAY_ADDR)[Idx];
}

STATIC inline VOID
KeepWdtOff (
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
EnableGccBranch (
  IN UINT64  Reg
  )
{
  UINT32  Val;
  UINTN   Timeout;

  Val = MmioRead32 (Reg);
  if ((Val & 1U) == 0) {
    MmioWrite32 (Reg, Val | 1U);
    MemoryFence ();
    for (Timeout = 0; Timeout < 200; Timeout++) {
      if ((MmioRead32 (Reg) & (1U << 31)) == 0) {
        break;
      }
      MicroSecondDelay (10);
    }
  }
}

STATIC
UINT32
Dwc3EpCmd (
  IN UINT32  PhyEp,
  IN UINT32  Cmd,
  IN UINT32  Par0,
  IN UINT32  Par1,
  IN UINT32  Par2
  )
{
  UINT32  Val;
  UINTN   Timeout;

  MmioWrite32 (DWC3_DEPCMDPAR2 (PhyEp), Par2);
  MmioWrite32 (DWC3_DEPCMDPAR1 (PhyEp), Par1);
  MmioWrite32 (DWC3_DEPCMDPAR0 (PhyEp), Par0);
  MemoryFence ();
  MmioWrite32 (DWC3_DEPCMD (PhyEp), Cmd | DEPCMD_CMDACT);
  MemoryFence ();

  for (Timeout = 0; Timeout < 50000; Timeout++) {
    Val = MmioRead32 (DWC3_DEPCMD (PhyEp));
    if ((Val & DEPCMD_CMDACT) == 0) {
      return Val;
    }
  }
  return Val;
}

STATIC
VOID
Dwc3ConfigEp (
  IN UINT32  PhyEp,
  IN UINT32  EpType,
  IN UINT32  MaxPkt,
  IN UINT32  FifoNum,
  IN UINT32  Action
  )
{
  UINT32  Par0;
  UINT32  Par1;

  Par0 = (EpType << 1) | (MaxPkt << 3) | (FifoNum << 17) | (Action << 30);
  Par1 = (1U << 8) | (1U << 10) | (PhyEp << 25); // XferComplete + XferNotReady + UsbEpNum
  Dwc3EpCmd (PhyEp, DEPCMD_SETEPCONFIG, Par0, Par1, 0);
  if (Action == 0) {
    Dwc3EpCmd (PhyEp, DEPCMD_SETTRANSFRESOURCE, 1, 0, 0);
  }
}

STATIC
UINT32
Dwc3StartTrb (
  IN UINT32  PhyEp,
  IN UINT32  TrbIdx,
  IN UINT64  BufAddr,
  IN UINT32  Len,
  IN UINT32  TrbCtl
  )
{
  DWC3_TRB  *Trb;
  UINT64    TrbPhys;
  UINT32    CmdRes;

  Trb       = GetTrb (TrbIdx);
  TrbPhys   = (UINT64)(UINTN)Trb;
  Trb->Bpl  = (UINT32)(BufAddr & 0xFFFFFFFFULL);
  Trb->Bph  = (UINT32)(BufAddr >> 32);
  Trb->Size = Len & 0x00FFFFFFU;
  Trb->Ctrl = TRB_HWO | TRB_LST | TRB_IOC | TrbCtl;
  MemoryFence ();

  CmdRes = Dwc3EpCmd (
             PhyEp,
             DEPCMD_STARTTRANSFER,
             (UINT32)(TrbPhys >> 32),
             (UINT32)(TrbPhys & 0xFFFFFFFFULL),
             0
             );
  return (CmdRes >> 16) & 0x7FU;
}

STATIC
VOID
Dwc3ArmEp0Setup (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();

  St->Ep0State      = EP0_STATE_SETUP;
  St->Ep0ThreeStage = 0;
  Dwc3StartTrb (PHY_EP0_OUT, TRB_IDX_EP0_SETUP, DMA_EP0_SETUP_ADDR, 8, TRBCTL_CONTROL_SETUP);
}

STATIC
VOID
Dwc3ArmBulkOut (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  UINT32             MaxPkt;

  if (!St->Configured || St->BulkOutArmed) {
    return;
  }

  MaxPkt            = (St->Speed == 0) ? 512U : 64U;
  St->BulkOutArmed  = 1;
  St->BulkOutRscIdx = Dwc3StartTrb (
                        PHY_EP1_OUT,
                        TRB_IDX_BULK_OUT,
                        DMA_BULK_OUT_ADDR,
                        MaxPkt,
                        TRBCTL_NORMAL | TRB_ISP_IMI
                        );
}

STATIC
VOID
Dwc3KickBulkIn (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  UINT8              *Buf = (UINT8 *)(UINTN)DMA_BULK_IN_ADDR;
  UINT32             MaxPkt;
  UINT32             Count;

  if (!St->Configured || St->BulkInBusy) {
    return;
  }

  if (St->TxHead == St->TxTail) {
    return;
  }

  MaxPkt = (St->Speed == 0) ? 512U : 64U;
  Count  = 0;
  while (St->TxHead != St->TxTail && Count < MaxPkt) {
    Buf[Count++] = St->TxRing[St->TxTail];
    St->TxTail   = (St->TxTail + 1U) % DWC3_TX_RING_SIZE;
  }

  if (Count > 0) {
    MemoryFence ();
    St->BulkInBusy   = 1;
    St->BulkInRscIdx = Dwc3StartTrb (
                         PHY_EP1_IN,
                         TRB_IDX_BULK_IN,
                         DMA_BULK_IN_ADDR,
                         Count,
                         TRBCTL_NORMAL
                         );
  }
}

STATIC
UINT32
BuildUsbStringDesc (
  IN  CONST CHAR8  *Ascii,
  OUT UINT8        *OutBuf,
  IN  UINT32       MaxLen
  )
{
  UINT32  Len = 0;
  UINT32  Idx = 0;

  while (Ascii[Len] != '\0') {
    Len++;
  }

  UINT32 Total = 2U + Len * 2U;
  if (Total > MaxLen) {
    Total = MaxLen & ~1U;
  }
  OutBuf[0] = (UINT8)Total;
  OutBuf[1] = 0x03; // STRING descriptor
  for (Idx = 0; (2U + Idx * 2U + 1U) < Total; Idx++) {
    OutBuf[2U + Idx * 2U]     = (UINT8)Ascii[Idx];
    OutBuf[2U + Idx * 2U + 1U] = 0;
  }
  return Total;
}

STATIC
VOID
Dwc3HandleSetup (
  VOID
  )
{
  DWC3_SHARED_STATE  *St    = GetState ();
  USB_SETUP_PKT      *Setup = (USB_SETUP_PKT *)(UINTN)DMA_EP0_SETUP_ADDR;
  UINT8              *Data  = (UINT8 *)(UINTN)DMA_EP0_DATA_ADDR;
  UINT32             RespLen = 0;
  BOOLEAN            SendData = FALSE;
  BOOLEAN            RecvData = FALSE;
  BOOLEAN            Stall    = FALSE;
  UINT32             ReqType  = Setup->bmRequestType & 0x60U;
  UINT32             MaxPkt;
  UINT32             Val;

  MemoryFence ();

  if (ReqType == 0x00U) {
    // Standard USB Request
    switch (Setup->bRequest) {
      case 0x06: // GET_DESCRIPTOR
      {
        UINT8  DescType = (UINT8)(Setup->wValue >> 8);
        UINT8  DescIdx  = (UINT8)(Setup->wValue & 0xFFU);
        if (DescType == 0x01) {
          CopyMem (Data, mUsbDeviceDesc, sizeof (mUsbDeviceDesc));
          RespLen  = sizeof (mUsbDeviceDesc);
          SendData = TRUE;
        } else if (DescType == 0x02) {
          if (St->Speed == 0) {
            CopyMem (Data, mUsbConfigDescHS, sizeof (mUsbConfigDescHS));
            RespLen = sizeof (mUsbConfigDescHS);
          } else {
            CopyMem (Data, mUsbConfigDescFS, sizeof (mUsbConfigDescFS));
            RespLen = sizeof (mUsbConfigDescFS);
          }
          SendData = TRUE;
        } else if (DescType == 0x06) {
          CopyMem (Data, mUsbDevQualDesc, sizeof (mUsbDevQualDesc));
          RespLen  = sizeof (mUsbDevQualDesc);
          SendData = TRUE;
        } else if (DescType == 0x03) {
          if (DescIdx == 0) {
            Data[0] = 4; Data[1] = 3; Data[2] = 0x09; Data[3] = 0x04;
            RespLen = 4;
          } else if (DescIdx == 1) {
            RespLen = BuildUsbStringDesc ("Xiaomi Mi A1", Data, 128);
          } else if (DescIdx == 2) {
            RespLen = BuildUsbStringDesc ("tissot UEFI Live Debug", Data, 128);
          } else {
            RespLen = BuildUsbStringDesc ("TISSOT-UEFI-01", Data, 128);
          }
          SendData = TRUE;
        } else {
          Stall = TRUE;
        }
        break;
      }

      case 0x05: // SET_ADDRESS
        Val  = MmioRead32 (DWC3_DCFG);
        Val &= ~(0x7FU << 3);
        Val |= ((UINT32)(Setup->wValue & 0x7FU) << 3);
        MmioWrite32 (DWC3_DCFG, Val);
        break;

      case 0x09: // SET_CONFIGURATION
        St->ConfigValue = Setup->wValue & 0xFFU;
        if (St->ConfigValue != 0) {
          MaxPkt = (St->Speed == 0) ? 512U : 64U;
          // Re-initialize non-EP0 resource allocation starting at XferRsc 2
          Dwc3EpCmd (PHY_EP0_OUT, DEPCMD_STARTCFG | (2U << 16), 0, 0, 0);
          Dwc3ConfigEp (PHY_EP1_OUT, 2, MaxPkt, 0, 0); // Bulk OUT 0x01
          Dwc3ConfigEp (PHY_EP1_IN,  2, MaxPkt, 1, 0); // Bulk IN  0x81, FIFO 1
          Dwc3ConfigEp (PHY_EP2_IN,  3, 16,     2, 0); // Intr IN  0x82, FIFO 2
          MmioWrite32 (
            DWC3_DALEPENA,
            (1U << PHY_EP0_OUT) | (1U << PHY_EP0_IN) |
            (1U << PHY_EP1_OUT) | (1U << PHY_EP1_IN) | (1U << PHY_EP2_IN)
            );
          St->Configured   = 1;
          St->BulkInBusy   = 0;
          St->BulkOutArmed = 0;
          Dwc3ArmBulkOut ();
          Dwc3KickBulkIn ();
        } else {
          St->Configured = 0;
        }
        break;

      case 0x08: // GET_CONFIGURATION
        Data[0]  = (UINT8)St->ConfigValue;
        RespLen  = 1;
        SendData = TRUE;
        break;

      case 0x00: // GET_STATUS
        Data[0]  = 0x01; // Self-powered
        Data[1]  = 0x00;
        RespLen  = 2;
        SendData = TRUE;
        break;

      case 0x01: // CLEAR_FEATURE (re-arm bulk endpoints cleanly on host reconnect)
        if ((Setup->bmRequestType & 0x1FU) == 0x02U && Setup->wValue == 0) {
          if (Setup->wIndex == 0x01U) {
            Dwc3EpCmd (PHY_EP1_OUT, DEPCMD_CLEARSTALL, 0, 0, 0);
            St->BulkOutArmed = 0;
            Dwc3ArmBulkOut ();
          } else if (Setup->wIndex == 0x81U) {
            Dwc3EpCmd (PHY_EP1_IN, DEPCMD_CLEARSTALL, 0, 0, 0);
            St->BulkInBusy = 0;
            Dwc3KickBulkIn ();
          }
        }
        break;

      case 0x03: // SET_FEATURE
      case 0x0B: // SET_INTERFACE
        break;

      default:
        Stall = TRUE;
        break;
    }
  } else if (ReqType == 0x20U) {
    // CDC-ACM Class Requests
    switch (Setup->bRequest) {
      case 0x20: // SET_LINE_CODING
        RecvData = (Setup->wLength > 0);
        RespLen  = Setup->wLength;
        break;

      case 0x21: // GET_LINE_CODING
        CopyMem (Data, &St->LineCoding, sizeof (St->LineCoding));
        RespLen  = sizeof (St->LineCoding);
        SendData = TRUE;
        break;

      case 0x22: // SET_CONTROL_LINE_STATE (DTR = bit 0)
        St->DtrActive = Setup->wValue & 1U;
        if (St->Configured) {
          Dwc3ArmBulkOut ();
          Dwc3KickBulkIn ();
        }
        break;

      default:
        break;
    }
  } else {
    Stall = TRUE;
  }

  if (Stall) {
    Dwc3EpCmd (PHY_EP0_OUT, DEPCMD_SETSTALL, 0, 0, 0);
    Dwc3ArmEp0Setup ();
    return;
  }

  if (SendData) {
    if (RespLen > Setup->wLength) {
      RespLen = Setup->wLength;
    }
    St->Ep0ThreeStage = 1;
    St->Ep0DataIsIn   = 1;
    St->Ep0State      = EP0_STATE_DATA_IN;
    MemoryFence ();
    Dwc3StartTrb (PHY_EP0_IN, TRB_IDX_EP0_DATA, DMA_EP0_DATA_ADDR, RespLen, TRBCTL_CONTROL_DATA);
  } else if (RecvData) {
    // Synopsys DWC3 requires EP0 OUT TRB length to be a multiple of MaxPacketSize (64 bytes).
    UINT32 OutLen = (RespLen <= 64U) ? 64U : ((RespLen + 63U) & ~63U);
    if (OutLen > 256U) {
      OutLen = 256U;
    }
    St->Ep0ThreeStage = 1;
    St->Ep0DataIsIn   = 0;
    St->Ep0State      = EP0_STATE_DATA_OUT;
    Dwc3StartTrb (PHY_EP0_OUT, TRB_IDX_EP0_DATA, DMA_EP0_DATA_ADDR, OutLen, TRBCTL_CONTROL_DATA);
  } else {
    // 2-stage control transfer: Status IN on EP0 IN
    St->Ep0ThreeStage = 0;
    St->Ep0State      = EP0_STATE_STATUS_IN;
    Dwc3StartTrb (PHY_EP0_IN, TRB_IDX_EP0_STATUS, DMA_EP0_DATA_ADDR, 0, TRBCTL_CONTROL_STATUS2);
  }
}

STATIC
VOID
Dwc3HandleUsbReset (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  UINT32             Val;

  St->ResetCount++;
  St->Configured   = 0;
  St->DtrActive    = 0;
  St->BulkInBusy   = 0;
  St->BulkOutArmed = 0;
  St->ConfigValue  = 0;

  // Reset Device Address to 0
  Val  = MmioRead32 (DWC3_DCFG);
  Val &= ~(0x7FU << 3);
  MmioWrite32 (DWC3_DCFG, Val);

  // Clear stall on EP0
  Dwc3EpCmd (PHY_EP0_OUT, DEPCMD_CLEARSTALL, 0, 0, 0);
  Dwc3EpCmd (PHY_EP0_IN,  DEPCMD_CLEARSTALL, 0, 0, 0);
}

STATIC
VOID
Dwc3HandleConnectDone (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  UINT32             Dsts;
  UINT32             Spd;

  Dsts = MmioRead32 (DWC3_DSTS);
  Spd  = Dsts & 0x7U;
  // 0 = High-Speed, 1/3 = Full-Speed
  St->Speed = (Spd == 0) ? 0U : 1U;

  // Update EP0 MaxPacketSize (64 bytes for both HS and FS)
  Dwc3ConfigEp (PHY_EP0_OUT, 0, 64, 0, 2); // Action=2 (Modify)
  Dwc3ConfigEp (PHY_EP0_IN,  0, 64, 0, 2);
}

VOID
EFIAPI
Dwc3UsbSerialPoll (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  UINT32             *EvntBuf = (UINT32 *)(UINTN)DMA_EVNT_BUF_ADDR;
  UINT32             Count;
  UINT32             Processed;
  UINT32             Evt;
  BOOLEAN            IrqState;

  if (St->Magic != DWC3_SHARED_MAGIC || !St->HardwareOk) {
    return;
  }

  // Never touch Device-mode DWC3 registers (GEVNTCOUNT0 / DEPCMD) when DWC3 is in xHCI Host mode!
  if (((MmioRead32 (DWC3_GCTL) >> 12) & 3U) == 1U) {
    St->Configured = 0;
    return;
  }

  IrqState = ArmGetInterruptState ();
  ArmDisableInterrupts ();

  if (St->InPoll) {
    if (IrqState) {
      ArmEnableInterrupts ();
    }
    return;
  }
  St->InPoll = 1;

  Count = MmioRead32 (DWC3_GEVNTCOUNT0) & 0xFFFCU;
  Processed = 0;

  while (Processed < Count) {
    Evt = EvntBuf[St->EvntIdx];
    St->EvntIdx = (St->EvntIdx + 1U) % (DWC3_EVNT_BUF_SIZE / 4U);
    Processed  += 4U;

    if ((Evt & 1U) != 0) {
      // Device-Specific Event
      UINT32 DevEvt = (Evt >> 8) & 0xFU;
      if (DevEvt == 0) {
        // Disconnect
        St->Configured   = 0;
        St->BulkInBusy   = 0;
        St->BulkOutArmed = 0;
      } else if (DevEvt == 1) {
        // USB Reset
        Dwc3HandleUsbReset ();
      } else if (DevEvt == 2) {
        // Connect Done
        Dwc3HandleConnectDone ();
      }
    } else {
      // Endpoint-Specific Event
      UINT32 PhyEp   = (Evt >> 1) & 0x1FU;
      UINT32 EpEvt   = (Evt >> 6) & 0xFU;

      if (EpEvt == 1) {
        // XferComplete
        if (PhyEp == PHY_EP0_OUT) {
          if (St->Ep0State == EP0_STATE_SETUP) {
            Dwc3HandleSetup ();
          } else if (St->Ep0State == EP0_STATE_DATA_OUT) {
            // Capture SET_LINE_CODING payload if applicable
            USB_SETUP_PKT *Setup = (USB_SETUP_PKT *)(UINTN)DMA_EP0_SETUP_ADDR;
            if ((Setup->bmRequestType & 0x60U) == 0x20U && Setup->bRequest == 0x20) {
              CopyMem (&St->LineCoding, (VOID *)(UINTN)DMA_EP0_DATA_ADDR, sizeof (St->LineCoding));
            }
            // Start 3-stage Status IN on EP0 IN
            St->Ep0State = EP0_STATE_STATUS_IN;
            Dwc3StartTrb (PHY_EP0_IN, TRB_IDX_EP0_STATUS, DMA_EP0_DATA_ADDR, 0, TRBCTL_CONTROL_STATUS3);
          } else if (St->Ep0State == EP0_STATE_STATUS_OUT) {
            Dwc3ArmEp0Setup ();
          }
        } else if (PhyEp == PHY_EP0_IN) {
          if (St->Ep0State == EP0_STATE_DATA_IN) {
            // Start 3-stage Status OUT on EP0 OUT
            St->Ep0State = EP0_STATE_STATUS_OUT;
            Dwc3StartTrb (PHY_EP0_OUT, TRB_IDX_EP0_STATUS, DMA_EP0_DATA_ADDR, 0, TRBCTL_CONTROL_STATUS3);
          } else if (St->Ep0State == EP0_STATE_STATUS_IN) {
            Dwc3ArmEp0Setup ();
          }
        } else if (PhyEp == PHY_EP1_IN) {
          St->BulkInBusy = 0;
          Dwc3KickBulkIn ();
        } else if (PhyEp == PHY_EP1_OUT) {
          DWC3_TRB *Trb    = GetTrb (TRB_IDX_BULK_OUT);
          UINT32    MaxPkt = (St->Speed == 0) ? 512U : 64U;
          UINT32    Rem    = Trb->Size & 0x00FFFFFFU;
          UINT32    Got    = (Rem <= MaxPkt) ? (MaxPkt - Rem) : 0;
          UINT8     *RxBuf = (UINT8 *)(UINTN)DMA_BULK_OUT_ADDR;
          UINT32    i;

          MemoryFence ();
          for (i = 0; i < Got; i++) {
            UINT32 NextHead = (St->RxHead + 1U) % DWC3_RX_RING_SIZE;
            if (NextHead != St->RxTail) {
              St->RxRing[St->RxHead] = RxBuf[i];
              St->RxHead             = NextHead;
            }
          }
          St->BulkOutArmed = 0;
          Dwc3ArmBulkOut ();
        }
      }
    }
  }

  if (Processed > 0) {
    MmioWrite32 (DWC3_GEVNTCOUNT0, Processed);
    MemoryFence ();
  }

  Dwc3KickBulkIn ();
  St->InPoll = 0;
  if (IrqState) {
    ArmEnableInterrupts ();
  }
}

BOOLEAN
EFIAPI
Dwc3UsbSerialInit (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  UINT32             Val;
  UINT32             GsnpsId;
  UINTN              Timeout;

  // If already initialized by an earlier stage (e.g. PrePi -> DXE), reuse seamlessly!
  if (St->Magic == DWC3_SHARED_MAGIC && St->Initialized) {
    if (St->HardwareOk) {
      Dwc3UsbSerialPoll ();
    }
    return (St->HardwareOk != 0);
  }

  ZeroMem (St, sizeof (*St));
  St->Magic                 = DWC3_SHARED_MAGIC;
  St->Initialized           = 1;
  St->LineCoding.DteRate    = 115200;
  St->LineCoding.CharFormat = 0;
  St->LineCoding.ParityType = 0;
  St->LineCoding.DataBits   = 8;

  // 1. Ensure MSM8953 USB30 GDSC and clocks are enabled (aboot usually leaves GDSC on)
  Val = MmioRead32 (GCC_USB30_GDSCR);
  if ((Val & 1U) != 0) {
    MmioWrite32 (GCC_USB30_GDSCR, Val & ~1U);
    MemoryFence ();
    for (Timeout = 0; Timeout < 200; Timeout++) {
      if ((MmioRead32 (GCC_USB30_GDSCR) & (1U << 31)) != 0) {
        break;
      }
      MicroSecondDelay (10);
    }
  }
  EnableGccBranch (GCC_USB_PHY_CFG_AHB_CBCR);
  EnableGccBranch (GCC_PCNOC_USB3_AXI_CBCR);
  EnableGccBranch (GCC_USB30_MASTER_CBCR);
  EnableGccBranch (GCC_USB30_SLEEP_CBCR);
  EnableGccBranch (GCC_USB30_MOCK_UTMI_CBCR);
  EnableGccBranch (GCC_QUSB_REF_CBCR);

  // 2. Verify Synopsys DWC3 core ID (0x5533xxxx = "U3xx")
  GsnpsId     = MmioRead32 (DWC3_GSNPSID);
  St->GsnpsId = GsnpsId;
  if ((GsnpsId & 0xFFFF0000U) != 0x55330000U) {
    St->HardwareOk = 0;
    return FALSE;
  }

  // 3. Soft-disconnect for 150ms so host xHCI cleanly sees disconnect from aboot/fastboot, then CSFTRST
  MmioWrite32 (DWC3_DCTL, MmioRead32 (DWC3_DCTL) & ~(1U << 31));
  MemoryFence ();
  for (Timeout = 0; Timeout < 150; Timeout++) {
    KeepWdtOff ();
    MicroSecondDelay (1000);
  }
  MmioWrite32 (DWC3_DCTL, (1U << 30));
  for (Timeout = 0; Timeout < 1000; Timeout++) {
    if ((MmioRead32 (DWC3_DCTL) & (1U << 30)) == 0) {
      break;
    }
    MicroSecondDelay (100);
  }

  // 4. Configure QSCRATCH to force UTMI VBUS valid in device mode
  Val  = MmioRead32 (QSCRATCH_HS_PHY_CTRL);
  Val |= (1U << 20) | (1U << 10); // UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL
  MmioWrite32 (QSCRATCH_HS_PHY_CTRL, Val);

  // 5. Disable USB2/USB3 PHY suspend and force Device Mode in GCTL
  MmioWrite32 (DWC3_GUSB2PHYCFG0, MmioRead32 (DWC3_GUSB2PHYCFG0) & ~(1U << 6));
  MmioWrite32 (DWC3_GUSB3PIPECTL0, MmioRead32 (DWC3_GUSB3PIPECTL0) & ~(1U << 17));
  Val  = MmioRead32 (DWC3_GCTL);
  Val &= ~(3U << 12);
  Val |= (2U << 12); // PRTCAPDIR = Device
  MmioWrite32 (DWC3_GCTL, Val);

  // 6. Set up Event Buffer 0 at fixed non-cacheable DMA address
  ZeroMem ((VOID *)(UINTN)DMA_EVNT_BUF_ADDR, DWC3_EVNT_BUF_SIZE);
  St->EvntIdx = 0;
  MmioWrite32 (DWC3_GEVNTADRLO0, (UINT32)(DMA_EVNT_BUF_ADDR & 0xFFFFFFFFULL));
  MmioWrite32 (DWC3_GEVNTADRHI0, (UINT32)(DMA_EVNT_BUF_ADDR >> 32));
  MmioWrite32 (DWC3_GEVNTSIZ0,   DWC3_EVNT_BUF_SIZE | (1U << 31)); // INTMASK=1 (polled)
  MmioWrite32 (DWC3_GEVNTCOUNT0, 0);

  // 7. Configure Device speed = USB 2.0 High-Speed (bits [2:0] = 0)
  Val  = MmioRead32 (DWC3_DCFG);
  Val &= ~0x7U;
  Val &= ~(0x7FU << 3); // DevAddr = 0
  MmioWrite32 (DWC3_DCFG, Val);

  // Enable Disconnect, Reset, ConnectDone, LinkState events
  MmioWrite32 (DWC3_DEVTEN, 0x0FU);

  // 8. Configure EP0 OUT (phy 0) and EP0 IN (phy 1)
  Dwc3EpCmd (PHY_EP0_OUT, DEPCMD_STARTCFG, 0, 0, 0);
  Dwc3ConfigEp (PHY_EP0_OUT, 0, 64, 0, 0);
  Dwc3ConfigEp (PHY_EP0_IN,  0, 64, 0, 0);
  MmioWrite32 (DWC3_DALEPENA, (1U << PHY_EP0_OUT) | (1U << PHY_EP0_IN));

  // Arm initial EP0 SETUP TRB
  Dwc3ArmEp0Setup ();

  // 9. Start USB Device Controller (DCTL.RUN_STOP = 1)
  MmioWrite32 (DWC3_DCTL, MmioRead32 (DWC3_DCTL) | (1U << 31));
  MemoryFence ();

  St->HardwareOk = 1;
  return TRUE;
}

BOOLEAN
EFIAPI
Dwc3UsbSerialIsReady (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  return (St->Magic == DWC3_SHARED_MAGIC && St->HardwareOk && St->Configured);
}

BOOLEAN
EFIAPI
Dwc3UsbSerialConsumeBreak (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  UINT32             Idx;
  BOOLEAN            IrqState;
  BOOLEAN            Found = FALSE;

  if (St->Magic != DWC3_SHARED_MAGIC || !St->HardwareOk) {
    return FALSE;
  }

  IrqState = ArmGetInterruptState ();
  ArmDisableInterrupts ();

  Dwc3UsbSerialPoll ();

  Idx = St->RxTail;
  while (Idx != St->RxHead) {
    if (St->RxRing[Idx] == 0x1DU) { // Ctrl+]
      St->RxTail = (Idx + 1U) % DWC3_RX_RING_SIZE;
      Found = TRUE;
      break;
    }
    Idx = (Idx + 1U) % DWC3_RX_RING_SIZE;
  }

  if (IrqState) {
    ArmEnableInterrupts ();
  }
  return Found;
}

UINTN
EFIAPI
Dwc3UsbSerialWrite (
  IN CONST UINT8  *Buffer,
  IN UINTN        NumberOfBytes
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  UINTN              i;
  BOOLEAN            IrqState;

  if (Buffer == NULL || NumberOfBytes == 0) {
    return 0;
  }
  if (St->Magic != DWC3_SHARED_MAGIC || !St->HardwareOk) {
    return 0;
  }
  if (((MmioRead32 (DWC3_GCTL) >> 12) & 3U) == 1U) {
    St->Configured = 0;
    return 0;
  }

  IrqState = ArmGetInterruptState ();
  ArmDisableInterrupts ();

  for (i = 0; i < NumberOfBytes; i++) {
    UINT32 NextHead = (St->TxHead + 1U) % DWC3_TX_RING_SIZE;
    if (NextHead == St->TxTail) {
      // Ring full: poll briefly ONLY if host terminal actively asserted DTR, else drop oldest byte with zero lag
      if (St->Configured && St->DtrActive) {
        UINTN Spin;
        for (Spin = 0; Spin < 25 && NextHead == St->TxTail; Spin++) {
          Dwc3UsbSerialPoll ();
        }
      }
      if (NextHead == St->TxTail) {
        St->TxTail = (St->TxTail + 1U) % DWC3_TX_RING_SIZE;
      }
    }
    St->TxRing[St->TxHead] = Buffer[i];
    St->TxHead             = NextHead;
  }

  // Single fast poll when configured so early DXE logs drain smoothly without multi-spin lag
  if (St->Configured || !ArmMmuEnabled ()) {
    Dwc3UsbSerialPoll ();
  }

  if (IrqState) {
    ArmEnableInterrupts ();
  }
  return NumberOfBytes;
}

BOOLEAN
EFIAPI
Dwc3UsbSerialRxAvailable (
  VOID
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  Dwc3UsbSerialPoll ();
  if (St->Magic != DWC3_SHARED_MAGIC || !St->HardwareOk) {
    return FALSE;
  }
  return (St->RxHead != St->RxTail);
}

UINTN
EFIAPI
Dwc3UsbSerialRead (
  OUT UINT8  *Buffer,
  IN  UINTN  NumberOfBytes
  )
{
  DWC3_SHARED_STATE  *St = GetState ();
  UINTN              Got = 0;
  BOOLEAN            IrqState;

  if (Buffer == NULL || NumberOfBytes == 0 || St->Magic != DWC3_SHARED_MAGIC || !St->HardwareOk) {
    return 0;
  }

  IrqState = ArmGetInterruptState ();
  ArmDisableInterrupts ();

  Dwc3UsbSerialPoll ();

  while (Got < NumberOfBytes && St->RxHead != St->RxTail) {
    Buffer[Got++] = St->RxRing[St->RxTail];
    St->RxTail    = (St->RxTail + 1U) % DWC3_RX_RING_SIZE;
  }

  if (IrqState) {
    ArmEnableInterrupts ();
  }
  return Got;
}

STATIC
VOID
UsbPrintf (
  IN CONST CHAR8  *Fmt,
  ...
  )
{
  CHAR8    Buf[256];
  VA_LIST  Args;
  UINTN    Len;

  VA_START (Args, Fmt);
  Len = AsciiVSPrint (Buf, sizeof (Buf), Fmt, Args);
  VA_END (Args);
  Dwc3UsbSerialWrite ((CONST UINT8 *)Buf, Len);
}

STATIC
UINT64
ParseHexU64 (
  IN CONST CHAR8  *Str
  )
{
  UINT64  Val = 0;

  while (*Str == ' ') Str++;
  if (Str[0] == '0' && (Str[1] == 'x' || Str[1] == 'X')) {
    Str += 2;
  }
  while (*Str != '\0' && *Str != ' ') {
    CHAR8 c = *Str++;
    Val <<= 4;
    if (c >= '0' && c <= '9')      Val |= (UINT64)(c - '0');
    else if (c >= 'a' && c <= 'f') Val |= (UINT64)(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') Val |= (UINT64)(c - 'A' + 10);
    else break;
  }
  return Val;
}

STATIC
VOID
DumpRamoopsOverUsb (
  VOID
  )
{
  volatile UINT32  *Hdr  = (volatile UINT32 *)(UINTN)RAMOOPS_CONSOLE_BASE;
  UINT8            *Data = (UINT8 *)(UINTN)(RAMOOPS_CONSOLE_BASE + 12ULL);
  UINT32           Sig   = Hdr[0];
  UINT32           Size  = Hdr[2];
  UINT32           Off;

  UsbPrintf ("\r\n--- RAMOOPS (sig=0x%08x size=%u) ---\r\n", Sig, Size);
  if (Sig != PERSISTENT_RAM_SIG || Size == 0 || Size > RAMOOPS_DATA_MAX) {
    UsbPrintf ("(empty or invalid)\r\n");
    return;
  }
  for (Off = 0; Off < Size; Off += 256) {
    UINT32 Chunk = (Size - Off > 256) ? 256 : (Size - Off);
    Dwc3UsbSerialWrite (&Data[Off], Chunk);
    for (UINTN w = 0; w < 200; w++) {
      Dwc3UsbSerialPoll ();
      MicroSecondDelay (50);
    }
  }
  UsbPrintf ("\r\n--- END RAMOOPS ---\r\n");
}

VOID
EFIAPI
Dwc3UsbDebugMonitor (
  IN CONST CHAR8  *Banner,
  IN BOOLEAN      AllowContinue
  )
{
  CHAR8  Line[128];
  UINTN  Pos = 0;
  UINT8  Ch;

  Dwc3UsbSerialInit ();
  GetState ()->InPoll = 0;
  UsbPrintf ("\r\n========================================\r\n");
  UsbPrintf ("TISSOT UEFI LIVE USB DEBUG MONITOR\r\n");
  if (Banner != NULL) {
    UsbPrintf ("Reason: %a\r\n", Banner);
  }
  UsbPrintf ("Commands: help, regs, buttons, md <addr> [len], mw <addr> <val>, log, %areboot\r\n",
             AllowContinue ? "go, " : "");
  UsbPrintf ("========================================\r\n");
  UsbPrintf ("tissot-uefi> ");

  for (;;) {
    KeepWdtOff ();
    Dwc3UsbSerialPoll ();

    if (Dwc3UsbSerialRead (&Ch, 1) == 0) {
      CpuPause ();
      continue;
    }

    if (Ch == '\r' || Ch == '\n') {
      UsbPrintf ("\r\n");
      Line[Pos] = '\0';

      if (Pos == 0) {
        // Empty line
      } else if (AsciiStrCmp (Line, "help") == 0) {
        UsbPrintf ("  help                  - show commands\r\n");
        UsbPrintf ("  regs                  - dump ARM64 system & WDT/USB regs\r\n");
        UsbPrintf ("  buttons               - read live VolUp (GPIO85) & Power/VolDown (PM8953 PON)\r\n");
        UsbPrintf ("  md <hexaddr> [hexlen] - memory/MMIO hex dump (default 0x40)\r\n");
        UsbPrintf ("  mw <hexaddr> <hexval> - write 32-bit value\r\n");
        UsbPrintf ("  log                   - replay full ramoops boot log\r\n");
        if (AllowContinue) {
          UsbPrintf ("  go                    - continue UEFI boot\r\n");
        }
        UsbPrintf ("  reboot                - hardware reboot (APCS WDT + PS_HOLD)\r\n");
      } else if (AsciiStrCmp (Line, "buttons") == 0) {
        UINT32 Gpio85 = MmioRead32 (0x01055004ULL);
        UINT32 SpmiVer = MmioRead32 (0x0200F000ULL);
        INT32  PonApid = -1;
        UINT32 PonRtSts = 0;
        for (UINT32 a = 0; a < 256; a++) {
          UINT32 m = MmioRead32 (0x0200F800ULL + 4ULL * a);
          if (((m >> 8) & 0xFFFU) == 0x008U) {
            PonApid = (INT32)a;
            break;
          }
        }
        if (PonApid >= 0) {
          UINT64 Obs = 0x02C00000ULL + (0x8000ULL * (UINT64)PonApid);
          MmioWrite32 (Obs + 0x00, (1U << 27) | (0x10U << 4) | 0U);
          MemoryFence ();
          for (UINTN t = 0; t < 10000; t++) {
            if ((MmioRead32 (Obs + 0x08) & 1U) != 0) {
              break;
            }
          }
          PonRtSts = MmioRead32 (Obs + 0x18) & 0xFFU;
        }
        UsbPrintf ("  GPIO85(VolUp) IN_OUT=0x%08x -> VolUp=%a\r\n",
                   Gpio85, ((Gpio85 & 1U) == 0) ? "PRESSED" : "released");
        UsbPrintf ("  SPMI Ver=0x%08x PON APID=%d RT_STS=0x%02x -> Power=%a VolDown=%a\r\n",
                   SpmiVer, PonApid, PonRtSts,
                   ((PonRtSts & 1U) != 0) ? "PRESSED" : "released",
                   ((PonRtSts & 2U) != 0) ? "PRESSED" : "released");
      } else if (AsciiStrCmp (Line, "regs") == 0) {
        DWC3_SHARED_STATE *St = GetState ();
        UsbPrintf ("  CurrentEL = %u\r\n", (UINT32)(ArmReadCurrentEL () >> 2));
        UsbPrintf ("  SCTLR     = 0x%016lx (MMU=%u C=%u I=%u)\r\n",
                   (UINT64)ArmReadSctlr (),
                   (UINT32)(ArmReadSctlr () & 1),
                   (UINT32)((ArmReadSctlr () >> 2) & 1),
                   (UINT32)((ArmReadSctlr () >> 12) & 1));
        UsbPrintf ("  TTBR0     = 0x%016lx\r\n", (UINT64)(UINTN)ArmGetTTBR0BaseAddress ());
        UsbPrintf ("  VBAR      = 0x%016lx\r\n", (UINT64)ArmReadVBar ());
        UsbPrintf ("  MPIDR     = 0x%016lx\r\n", (UINT64)ArmReadMpidr ());
        UsbPrintf ("  PhysBits  = %u\r\n", (UINT32)ArmGetPhysicalAddressBits ());
        UsbPrintf ("  WDT_EN    = 0x%08x  WDT_STS = 0x%08x\r\n",
                   MmioRead32 (APCS_WDOG_EN_REG), MmioRead32 (0x0B01700CULL));
        UsbPrintf ("  DWC3_ID   = 0x%08x  DSTS = 0x%08x  Resets=%u\r\n",
                   St->GsnpsId, MmioRead32 (DWC3_DSTS), St->ResetCount);
      } else if (AsciiStrCmp (Line, "log") == 0) {
        DumpRamoopsOverUsb ();
      } else if (AllowContinue && AsciiStrCmp (Line, "go") == 0) {
        UsbPrintf ("Continuing boot...\r\n");
        return;
      } else if (AsciiStrCmp (Line, "reboot") == 0 || AsciiStrCmp (Line, "fastboot") == 0 || AsciiStrCmp (Line, "recovery") == 0) {
        UINTN   Arg0    = 0x84000009ULL; // PSCI SYSTEM_RESET
        UINT32  Reason  = (Line[0] == 'f') ? 0x77665500U : ((Line[0] == 'r' && Line[2] == 'c') ? 0x77665502U : 0x77665501U);
        UINT8   PonMode = (Line[0] == 'f') ? 0x02U : ((Line[0] == 'r' && Line[2] == 'c') ? 0x01U : 0x00U);
        UsbPrintf ("Issuing MSM8953+PM8953 reset (PON=0x%02x IMEM=0x%08x)...\r\n", (UINT32)PonMode, Reason);
        for (UINTN w = 0; w < 500; w++) {
          Dwc3UsbSerialPoll ();
          MicroSecondDelay (100);
        }
        // Program PM8953 PON_SOFT_RB_SPARE (0x088F) + PS_HOLD=WARM_RESET (0x01) via SPMI
        INT32 PonApid = -1;
        for (UINT32 a = 0; a < 256; a++) {
          if (((MmioRead32 (0x0200F800ULL + 4ULL * a) >> 8) & 0xFFFU) == 0x008U) {
            PonApid = (INT32)a;
            break;
          }
        }
        if (PonApid >= 0) {
          UINT64 Chn = 0x02400000ULL + (0x8000ULL * (UINT64)PonApid);
          // Write PON_SOFT_RB_SPARE (0x8F) = PonMode << 2
          MmioWrite32 (Chn + 0x10, (UINT32)(PonMode << 2));
          MmioWrite32 (Chn + 0x00, (0x8FU << 4));
          for (UINTN t = 0; t < 10000 && (MmioRead32 (Chn + 0x08) & 1U) == 0; t++) {}
          // Disable PS_HOLD_ENABLE -> set WARM_RESET (0x01) -> enable PS_HOLD_ENABLE (0x80)
          MmioWrite32 (Chn + 0x10, 0x00);
          MmioWrite32 (Chn + 0x00, (0x5BU << 4));
          for (UINTN t = 0; t < 10000 && (MmioRead32 (Chn + 0x08) & 1U) == 0; t++) {}
          MicroSecondDelay (400);
          MmioWrite32 (Chn + 0x10, 0x01);
          MmioWrite32 (Chn + 0x00, (0x5AU << 4));
          for (UINTN t = 0; t < 10000 && (MmioRead32 (Chn + 0x08) & 1U) == 0; t++) {}
          MicroSecondDelay (400);
          MmioWrite32 (Chn + 0x10, 0x80);
          MmioWrite32 (Chn + 0x00, (0x5BU << 4));
          for (UINTN t = 0; t < 10000 && (MmioRead32 (Chn + 0x08) & 1U) == 0; t++) {}
          MicroSecondDelay (400);
        }
        MmioWrite32 (0x0860065CULL, Reason);
        MemoryFence ();
        // Pull MPM2 PS_HOLD low first (preserves PON_SOFT_RB_SPARE cleanly!)
        MmioWrite32 (0x004AB000ULL, 0);
        MemoryFence ();
        MicroSecondDelay (50000);
        // Fallback if PS_HOLD didn't fire
        ArmCallSmc0 (Arg0, NULL, NULL, NULL);
        MmioWrite32 (APCS_WDOG_EN_REG, 0);
        MmioWrite32 (APCS_WDOG_RST_REG, 1);
        MmioWrite32 (APCS_WDOG_BARK_VAL_REG, 64);
        MmioWrite32 (APCS_WDOG_BITE_VAL_REG, 32);
        MmioWrite32 (APCS_WDOG_RST_REG, 1);
        MmioWrite32 (APCS_WDOG_EN_REG, 1);
        MemoryFence ();
        for (;;) {
          CpuPause ();
        }
      } else if (Line[0] == 'm' && Line[1] == 'd' && Line[2] == ' ') {
        CHAR8  *p    = &Line[3];
        UINT64 Addr  = ParseHexU64 (p);
        UINT64 Len   = 0x40;
        while (*p == ' ') p++;
        while (*p != '\0' && *p != ' ') p++;
        if (*p == ' ') {
          Len = ParseHexU64 (p);
          if (Len == 0 || Len > 0x400) Len = 0x40;
        }
        Addr &= ~3ULL;
        for (UINT64 Off = 0; Off < Len; Off += 16) {
          UINT32 w0 = *(volatile UINT32 *)(UINTN)(Addr + Off + 0);
          UINT32 w1 = *(volatile UINT32 *)(UINTN)(Addr + Off + 4);
          UINT32 w2 = *(volatile UINT32 *)(UINTN)(Addr + Off + 8);
          UINT32 w3 = *(volatile UINT32 *)(UINTN)(Addr + Off + 12);
          UsbPrintf ("  %08lx: %08x %08x %08x %08x\r\n", Addr + Off, w0, w1, w2, w3);
        }
      } else if (Line[0] == 'm' && Line[1] == 'w' && Line[2] == ' ') {
        CHAR8  *p   = &Line[3];
        UINT64 Addr = ParseHexU64 (p);
        while (*p == ' ') p++;
        while (*p != '\0' && *p != ' ') p++;
        UINT32 Val  = (UINT32)ParseHexU64 (p);
        *(volatile UINT32 *)(UINTN)(Addr & ~3ULL) = Val;
        MemoryFence ();
        UsbPrintf ("  Wrote [0x%08lx] = 0x%08x\r\n", Addr & ~3ULL, Val);
      } else {
        UsbPrintf ("Unknown command '%a'. Type 'help'.\r\n", Line);
      }

      Pos = 0;
      UsbPrintf ("tissot-uefi> ");
    } else if (Ch == 0x08 || Ch == 0x7F) {
      if (Pos > 0) {
        Pos--;
        UsbPrintf ("\b \b");
      }
    } else if (Ch >= 32 && Ch < 127 && Pos < sizeof (Line) - 1) {
      Line[Pos++] = (CHAR8)Ch;
      Dwc3UsbSerialWrite (&Ch, 1);
    }
  }
}
