// per-device BSP DXEs

// Continuous 100Hz Live USB CDC-ACM Polling + Ctrl+] Debug Monitor Break Driver
INF Silicon/Qualcomm/msm8953/Drivers/Dwc3UsbPollDxe/Dwc3UsbPollDxe.inf

// Xiaomi Mi A1 Hardware Side Buttons (VolUp=UP, VolDown=DOWN, Power=ENTER, PowerHold/Combo=ESC)
INF Silicon/Qualcomm/msm8953/Drivers/TissotButtonsDxe/TissotButtonsDxe.inf

// Open-Source MSM8953 SDHCI BlockIo Driver (SDCC1 eMMC Read-Only Anti-Brick + SDCC2 microSD R/W)
INF Silicon/Qualcomm/msm8953/Drivers/Msm8953SdhciDxe/Msm8953SdhciDxe.inf

// Open-Source FocalTech FT5x06 Touchscreen over BLSP1 QUP3 I2C (0x78B7000 @ 0x38) for SimpleInit GUI
INF Silicon/Qualcomm/msm8953/Drivers/Ft5x06TouchDxe/Ft5x06TouchDxe.inf

// Native UEFI USB Host Support (PMI8950 5V OTG VBUS + DWC3 xHCI -> USB flash drives, keyboard & mouse in UEFI!)
// Hold Volume Up during boot to stay in USB CDC-ACM (COM36) Debug Mode.
INF Silicon/Qualcomm/msm8953/Drivers/Msm8953XhciDxe/Msm8953XhciDxe.inf
INF MdeModulePkg/Bus/Pci/NonDiscoverablePciDeviceDxe/NonDiscoverablePciDeviceDxe.inf
INF MdeModulePkg/Bus/Pci/XhciDxe/XhciDxe.inf
INF MdeModulePkg/Bus/Usb/UsbKbDxe/UsbKbDxe.inf

// Clean Hardware-Verified MSM8953 Windows ARM64 ACPI Tables
// (Removed broken MSM8952 CSRT/DBG2/MCFG; MADT/GTDT/FADT/DSDT verified against live Mi A1 DTB)
FILE FREEFORM = 7E374E25-8E01-4FEE-87F2-390C23C606CD {
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/DSDT/DSDT.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/FACS.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/FADT.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/GTDT.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/MADT.aml
  SECTION UI = "AcpiTables"
}
