/** @file
  Qualcomm MSM8953 Synopsys DWC3 USB xHCI Host Platform DXE Driver
  for Xiaomi Mi A1 (tissot).

  Dual-mode boot behavior:
    - Hold Volume Up (TLMM GPIO 85 active-low) during UEFI boot:
        Keep USB in Device CDC-ACM (COM36) Live Debug Mode.
    - Normal boot (Volume Up released):
        1. Enable PMI8950 5V OTG VBUS boost via SPMI (SID=2, 0x1242 |= BIT0).
        2. Clear QSCRATCH Device-mode VBUS overrides & reset DWC3 into xHCI Host.
        3. Register 0x07000000 (64 KB) as NonDiscoverable xHCI controller so
           EDK2 XhciDxe + UsbBusDxe + UsbMassStorageDxe + UsbKbDxe + UsbMouseDxe
           drive USB flash drives, keyboards & mice natively inside UEFI & SimpleInit!

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/NonDiscoverableDeviceRegistrationLib.h>
#include <Library/TimerLib.h>
#include <Library/UefiBootServicesTableLib.h>

// Volume Up GPIO 85 (active low): hold at boot to keep USB CDC-ACM debug mode
#define TISSOT_VOLUP_GPIO_IN_OUT  0x01055004ULL

// MSM8953 SPMI PMIC Arbiter v2 + PMI8950 SMBCHG OTG 5V VBUS (SID=2, 0x1242 BIT0)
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
#define PMI8950_SMBCHG_BATIF_PPID 0x212U
#define SMBCHG_BAT_IF_CMD_CHG_OFF 0x42U

// MSM8953 Synopsys DWC3 + QSCRATCH
#define DWC3_BASE                 0x07000000ULL
#define QSCRATCH_HS_PHY_CTRL      0x070F8810ULL
#define DWC3_GCTL                 (DWC3_BASE + 0xC110ULL)
#define DWC3_GUSB2PHYCFG0         (DWC3_BASE + 0xC200ULL)
#define DWC3_GUSB3PIPECTL0        (DWC3_BASE + 0xC2C0ULL)
#define DWC3_GFLADJ               (DWC3_BASE + 0xC630ULL)
#define DWC3_DCTL                 (DWC3_BASE + 0xC704ULL)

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

  Val |= 0x01U; // OTG_EN_BIT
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

EFI_STATUS
EFIAPI
Msm8953XhciDxeEntryPoint (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;
  UINT32      Reg;
  BOOLEAN     OtgOk;

  // Hold Volume Up (GPIO 85 low) at boot to keep USB CDC-ACM (COM36) Debug Mode!
  if ((MmioRead32 (TISSOT_VOLUP_GPIO_IN_OUT) & 1U) == 0U) {
    DEBUG ((DEBUG_ERROR, "Msm8953XhciDxe: VolUp held -> keeping USB CDC-ACM Debug Mode\n"));
    return EFI_SUCCESS;
  }

  // 1. Enable 5V OTG VBUS boost on PMI8950
  OtgOk = EnablePmi8950OtgVbus ();
  DEBUG ((DEBUG_ERROR, "Msm8953XhciDxe: Enabling UEFI USB Host (PMI8950 5V VBUS=%u)\n", OtgOk ? 1U : 0U));

  // 2. Disconnect UEFI CDC-ACM gadget & clear QSCRATCH Device-mode overrides
  MmioWrite32 (DWC3_DCTL, MmioRead32 (DWC3_DCTL) & ~(1U << 31));
  MmioWrite32 (QSCRATCH_HS_PHY_CTRL,
               MmioRead32 (QSCRATCH_HS_PHY_CTRL) & ~((1U << 20) | (1U << 10) | (1U << 28)));
  MemoryFence ();

  // 3. Full DWC3 + PHY soft reset into xHCI Host Mode (PRTCAPDIR = 1)
  MmioWrite32 (DWC3_GCTL, MmioRead32 (DWC3_GCTL) | (1U << 11));
  MmioWrite32 (DWC3_GUSB2PHYCFG0, MmioRead32 (DWC3_GUSB2PHYCFG0) | (1U << 31));
  MmioWrite32 (DWC3_GUSB3PIPECTL0, MmioRead32 (DWC3_GUSB3PIPECTL0) | (1U << 31));
  MemoryFence ();
  MicroSecondDelay (5000);

  MmioWrite32 (DWC3_GUSB2PHYCFG0, MmioRead32 (DWC3_GUSB2PHYCFG0) & ~((1U << 31) | (1U << 6)));
  MmioWrite32 (DWC3_GUSB3PIPECTL0, MmioRead32 (DWC3_GUSB3PIPECTL0) & ~((1U << 31) | (1U << 17)));
  MemoryFence ();
  MicroSecondDelay (2000);

  Reg = MmioRead32 (DWC3_GCTL);
  Reg &= ~((1U << 11) | (3U << 12) | (3U << 4));
  Reg |= (1U << 12) | (1U << 0); // PRTCAPDIR=Host(1) | DSBLCLKGTNG
  MmioWrite32 (DWC3_GCTL, Reg);
  MmioWrite32 (DWC3_GFLADJ, (1U << 7) | 0x20U);
  MemoryFence ();

  // 4. Register DWC3 xHCI MMIO block with EDK2 NonDiscoverablePciDeviceDxe -> XhciDxe!
  Status = RegisterNonDiscoverableMmioDevice (
             NonDiscoverableDeviceTypeXhci,
             NonDiscoverableDeviceDmaTypeNonCoherent,
             NULL,
             NULL,
             1,
             DWC3_BASE,
             0x10000ULL
             );
  DEBUG ((DEBUG_ERROR, "Msm8953XhciDxe: RegisterNonDiscoverableMmioDevice(xHCI @ 0x7000000): %r\n", Status));
  return Status;
}
