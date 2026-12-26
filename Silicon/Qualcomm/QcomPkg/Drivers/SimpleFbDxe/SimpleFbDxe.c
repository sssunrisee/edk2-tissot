/* SimpleFbDxe: Zero-lag Write-Combining FrameBuffer with:
 *   Mode 0: Crisp anti-aliased 1.5x scaling (720x1280 -> 1080x1920) for BIOS/Shell/SimpleInit
 *   Mode 1: Native 1:1 physical 1080x1920 @ 0x90000000 for GRUB/Ubuntu efifb/Windows ARM64
 */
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

STATIC UINT32                 *mPhysFb        = NULL;
STATIC UINT32                 *mShadowFb      = NULL;
STATIC UINT32                  mPhysWidth     = 0;
STATIC UINT32                  mPhysHeight    = 0;
STATIC UINT32                  mScaledWidth   = 0;
STATIC UINT32                  mScaledHeight  = 0;
STATIC BOOLEAN                 mHasScaleMode  = FALSE;
STATIC BOOLEAN                 mActiveScale15 = FALSE;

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

// Fast branchless 50/50 RGB pixel average for crisp symmetric 2->3 scaling
STATIC
UINT32
AvgPixel(
    IN UINT32 a,
    IN UINT32 b)
{
  return (((a & 0xFEFEFEFEU) >> 1) + ((b & 0xFEFEFEFEU) >> 1) + (a & b & 0x01010101U));
}

STATIC
VOID
FastFillPhysRect(
    IN UINTN  PxStart,
    IN UINTN  PyStart,
    IN UINTN  PxEnd,
    IN UINTN  PyEnd,
    IN UINT32 Color)
{
  UINTN  Span = PxEnd - PxStart;
  UINT64 Pair = ((UINT64)Color << 32) | (UINT64)Color;

  for (UINTN py = PyStart; py < PyEnd; py++) {
    UINT32 *dst = mPhysFb + (py * mPhysWidth) + PxStart;
    UINTN   n   = Span;

    if (((UINTN)dst & 7U) != 0 && n > 0) {
      *dst++ = Color;
      n--;
    }
    UINT64 *dst64 = (UINT64 *)dst;
    while (n >= 4) {
      dst64[0] = Pair;
      dst64[1] = Pair;
      dst64 += 2;
      n -= 4;
    }
    while (n >= 2) {
      *dst64++ = Pair;
      n -= 2;
    }
    dst = (UINT32 *)dst64;
    if (n > 0) {
      *dst = Color;
    }
  }
}

STATIC
VOID
Scale15xRectToPhys(
    IN UINTN DestX,
    IN UINTN DestY,
    IN UINTN Width,
    IN UINTN Height)
{
  if (!mActiveScale15 || mShadowFb == NULL || mPhysFb == NULL || Width == 0 || Height == 0) {
    return;
  }

  UINTN x0 = DestX & ~(UINTN)1;
  UINTN y0 = DestY & ~(UINTN)1;
  UINTN x1 = (DestX + Width + 1) & ~(UINTN)1;
  UINTN y1 = (DestY + Height + 1) & ~(UINTN)1;

  if (x1 > mScaledWidth) {
    x1 = mScaledWidth;
  }
  if (y1 > mScaledHeight) {
    y1 = mScaledHeight;
  }
  if (x0 >= x1 || y0 >= y1) {
    return;
  }

  UINTN pxStart = (x0 >> 1) * 3;
  UINTN pyStart = (y0 >> 1) * 3;

  // mPhysFb is mapped Normal Non-Cacheable (Write-Combining): no cache cleans needed!
  for (UINTN ly = y0; ly < y1; ly += 2) {
    UINT32 *src0  = mShadowFb + (ly * mScaledWidth) + x0;
    UINT32 *src1  = mShadowFb + ((ly + 1) * mScaledWidth) + x0;
    UINTN   py    = pyStart + (((ly - y0) >> 1) * 3);
    UINT32 *dst0  = mPhysFb + ((py + 0) * mPhysWidth) + pxStart;
    UINT32 *dst1  = mPhysFb + ((py + 1) * mPhysWidth) + pxStart;
    UINT32 *dst2  = mPhysFb + ((py + 2) * mPhysWidth) + pxStart;
    UINTN   pairs = (x1 - x0) >> 1;

    while (pairs--) {
      UINT32 a0 = src0[0];
      UINT32 b0 = src0[1];
      UINT32 a1 = src1[0];
      UINT32 b1 = src1[1];
      src0 += 2;
      src1 += 2;

      if (a0 == b0 && a0 == a1 && a0 == b1) {
        // Fast path for uniform background/solid blocks (common in BIOS UI & Shell)
        dst0[0] = a0; dst0[1] = a0; dst0[2] = a0; dst0 += 3;
        dst1[0] = a0; dst1[1] = a0; dst1[2] = a0; dst1 += 3;
        dst2[0] = a0; dst2[1] = a0; dst2[2] = a0; dst2 += 3;
      } else {
        // Symmetric anti-aliased 2x2 -> 3x3 for uniform crisp text strokes & smooth icons
        UINT32 m0 = AvgPixel(a0, b0);
        UINT32 m1 = AvgPixel(a1, b1);
        UINT32 l  = AvgPixel(a0, a1);
        UINT32 r  = AvgPixel(b0, b1);
        UINT32 c  = AvgPixel(m0, m1);

        dst0[0] = a0; dst0[1] = m0; dst0[2] = b0; dst0 += 3;
        dst1[0] = l;  dst1[1] = c;  dst1[2] = r;  dst1 += 3;
        dst2[0] = a1; dst2[1] = m1; dst2[2] = b1; dst2 += 3;
      }
    }
  }
}

STATIC
EFI_STATUS
ConfigureGopMode(
    IN UINT32 ModeNumber)
{
  RETURN_STATUS Status;
  BOOLEAN       UseScaled;
  UINT32        W;
  UINT32        H;
  VOID          *FbBase;

  UseScaled = (mHasScaleMode && ModeNumber == 0);
  W         = UseScaled ? mScaledWidth  : mPhysWidth;
  H         = UseScaled ? mScaledHeight : mPhysHeight;
  FbBase    = UseScaled ? (VOID *)mShadowFb : (VOID *)mPhysFb;

  mActiveScale15                            = UseScaled;
  mDisplay.Mode->Mode                       = ModeNumber;
  mDisplay.Mode->Info->Version              = 0;
  mDisplay.Mode->Info->HorizontalResolution = W;
  mDisplay.Mode->Info->VerticalResolution   = H;
  mDisplay.Mode->Info->PixelsPerScanLine    = W;
  mDisplay.Mode->Info->PixelFormat          = PixelBlueGreenRedReserved8BitPerColor;
  mDisplay.Mode->SizeOfInfo                 = sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  mDisplay.Mode->FrameBufferBase            = (EFI_PHYSICAL_ADDRESS)(UINTN)FbBase;
  mDisplay.Mode->FrameBufferSize            = (UINTN)W * (UINTN)H * VNBYTES(VIDEO_BPP32);

  Status = FrameBufferBltConfigure(
      FbBase, mDisplay.Mode->Info,
      mFrameBufferBltLibConfigure, &mFrameBufferBltLibConfigureSize);
  if (Status == RETURN_BUFFER_TOO_SMALL) {
    if (mFrameBufferBltLibConfigure != NULL) {
      FreePool(mFrameBufferBltLibConfigure);
    }
    mFrameBufferBltLibConfigure = AllocatePool(mFrameBufferBltLibConfigureSize);
    if (mFrameBufferBltLibConfigure == NULL) {
      return EFI_OUT_OF_RESOURCES;
    }
    Status = FrameBufferBltConfigure(
        FbBase, mDisplay.Mode->Info,
        mFrameBufferBltLibConfigure, &mFrameBufferBltLibConfigureSize);
  }

  return RETURN_ERROR(Status) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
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

  BOOLEAN UseScaled = (mHasScaleMode && ModeNumber == 0);
  UINT32  W         = UseScaled ? mScaledWidth  : mPhysWidth;
  UINT32  H         = UseScaled ? mScaledHeight : mPhysHeight;

  *SizeOfInfo                   = sizeof(EFI_GRAPHICS_OUTPUT_MODE_INFORMATION);
  (*Info)->Version              = 0;
  (*Info)->HorizontalResolution = W;
  (*Info)->VerticalResolution   = H;
  (*Info)->PixelFormat          = PixelBlueGreenRedReserved8BitPerColor;
  (*Info)->PixelsPerScanLine    = W;

  return EFI_SUCCESS;
}

STATIC
EFI_STATUS
EFIAPI
DisplaySetMode(IN EFI_GRAPHICS_OUTPUT_PROTOCOL *This, IN UINT32 ModeNumber)
{
  EFI_STATUS Status;
  EFI_TPL    Tpl;

  if (ModeNumber >= This->Mode->MaxMode) {
    return EFI_UNSUPPORTED;
  }

  Tpl = gBS->RaiseTPL(TPL_NOTIFY);
  if (ModeNumber != This->Mode->Mode) {
    Status = ConfigureGopMode(ModeNumber);
    if (EFI_ERROR(Status)) {
      gBS->RestoreTPL(Tpl);
      return Status;
    }
    if (mActiveScale15 && mShadowFb != NULL) {
      ZeroMem(mShadowFb, (UINTN)mScaledWidth * (UINTN)mScaledHeight * sizeof(UINT32));
    }
    FastFillPhysRect(0, 0, mPhysWidth, mPhysHeight, 0);
  }
  gBS->RestoreTPL(Tpl);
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

  if (!RETURN_ERROR(Status) && mActiveScale15 && BltOperation != EfiBltVideoToBltBuffer) {
    if (BltOperation == EfiBltVideoFill && BltBuffer != NULL &&
        (DestinationX & 1U) == 0 && (DestinationY & 1U) == 0 &&
        (Width & 1U) == 0 && (Height & 1U) == 0)
    {
      // Direct 64-bit Write-Combining fill for aligned rectangles (e.g. full-screen clear!)
      UINTN pxStart = (DestinationX >> 1) * 3;
      UINTN pxEnd   = ((DestinationX + Width) >> 1) * 3;
      UINTN pyStart = (DestinationY >> 1) * 3;
      UINTN pyEnd   = ((DestinationY + Height) >> 1) * 3;
      if (pxEnd > mPhysWidth)  pxEnd = mPhysWidth;
      if (pyEnd > mPhysHeight) pyEnd = mPhysHeight;
      UINT32 Color = ((UINT32)BltBuffer->Blue) |
                     ((UINT32)BltBuffer->Green << 8) |
                     ((UINT32)BltBuffer->Red << 16);
      FastFillPhysRect(pxStart, pyStart, pxEnd, pyEnd, Color);
    } else {
      Scale15xRectToPhys(DestinationX, DestinationY, Width, Height);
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

  // Mode 0: Crisp anti-aliased 1.5x (720x1280 -> 1080x1920), Mode 1: Native 1080x1920 @ 0x90000000
  if ((mPhysWidth % 3) == 0 && (mPhysHeight % 3) == 0 && mPhysWidth >= 1080) {
    mScaledWidth  = (mPhysWidth * 2) / 3;
    mScaledHeight = (mPhysHeight * 2) / 3;
    UINTN ShadowSize = (UINTN)mScaledWidth * (UINTN)mScaledHeight * VNBYTES(VIDEO_BPP32);
    mShadowFb = AllocatePages(EFI_SIZE_TO_PAGES(ShadowSize));
    if (mShadowFb != NULL) {
      ZeroMem(mShadowFb, ShadowSize);
      mHasScaleMode = TRUE;
    }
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

  mDisplay.Mode->MaxMode = mHasScaleMode ? 2 : 1;
  Status = ConfigureGopMode(0);
  ASSERT_EFI_ERROR(Status);

  // Clear physical screen to black using fast 64-bit Write-Combining fill
  FastFillPhysRect(0, 0, mPhysWidth, mPhysHeight, 0);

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
      MemoryFence();
    }
  }

  DEBUG((EFI_D_ERROR, "SimpleFbDxe: GOP installed (Modes=%u: Mode0=%ux%u AA1.5x, Mode1=%ux%u Native @ 0x%x WC): %r\n",
         mDisplay.Mode->MaxMode,
         mHasScaleMode ? mScaledWidth : mPhysWidth,
         mHasScaleMode ? mScaledHeight : mPhysHeight,
         mPhysWidth, mPhysHeight, MipiFrameBufferAddr, Status));
  return Status;
}
