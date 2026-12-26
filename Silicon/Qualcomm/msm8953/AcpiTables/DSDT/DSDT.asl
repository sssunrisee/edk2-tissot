/*
 * Clean Windows 10/11 ARM64 ACPI DSDT for Xiaomi Mi A1 (tissot / Qualcomm MSM8953)
 *
 * Hardware addresses & GIC SPI GSIs verified directly against live Mi A1 DTB:
 *   - 8x Cortex-A53 CPUs: UID 0..7 (MPIDR 0x0..0x3, 0x100..0x103)
 *   - SDCC2 microSD (PNP0D40): 0x07864900..0x07864DFF, GSI 157 (SPI 125)
 *   - DWC3 USB xHCI (PNP0D10): 0x07000000..0x0700FFFF, GSI 172 (SPI 140)
 *
 * ANTI-BRICK SAFETY: Internal eMMC (SDCC1 @ 0x07824900) is intentionally
 * omitted from Windows ACPI so Windows Setup can never overwrite Android eMMC.
 */

DefinitionBlock ("DSDT.aml", "DSDT", 2, "QCOM  ", "MSM8953 ", 0x00008953)
{
    Scope (\_SB)
    {
        // 8x ARM Cortex-A53 cores (Cluster 0: 0..3, Cluster 1: 4..7)
        Device (CPU0) { Name (_HID, "ACPI0007") Name (_UID, 0) Method (_STA) { Return (0x0F) } }
        Device (CPU1) { Name (_HID, "ACPI0007") Name (_UID, 1) Method (_STA) { Return (0x0F) } }
        Device (CPU2) { Name (_HID, "ACPI0007") Name (_UID, 2) Method (_STA) { Return (0x0F) } }
        Device (CPU3) { Name (_HID, "ACPI0007") Name (_UID, 3) Method (_STA) { Return (0x0F) } }
        Device (CPU4) { Name (_HID, "ACPI0007") Name (_UID, 4) Method (_STA) { Return (0x0F) } }
        Device (CPU5) { Name (_HID, "ACPI0007") Name (_UID, 5) Method (_STA) { Return (0x0F) } }
        Device (CPU6) { Name (_HID, "ACPI0007") Name (_UID, 6) Method (_STA) { Return (0x0F) } }
        Device (CPU7) { Name (_HID, "ACPI0007") Name (_UID, 7) Method (_STA) { Return (0x0F) } }

        // SDCC2 Removable microSD Card (Standard SDHCI -> Microsoft sdbus.sys)
        Device (SDC2)
        {
            Name (_HID, "PNP0D40")
            Name (_CID, "PNP0D40")
            Name (_UID, 2)
            Name (_CCA, 0)

            Method (_STA)
            {
                Return (0x0F)
            }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x07864900, 0x00000500)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 157 }
            })
        }

        // Synopsys DWC3 USB xHCI Host Controller (Standard xHCI -> Microsoft usbxhci.sys)
        Device (USB0)
        {
            Name (_HID, "PNP0D10")
            Name (_CID, "PNP0D10")
            Name (_UID, 0)
            Name (_CCA, 0)

            Method (_STA)
            {
                Return (0x0F)
            }

            Name (_CRS, ResourceTemplate ()
            {
                Memory32Fixed (ReadWrite, 0x07000000, 0x00010000)
                Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 172 }
            })
        }
    }
}
