// per-device BSP DXEs

// Continuous 100Hz Live USB CDC-ACM Polling + Ctrl+] Debug Monitor Break Driver
INF Silicon/Qualcomm/msm8953/Drivers/Dwc3UsbPollDxe/Dwc3UsbPollDxe.inf

// Xiaomi Mi A1 Hardware Side Buttons (VolUp=UP, VolDown=DOWN, Power=ENTER, PowerHold/Combo=ESC)
INF Silicon/Qualcomm/msm8953/Drivers/TissotButtonsDxe/TissotButtonsDxe.inf

// Open-Source MSM8953 SDHCI BlockIo Driver (SDCC1 eMMC Read-Only Anti-Brick + SDCC2 microSD R/W)
INF Silicon/Qualcomm/msm8953/Drivers/Msm8953SdhciDxe/Msm8953SdhciDxe.inf

// ACPI Tables
FILE FREEFORM = 7E374E25-8E01-4FEE-87F2-390C23C606CD {
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/DSDT/DSDT.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/CSRT.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/DBG2.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/FACS.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/FADT.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/GTDT.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/MADT.aml
  SECTION RAW = Silicon/Qualcomm/msm8953/AcpiTables/BuiltIn/MCFG.aml
  SECTION UI = "AcpiTables"
}
