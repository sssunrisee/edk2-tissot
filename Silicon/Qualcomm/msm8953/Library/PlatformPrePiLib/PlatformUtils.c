#include <Library/PcdLib.h>
#include <Library/ArmLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/HobLib.h>
#include <Library/SerialPortLib.h>
#include <Library/PrintLib.h>
#include <Library/BaseLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/PlatformPrePiLib.h>
#include <Library/CacheMaintenanceLib.h>

#include "PlatformUtils.h"

#define MDP_BASE                        0x01A00000
#define MDP_CTL_0_BASE                  0x01A02000
#define CTL_START                       0x00
#define CTL_FLUSH                       0x18

// MSM8953 safe pipes: VIG_0, RGB_0, DMA_0
#define MDP_VP_0_VIG_0_BASE             0x01A05000
#define MDP_VP_0_RGB_0_BASE             0x01A15000
#define MDP_VP_0_DMA_0_BASE             0x01A25000

#define PIPE_SSPP_SRC_SIZE              0x00
#define PIPE_SSPP_SRC_IMG_SIZE          0x04
#define PIPE_SSPP_SRC_XY                0x08
#define PIPE_SSPP_SRC_OUT_SIZE          0x0C
#define PIPE_SSPP_OUT_XY                0x10
#define PIPE_SSPP_SRC0_ADDR             0x14
#define PIPE_SSPP_SRC_YSTRIDE           0x24
#define PIPE_SSPP_SRC_FORMAT            0x30
#define PIPE_SSPP_SRC_UNPACK_PATTERN    0x34

#define FBCON_SHARED_MAGIC              0x544953534F54434FULL

typedef struct {
  volatile UINT64  Magic;
  volatile INTN    X;
  volatile INTN    Y;
  volatile UINT32  Flags;
  volatile UINT32  Reserved;
} FBCON_SHARED_STATE;

STATIC CONST UINT32 mMdpPipes[] = {
  MDP_VP_0_RGB_0_BASE,
  MDP_VP_0_VIG_0_BASE,
  MDP_VP_0_DMA_0_BASE,
};

STATIC UINT32 mOrigPipeAddr[3];
STATIC UINT32 mOrigPipeFmt[3];
STATIC UINT32 mOrigPipeStride[3];
STATIC UINT32 mOrigPipeSize[3];

STATIC VOID ConfigureDisplayHardware(VOID)
{
  UINT32 FbBase  = FixedPcdGet32(PcdMipiFrameBufferAddress); // 0x90000000
  UINT32 Width   = FixedPcdGet32(PcdMipiFrameBufferWidth);   // 1080
  UINT32 Height  = FixedPcdGet32(PcdMipiFrameBufferHeight);  // 1920
  UINT32 Stride  = Width * 4;                                // 4320 bytes
  UINT32 ImgSize = (Height << 16) | Width;

  // Reconfigure any active pipe discovered from previous bootloader
  for (UINTN i = 0; i < ARRAY_SIZE(mMdpPipes); i++) {
    UINT32 PipeBase    = mMdpPipes[i];
    UINT32 CurrentAddr = MmioRead32(PipeBase + PIPE_SSPP_SRC0_ADDR);
    mOrigPipeAddr[i]   = CurrentAddr;
    mOrigPipeFmt[i]    = MmioRead32(PipeBase + PIPE_SSPP_SRC_FORMAT);
    mOrigPipeStride[i] = MmioRead32(PipeBase + PIPE_SSPP_SRC_YSTRIDE);
    mOrigPipeSize[i]   = MmioRead32(PipeBase + PIPE_SSPP_SRC_SIZE);

    if (CurrentAddr != 0) {
      MmioWrite32(PipeBase + PIPE_SSPP_SRC0_ADDR, FbBase);
      MmioWrite32(PipeBase + PIPE_SSPP_SRC_FORMAT, 0x000236FF);          // 32bpp XRGB8888
      MmioWrite32(PipeBase + PIPE_SSPP_SRC_UNPACK_PATTERN, 0x03020001);  // XRGB/BGRX
      MmioWrite32(PipeBase + PIPE_SSPP_SRC_YSTRIDE, Stride);
      MmioWrite32(PipeBase + PIPE_SSPP_SRC_IMG_SIZE, ImgSize);
      MmioWrite32(PipeBase + PIPE_SSPP_SRC_SIZE, ImgSize);
      MmioWrite32(PipeBase + PIPE_SSPP_SRC_OUT_SIZE, ImgSize);
    }
  }

  // Flush pipe shadow registers (Bit 0=VIG0, Bit 3=CTL, Bit 6=RGB0, Bit 11=DMA0, Bit 13=INTF, Bit 17=LM0)
  MmioWrite32(MDP_CTL_0_BASE + CTL_FLUSH, 0x00022849);
}

VOID ClearScreenBlack(VOID)
{
  UINT32           FbBase = FixedPcdGet32(PcdMipiFrameBufferAddress);
  UINT32           Width  = FixedPcdGet32(PcdMipiFrameBufferWidth);
  UINT32           Height = FixedPcdGet32(PcdMipiFrameBufferHeight);
  volatile UINT64 *p      = (volatile UINT64 *)(UINTN)FbBase;
  UINTN            Count  = (Width * Height * 4) / sizeof(UINT64);

  for (UINTN i = 0; i < Count; i++) {
    p[i] = 0;
  }
  WriteBackInvalidateDataCacheRange((VOID *)(UINTN)FbBase, Width * Height * 4);
}

VOID EarlyPaintCheckpoint(UINTN StartRow, UINTN NumRows, UINT32 Color)
{
  UINT32           Width  = FixedPcdGet32(PcdMipiFrameBufferWidth);
  UINT32           Height = FixedPcdGet32(PcdMipiFrameBufferHeight);
  volatile UINT32 *pFb    = (volatile UINT32 *)(UINTN)FixedPcdGet32(PcdMipiFrameBufferAddress);

  MmioWrite32(APCS_WDOG_CTL_REG, 0);
  MmioWrite32(APCS_WDOG_BARK_VAL_REG, 0xFFFFFFFF);
  MmioWrite32(APCS_WDOG_BITE_VAL_REG, 0xFFFFFFFF);
  MmioWrite32(APCS_WDOG_RST_REG, 1);

  if (StartRow >= Height) {
    return;
  }
  if (StartRow + NumRows > Height) {
    NumRows = Height - StartRow;
  }

  for (UINTN row = StartRow; row < StartRow + NumRows; row++) {
    for (UINTN col = 0; col < Width; col++) {
      pFb[row * Width + col] = Color;
    }
  }
  WriteBackInvalidateDataCacheRange((VOID *)((UINTN)pFb + StartRow * Width * 4), NumRows * Width * 4);
}

VOID InitializeSharedUartBuffers(VOID)
{
  FBCON_SHARED_STATE *Shared = (FBCON_SHARED_STATE *)(UINTN)(
      FixedPcdGet32(PcdMipiFrameBufferAddress) +
      (FixedPcdGet32(PcdMipiFrameBufferWidth) *
       FixedPcdGet32(PcdMipiFrameBufferHeight) *
       (FixedPcdGet32(PcdMipiFrameBufferPixelBpp) / 8)));

  Shared->Magic    = FBCON_SHARED_MAGIC;
  Shared->X        = 0;
  Shared->Y        = 2;
  Shared->Flags    = 0;
  Shared->Reserved = 0;
  WriteBackInvalidateDataCacheRange((VOID *)Shared, sizeof(*Shared));
}

VOID UartInit(VOID)
{
  InitializeSharedUartBuffers();
  SerialPortInitialize();

  DEBUG((EFI_D_ERROR, "\n========================================\n"));
  DEBUG((EFI_D_ERROR, "Renegade Project edk2-msm (AArch64)\n"));
  DEBUG((EFI_D_ERROR, "Xiaomi Mi A1 (tissot / MSM8953) FULL-DEBUG [%a %a]\n", __TIME__, __DATE__));
  DEBUG((EFI_D_ERROR, "FB: 0x%x (%ux%u @ %ubpp) Ramoops: 0x9FF77000\n",
         FixedPcdGet32(PcdMipiFrameBufferAddress),
         FixedPcdGet32(PcdMipiFrameBufferWidth),
         FixedPcdGet32(PcdMipiFrameBufferHeight),
         FixedPcdGet32(PcdMipiFrameBufferPixelBpp)));
  DEBUG((EFI_D_ERROR, "MDP5 Orig RGB0: addr=0x%x fmt=0x%x str=%u sz=0x%x\n",
         mOrigPipeAddr[0], mOrigPipeFmt[0], mOrigPipeStride[0], mOrigPipeSize[0]));
  DEBUG((EFI_D_ERROR, "MDP5 Orig VIG0: addr=0x%x fmt=0x%x str=%u sz=0x%x\n",
         mOrigPipeAddr[1], mOrigPipeFmt[1], mOrigPipeStride[1], mOrigPipeSize[1]));
  DEBUG((EFI_D_ERROR, "MDP5 Orig DMA0: addr=0x%x fmt=0x%x str=%u sz=0x%x\n",
         mOrigPipeAddr[2], mOrigPipeFmt[2], mOrigPipeStride[2], mOrigPipeSize[2]));
  DEBUG((EFI_D_ERROR, "========================================\n"));
}

VOID SetWatchdogState(BOOLEAN Enable)
{
  MmioWrite32(APCS_WDOG_CTL_REG, Enable ? 1 : 0);
}

VOID PlatformInitialize()
{
  // 1. Disable and pet APCS hardware watchdog (0x0B017000)
  SetWatchdogState(FALSE);
  MmioWrite32(APCS_WDOG_BARK_VAL_REG, 0xFFFFFFFF);
  MmioWrite32(APCS_WDOG_BITE_VAL_REG, 0xFFFFFFFF);
  MmioWrite32(APCS_WDOG_RST_REG, 1);
  MemoryFence();

  // 2. Reconfigure active MDP5 pipe(s) to 32bpp XRGB8888
  ConfigureDisplayHardware();

  // 3. Clear console area
  ClearScreenBlack();

  // 4. Status indicator: thin rows 0-8 green (PrePi live)
  EarlyPaintCheckpoint(0, 8, 0x0000FF00);

  // 5. Initialize shared framebuffer + ramoops console
  UartInit();
}
