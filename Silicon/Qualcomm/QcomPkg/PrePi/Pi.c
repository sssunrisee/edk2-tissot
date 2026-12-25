// Pi.c: Entry point for SEC(Security).

#include <PiPei.h>
#include <Pi/PiBootMode.h>

#include <Library/PrePiLib.h>
#include <Library/PrintLib.h>
#include <Library/PrePiHobListPointerLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/PlatformPrePiLib.h>
#include <Library/ArmMmuLib.h>
#include <Library/PlatformMemoryMapLib.h>
#include <Library/Dwc3UsbSerialLib.h>
#include <Library/TimerLib.h>

#include <Ppi/GuidedSectionExtraction.h>

#include "Pi.h"

#define IS_XIP()  (((UINT64)FixedPcdGet64 (PcdFdBaseAddress) > mSystemMemoryEnd) ||\
                  ((FixedPcdGet64 (PcdFdBaseAddress) + FixedPcdGet32 (PcdFdSize)) <= FixedPcdGet64 (PcdSystemMemoryBase)))

#define APCS_WDOG_RST_REG       0x0B017004ULL
#define APCS_WDOG_EN_REG        0x0B017008ULL
#define APCS_WDOG_BARK_VAL_REG  0x0B017010ULL
#define APCS_WDOG_BITE_VAL_REG  0x0B017014ULL

UINT64  mSystemMemoryEnd = FixedPcdGet64 (PcdSystemMemoryBase) +
                           FixedPcdGet64 (PcdSystemMemorySize) - 1;

VOID EFIAPI ProcessLibraryConstructorList(VOID);

STATIC
VOID
PetAndDisableWdt (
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
ArmWdtSafetyNet (
  IN UINT32  Seconds
  )
{
  // Sleep clock = 32768 Hz on MSM8953. Used ONLY around MMU enable so a CPU hard-lock recovers cleanly.
  UINT32 Ticks = Seconds * 32768U;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_EN_REG       = 0;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_RST_REG      = 1;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_BARK_VAL_REG = Ticks + 32768U;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_BITE_VAL_REG = Ticks;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_RST_REG      = 1;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_EN_REG       = 1;
  MemoryFence ();
}

STATIC
VOID
FreezeForever (
  IN CONST CHAR8  *Reason,
  IN EFI_STATUS   Status
  )
{
  DEBUG ((EFI_D_ERROR, "\n*** PREPI HALTED: %a (%r) ***\n", Reason, Status));
  DEBUG ((EFI_D_ERROR, "Auto-reboot disabled. Entering Live USB Debug Monitor...\n"));
  EarlyPaintCheckpoint (0, 12, 0x00FF0000);
  Dwc3UsbDebugMonitor (Reason, FALSE);
  for (;;) {
    PetAndDisableWdt ();
    CpuPause ();
  }
}

STATIC
VOID
AddHob (
  PARM_MEMORY_REGION_DESCRIPTOR_EX Desc
  )
{
  BuildResourceDescriptorHob (
      Desc->ResourceType, Desc->ResourceAttribute, Desc->Address, Desc->Length);

  if (Desc->ResourceType == EFI_RESOURCE_SYSTEM_MEMORY &&
      Desc->MemoryType != EfiConventionalMemory)
  {
    BuildMemoryAllocationHob (Desc->Address, Desc->Length, Desc->MemoryType);
  }
}

STATIC
CONST CHAR8 *
GetVectorName (
  IN UINT64  VectorId
  )
{
  STATIC CONST CHAR8 * CONST Names[16] = {
    "CurEL_SP0_Sync",  "CurEL_SP0_IRQ",  "CurEL_SP0_FIQ",  "CurEL_SP0_SError",
    "CurEL_SPx_Sync",  "CurEL_SPx_IRQ",  "CurEL_SPx_FIQ",  "CurEL_SPx_SError",
    "Low64_Sync",      "Low64_IRQ",      "Low64_FIQ",      "Low64_SError",
    "Low32_Sync",      "Low32_IRQ",      "Low32_FIQ",      "Low32_SError"
  };
  if (VectorId < 16) {
    return Names[VectorId];
  }
  return "Unknown";
}

STATIC
CONST CHAR8 *
GetEcName (
  IN UINT32  Ec
  )
{
  switch (Ec) {
    case 0x00: return "Unknown";
    case 0x07: return "FP/SIMD Trap";
    case 0x0E: return "Illegal Execution State";
    case 0x15: return "SVC64";
    case 0x16: return "HVC64";
    case 0x17: return "SMC64";
    case 0x18: return "MSR/MRS Trap";
    case 0x20: return "InstAbort (LowerEL)";
    case 0x21: return "InstAbort (CurEL)";
    case 0x22: return "PC Alignment Fault";
    case 0x24: return "DataAbort (LowerEL)";
    case 0x25: return "DataAbort (CurEL)";
    case 0x26: return "SP Alignment Fault";
    case 0x2F: return "SError";
    case 0x3C: return "BRK64";
    default:   return "Other";
  }
}

VOID
EFIAPI
PeiExceptionHandler (
  IN UINT64  VectorId,
  IN UINT64  Esr,
  IN UINT64  Far,
  IN UINT64  Elr,
  IN UINT64  Spsr,
  IN UINT64  SavedSp,
  IN UINT64  SavedLr
  )
{
  UINT32  Ec;
  UINT32  Iss;
  UINT64  Sctlr;
  UINT64  Ttbr0;
  UINTN   CurEl;

  // 1. Pet and keep watchdog disabled immediately
  PetAndDisableWdt ();

  // 2. Paint prominent RED top banner (rows 0-12)
  EarlyPaintCheckpoint (0, 12, 0x00FF0000);

  Ec    = (UINT32)((Esr >> 26) & 0x3F);
  Iss   = (UINT32)(Esr & 0x01FFFFFF);
  CurEl = ArmReadCurrentEL () >> 2;
  Sctlr = (UINT64)ArmReadSctlr ();
  Ttbr0 = (UINT64)(UINTN)ArmGetTTBR0BaseAddress ();

  // 3. Print full exception state to framebuffer, ramoops, and live USB COM
  DEBUG ((EFI_D_ERROR, "\n========================================\n"));
  DEBUG ((EFI_D_ERROR, "*** PREPI/EARLY-DXE CPU EXCEPTION ***\n"));
  DEBUG ((EFI_D_ERROR, "Vector: %u (%a)  EL=%u\n", (UINT32)VectorId, GetVectorName (VectorId), (UINT32)CurEl));
  DEBUG ((EFI_D_ERROR, "EC    : 0x%02x (%a)  ISS=0x%07x\n", Ec, GetEcName (Ec), Iss));
  DEBUG ((EFI_D_ERROR, "ESR   : 0x%016lx\n", Esr));
  DEBUG ((EFI_D_ERROR, "FAR   : 0x%016lx\n", Far));
  DEBUG ((EFI_D_ERROR, "ELR   : 0x%016lx\n", Elr));
  DEBUG ((EFI_D_ERROR, "SPSR  : 0x%016lx\n", Spsr));
  DEBUG ((EFI_D_ERROR, "SP    : 0x%016lx\n", SavedSp));
  DEBUG ((EFI_D_ERROR, "LR    : 0x%016lx\n", SavedLr));
  DEBUG ((EFI_D_ERROR, "SCTLR : 0x%016lx  TTBR0: 0x%016lx\n", Sctlr, Ttbr0));
  DEBUG ((EFI_D_ERROR, "Entering Live USB Debug Monitor (no auto-reboot)\n"));
  DEBUG ((EFI_D_ERROR, "========================================\n"));

  // 4. Interactive USB debug monitor (never reboots)
  Dwc3UsbDebugMonitor ("CPU EXCEPTION", FALSE);
  for (;;) {
    PetAndDisableWdt ();
    CpuPause ();
  }
}

STATIC
VOID
ValidateDeviceTreeStore (
  VOID
  )
{
  EFI_PHYSICAL_ADDRESS  *DtbStore;
  EFI_PHYSICAL_ADDRESS  FdtAddr;

  DtbStore = (EFI_PHYSICAL_ADDRESS *)(UINTN)FixedPcdGet64 (PcdDeviceTreeStore);
  FdtAddr  = *DtbStore;

  DEBUG ((EFI_D_ERROR, "PrePi: DTB store @ 0x%lx = 0x%016lx\n",
          (UINT64)(UINTN)DtbStore, (UINT64)FdtAddr));

  if (FdtAddr >= 0x80000000ULL && FdtAddr < 0xF2000000ULL &&
      *(volatile UINT32 *)(UINTN)FdtAddr == 0xedfe0dd0U)
  {
    DEBUG ((EFI_D_ERROR, "PrePi: Valid FDT found at 0x%016lx\n", (UINT64)FdtAddr));
    return;
  }

  // Fallback check at standard tags_addr (0x80000100)
  if (*(volatile UINT32 *)(UINTN)0x80000100ULL == 0xedfe0dd0U) {
    *DtbStore = 0x80000100ULL;
    DEBUG ((EFI_D_ERROR, "PrePi: Recovered valid FDT at 0x80000100\n"));
    return;
  }

  // Clear invalid pointer so KernelFdtDxe returns EFI_NOT_FOUND cleanly instead of crashing
  *DtbStore = 0;
  DEBUG ((EFI_D_ERROR, "PrePi: No valid bootloader FDT found; cleared DTB store to 0\n"));
}

VOID
PrePiMain(
  IN VOID *StackBase,
  IN UINTN StackSize
  )
{
  EFI_HOB_HANDOFF_INFO_TABLE *HobList;
  EFI_STATUS                  Status;

  UINTN MemoryBase     = 0;
  UINTN MemorySize     = 0;
  UINTN UefiMemoryBase = 0;
  UINTN UefiMemorySize = 0;
  UINTN CurEl;
  BOOLEAN UsbOk;

  PetAndDisableWdt ();

  // Architecture-specific initialization
  ArmEnableVFP();

  CurEl = ArmReadCurrentEL ();
  if (CurEl == AARCH64_EL2) {
    ArmWriteHcr(0);
    ArmWriteCntHctl(CNTHCTL_EL2_EL1PCTEN | CNTHCTL_EL2_EL1PCEN);
  }

  ArmEnableBranchPrediction();

  // Checkpoint 1: PrePiMain Entry (thin Green strip at rows 0-8)
  EarlyPaintCheckpoint(0, 8, 0x0000FF00);
  UsbOk = Dwc3UsbSerialInit ();
  DEBUG((EFI_D_ERROR, "PrePiMain Started (EL=%u, SCTLR=0x%016lx, VBAR=0x%016lx, PhysBits=%u, USB=%u)\n",
         (UINT32)(CurEl >> 2),
         (UINT64)ArmReadSctlr (),
         (UINT64)ArmReadVBar (),
         (UINT32)ArmGetPhysicalAddressBits (),
         UsbOk ? 1U : 0U));

  // Give USB host up to 4s to enumerate CDC-ACM Virtual COM Port, then 3s to break into live monitor
  if (UsbOk) {
    UINTN ReadyTicks = 0;
    DEBUG((EFI_D_ERROR, "USB CDC-ACM live (VID=0x1209 PID=0x8953). Waiting for host...\n"));
    for (UINTN ms = 0; ms < 7000; ms++) {
      PetAndDisableWdt ();
      Dwc3UsbSerialPoll ();
      if (Dwc3UsbSerialRxAvailable ()) {
        UINT8 Key = 0;
        Dwc3UsbSerialRead (&Key, 1);
        DEBUG((EFI_D_ERROR, "Host key 0x%02x received -> entering live monitor!\n", Key));
        Dwc3UsbDebugMonitor ("PrePi Pre-MMU Break", TRUE);
        break;
      }
      if (Dwc3UsbSerialIsReady ()) {
        ReadyTicks++;
        if (ReadyTicks >= 3000) {
          break;
        }
      } else if (ms >= 3500) {
        break;
      }
      MicroSecondDelay (1000);
    }
    DEBUG((EFI_D_ERROR, "USB ready=%u, continuing PrePi...\n", Dwc3UsbSerialIsReady () ? 1U : 0U));
  }

  // Declare UEFI region
  MemoryBase     = FixedPcdGet32(PcdSystemMemoryBase);
  MemorySize     = FixedPcdGet32(PcdSystemMemorySize);
  UefiMemoryBase = FixedPcdGet32(PcdUefiMemPoolBase);
  UefiMemorySize = FixedPcdGet32(PcdUefiMemPoolSize);
  StackBase      = (VOID *)(UefiMemoryBase + UefiMemorySize - StackSize);

  DEBUG(
      (EFI_D_ERROR,
       "System RAM: Base=0x%lx Size=0x%lx\n"
       "UEFI Pool : Base=0x%lx Size=0x%lx\n"
       "DXE Stack : Base=0x%lx Size=0x%lx\n",
       (UINT64)MemoryBase, (UINT64)MemorySize,
       (UINT64)UefiMemoryBase, (UINT64)UefiMemorySize,
       (UINT64)(UINTN)StackBase, (UINT64)StackSize));

  // Set up HOB
  HobList = HobConstructor(
      (VOID *)UefiMemoryBase, UefiMemorySize, (VOID *)UefiMemoryBase,
      StackBase);

  PrePeiSetHobList (HobList);

  // Invalidate cache for FD
  InvalidateDataCacheRange(
      (VOID *)(UINTN)PcdGet64(PcdFdBaseAddress), PcdGet32(PcdFdSize));

  // Initialize MMU directly inside PrePiMain
  {
    PARM_MEMORY_REGION_DESCRIPTOR_EX MemoryDescriptorEx = GetPlatformMemoryMap();
    ARM_MEMORY_REGION_DESCRIPTOR     MemoryDescriptor[MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT];
    UINTN                            Index = 0;
    VOID                            *TranslationTableBase;
    UINTN                            TranslationTableSize;
    VOID                            *TestPage;

    DEBUG((EFI_D_ERROR, "Configuring MMU in PrePiMain...\n"));

    while (MemoryDescriptorEx->Length != 0) {
      if (MemoryDescriptorEx->HobOption == AddMem ||
          MemoryDescriptorEx->HobOption == AddDev ||
          MemoryDescriptorEx->HobOption == HobOnlyNoCacheSetting)
      {
        AddHob(MemoryDescriptorEx);
      }

      if (MemoryDescriptorEx->HobOption != HobOnlyNoCacheSetting) {
        ASSERT(Index < MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT);
        MemoryDescriptor[Index].PhysicalBase = MemoryDescriptorEx->Address;
        MemoryDescriptor[Index].VirtualBase  = MemoryDescriptorEx->Address;
        MemoryDescriptor[Index].Length       = MemoryDescriptorEx->Length;
        MemoryDescriptor[Index].Attributes   = MemoryDescriptorEx->ArmAttributes;
        Index++;
      }
      MemoryDescriptorEx++;
    }

    // Terminator
    ASSERT(Index < MAX_ARM_MEMORY_REGION_DESCRIPTOR_COUNT);
    MemoryDescriptor[Index].PhysicalBase = 0;
    MemoryDescriptor[Index].VirtualBase  = 0;
    MemoryDescriptor[Index].Length       = 0;
    MemoryDescriptor[Index].Attributes   = 0;

    // Sanity check PrePi AllocatePages before ArmConfigureMmu
    TestPage = AllocatePages (1);
    DEBUG((EFI_D_ERROR, "Pre-MMU TestPage=%p, calling ArmConfigureMmu (%u descs, XPU regions unmapped)...\n",
           TestPage, (UINT32)Index));
    if (TestPage != NULL) {
      *(volatile UINT64 *)TestPage = 0x1122334455667788ULL;
      DEBUG((EFI_D_ERROR, "TestPage readback=0x%016lx\n", *(volatile UINT64 *)TestPage));
    }

    // Flush USB output before MMU switch and arm 20s WDT safety net ONLY across ArmConfigureMmu
    Dwc3UsbSerialPoll ();
    MemoryFence ();
    ArmWdtSafetyNet (20);

    Status = ArmConfigureMmu(MemoryDescriptor, &TranslationTableBase, &TranslationTableSize);

    // Immediately disable WDT once MMU is alive so debugging never auto-reboots
    PetAndDisableWdt ();
    Dwc3UsbSerialPoll ();

    DEBUG((EFI_D_ERROR, "MMU Configured: %r! TTBR0=%p Size=0x%lx SCTLR=0x%016lx\n",
           Status, TranslationTableBase, (UINT64)TranslationTableSize, (UINT64)ArmReadSctlr ()));
    if (EFI_ERROR(Status)) {
      FreezeForever ("ArmConfigureMmu failed", Status);
    }

    // Checkpoint 2: MMU Configured and Enabled (Cyan strip at rows 8-16)
    EarlyPaintCheckpoint(8, 8, 0x0000FFFF);
    DEBUG((EFI_D_ERROR, "=== MMU STABLE AND VERIFIED ===\n"));

    if (FeaturePcdGet(PcdPrePiProduceMemoryTypeInformationHob)) {
      BuildMemoryTypeInformationHob();
    }
  }

  // Validate bootloader DTB store safely after MMU is up
  ValidateDeviceTreeStore ();

  // Add HOBs
  DEBUG((EFI_D_ERROR, "Calling BuildStackHob...\n"));
  BuildStackHob ((UINTN)StackBase, StackSize);

  DEBUG((EFI_D_ERROR, "Calling BuildCpuHob...\n"));
  BuildCpuHob (ArmGetPhysicalAddressBits (), PcdGet8 (PcdPrePiCpuIoSize));

  // Set the Boot Mode
  DEBUG((EFI_D_ERROR, "Calling SetBootMode...\n"));
  SetBootMode (BOOT_WITH_DEFAULT_SETTINGS);

  // Initialize Platform HOBs (CpuHob and FvHob)
  DEBUG((EFI_D_ERROR, "PlatformPeim In\n"));
  Status = PlatformPeim();
  DEBUG((EFI_D_ERROR, "PlatformPeim Out: %r\n", Status));
  if (EFI_ERROR(Status)) {
    FreezeForever ("PlatformPeim failed", Status);
  }

  // SEC phase needs to run library constructors by hand.
  DEBUG((EFI_D_ERROR, "ProcessLibraryConstructorList In\n"));
  ProcessLibraryConstructorList();
  DEBUG((EFI_D_ERROR, "ProcessLibraryConstructorList Out\n"));

  // Pet watchdog before heavy LZMA decompression
  PetAndDisableWdt ();

  // Assume the FV that contains the SEC (our code) also contains a compressed FV.
  DEBUG((EFI_D_ERROR, "DecompressFirstFv In\n"));
  Status = DecompressFirstFv();
  DEBUG((EFI_D_ERROR, "DecompressFirstFv Out: %r\n", Status));
  if (EFI_ERROR(Status)) {
    FreezeForever ("DecompressFirstFv failed", Status);
  }

  PetAndDisableWdt ();

  // Load the DXE Core and transfer control to it
  DEBUG((EFI_D_ERROR, "=== HANDING OFF TO DXE CORE ===\n"));
  Status = LoadDxeCoreFromFv(NULL, 0);
  FreezeForever ("LoadDxeCoreFromFv returned", Status);
}

VOID
CEntryPoint(
  IN VOID *StackBase,
  IN UINTN StackSize
  )
{
  // Do platform specific initialization here
  PlatformInitialize();

  // Goto primary Main.
  PrePiMain(StackBase, StackSize);

  // DXE Core should always load and never return
  FreezeForever ("PrePiMain returned", EFI_ABORTED);
}

VOID
SecondaryCEntryPoint(
  IN  UINTN  MpId
  )
{
  for (;;) {
    CpuPause ();
  }
}
