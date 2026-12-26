#include <Library/BaseLib.h>
#include <Library/PlatformMemoryMapLib.h>

static ARM_MEMORY_REGION_DESCRIPTOR_EX gDeviceMemoryDescriptorEx[] = {
    /* Name               Address     Length      HobOption              ResourceAttribute    ArmAttributes
                                                                  ResourceType          MemoryType */

    /* DDR Bank 0 (Snapdragon 625 / Xiaomi Mi A1 4 GiB: 0x10000000 - 0x7FFFFFFF = 1792 MiB) */
    {"RAM Partition 0",   0x10000000, 0x70000000, AddMem,                SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},

    /* DDR Regions starting at 0x80000000 (Snapdragon 625 / MSM8953 Bank 1, 2 GiB)
     * Matches real Xiaomi Mi A1 /proc/iomem exactly:
     *   0x80000000-0x849FFFFF : System RAM
     *   0x84A00000-0x867FFFFF : XPU-protected TZ/Hyp/other_ext (NO-MAP!)
     *   0x86800000-0x86BFFFFF : System RAM (SMEM / reserved)
     *   0x86C00000-0x8EEFFFFF : XPU-protected Modem/ADSP/WCNSS PIL (NO-MAP!)
     *   0x8EF00000-0x9FEFFFFF : System RAM (aboot, display, UEFI FD, stack)
     *   0x9FF00000-0x9FFFFFFF : Pstore ramoops
     *   0xA0000000-0xFFFFFFFF : System RAM (DXE heap + upper RAM)
     */
    {"ABOOT Tags",        0x80000000, 0x00100000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},
    {"HLOS Low RAM",      0x80100000, 0x03200000, AddMem,                SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    {"DTB Store",         0x83300000, 0x00100000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},
    {"HLOS Low RAM 2",    0x83400000, 0x01600000, AddMem,                SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},

    /* XPU-protected regions: publish Reserved HOBs ONLY, do NOT map in MMU (prevents speculative XPU PS_HOLD reset) */
    {"TZ Hyp OtherExt",   0x84A00000, 0x01E00000, HobOnlyNoCacheSetting, MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED_UNBUFFERED_XN},
    {"SMEM Reserved",     0x86800000, 0x00400000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED_UNBUFFERED_XN},
    {"PIL Modem ADSP",    0x86C00000, 0x08300000, HobOnlyNoCacheSetting, MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED_UNBUFFERED_XN},

    {"HLOS Low RAM 3",    0x8EF00000, 0x00700000, AddMem,                SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    {"ABOOT / lk2nd",     0x8F600000, 0x00A00000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},

    /* Display Reserved (20MB: dfps_data_mem@90000000 + splash_region@90001000..91400000)
     * Mapped Normal Non-Cacheable (Write-Combining on Cortex-A53) for zero-lag GOP blits
     * with no per-scanline cache clean overhead and instant coherency for Linux efifb/simpledrm.
     */
    {"Display Reserved",  0x90000000, 0x01400000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED_UNBUFFERED_XN},
    {"HLOS Free 2",       0x91400000, 0x0AC00000, AddMem,                SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},

    /* UEFI FD (Firmware Device: 32MB at 0x9C000000) */
    {"UEFI FD",           0x9C000000, 0x02000000, AddMem,                SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
    {"HLOS Free 3",       0x9E000000, 0x01E70000, AddMem,                SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},

    /* Live USB DWC3 Non-Cacheable DMA Block (64KB, persistent across PrePi -> DXE) */
    {"USB DWC3 DMA",      0x9FE70000, 0x00010000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED_UNBUFFERED_XN},
    {"USB DMA Pad",       0x9FE80000, 0x0000C000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},

    /* UEFI Core Runtime / Stack / Vectors (relocated below 0x9FF00000 to preserve pstore) */
    {"CPU Vectors",       0x9FE8C000, 0x00001000, AddMem,                SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
    {"MMU PageTables",    0x9FE8D000, 0x00003000, AddMem,                SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
    {"UEFI Stack",        0x9FE90000, 0x00040000, AddMem,                SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN},
    {"Stack Pad",         0x9FED0000, 0x00027000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},
    {"Log Buffer",        0x9FEF7000, 0x00008000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},
    {"Info Blk",          0x9FEFF000, 0x00001000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, WRITE_BACK_XN},

    /* Linux Pstore / Ramoops Persistent RAM (1MB: console-ramoops-0 at 0x9FF77000) */
    {"Pstore Ramoops",    0x9FF00000, 0x00100000, AddMem,                MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED_UNBUFFERED_XN},

    /* DXE Heap (480MB from 0xA0000000 to 0xBE000000) */
    {"DXE Heap",          0xA0000000, 0x1E000000, AddMem,                SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},

    /* Upper Bank 1 memory: Free RAM up to 0xF2000000 */
    {"RAM Partition 1A",  0xBE000000, 0x34000000, AddMem,                SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK_XN},
    /* Protect upper secure/QSEECOM/ADSP shared memory: HOB only, NO MMU mapping */
    {"TZ & Sec Subsys",   0xF2000000, 0x0E000000, HobOnlyNoCacheSetting, MEM_RES, SYS_MEM_CAP, Reserv, UNCACHED_UNBUFFERED_XN},

    /* Register regions for MSM8953 (strictly sorted, NO overlaps) */
    {"SECURITY CONTROL",  0x00058000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
    {"QUSB PHY",          0x00078000, 0x00008000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
    {"MPM2_MPM_CTRL",     0x004A0000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
    {"TLMM CSR",          0x01000000, 0x00300000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
    {"GCC CLK CTL",       0x01800000, 0x000B0000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
    {"MDSS",              0x01A00000, 0x00200000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
    {"PMIC ARB SPMI",     0x02000000, 0x01A00000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
    {"USB30_PRIM",        0x07000000, 0x00200000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
    {"PERIPH_SS",         0x07800000, 0x00200000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
    {"IMEM Base",         0x08600000, 0x00010000, NoHob,  MMAP_IO, INITIALIZED, Conv,   NS_DEVICE},
    {"APCS Subsystem",    0x0B000000, 0x00100000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},

    /* Terminator for MMU */
    {"Terminator", 0, 0, 0, 0, 0, 0, 0}
};

ARM_MEMORY_REGION_DESCRIPTOR_EX *GetPlatformMemoryMap()
{
  return gDeviceMemoryDescriptorEx;
}
