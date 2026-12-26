[Defines]
  VENDOR_NAME                    = Xiaomi
  PLATFORM_NAME                  = tissot
  PLATFORM_GUID                  = 7f83b1cb-8a4e-48a2-94f7-3312384a6c2f
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010019
  OUTPUT_DIRECTORY               = Build/$(PLATFORM_NAME)
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = DEBUG|RELEASE
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = Platform/Qualcomm/msm8953/msm8953.fdf
  DEVICE_DXE_FV_COMPONENTS       = Platform/Xiaomi/msm8953/tissot.fdf.inc

!include Platform/Qualcomm/msm8953/msm8953.dsc

[BuildOptions.common]
  GCC:*_*_AARCH64_CC_FLAGS = -DENABLE_SIMPLE_INIT

[PcdsFixedAtBuild.common]
  # Full error/warning/driver-load debug logging without noisy INFO spam
  gEfiMdePkgTokenSpaceGuid.PcdDebugPrintErrorLevel|0x80000042
  gEfiMdePkgTokenSpaceGuid.PcdDebugPropertyMask|0x0F
  gEfiMdeModulePkgTokenSpaceGuid.PcdImageProtectionPolicy|0x00000000
  gEfiMdeModulePkgTokenSpaceGuid.PcdDxeNxMemoryProtectionPolicy|0x00000000

  gQcomTokenSpaceGuid.PcdMipiFrameBufferWidth|1080
  gQcomTokenSpaceGuid.PcdMipiFrameBufferHeight|1920
  gQcomTokenSpaceGuid.PcdMipiFrameBufferVisibleWidth|1080
  gQcomTokenSpaceGuid.PcdMipiFrameBufferVisibleHeight|1920

  # Simple Init (240 DPI matches 720x1280 1.5x-scaled logical GOP so all labels fit cleanly)
  gSimpleInitTokenSpaceGuid.PcdGuiDefaultDPI|240

  gRenegadePkgTokenSpaceGuid.PcdDeviceVendor|"Xiaomi"
  gRenegadePkgTokenSpaceGuid.PcdDeviceProduct|"Mi A1"
  gRenegadePkgTokenSpaceGuid.PcdDeviceCodeName|"tissot"

[PcdsPatchableInModule.common]
  # Full portrait 80x50 console & BIOS Setup Menu (supported natively by both GraphicsConsole & TerminalDxe)
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutColumn|80
  gEfiMdeModulePkgTokenSpaceGuid.PcdConOutRow|50
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutColumn|80
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupConOutRow|50
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoHorizontalResolution|720
  gEfiMdeModulePkgTokenSpaceGuid.PcdVideoVerticalResolution|1280
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoHorizontalResolution|720
  gEfiMdeModulePkgTokenSpaceGuid.PcdSetupVideoVerticalResolution|1280

[LibraryClasses.common]
  # Anti-reboot debug trap: intercept all ResetSystem calls and freeze in Live USB Monitor
  HwResetSystemLib|Silicon/Qualcomm/msm8953/Library/DebugResetSystemLib/DebugResetSystemLib.inf
  ResetSystemLib|Silicon/Qualcomm/msm8953/Library/DebugResetSystemLib/DebugResetSystemLib.inf
  # Route ASSERTs and DXE Exceptions directly to Live USB Debug Monitor (never dead-loop USB)
  DebugLib|Silicon/Qualcomm/msm8953/Library/UsbDebugLibSerialPort/UsbDebugLibSerialPort.inf
  DefaultExceptionHandlerLib|Silicon/Qualcomm/msm8953/Library/UsbDefaultExceptionHandlerLib/UsbDefaultExceptionHandlerLib.inf

[LibraryClasses.common.DXE_RUNTIME_DRIVER]
  HwResetSystemLib|Silicon/Qualcomm/msm8953/Library/DebugResetSystemLib/DebugResetSystemLib.inf
  ResetSystemLib|Silicon/Qualcomm/msm8953/Library/DebugResetSystemLib/DebugResetSystemLib.inf

[Components.common]
  MdeModulePkg/Universal/SerialDxe/SerialDxe.inf
  Silicon/Qualcomm/msm8953/Drivers/Dwc3UsbPollDxe/Dwc3UsbPollDxe.inf
  Silicon/Qualcomm/msm8953/Drivers/TissotButtonsDxe/TissotButtonsDxe.inf
  Silicon/Qualcomm/msm8953/Drivers/Msm8953SdhciDxe/Msm8953SdhciDxe.inf
