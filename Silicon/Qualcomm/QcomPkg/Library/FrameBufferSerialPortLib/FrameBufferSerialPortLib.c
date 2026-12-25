#include <PiDxe.h>

#include <Library/ArmLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/CacheMaintenanceLib.h>
#include <Library/Dwc3UsbSerialLib.h>
#include <Library/HobLib.h>
#include <Library/SerialPortLib.h>
#include <Library/TimerLib.h>

#include <Resources/FbColor.h>
#include <Resources/font5x12.h>

#include "Library/FrameBufferSerialPortLib.h"

#define APCS_WDOG_RST_REG       0x0B017004ULL
#define APCS_WDOG_EN_REG        0x0B017008ULL
#define APCS_WDOG_BARK_VAL_REG  0x0B017010ULL
#define APCS_WDOG_BITE_VAL_REG  0x0B017014ULL

// Linux ramoops console-ramoops-0 on Xiaomi Mi A1 (0x9FF77000, 512 KB, ecc=0)
#define RAMOOPS_CONSOLE_BASE    0x9FF77000ULL
#define RAMOOPS_CONSOLE_SIZE    0x00080000UL
#define RAMOOPS_HEADER_SIZE     12UL
#define RAMOOPS_DATA_MAX        (RAMOOPS_CONSOLE_SIZE - RAMOOPS_HEADER_SIZE)
#define PERSISTENT_RAM_SIG      0x43474244U /* "DBGC" */

#define FBCON_SHARED_MAGIC      0x544953534F54434FULL /* "TISSOTCO" */

typedef struct {
  volatile UINT32  Sig;
  volatile UINT32  Start;
  volatile UINT32  Size;
  volatile UINT8   Data[1];
} RAMOOPS_CONSOLE_BUFFER;

typedef struct {
  volatile UINT64  Magic;
  volatile INTN    X;
  volatile INTN    Y;
  volatile UINT32  Flags;
  volatile UINT32  Reserved;
} FBCON_SHARED_STATE;

FBCON_POSITION m_Position;
FBCON_POSITION m_MaxPosition;
FBCON_COLOR    m_Color;
BOOLEAN        m_Initialized = FALSE;

UINTN gWidth  = FixedPcdGet32(PcdMipiFrameBufferWidth);
UINTN gHeight = FixedPcdGet32(PcdMipiFrameBufferHeight);
UINTN gBpp    = FixedPcdGet32(PcdMipiFrameBufferPixelBpp);
UINTN delay   = FixedPcdGet32(PcdMipiFrameBufferDelay);

STATIC inline VOID PetAndDisableWatchdog(VOID)
{
  *(volatile UINT32 *)(UINTN)APCS_WDOG_EN_REG       = 0;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_BARK_VAL_REG = 0xFFFFFFFF;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_BITE_VAL_REG = 0xFFFFFFFF;
  *(volatile UINT32 *)(UINTN)APCS_WDOG_RST_REG      = 1;
  MemoryFence();
}

STATIC VOID SafeDelayMs(UINTN Milliseconds)
{
  UINTN Count = Milliseconds / 50;
  if (Count == 0) {
    PetAndDisableWatchdog();
    MicroSecondDelay(Milliseconds * 1000);
    return;
  }
  for (UINTN i = 0; i < Count; i++) {
    PetAndDisableWatchdog();
    MicroSecondDelay(50000);
  }
}

STATIC VOID RamoopsAppend(IN CONST UINT8 *Buffer, IN UINTN NumberOfBytes)
{
  RAMOOPS_CONSOLE_BUFFER *Ram = (RAMOOPS_CONSOLE_BUFFER *)(UINTN)RAMOOPS_CONSOLE_BASE;
  UINT32 Start;
  UINT32 Size;
  UINT32 FirstStart;
  UINTN  Idx;

  if (Buffer == NULL || NumberOfBytes == 0) {
    return;
  }

  if (Ram->Sig != PERSISTENT_RAM_SIG ||
      Ram->Start >= RAMOOPS_DATA_MAX ||
      Ram->Size > RAMOOPS_DATA_MAX)
  {
    Ram->Sig   = PERSISTENT_RAM_SIG;
    Ram->Start = 0;
    Ram->Size  = 0;
  }

  Start      = Ram->Start;
  Size       = Ram->Size;
  FirstStart = Start;

  for (Idx = 0; Idx < NumberOfBytes; Idx++) {
    Ram->Data[Start] = Buffer[Idx];
    Start++;
    if (Start >= RAMOOPS_DATA_MAX) {
      Start = 0;
    }
    if (Size < RAMOOPS_DATA_MAX) {
      Size++;
    }
  }

  Ram->Start = Start;
  Ram->Size  = Size;
  MemoryFence();

  // Flush header and written region so logs persist across hard reset/power-cycle
  WriteBackDataCacheRange((VOID *)(UINTN)RAMOOPS_CONSOLE_BASE, 64);
  if (FirstStart + NumberOfBytes <= RAMOOPS_DATA_MAX) {
    WriteBackDataCacheRange(
      (VOID *)(UINTN)(RAMOOPS_CONSOLE_BASE + RAMOOPS_HEADER_SIZE + FirstStart),
      NumberOfBytes
    );
  } else {
    WriteBackDataCacheRange(
      (VOID *)(UINTN)(RAMOOPS_CONSOLE_BASE + RAMOOPS_HEADER_SIZE + FirstStart),
      RAMOOPS_DATA_MAX - FirstStart
    );
    WriteBackDataCacheRange(
      (VOID *)(UINTN)(RAMOOPS_CONSOLE_BASE + RAMOOPS_HEADER_SIZE),
      Start
    );
  }
}

// Module-used internal routines
void FbConPutCharWithFactor(char c, int type, unsigned scale_factor);

void FbConDrawglyph(
    char *pixels, unsigned stride, unsigned bpp, unsigned *glyph,
    unsigned scale_factor);

void FbConReset(void);
void FbConScrollUp(void);
void FbConFlush(void);

STATIC inline FBCON_SHARED_STATE* GetSharedState(VOID)
{
  return (FBCON_SHARED_STATE *)(UINTN)(
      FixedPcdGet32(PcdMipiFrameBufferAddress) +
      (FixedPcdGet32(PcdMipiFrameBufferWidth) *
       FixedPcdGet32(PcdMipiFrameBufferHeight) *
       (FixedPcdGet32(PcdMipiFrameBufferPixelBpp) / 8)));
}

STATIC VOID SyncFromShared(VOID)
{
  FBCON_SHARED_STATE *Shared = GetSharedState();
  INTN MaxCols = (INTN)(m_MaxPosition.x / SCALE_FACTOR);
  INTN MaxRows = (INTN)(m_MaxPosition.y - SCALE_FACTOR);

  if (Shared->Magic == FBCON_SHARED_MAGIC &&
      Shared->X >= 0 && Shared->X < MaxCols &&
      Shared->Y >= 0 && Shared->Y < MaxRows)
  {
    m_Position.x = Shared->X;
    m_Position.y = Shared->Y;
  } else {
    Shared->Magic    = FBCON_SHARED_MAGIC;
    Shared->X        = 0;
    Shared->Y        = 2; // Start below thin top status bar
    Shared->Flags    = 0;
    Shared->Reserved = 0;
    m_Position.x     = 0;
    m_Position.y     = 2;
    WriteBackDataCacheRange((VOID *)Shared, sizeof(*Shared));
  }
}

STATIC VOID SyncToShared(VOID)
{
  FBCON_SHARED_STATE *Shared = GetSharedState();
  Shared->Magic = FBCON_SHARED_MAGIC;
  Shared->X     = m_Position.x;
  Shared->Y     = m_Position.y;
  WriteBackDataCacheRange((VOID *)Shared, sizeof(*Shared));
}

RETURN_STATUS
EFIAPI
SerialPortInitialize(VOID)
{
  BOOLEAN InterruptState;

  if (m_Initialized)
    return RETURN_SUCCESS;

  InterruptState = ArmGetInterruptState();
  ArmDisableInterrupts();

  FbConReset();
  Dwc3UsbSerialInit();
  m_Initialized = TRUE;

  if (InterruptState)
    ArmEnableInterrupts();
  return RETURN_SUCCESS;
}

void ResetFb(void)
{
  UINT32 *Pixels = (UINT32 *)(UINTN)FixedPcdGet32(PcdMipiFrameBufferAddress);
  UINTN   Total  = gWidth * gHeight;

  for (UINTN i = 0; i < Total; i++) {
    Pixels[i] = FB_BGRA8888_BLACK;
  }
}

void FbConReset(void)
{
  // Calc max position.
  m_MaxPosition.x = gWidth / (FONT_WIDTH + 1);
  m_MaxPosition.y = (gHeight - 1) / FONT_HEIGHT;

  SyncFromShared();

  // Reset color.
  m_Color.Foreground = FB_BGRA8888_WHITE;
  m_Color.Background = FB_BGRA8888_BLACK;
}

void FbConPutCharWithFactor(char c, int type, unsigned scale_factor)
{
  char *Pixels;
  INTN  MaxCols = (INTN)(m_MaxPosition.x / scale_factor);
  INTN  MaxRows = (INTN)(m_MaxPosition.y - scale_factor);

  if (!m_Initialized)
    SerialPortInitialize();

  if ((unsigned char)c > 127)
    return;

  if ((unsigned char)c < 32) {
    if (c == '\n') {
      goto newline;
    }
    else if (c == '\r') {
      m_Position.x = 0;
      SyncToShared();
      return;
    }
    else {
      return;
    }
  }

  // Clamp coordinates strictly inside screen bounds
  if (m_Position.x < 0 || m_Position.x >= MaxCols) {
    m_Position.x = 0;
  }
  if (m_Position.y < 0 || m_Position.y >= MaxRows) {
    m_Position.y = 2;
  }

  Pixels = (char *)(UINTN)FixedPcdGet32(PcdMipiFrameBufferAddress);
  Pixels += m_Position.y * ((gBpp / 8) * FONT_HEIGHT * gWidth);
  Pixels += m_Position.x * scale_factor * ((gBpp / 8) * (FONT_WIDTH + 1));

  FbConDrawglyph(
      Pixels, (unsigned)gWidth, (unsigned)(gBpp / 8), font5x12 + (c - 32) * 2,
      scale_factor);

  m_Position.x++;
  SyncToShared();

  if (m_Position.x >= MaxCols)
    goto newline;

  return;

newline:
  PetAndDisableWatchdog();

  m_Position.y += scale_factor;
  m_Position.x = 0;

  if (m_Position.y >= MaxRows) {
    // Brief pause on page wrap so full screen is readable, then wrap cleanly
    FbConFlush();
    SafeDelayMs(150);
    m_Position.x = 0;
    m_Position.y = 2;
    SyncToShared();
    ResetFb();
    FbConFlush();
    return;
  }
  else {
    SyncToShared();
    Pixels = (char *)(UINTN)FixedPcdGet32(PcdMipiFrameBufferAddress);
    Pixels += m_Position.y * ((gBpp / 8) * FONT_HEIGHT * gWidth);
    ZeroMem(Pixels, ((gBpp / 8) * FONT_HEIGHT * gWidth) * scale_factor);
    WriteBackInvalidateDataCacheRange(
        Pixels, ((gBpp / 8) * FONT_HEIGHT * gWidth) * scale_factor);
  }
}

void FbConDrawglyph(
    char *pixels, unsigned stride, unsigned bpp, unsigned *glyph,
    unsigned scale_factor)
{
  char *       bg_pixels = pixels;
  unsigned     x, y, i, j, k;
  unsigned     data, temp;
  unsigned int fg_color = (unsigned int)m_Color.Foreground;
  unsigned int bg_color = (unsigned int)m_Color.Background;
  stride -= FONT_WIDTH * scale_factor;

  for (y = 0; y < FONT_HEIGHT / 2; ++y) {
    for (i = 0; i < scale_factor; i++) {
      for (x = 0; x < FONT_WIDTH; ++x) {
        for (j = 0; j < scale_factor; j++) {
          bg_color = (unsigned int)m_Color.Background;
          for (k = 0; k < bpp; k++) {
            *bg_pixels = (unsigned char)bg_color;
            bg_color   = bg_color >> 8;
            bg_pixels++;
          }
        }
      }
      bg_pixels += (stride * bpp);
    }
  }

  for (y = 0; y < FONT_HEIGHT / 2; ++y) {
    for (i = 0; i < scale_factor; i++) {
      for (x = 0; x < FONT_WIDTH; ++x) {
        for (j = 0; j < scale_factor; j++) {
          bg_color = (unsigned int)m_Color.Background;
          for (k = 0; k < bpp; k++) {
            *bg_pixels = (unsigned char)bg_color;
            bg_color   = bg_color >> 8;
            bg_pixels++;
          }
        }
      }
      bg_pixels += (stride * bpp);
    }
  }

  data = glyph[0];
  for (y = 0; y < FONT_HEIGHT / 2; ++y) {
    temp = data;
    for (i = 0; i < scale_factor; i++) {
      data = temp;
      for (x = 0; x < FONT_WIDTH; ++x) {
        if (data & 1) {
          for (j = 0; j < scale_factor; j++) {
            fg_color = (unsigned int)m_Color.Foreground;
            for (k = 0; k < bpp; k++) {
              *pixels  = (unsigned char)fg_color;
              fg_color = fg_color >> 8;
              pixels++;
            }
          }
        }
        else {
          for (j = 0; j < scale_factor; j++) {
            pixels = pixels + bpp;
          }
        }
        data >>= 1;
      }
      pixels += (stride * bpp);
    }
  }

  data = glyph[1];
  for (y = 0; y < FONT_HEIGHT / 2; ++y) {
    temp = data;
    for (i = 0; i < scale_factor; i++) {
      data = temp;
      for (x = 0; x < FONT_WIDTH; ++x) {
        if (data & 1) {
          for (j = 0; j < scale_factor; j++) {
            fg_color = (unsigned int)m_Color.Foreground;
            for (k = 0; k < bpp; k++) {
              *pixels  = (unsigned char)fg_color;
              fg_color = fg_color >> 8;
              pixels++;
            }
          }
        }
        else {
          for (j = 0; j < scale_factor; j++) {
            pixels = pixels + bpp;
          }
        }
        data >>= 1;
      }
      pixels += (stride * bpp);
    }
  }
}

void FbConScrollUp(void)
{
  UINT32 *dst   = (UINT32 *)(UINTN)FixedPcdGet32(PcdMipiFrameBufferAddress);
  UINT32 *src   = dst + (gWidth * FONT_HEIGHT);
  UINTN   count = gWidth * (gHeight - FONT_HEIGHT);

  while (count--) {
    *dst++ = *src++;
  }

  count = gWidth * FONT_HEIGHT;
  while (count--) {
    *dst++ = (UINT32)m_Color.Background;
  }

  FbConFlush();
}

void FbConFlush(void)
{
  WriteBackInvalidateDataCacheRange(
      (VOID *)(UINTN)FixedPcdGet32(PcdMipiFrameBufferAddress),
      (gWidth * gHeight * (gBpp / 8)));
}

UINTN
EFIAPI
SerialPortWrite(IN UINT8 *Buffer, IN UINTN NumberOfBytes)
{
  UINT8 *CONST Final = &Buffer[NumberOfBytes];
  BOOLEAN      InterruptState;
  INTN         start_y;
  INTN         end_y;

  if (Buffer == NULL || NumberOfBytes == 0) {
    return 0;
  }

  if (!m_Initialized)
    SerialPortInitialize();

  InterruptState = ArmGetInterruptState();
  ArmDisableInterrupts();

  // Keep APCS watchdog disabled and petted
  PetAndDisableWatchdog();

  // Always mirror every byte into persistent ramoops console (0x9FF77000) and live USB CDC-ACM
  RamoopsAppend(Buffer, NumberOfBytes);
  Dwc3UsbSerialWrite(Buffer, NumberOfBytes);

  // Once SimpleFbDxe installs GOP (Flags bit 0 = 1), let GOP own the screen cleanly
  // while all debug & UEFI Shell serial traffic continues streaming over USB + ramoops.
  if (GetSharedState()->Magic == FBCON_SHARED_MAGIC && (GetSharedState()->Flags & 1U) != 0) {
    if (InterruptState)
      ArmEnableInterrupts();
    return NumberOfBytes;
  }

  // Always resync shared cursor so multiple DXE modules never overwrite each other
  SyncFromShared();

  start_y = m_Position.y;
  while (Buffer < Final) {
    FbConPutCharWithFactor((char)*Buffer++, FBCON_COMMON_MSG, SCALE_FACTOR);
  }

  end_y = m_Position.y;
  if (start_y <= end_y) {
    char *p = (char *)(UINTN)FixedPcdGet32(PcdMipiFrameBufferAddress);
    p += start_y * ((gBpp / 8) * FONT_HEIGHT * gWidth);
    UINTN flush_size = (UINTN)(end_y - start_y + SCALE_FACTOR) * ((gBpp / 8) * FONT_HEIGHT * gWidth);
    WriteBackInvalidateDataCacheRange(p, flush_size);
  } else {
    FbConFlush();
  }

  if (InterruptState)
    ArmEnableInterrupts();
  return NumberOfBytes;
}

UINTN
EFIAPI
SerialPortWriteCritical(IN UINT8 *Buffer, IN UINTN NumberOfBytes)
{
  UINT8 *CONST Final             = &Buffer[NumberOfBytes];
  UINTN        CurrentForeground = m_Color.Foreground;
  BOOLEAN      InterruptState;
  INTN         start_y;
  INTN         end_y;

  if (Buffer == NULL || NumberOfBytes == 0) {
    return 0;
  }

  if (!m_Initialized)
    SerialPortInitialize();

  InterruptState = ArmGetInterruptState();
  ArmDisableInterrupts();

  PetAndDisableWatchdog();
  RamoopsAppend(Buffer, NumberOfBytes);
  Dwc3UsbSerialWrite(Buffer, NumberOfBytes);
  SyncFromShared();

  m_Color.Foreground = FB_BGRA8888_YELLOW;

  start_y = m_Position.y;
  while (Buffer < Final) {
    FbConPutCharWithFactor((char)*Buffer++, FBCON_COMMON_MSG, SCALE_FACTOR);
  }

  end_y = m_Position.y;
  if (start_y <= end_y) {
    char *p = (char *)(UINTN)FixedPcdGet32(PcdMipiFrameBufferAddress);
    p += start_y * ((gBpp / 8) * FONT_HEIGHT * gWidth);
    UINTN flush_size = (UINTN)(end_y - start_y + SCALE_FACTOR) * ((gBpp / 8) * FONT_HEIGHT * gWidth);
    WriteBackInvalidateDataCacheRange(p, flush_size);
  } else {
    FbConFlush();
  }

  m_Color.Foreground = CurrentForeground;

  if (InterruptState)
    ArmEnableInterrupts();
  return NumberOfBytes;
}

UINTN
EFIAPI
SerialPortRead(OUT UINT8 *Buffer, IN UINTN NumberOfBytes)
{
  return Dwc3UsbSerialRead(Buffer, NumberOfBytes);
}

BOOLEAN
EFIAPI
SerialPortPoll(VOID)
{
  return Dwc3UsbSerialRxAvailable();
}

RETURN_STATUS
EFIAPI
SerialPortSetControl(IN UINT32 Control) { return RETURN_UNSUPPORTED; }

RETURN_STATUS
EFIAPI
SerialPortGetControl(OUT UINT32 *Control) { return RETURN_UNSUPPORTED; }

RETURN_STATUS
EFIAPI
SerialPortSetAttributes(
    IN OUT UINT64 *BaudRate, IN OUT UINT32 *ReceiveFifoDepth,
    IN OUT UINT32 *Timeout, IN OUT EFI_PARITY_TYPE *Parity,
    IN OUT UINT8 *DataBits, IN OUT EFI_STOP_BITS_TYPE *StopBits)
{
  return RETURN_UNSUPPORTED;
}

UINTN SerialPortFlush(VOID) { return 0; }

VOID EnableSynchronousSerialPortIO(VOID)
{
  // Already synchronous
}
