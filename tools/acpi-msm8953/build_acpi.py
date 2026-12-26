#!/usr/bin/env python3
"""
Build hardware-verified Windows 10/11 ARM64 ACPI tables (MADT, GTDT, FADT, DSDT)
for Xiaomi Mi A1 (tissot / Qualcomm MSM8953).
"""
import os
import struct
import subprocess
import sys

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
BUILTIN_DIR = os.path.join(REPO, "Silicon", "Qualcomm", "msm8953", "AcpiTables", "BuiltIn")
DSDT_DIR = os.path.join(REPO, "Silicon", "Qualcomm", "msm8953", "AcpiTables", "DSDT")

def fix_checksum(buf: bytearray) -> bytes:
    buf[9] = 0
    buf[9] = (-sum(buf)) & 0xFF
    return bytes(buf)

def acpi_header(sig: bytes, total_len: int, rev: int) -> bytearray:
    assert len(sig) == 4
    hdr = bytearray(36)
    hdr[0:4] = sig
    struct.pack_into("<I", hdr, 4, total_len)
    hdr[8] = rev
    hdr[9] = 0
    hdr[10:16] = b"QCOM  "
    hdr[16:24] = b"MSM8953 "
    struct.pack_into("<I", hdr, 24, 0x00008953)
    hdr[28:32] = b"QCOM"
    struct.pack_into("<I", hdr, 32, 0x00000001)
    return hdr

def build_madt() -> bytes:
    # MSM8953 GIC-400 (GICv2): GICD=0x0B000000, GICC=0x0B002000, GICH=0x0B001000, GICV=0x0B004000
    # 8x Cortex-A53: Cluster 0 (MPIDR 0x0..0x3), Cluster 1 (MPIDR 0x100..0x103)
    body = bytearray()
    body += struct.pack("<II", 0x0B002000, 0x00000000)  # LocalIntCtrl, Flags

    cpus = [
        (0, 0x000), (1, 0x001), (2, 0x002), (3, 0x003),
        (4, 0x100), (5, 0x101), (6, 0x102), (7, 0x103),
    ]
    for uid, mpidr in cpus:
        gicc = bytearray(80)
        gicc[0] = 0x0B  # GICC
        gicc[1] = 80    # Length (ACPI 6.0)
        struct.pack_into("<H", gicc, 2, 0)
        struct.pack_into("<I", gicc, 4, uid)         # CPU Interface Number
        struct.pack_into("<I", gicc, 8, uid)         # ACPI Processor UID
        struct.pack_into("<I", gicc, 12, 0x00000001) # Flags: Enabled
        struct.pack_into("<I", gicc, 16, 0)          # Parking Protocol Version (PSCI)
        struct.pack_into("<I", gicc, 20, 23)         # Performance Interrupt GSIV (PPI 7 -> 23)
        struct.pack_into("<Q", gicc, 24, 0)          # Parked Address (0 for PSCI)
        struct.pack_into("<Q", gicc, 32, 0x0B002000) # GICC Physical Base Address
        struct.pack_into("<Q", gicc, 40, 0x0B004000) # GICV Physical Base Address
        struct.pack_into("<Q", gicc, 48, 0x0B001000) # GICH Physical Base Address
        struct.pack_into("<I", gicc, 56, 25)         # VGIC Maintenance Interrupt (PPI 9 -> 25)
        struct.pack_into("<Q", gicc, 60, 0)          # GICR Base (0 for GICv2)
        struct.pack_into("<Q", gicc, 68, mpidr)      # MPIDR
        gicc[76] = 0                                 # Processor Power Efficiency Class
        body += gicc

    # GICD (24 bytes)
    gicd = bytearray(24)
    gicd[0] = 0x0C       # GICD
    gicd[1] = 24         # Length
    struct.pack_into("<H", gicd, 2, 0)
    struct.pack_into("<I", gicd, 4, 0)           # GIC ID
    struct.pack_into("<Q", gicd, 8, 0x0B000000)  # Physical Base Address
    struct.pack_into("<I", gicd, 16, 0)          # System Vector Base
    gicd[20] = 2                                 # GIC Version = GICv2
    body += gicd

    tbl = acpi_header(b"APIC", 36 + len(body), 3) + body
    return fix_checksum(tbl)

def build_gtdt() -> bytes:
    # MSM8953 ARMv8 Arch Timer: SecEL1=18, NonSecEL1=19, Virt=20, Hyp=17 (Active-Low Level = 0x2)
    # MSM8953 QTMR GT Block: 0x0B120000, Frame 0: Base=0x0B121000, EL0=0x0B122000, Phys=40, Virt=39
    body = bytearray()
    body += struct.pack(
        "<QIIIIIIIIIQII",
        0xFFFFFFFFFFFFFFFF,  # CntControlBase (not present)
        0,                   # Reserved
        18, 0x2,             # Secure EL1 GSIV=18, Level Active-Low
        19, 0x2,             # Non-Secure EL1 GSIV=19, Level Active-Low
        20, 0x2,             # Virtual Timer GSIV=20, Level Active-Low
        17, 0x2,             # Non-Secure EL2 GSIV=17, Level Active-Low
        0xFFFFFFFFFFFFFFFF,  # CntReadBase (not present)
        1,                   # Platform Timer Count = 1
        96,                  # Platform Timer Offset = 36 + 60 = 96
    )

    # GT Block header (20 bytes) + 1 GT Block Timer (40 bytes) = 60 bytes
    gt_block = struct.pack(
        "<BHBQII",
        0,           # Type = GT Block
        60,          # Length
        0,           # Reserved
        0x0B120000,  # CntCtlBase (MSM8953 QTMR!)
        1,           # GT Block Timer Count
        20,          # GT Block Timer Offset
    )
    gt_frame0 = struct.pack(
        "<B3sQQIIIII",
        0,           # Frame Number
        b"\x00\x00\x00",
        0x0B121000,  # CntBaseX
        0x0B122000,  # CntEL0BaseX
        40,          # Physical Timer GSIV (SPI 8 -> GSI 40)
        0x0,         # Physical Timer Flags (Level Active-High)
        39,          # Virtual Timer GSIV (SPI 7 -> GSI 39)
        0x0,         # Virtual Timer Flags (Level Active-High)
        0x2,         # Common Flags: Always-On
    )
    body += gt_block + gt_frame0

    tbl = acpi_header(b"GTDT", 36 + len(body), 2) + body
    return fix_checksum(tbl)

def build_fadt() -> bytes:
    # ACPI 5.1 FADT (268 bytes or 244 bytes rev 5; keep 268 bytes rev 5 clean)
    fadt = bytearray(268)
    fadt[0:36] = acpi_header(b"FACP", len(fadt), 5)
    fadt[45] = 8  # Preferred_PM_Profile = Tablet
    # Flags (offset 112): HW_REDUCED_ACPI (bit 20) | LOW_POWER_S0_IDLE_CAPABLE (bit 21)
    struct.pack_into("<I", fadt, 112, (1 << 20) | (1 << 21))
    # ARM_BOOT_ARCH (offset 129): PSCI_COMPLIANT (bit 0) = 1, PSCI_USE_HVC (bit 1) = 0 (SMC)
    struct.pack_into("<H", fadt, 129, 0x0001)
    fadt[131] = 1  # FADT Minor Version = 1 (ACPI 5.1)
    return fix_checksum(fadt)

def main():
    iasl = sys.argv[1] if len(sys.argv) > 1 else r"i:\tissot\tools\iasl.exe"
    os.makedirs(BUILTIN_DIR, exist_ok=True)
    os.makedirs(DSDT_DIR, exist_ok=True)

    with open(os.path.join(BUILTIN_DIR, "MADT.aml"), "wb") as f:
        f.write(build_madt())
    with open(os.path.join(BUILTIN_DIR, "GTDT.aml"), "wb") as f:
        f.write(build_gtdt())
    with open(os.path.join(BUILTIN_DIR, "FADT.aml"), "wb") as f:
        f.write(build_fadt())

    dsdt_asl = os.path.join(DSDT_DIR, "DSDT.asl")
    subprocess.run([iasl, "-p", os.path.join(DSDT_DIR, "DSDT"), dsdt_asl], check=True)
    print("Compiled MADT.aml, GTDT.aml, FADT.aml, DSDT.aml successfully!")

if __name__ == "__main__":
    main()
