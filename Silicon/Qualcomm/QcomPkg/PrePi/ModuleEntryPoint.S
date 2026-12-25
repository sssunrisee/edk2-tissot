#include <Library/PcdLib.h>
#include <AsmMacroIoLibV8.h>
#include <Chipset/AArch64.h>

.text
.align 3

.set CTRL_SPAN_BIT, (1 << 23)

GCC_ASM_IMPORT (CEntryPoint)
GCC_ASM_IMPORT (SecondaryCEntryPoint)
GCC_ASM_IMPORT (PeiExceptionHandler)

GCC_ASM_IMPORT (ArmEnableInstructionCache)
GCC_ASM_IMPORT (ArmEnableDataCache)
GCC_ASM_IMPORT (ArmInvalidateTlb)

GCC_ASM_EXPORT (_ModuleEntryPoint)
GCC_ASM_EXPORT (SecondaryCpuEntry)

.global _StackBase
.global _StackSize

_StackBase:
  .quad FixedPcdGet32(PcdPrePiStackBase)

_StackSize:
  .quad FixedPcdGet32(PcdPrePiStackSize)

_ModuleEntryPoint:
  /* Save DTB pointer passed in x0 by bootloader */
  mov   x10, FixedPcdGet64 (PcdDeviceTreeStore)
  str   x0, [x10]

  /* Disable & pet APCS hardware watchdog (0x0B017000) immediately */
  movz  x7, #0x7000
  movk  x7, #0x0B01, lsl #16
  mov   w8, #0xFFFFFFFF
  str   wzr, [x7, #8]                  /* WDT0_EN = 0 */
  str   w8, [x7, #16]                  /* WDT0_BARK_TIME = max */
  str   w8, [x7, #20]                  /* WDT0_BITE_TIME = max */
  movz  w8, #1
  str   w8, [x7, #4]                   /* WDT0_RST = 1 (pet) */
  dsb   sy

  /* Checkpoint 3: PrePi ASM Entry (Paint 10 rows YELLOW at rows 20-30, 1080px stride=4320) */
  movz  x7, #(4320 * 20) & 0xFFFF
  movk  x7, #(0x90000000 + (4320 * 20)) >> 16, lsl #16
  movz  x8, #0xFFFF
  orr   x8, x8, x8, lsl #32
  movz  x9, #(1080 * 10 / 2)
.Lpaint_yellow:
  str   x8, [x7], #8
  subs  x9, x9, #1
  b.ne  .Lpaint_yellow

  mov   x0, #0
  mov   x1, #0

  /* First ensure all interrupts are disabled */
  bl    ASM_PFX(ArmDisableInterrupts)

  /* Ensure that the MMU and caches are off */
  bl    ASM_PFX(ArmDisableCachesAndMmu)

  /* Invalidate I-Cache */
  bl    ASM_PFX(ArmInvalidateInstructionCache)

  /* Invalidate TLB */
  bl    ASM_PFX(ArmInvalidateTlb)

  mrs   x0, sctlr_el1
  orr   x0, x0, #CTRL_SPAN_BIT
  msr   sctlr_el1, x0

_SetupExceptionVector:
  ldr   x0, =VectorTable
  bl    ArmWriteVBar

  /* Also set VBAR_EL2 if running at EL2 */
  mrs   x0, CurrentEL
  cmp   x0, #(2 << 2)
  b.ne  1f
  ldr   x0, =VectorTable
  msr   vbar_el2, x0
  isb
1:
  mrs   x4, mpidr_el1
  and   x4, x4, #0xFFFF
  lsr   x4, x4, #8
  cbnz  x4, SecondaryCpuEntry

_DonNotTrap_VFP_SIMD:
  mrs   x0, CPACR_EL1
  /* Bit 20 and 21 */
  orr   x0, x0, #0x300000
  msr   CPACR_EL1, x0
  isb   sy

_SetupPrimaryCoreStack:
  ldr   x0, _StackBase     /* Stack base arg0 */
  ldr   x1, _StackSize     /* Stack size arg1 */

  /* Zero Init stack safely with 64-bit integer stores */
  add   x2, x0, x1         /* End of Stack */
  mov   x3, x0             /* Stack Base */

  mov   x4, xzr
  mov   x5, xzr

_ClearStack:
  /* Assumes StackBase is 128-bit aligned, StackSize is a multiple of 16B */
  stp   x4, x5, [x3], #16
  cmp   x3, x2
  b.lt  _ClearStack

  add   sp, x2, xzr        /* Initialize SP */

_EnableCache:
  bl    ArmInvalidateDataCache
  bl    ASM_PFX(ArmEnableInstructionCache)
  /* Do NOT enable D-cache before MMU is configured; ArmConfigureMmu enables MMU+D-cache cleanly */

_PrepareArguments:
  /* Checkpoint 4: Primary Stack Ready & Caches Enabled (Paint 10 rows MAGENTA at rows 30-40) */
  movz  x7, #(4320 * 30) & 0xFFFF
  movk  x7, #(0x90000000 + (4320 * 30)) >> 16, lsl #16
  movz  x8, #0x00FF
  movk  x8, #0x00FF, lsl #16
  orr   x8, x8, x8, lsl #32
  movz  x9, #(1080 * 10 / 2)
.Lpaint_magenta:
  str   x8, [x7], #8
  subs  x9, x9, #1
  b.ne  .Lpaint_magenta

  /* x0 = _StackBase and x1 = _StackSize */
  ldr   x0, _StackBase     /* Stack base arg0 */
  ldr   x1, _StackSize     /* Stack size arg1 */

  bl    CEntryPoint

.align 3
dead:
  movz  x7, #0x7000
  movk  x7, #0x0B01, lsl #16
  movz  w8, #1
  str   wzr, [x7, #8]
  str   w8, [x7, #4]
  b     dead

.balign 2048
VectorTable:
  /* ARM64 Vector Table: 16 vectors, each 0x80 (128) bytes, tagged with vector ID 0..15 */
  /* Current EL with SP0: Sync(0), IRQ(1), FIQ(2), SError(3) */
  movz  x16, #0
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #1
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #2
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #3
  b     _ExceptionHandler
  .space 0x80 - 8
  /* Current EL with SPx: Sync(4), IRQ(5), FIQ(6), SError(7) */
  movz  x16, #4
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #5
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #6
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #7
  b     _ExceptionHandler
  .space 0x80 - 8
  /* Lower EL using AArch64: Sync(8), IRQ(9), FIQ(10), SError(11) */
  movz  x16, #8
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #9
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #10
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #11
  b     _ExceptionHandler
  .space 0x80 - 8
  /* Lower EL using AArch32: Sync(12), IRQ(13), FIQ(14), SError(15) */
  movz  x16, #12
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #13
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #14
  b     _ExceptionHandler
  .space 0x80 - 8
  movz  x16, #15
  b     _ExceptionHandler
  .space 0x80 - 8

.global _ExceptionHandler
.align 3
_ExceptionHandler:
  /* 1. Disable & pet hardware watchdog IMMEDIATELY */
  movz  x7, #0x7000
  movk  x7, #0x0B01, lsl #16           /* 0x0B017000 */
  str   wzr, [x7, #8]                  /* WDT0_EN = 0 (disable) */
  movz  w8, #1
  str   w8, [x7, #4]                   /* WDT0_RST = 1 (pet) */

  /* 1b. Write raw "[EXC]\n" marker directly to ramoops (0x9FF77000) before touching stack */
  movz  x7, #0x7000
  movk  x7, #0x9FF7, lsl #16
  ldr   w8, [x7, #4]                   /* current start */
  movz  w9, #0xFFF0
  movk  w9, #0x0007, lsl #16           /* 0x7FFF0 safety bound */
  cmp   w8, w9
  b.hs  .Lskip_raw_exc
  add   x10, x7, #12
  add   x10, x10, x8
  movz  w11, #'['
  strb  w11, [x10, #0]
  movz  w11, #'E'
  strb  w11, [x10, #1]
  movz  w11, #'X'
  strb  w11, [x10, #2]
  movz  w11, #'C'
  strb  w11, [x10, #3]
  movz  w11, #']'
  strb  w11, [x10, #4]
  movz  w11, #'\n'
  strb  w11, [x10, #5]
  add   w8, w8, #6
  str   w8, [x7, #4]
  ldr   w11, [x7, #8]
  add   w11, w11, #6
  str   w11, [x7, #8]
  dsb   sy
.Lskip_raw_exc:

  /* 2. Capture SP and LR before switching to safe emergency stack */
  mov   x5, sp
  mov   x6, x30

  /* 3. Read exception syndrome/address/PC/SPSR for current EL */
  mrs   x7, CurrentEL
  cmp   x7, #(2 << 2)
  b.eq  .Lexc_el2
  mrs   x1, esr_el1
  mrs   x2, far_el1
  mrs   x3, elr_el1
  mrs   x4, spsr_el1
  b     .Lexc_call_c
.Lexc_el2:
  mrs   x1, esr_el2
  mrs   x2, far_el2
  mrs   x3, elr_el2
  mrs   x4, spsr_el2

.Lexc_call_c:
  mov   x0, x16                        /* arg0 = VectorId (0..15) */

  /* Switch SP to safe emergency stack at top of PrePi stack - 0x400 */
  ldr   x7, _StackBase
  ldr   x8, _StackSize
  add   x7, x7, x8
  sub   x7, x7, #0x400
  and   x7, x7, #~0xF
  mov   sp, x7

  /* Call C handler: PeiExceptionHandler(VectorId, Esr, Far, Elr, Spsr, SavedSp, SavedLr) */
  bl    ASM_PFX(PeiExceptionHandler)

  /* Fallback if C ever returns: paint 20-row RED strip at rows 0-20 and freeze forever */
  movz  x7, #0x0000
  movk  x7, #0x9000, lsl #16
  movz  x8, #0x0000
  movk  x8, #0x00FF, lsl #16
  orr   x8, x8, x8, lsl #32
  movz  x9, #(20 * 1080 / 2)
.Lpaint_red_strip:
  str   x8, [x7], #8
  subs  x9, x9, #1
  b.ne  .Lpaint_red_strip

.Lfreeze_loop:
  movz  x7, #0x7000
  movk  x7, #0x0B01, lsl #16
  str   wzr, [x7, #8]
  movz  w8, #1
  str   w8, [x7, #4]
  b     .Lfreeze_loop

SecondaryCpuEntry:
  /* Keep the incoming index */
  mov   x19, x4

  mov   x5, #0x8
  sub   x4, x5, x4

  ubfiz x2, x4, #15, #8

_SetupSecondaryCoreStack:
  ldr   x3, _StackBase     /* Stack base arg0 */

  add   x2, x3, x2
  sub   x3, x2, #0x8000    /* Stack size arg1 */

  mov   x4, xzr
  mov   x5, xzr

_ClearStackSecondary:
  /* Assumes StackBase is 128-bit aligned, StackSize is a multiple of 16B */
  stp   x4, x5, [x3], #16
  cmp   x3, x2
  b.lt  _ClearStackSecondary

  add   sp, x2, xzr        /* Initialize SP */

  bl    ArmInvalidateDataCache

  /* Enter MpPark spin */
  mov   x0, x19
  bl    SecondaryCEntryPoint

secondarydead:
  wfe
  b     secondarydead
