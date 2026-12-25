#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DebugLib.h>
#include <Library/Dwc3UsbSerialLib.h>
#include <Library/PeCoffGetEntryPointLib.h>
#include <Library/PrintLib.h>
#include <Library/SerialPortLib.h>
#include <Library/UefiLib.h>

#include <Guid/DebugImageInfoTable.h>
#include <Protocol/DebugSupport.h>
#include <Protocol/LoadedImage.h>

STATIC CONST CHAR8  *gExceptionTypeString[] = {
  "Synchronous",
  "IRQ",
  "FIQ",
  "SError"
};

STATIC BOOLEAN  mRecursiveException = FALSE;

STATIC
CHAR8 *
FindFaultImageName (
  IN  UINTN  FaultAddress,
  OUT UINTN  *ImageBase,
  OUT UINTN  *PeCoffSizeOfHeaders
  )
{
  EFI_STATUS                        Status;
  EFI_DEBUG_IMAGE_INFO_TABLE_HEADER *DebugTableHeader;
  EFI_DEBUG_IMAGE_INFO              *DebugTable;
  UINTN                             Entry;
  CHAR8                             *Address;

  *ImageBase           = 0;
  *PeCoffSizeOfHeaders = 0;

  Status = EfiGetSystemConfigurationTable (&gEfiDebugImageInfoTableGuid, (VOID **)&DebugTableHeader);
  if (EFI_ERROR (Status) || DebugTableHeader == NULL) {
    return NULL;
  }

  DebugTable = DebugTableHeader->EfiDebugImageInfoTable;
  if (DebugTable == NULL) {
    return NULL;
  }

  Address = (CHAR8 *)(UINTN)FaultAddress;
  for (Entry = 0; Entry < DebugTableHeader->TableSize; Entry++, DebugTable++) {
    if (DebugTable->NormalImage != NULL &&
        DebugTable->NormalImage->ImageInfoType == EFI_DEBUG_IMAGE_INFO_TYPE_NORMAL &&
        DebugTable->NormalImage->LoadedImageProtocolInstance != NULL)
    {
      CHAR8 *Base = (CHAR8 *)DebugTable->NormalImage->LoadedImageProtocolInstance->ImageBase;
      UINTN Size  = (UINTN)DebugTable->NormalImage->LoadedImageProtocolInstance->ImageSize;
      if (Address >= Base && Address < (Base + Size)) {
        *ImageBase           = (UINTN)Base;
        *PeCoffSizeOfHeaders = PeCoffGetSizeOfHeaders ((VOID *)(UINTN)*ImageBase);
        return PeCoffLoaderGetPdbPointer (DebugTable->NormalImage->LoadedImageProtocolInstance->ImageBase);
      }
    }
  }

  return NULL;
}

VOID
DefaultExceptionHandler (
  IN     EFI_EXCEPTION_TYPE  ExceptionType,
  IN OUT EFI_SYSTEM_CONTEXT  SystemContext
  )
{
  EFI_SYSTEM_CONTEXT_AARCH64  *Ctx = SystemContext.SystemContextAArch64;
  CHAR8                       *ImageName;
  UINTN                       ImageBase;
  UINTN                       HeaderSize;
  CONST CHAR8                 *TypeStr;
  UINT32                      Ec;
  UINT32                      Iss;

  // Disable APCS hardware watchdog immediately
  *(volatile UINT32 *)(UINTN)0x0B017008 = 0;
  *(volatile UINT32 *)(UINTN)0x0B017010 = 0xFFFFFFFF;
  *(volatile UINT32 *)(UINTN)0x0B017014 = 0xFFFFFFFF;
  *(volatile UINT32 *)(UINTN)0x0B017004 = 1;
  MemoryFence ();

  if (mRecursiveException) {
    DEBUG ((DEBUG_ERROR, "\n*** RECURSIVE DXE EXCEPTION! Entering Live USB Debug Monitor ***\n"));
    Dwc3UsbDebugMonitor ("Recursive DXE Exception", FALSE);
    for (;;) {
      Dwc3UsbSerialPoll ();
      CpuPause ();
    }
  }
  mRecursiveException = TRUE;

  TypeStr = ((UINTN)ExceptionType < ARRAY_SIZE (gExceptionTypeString))
              ? gExceptionTypeString[ExceptionType]
              : "Unknown";

  DEBUG ((DEBUG_ERROR, "\n====================================================\n"));
  DEBUG ((DEBUG_ERROR, "*** DXE %a EXCEPTION (Type=%d) ***\n", TypeStr, (INT32)ExceptionType));

  if (Ctx != NULL) {
    Ec  = (UINT32)((Ctx->ESR >> 26) & 0x3FU);
    Iss = (UINT32)(Ctx->ESR & 0x01FFFFFFU);

    ImageName = FindFaultImageName ((UINTN)Ctx->ELR, &ImageBase, &HeaderSize);
    if (ImageName != NULL) {
      DEBUG ((DEBUG_ERROR, "Module : %a (Base=0x%016lx + 0x%08lx)\n",
              ImageName, (UINT64)ImageBase, (UINT64)(Ctx->ELR - ImageBase)));
    } else {
      DEBUG ((DEBUG_ERROR, "Module : <unknown>\n"));
    }

    DEBUG ((DEBUG_ERROR, "ELR    : 0x%016lx  LR  : 0x%016lx\n", Ctx->ELR, Ctx->LR));
    DEBUG ((DEBUG_ERROR, "SP     : 0x%016lx  SPSR: 0x%08lx\n", Ctx->SP, Ctx->SPSR));
    DEBUG ((DEBUG_ERROR, "ESR    : 0x%08lx (EC=0x%02x ISS=0x%07x)\n", Ctx->ESR, Ec, Iss));
    DEBUG ((DEBUG_ERROR, "FAR    : 0x%016lx\n", Ctx->FAR));
    DEBUG ((DEBUG_ERROR, "X0 : 0x%016lx  X1 : 0x%016lx  X2 : 0x%016lx  X3 : 0x%016lx\n",
            Ctx->X0, Ctx->X1, Ctx->X2, Ctx->X3));
    DEBUG ((DEBUG_ERROR, "X4 : 0x%016lx  X5 : 0x%016lx  X6 : 0x%016lx  X7 : 0x%016lx\n",
            Ctx->X4, Ctx->X5, Ctx->X6, Ctx->X7));
    DEBUG ((DEBUG_ERROR, "X19: 0x%016lx  X20: 0x%016lx  X21: 0x%016lx  X22: 0x%016lx\n",
            Ctx->X19, Ctx->X20, Ctx->X21, Ctx->X22));
    DEBUG ((DEBUG_ERROR, "X27: 0x%016lx  X28: 0x%016lx  FP : 0x%016lx  LR : 0x%016lx\n",
            Ctx->X27, Ctx->X28, Ctx->FP, Ctx->LR));
  }

  DEBUG ((DEBUG_ERROR, "Auto-reboot disabled. Entering Live USB Debug Monitor...\n"));
  DEBUG ((DEBUG_ERROR, "====================================================\n"));

  Dwc3UsbDebugMonitor ("DXE Exception", FALSE);
  for (;;) {
    Dwc3UsbSerialPoll ();
    CpuPause ();
  }
}
