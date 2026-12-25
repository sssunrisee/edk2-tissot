#ifndef _DWC3_USB_SERIAL_LIB_H_
#define _DWC3_USB_SERIAL_LIB_H_

#include <Base.h>

// Initializes Qualcomm MSM8953 DWC3 USB 2.0 High-Speed CDC-ACM Virtual COM Port
// using fixed non-cacheable shared DMA memory at 0x9FE70000 so the live USB
// console persists seamlessly across PrePi -> MMU -> DXE Core -> DXE Drivers.
BOOLEAN
EFIAPI
Dwc3UsbSerialInit (
  VOID
  );

// Polls DWC3 event buffer (handles EP0 enumeration, Bulk OUT RX, Bulk IN TX).
VOID
EFIAPI
Dwc3UsbSerialPoll (
  VOID
  );

// Writes bytes to the live USB CDC-ACM Virtual COM Port (non-blocking if host not connected).
UINTN
EFIAPI
Dwc3UsbSerialWrite (
  IN CONST UINT8  *Buffer,
  IN UINTN        NumberOfBytes
  );

// Reads available bytes received from PC over USB CDC-ACM.
UINTN
EFIAPI
Dwc3UsbSerialRead (
  OUT UINT8  *Buffer,
  IN  UINTN  NumberOfBytes
  );

// Returns TRUE if at least one byte is waiting in the RX ring buffer.
BOOLEAN
EFIAPI
Dwc3UsbSerialRxAvailable (
  VOID
  );

// Returns TRUE if USB host has enumerated & configured the CDC-ACM device.
BOOLEAN
EFIAPI
Dwc3UsbSerialIsReady (
  VOID
  );

// Peeks RX ring for Ctrl+] (0x1D) live debug break hotkey; consumes it and returns TRUE if found.
BOOLEAN
EFIAPI
Dwc3UsbSerialConsumeBreak (
  VOID
  );

// Interactive live USB debug monitor (accepts commands: help, regs, md, mw, log, go, reboot).
// If AllowContinue is TRUE, typing 'go' returns; otherwise stays halted safely (no auto-reboot).
VOID
EFIAPI
Dwc3UsbDebugMonitor (
  IN CONST CHAR8  *Banner,
  IN BOOLEAN      AllowContinue
  );

#endif /* _DWC3_USB_SERIAL_LIB_H_ */
