_Head:
	/* Set _Entry address */
	adr	x1, _Payload

	/* Jump to the real code */
	b	_Start

	/* Fake Linux kernel header */

_StackBase0:
	/* Text Offset (512KB - required by Qualcomm MSM8953 aboot ARM64 loader) */
	.quad 0x00080000

_StackSize0:
	/* Image Size (UEFI_SIZE + 1MB headroom so aboot relocates ramdisk/tags cleanly) */
	.quad (UEFI_SIZE + 0x00100000)

	/* Flags (4KB pages, anywhere in RAM) */
	.quad 0x0000000A

	/* Reserved */
	.quad 0

	/* Reserved */
	.quad 0

	/* Reserved */
	.quad 0

	/* ARM64 Magic */
	.ascii "ARM\x64"

	/* Reserved */
	.long 0

	.ascii "EDK2-MSM"

_StackBase:
	/* Text Offset */
	.quad UEFI_BASE

_StackSize:
	/* Image Size */
	.quad UEFI_SIZE

_Start:
	/* 0. Immediately disable & pet APCS hardware watchdog (0x0B017000) */
	movz	x7, #0x7000
	movk	x7, #0x0B01, lsl #16
	mov	w8, #0xFFFFFFFF
	str	wzr, [x7, #8]		/* WDT0_EN = 0 */
	str	w8, [x7, #16]		/* WDT0_BARK_TIME = max */
	str	w8, [x7, #20]		/* WDT0_BITE_TIME = max */
	movz	w8, #1
	str	w8, [x7, #4]		/* WDT0_RST = 1 (pet) */
	dsb	sy

	/* 1. Initialize ramoops console-ramoops-0 at 0x9FF77000 (sig=0x43474244 "DBGC") */
	movz	x7, #0x7000
	movk	x7, #0x9FF7, lsl #16
	movz	w8, #0x4244
	movk	w8, #0x4347, lsl #16
	str	w8, [x7, #0]		/* sig = PERSISTENT_RAM_SIG */
	str	wzr, [x7, #4]		/* start = 0 */
	str	wzr, [x7, #8]		/* size = 0 */

	/* Write "[BOOTSHIM] Entry\n" (17 bytes) into ramoops */
	adr	x9, _MsgEntry
	add	x10, x7, #12
	movz	w11, #17
	movz	w12, #0
.Llog_entry:
	ldrb	w8, [x9, x12]
	strb	w8, [x10, x12]
	add	w12, w12, #1
	cmp	w12, w11
	b.lt	.Llog_entry
	str	w11, [x7, #4]		/* start = 17 */
	str	w11, [x7, #8]		/* size = 17 */
	dsb	sy

	/* 2. Save aboot's FDT pointer (x0) into PcdDeviceTreeStore (0x83300000) */
	movz	x7, #0x0000
	movk	x7, #0x8330, lsl #16
	str	x0, [x7]
	dsb	sy

	/* 2b. Zero shared console state at 0x907E9000 (1080x1920x4) and 0x9042C000 (720x1520x4) */
	movz	x7, #0x9000
	movk	x7, #0x907E, lsl #16
	stp	xzr, xzr, [x7, #0]
	stp	xzr, xzr, [x7, #16]
	movz	x7, #0xC000
	movk	x7, #0x9042, lsl #16
	stp	xzr, xzr, [x7, #0]

	/* 3. Checkpoint 1: BootShim Entry (Paint 10 rows BLUE at rows 0-10, 1080px stride=4320) */
	movz	x7, #0x0000
	movk	x7, #0x9000, lsl #16
	movz	x8, #0x00FF
	orr	x8, x8, x8, lsl #32
	movz	x9, #(1080 * 10 / 2)
.Lpaint_blue:
	str	x8, [x7], #8
	subs	x9, x9, #1
	b.ne	.Lpaint_blue

	/* 4. Relocate UEFI FD to UEFI_BASE (preserve x0 = DTB!) */
	mov	x4, x1
	ldr	x5, _StackBase
	cmp	x4, x5
	b.eq	_Entry
	ldr	x6, _StackSize
	movz	x7, #0x7000
	movk	x7, #0x0B01, lsl #16
	movz	w8, #1

_CopyLoop:
	ldp	x2, x3, [x4], #16
	stp	x2, x3, [x5], #16
	subs	x6, x6, #16
	tst	x6, #0xFFFF
	b.ne	.Lskip_pet
	str	wzr, [x7, #8]		/* WDT0_EN = 0 */
	str	w8, [x7, #4]		/* WDT0_RST = 1 (pet) */
.Lskip_pet:
	cbnz	x6, _CopyLoop
	ldr	x5, _StackBase

_Entry:
	/* 5. Log "[BOOTSHIM] Jump PrePi\n" (22 bytes) into ramoops */
	movz	x7, #0x7000
	movk	x7, #0x9FF7, lsl #16
	ldr	w11, [x7, #4]		/* current start */
	adr	x9, _MsgJump
	add	x10, x7, #12
	add	x10, x10, x11
	movz	w12, #0
.Llog_jump:
	ldrb	w8, [x9, x12]
	strb	w8, [x10, x12]
	add	w12, w12, #1
	cmp	w12, #22
	b.lt	.Llog_jump
	add	w11, w11, #22
	str	w11, [x7, #4]
	str	w11, [x7, #8]
	dsb	sy

	/* 6. Checkpoint 2: BootShim Relocation Done (Paint 10 rows GREEN at rows 10-20) */
	movz	x7, #(4320 * 10) & 0xFFFF
	movk	x7, #(0x90000000 + (4320 * 10)) >> 16, lsl #16
	movz	x8, #0xFF00
	orr	x8, x8, x8, lsl #32
	movz	x9, #(1080 * 10 / 2)
.Lpaint_green:
	str	x8, [x7], #8
	subs	x9, x9, #1
	b.ne	.Lpaint_green
	dsb	sy
	isb

	/* Jump to UEFI_BASE with x0 (DTB) preserved */
	br	x5

_Dead:
	/* We should never get here; keep WDT disabled */
	movz	x7, #0x7000
	movk	x7, #0x0B01, lsl #16
	movz	w8, #1
	str	wzr, [x7, #8]
	str	w8, [x7, #4]
	b	_Dead

_MsgEntry:
	.ascii "[BOOTSHIM] Entry\n"
_MsgJump:
	.ascii "[BOOTSHIM] Jump PrePi\n"

.text
.align 4

_Payload:
	/* Your code will get ran right after this binary */
