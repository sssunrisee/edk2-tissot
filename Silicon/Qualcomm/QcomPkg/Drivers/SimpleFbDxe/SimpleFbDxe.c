/* SimpleFbDxe: Simple FrameBuffer with crisp 1.5x (720x1280 -> 1080x1920) scaling */
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/DebugLib.h>
#include <Library/DxeServicesTableLib.h>
#include <Library/FrameBufferBltLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PcdLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <PiDxe.h>
#include <Protocol/GraphicsOutput.h>
#include <Uefi.h>

#define VNBYTES(bpix) (1 << (bpix)) / 8
#define VNBITS(bpix) (1 << (bpix))

#define FB_BITS_PER_PIXEL (32)
#define FB_BYTES_PER_PIXEL (FB_BITS_PER_PIXEL / 8)

enum video_log2_bpp {
  VIDEO_BPP1 = 0,
  VIDEO_BPP2,
  VIDEO_BPP4,
  VIDEO_BPP8,
  VIDEO_BPP16,
  VIDEO_BPP32,
};

typedef struct {
  VENDOR_DEVICE_PATH DisplayDevicePath;
  EFI_DEVICE_PATH    EndDevicePath;
} DISPLAY_DEVICE_PATH;

DISPLAY_DEVICE_PATH mDisplayDevicePath = {
    {{HARDWARE_DEVICE_PATH,
      HW_VENDOR_DP,
      {
          (UINT8)(sizeof(VENDOR_DEVICE_PATH)),
          (UINT8)((sizeof(VENDOR_DEVICE_PATH)) >> 8),
      }},
     EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID},
    {END_DEVICE_PATH_TYPE,
     END_ENTIRE_DEVICE_PATH_SUBTYPE,
     {sizeof(EFI_DEVICE_PATH_PROTOCOL), 0}}};

STATIC FRAME_BUFFER_CONFIGURE *mFrameBufferBltLibConfigure;
STATIC UINTN                   mFrameBufferBltLibConfigureSize;

STATIC UINT32                 *mPhysFb      = NULL;
STATIC UINT32                 *mShadowFb    = NULL;
STATIC UINT32                  mPhysWidth   = 0;
STATIC UINT32                  mPhysHeight  = 0;
STATIC UINT32                  mLogWidth    = 0;
STATIC UINT32                  mLogHeight   = 0;
STATIC BOOLEAN                 mUseScale15x = FALSE;

STATIC
EFI_STATUS
EFIAPI
DisplayQueryMode(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber,
    OUT UINTN *SizeOfInfo, OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info);

STATIC
EFI_STATUS
EFIAPI
DisplaySetMode(IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber);

STATIC
EFI_STATUS
EFIAPI
DisplayBlt(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This,
    IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL *            BltBuffer,
    OPTIONAL IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION BltOperation,
    IN UINTN SourceX, IN UINTN SourceY, IN UINTN DestinationX,
    IN UINTN DestinationY, IN UINTN Width, IN UINTN Height,
    IN UINTN Delta OPTIONAL);

STATIC EFI_GRAPHICS_OUTPUT_PROTOCOL mDisplay = {
    DisplayQueryMode, DisplaySetMode, DisplayBlt, NULL};

STATIC
VOID
Scale15xRectToPhys(
    IN UINTN DestX,
    IN UINTN DestY,
    IN UINTN Width,
    IN UINTN Height)
{
  if (!mUseScale15x || mShadowFb == NULL || mPhysFb == NULL || Width == 0 || Height == 0) {
    return;
  }

  UINTN x0 = DestX & ~(UINTN)1;
  UINTN y0 = DestY & ~(UINTN)1;
  UINTN x1 = (DestX + Width + 1) & ~(UINTN)1;
  UINTN y1 = (DestY + Height + 1) & ~(UINTN)1;

  if (x1 > mLogWidth) {
    x1 = mLogWidth;
  }
  if (y1 > mLogHeight) {
    y1 = mLogHeight;
  }
  if (x0 >= x1 || y0 >= y1) {
    return;
  }

  UINTN pxStart = (x0 >> 1) * 3;
  UINTN pxEnd   = (x1 >> 1) * 3;
  UINTN pyStart = (y0 >> 1) * 3;
  UINTN pyEnd   = (y1 >> 1) * 3;
  if (pxEnd > mPhysWidth) {
    pxEnd = mPhysWidth;
  }
  if (pyEnd > mPhysHeight) {
    pyEnd = mPhysHeight;
  }

  for (UINTN ly = y0; ly < y1; ly += 2) {
    UINT32 *src0 = mShadowFb + (ly * mLogWidth) + x0;
    UINT32 *src1 = mShadowFb + ((ly + 1) * mLogWidth) + x0;
    UINTN   py   = (ly >> 1) * 3;
    UINT32 *dst0 = mPhysFb + ((py + 0) * mPhysWidth) + pxStart;
    UINT32 *dst1 = mPhysFb + ((py + 1) * mPhysWidth) + pxStart;
    UINT32 *dst2 = mPhysFb + ((py + 2) * mPhysWidth) + pxStart;
    UINTN   pairs = (x1 - x0) >> 1;

    while (pairs--) {
      UINT32 a0 = src0[0];
      UINT32 b0 = src0[1];
      UINT32 a1 = src1[0];
      UINT32 b1 = src1[1];
      src0 += 2;
      src1 += 2;

      dst0[0] = a0; dst0[1] = a0; dst0[2] = b0; dst0 += 3;
      dst1[0] = a0; dst1[1] = a0; dst1[2] = b0; dst1 += 3;
      dst2[0] = a1; dst2[1] = a1; dst2[2] = b1; dst2 += 3;
    }
  }

  // Clean ONLY the dirty column span for narrow glyph/cursor blits (up to 67x less cache flushing!)
  if ((pxEnd - pxStart) <= (mPhysWidth >> 1)) {
    UINTN SpanBytes = (pxEnd - pxStart) * sizeof(UINT32);
    for (UINTN py = pyStart; py < pyEnd; py++) {
      WriteBackDataCacheRange(
          (VOID *)(mPhysFb + (py * mPhysWidth) + pxStart),
          SpanBytes);
    }
  } else {
    WriteBackDataCacheRange(
        (VOID *)(mPhysFb + (pyStart * mPhysWidth)),
        (pyEnd - pyStart) * mPhysWidth * sizeof(UINT32));
  }
}

STATIC
EFI_STATUS
EFIAPI
DisplayQueryMode(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber,
    OUT UINTN *SizeOfInfo, OUT EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **Info)
{
  EFI_STATUS Status;

  if (ModeNumber >= This->Mode->MaxMode) {
    return EFI_INVALID_PARAMETER;
  }

  Status = gBS->AllocatePool(
      EfiBootServicesData, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
      (VOID **)Info);

  ASSERT_EFI_ERROR(Status);
  if (EFI_ERROR(Status)) {
    return Status;
  }

  *SizeOfInfo                   = sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  (*Info)->Version              = This->Mode->Info->Version;
  (*Info)->HorizontalResolution = This->Mode->Info->HorizontalResolution;
  (*Info)->VerticalResolution   = This->Mode->Info->VerticalResolution;
  (*Info)->PixelFormat          = This->Mode->Info->PixelFormat;
  (*Info)->PixelsPerScanLine    = This->Mode->Info->PixelsPerScanLine;

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
DisplaySetMode(IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber)
{
  if (ModeNumber >= This->Mode->MaxMode) {
    return EFI_UNSUPPORTED;
  }
  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
DisplayBlt(
    IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This,
    IN EFI_GRAPHICS_OUTPUT_BLT_PIXEL *            BltBuffer,
    OPTIONAL IN EFI_GRAPHICS_OUTPUT_BLT_OPERATION BltOperation,
    IN UINTN SourceX, IN UINTN SourceY, IN UINTN DestinationX,
    IN UINTN DestinationY, IN UINTN Width, IN UINTN Height,
    IN UINTN Delta OPTIONAL)
{
  RETURN_STATUS Status;
  EFI_TPL       Tpl;

  Tpl    = gBS->RaiseTPL(TPL_NOTIFY);
  Status = FrameBufferBlt(
      mFrameBufferBltLibConfigure, BltBuffer, BltOperation, SourceX, SourceY,
      DestinationX, DestinationY, Width, Height, Delta);

  if (!RETURN_ERROR(Status) && BltOperation != EfiBltVideoToBltBuffer) {
    if (mUseScale15x) {
      Scale15xRectToPhys(DestinationX, DestinationY, Width, Height);
    } else {
      UINTN yStart = DestinationY;
      UINTN yEnd   = DestinationY + Height;
      if (yEnd > mPhysHeight) {
        yEnd = mPhysHeight;
      }
      if (yStart < yEnd) {
        WriteBackDataCacheRange(
            (VOID *)(mPhysFb + (yStart * mPhysWidth)),
            (yEnd - yStart) * mPhysWidth * sizeof(UINT32));
      }
    }
  }
  gBS->RestoreTPL(Tpl);

  return RETURN_ERROR(Status) ? EFI_INVALID_PARAMETER : EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
SimpleFbDxeInitialize(
    IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable)
{
  EFI_STATUS Status             = EFI_SUCCESS;
  EFI_HANDLE hUEFIDisplayHandle = NULL;

  DEBUG((EFI_D_ERROR, "SimpleFbDxe: Retrieve MIPI FrameBuffer parameters from PCD\n"));
  UINT32 MipiFrameBufferAddr   = FixedPcdGet32(PcdMipiFrameBufferAddress);
  UINT32 MipiFrameBufferWidth  = FixedPcdGet32(PcdMipiFrameBufferWidth);
  UINT32 MipiFrameBufferHeight = FixedPcdGet32(PcdMipiFrameBufferHeight);

  if (MipiFrameBufferAddr == 0 || MipiFrameBufferWidth == 0 ||
      MipiFrameBufferHeight == 0) {
    DEBUG((EFI_D_ERROR, "SimpleFbDxe: Invalid FrameBuffer parameters\n"));
    return EFI_DEVICE_ERROR;
  }

  mPhysFb     = (UINT32 *)(UINTN)MipiFrameBufferAddr;
  mPhysWidth  = MipiFrameBufferWidth;
  mPhysHeight = MipiFrameBufferHeight;

  UINT32 PhysFbSize = mPhysWidth * mPhysHeight * VNBYTES(VIDEO_BPP32);

  // Use crisp 1.5x integer scaling (720x1280 -> 1080x1920) for comfortable BIOS/Shell readability
  if ((mPhysWidth % 3) == 0 && (mPhysHeight % 3) == 0 && mPhysWidth >= 1080) {
    mLogWidth  = (mPhysWidth * 2) / 3;
    mLogHeight = (mPhysHeight * 2) / 3;
    UINTN ShadowSize = (UINTN)mLogWidth * (UINTN)mLogHeight * VNBYTES(VIDEO_BPP32);
    mShadowFb = AllocatePages(EFI_SIZE_TO_PAGES(ShadowSize));
    if (mShadowFb != NULL) {
      ZeroMem(mShadowFb, ShadowSize);
      mUseScale15x = TRUE;
    }
  }

  if (!mUseScale15x) {
    mLogWidth  = mPhysWidth;
    mLogHeight = mPhysHeight;
  }

  if (mDisplay.Mode == NULL) {
    Status = gBS->AllocatePool(
        EfiBootServicesData, sizeof(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE),
        (VOID **)&mDisplay.Mode);
    ASSERT_EFI_ERROR(Status);
    if (EFI_ERROR(Status))
      return Status;
    ZeroMem(mDisplay.Mode, sizeof(EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE));
  }

  if (mDisplay.Mode->Info == NULL) {
    Status = gBS->AllocatePool(
        EfiBootServicesData, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION),
        (VOID **)&mDisplay.Mode->Info);
    ASSERT_EFI_ERROR(Status);
    if (EFI_ERROR(Status))
      return Status;
    ZeroMem(mDisplay.Mode->Info, sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION));
  }

  mDisplay.Mode->MaxMode                    = 1;
  mDisplay.Mode->Mode                       = 0;
  mDisplay.Mode->Info->Version              = 0;
  mDisplay.Mode->Info->HorizontalResolution = mLogWidth;
  mDisplay.Mode->Info->VerticalResolution   = mLogHeight;
  mDisplay.Mode->Info->PixelsPerScanLine    = mLogWidth;
  mDisplay.Mode->Info->PixelFormat          = PixelBlueGreenRedReserved8BitPerColor;
  mDisplay.Mode->SizeOfInfo                 = sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  mDisplay.Mode->FrameBufferBase            = mUseScale15x
                                                ? (EFI_PHYSICAL_ADDRESS)(UINTN)mShadowFb
                                                : (EFI_PHYSICAL_ADDRESS)MipiFrameBufferAddr;
  mDisplay.Mode->FrameBufferSize            = mLogWidth * mLogHeight * VNBYTES(VIDEO_BPP32);

  Status = FrameBufferBltConfigure(
      (VOID *)(UINTN)mDisplay.Mode->FrameBufferBase, mDisplay.Mode->Info,
      mFrameBufferBltLibConfigure, &mFrameBufferBltLibConfigureSize);
  if (Status == RETURN_BUFFER_TOO_SMALL) {
    mFrameBufferBltLibConfigure = AllocatePool(mFrameBufferBltLibConfigureSize);
    if (mFrameBufferBltLibConfigure != NULL) {
      Status = FrameBufferBltConfigure(
          (VOID *)(UINTN)mDisplay.Mode->FrameBufferBase, mDisplay.Mode->Info,
          mFrameBufferBltLibConfigure, &mFrameBufferBltLibConfigureSize);
    }
  }
  ASSERT_EFI_ERROR(Status);

  // Clear physical screen to black
  ZeroMem((VOID *)mPhysFb, PhysFbSize);
  WriteBackInvalidateDataCacheRange((VOID *)mPhysFb, PhysFbSize);

  Status = gBS->InstallMultipleProtocolInterfaces(
      &hUEFIDisplayHandle, &gEfiDevicePathProtocolGuid, &mDisplayDevicePath,
      &gEfiGraphicsOutputProtocolGuid, &mDisplay, NULL);

  ASSERT_EFI_ERROR(Status);

  if (!EFI_ERROR(Status)) {
    // Hand off clean framebuffer ownership to GOP (FBCON_SHARED_STATE.Flags at offset +24)
    volatile UINT64 *SharedMagic = (volatile UINT64 *)(UINTN)(MipiFrameBufferAddr + PhysFbSize);
    volatile UINT32 *SharedFlags = (volatile UINT32 *)(UINTN)(MipiFrameBufferAddr + PhysFbSize + 24);
    if (*SharedMagic == 0x544953534F54434FULL) {
      *SharedFlags |= 1U;
      WriteBackDataCacheRange((VOID *)(UINTN)(MipiFrameBufferAddr + PhysFbSize), 32);
    }
  }

  DEBUG((EFI_D_ERROR, "SimpleFbDxe: GOP installed (Logical %ux%u -> Phys %ux%u @ 0x%x, scale15x=%u): %r\n",
         mLogWidth, mLogHeight, mPhysWidth, mPhysHeight, MipiFrameBufferAddr, mUseScale15x ? 1U : 0U, Status));
  return Status;
}
