/*
 * TT01 AArch64 boot wrapper. Every core enters here at EL3 (AArch64,
 * MMU/caches off) from reset, via PERI_CTRL RVBAR.
 *
 * CPU3 (BOOT_CPU) is reset first by the stock kernel and runs from where
 * kexec64_tt01 staged it: it waits for CPU0 to park, holds CPU0-2 in reset,
 * cleans the caches, copies the staged pieces into place (this wrapper to
 * FINAL_BASE, the DTB, the kernel), points RVBAR at FINAL_BASE, releases
 * CPU0-2 and enters the kernel at EL2. CPU0-2 start at FINAL_BASE and wait
 * on their spin-table release words.
 *
 * CPU0 ignores PERI_CPU_MODE: it always resets into AArch32 at 0xffff0000,
 * Secure. That is SRAM, holding a stock stub that drops to Non-secure; it is
 * replaced by rmr_stub, which warm-resets the core into AArch64 at RVBAR.
 */
#define BOOT_CPU	3
#define GICD		0xf1001000
#define GICC		0xf1002000
#define CRG_CPU_CLK	0xf8a22048
#define CRG_CPU_RST	0xf8a22050
#define PERI_CPU_MODE	0xf8a80030	/* bit n: core n resets into AArch64 */
#define PERI_RVBAR	0xf8a80034
#define RESET_VEC	0xffff0000	/* SRAM: AArch32 reset vector */
#define SPSR_EL2H	0x3c9		/* EL2h, DAIF masked */
#define LED_DATA	0xf8b2c3fc	/* GPIO12 data: bit2/bit3 drive the front LED */
#define SCR_VAL		0x5b1		/* NS | RES1 | SMD | HCE | RW */

	.text
	.global _start
_start:
	mrs	x19, mpidr_el1
	and	x19, x19, #0xff
	cmp	x19, #BOOT_CPU
	b.ne	secondary

	mov	w1, #0x8			/* LED: off = CPU3 is in the wrapper */
	bl	led
	bl	percpu_init
	/* wait for the stock kernel on CPU0 to park itself */
	adr	x0, flag
3:	ldr	w1, [x0]
	cbz	w1, 3b
	/* no interrupt may wake CPU0 (or enter the TEE there) while it is reset */
	ldr	x0, =GICD
	str	wzr, [x0]
	dsb	sy
	mrs	x1, cntpct_el0
	ldr	x2, =48000			/* 2 ms at 24 MHz */
	add	x2, x1, x2
4:	mrs	x1, cntpct_el0
	cmp	x1, x2
	b.lo	4b

	/* all SPIs to Group 1 (Non-secure), distributor on */
	ldr	x0, =GICD
	ldr	w1, [x0, #4]			/* GICD_TYPER */
	and	w1, w1, #0x1f			/* ITLinesNumber: (n+1)*32 irqs */
	mov	w2, #1
	mov	w3, #-1
1:	cmp	w2, w1
	b.hi	2f
	add	x4, x0, #0x80
	str	w3, [x4, w2, uxtw #2]		/* GICD_IGROUPRn */
	add	w2, w2, #1
	b	1b
2:
	/* hold CPU0-2 in reset (core + debug reset bits) */
	ldr	x0, =CRG_CPU_RST
	ldr	w1, [x0]
	mov	w2, #0x7700
	orr	w1, w1, w2
	str	w1, [x0]
	dsb	sy

	bl	dcache_cisw_all

	/* copy the staged pieces into place */
	adr	x21, entries
	ldr	x22, nentries
5:	cbz	x22, 7f
	ldp	x0, x1, [x21], #16
	ldr	x2, [x21], #8
6:	ldr	x3, [x0], #8
	str	x3, [x1], #8
	subs	x2, x2, #8
	b.gt	6b
	sub	x22, x22, #1
	b	5b
7:	dsb	sy
	ic	iallu
	dsb	sy
	isb
	mov	w1, #0xc			/* LED: red = CPU0-2 held, kernel copied */
	bl	led

	ldr	x0, =RESET_VEC
	adr	x1, rmr_stub
	mov	w2, #RMR_STUB_WORDS
15:	ldr	w3, [x1], #4
	str	w3, [x0], #4
	subs	w2, w2, #1
	b.ne	15b

	/* CPU0-2 restart in AArch64 at FINAL_BASE */
	ldr	x0, =PERI_RVBAR
	ldr	x1, final_base
	str	w1, [x0]
	ldr	x0, =PERI_CPU_MODE
	ldr	w1, [x0]
	orr	w1, w1, #0xf
	str	w1, [x0]
	dsb	sy
	/* release sequence of the stock slave_cores_power_up(), for CPU0-2 */
	ldr	x0, =CRG_CPU_CLK
	ldr	x1, =CRG_CPU_RST
	ldr	w5, [x0]
	mov	w2, #0x206
	str	w2, [x0]
	mov	w2, #0x606
	str	w2, [x0]
	ldr	w2, [x1]
	mov	w3, #0x7000
	bic	w2, w2, w3
	str	w2, [x1]
	ldr	w2, [x1]
	mov	w3, #0x0700
	bic	w2, w2, w3
	str	w2, [x1]
	mov	w3, #0x400
	bic	w2, w5, w3
	str	w2, [x0]
	str	w5, [x0]
	dsb	sy
	ldr	x0, =GICD
	mov	w1, #3
	str	w1, [x0]			/* GICD_CTLR */

	mov	w1, #0x4			/* LED: purple = entering the kernel at EL2 */
	bl	led
	/* DEBUG: SP805 watchdog (24 MHz) resets the SoC ~2 min from here unless init stops it */
	ldr	x1, =0xf8a2c000
	ldr	w2, =0x1acce551
	str	w2, [x1, #0xc00]		/* WDOGLOCK: unlock */
	ldr	w2, =60 * 24000000
	str	w2, [x1, #0x0]			/* WDOGLOAD */
	mov	w2, #3
	str	w2, [x1, #0x8]			/* WDOGCONTROL: INTEN | RESEN */
	str	wzr, [x1, #0xc00]		/* lock */
	dsb	sy
	ldr	x4, kernel_entry
	ldr	x0, dtb
	b	enter_el2

secondary:
	bl	percpu_init
	adr	x5, release
	add	x5, x5, x19, lsl #3
8:	wfe
	ldr	x4, [x5]
	cbz	x4, 8b
	mov	x0, #0

/* x4 = entry, x0 = first argument */
enter_el2:
	mov	x1, #0
	mov	x2, #0
	mov	x3, #0
	ldr	x5, =0x30c50830			/* SCTLR_EL2: RES1 only, little-endian, MMU off */
	msr	sctlr_el2, x5
	msr	elr_el3, x4
	mov	x5, #SPSR_EL2H
	msr	spsr_el3, x5
	isb
	eret

/* LED data = stock value ^ w1 (absolute, so markers are sticky) */
led:
	ldr	w2, led_stock
	eor	w2, w2, w1
	ldr	x3, =LED_DATA
	str	w2, [x3]
	dsb	sy
	ret

percpu_init:
	ldr	x0, =24000000
	msr	cntfrq_el0, x0
	msr	cptr_el3, xzr
	mov	x0, #SCR_VAL
	msr	scr_el3, x0
	mov	x0, #0x73			/* CPU/L2 ACTLR/ECTLR access for EL2/EL1 */
	msr	actlr_el3, x0
	msr	actlr_el2, x0
	mrs	x0, s3_1_c15_c2_1		/* CPUECTLR_EL1 */
	orr	x0, x0, #(1 << 6)		/* SMPEN */
	msr	s3_1_c15_c2_1, x0
	isb
	ldr	x0, =GICD
	mov	w1, #-1
	str	w1, [x0, #0x80]			/* banked GICD_IGROUPR0: SGIs/PPIs Group 1 */
	ldr	x0, =GICC
	mov	w1, #3
	str	w1, [x0]			/* GICC_CTLR: both groups */
	mov	w1, #0xff
	str	w1, [x0, #4]			/* GICC_PMR */
	ret

/* clean+invalidate every data/unified cache level by set/way */
dcache_cisw_all:
	mrs	x0, clidr_el1
	ubfx	w3, w0, #24, #3			/* LoC */
	lsl	w3, w3, #1
	cbz	w3, 14f
	mov	w10, #0				/* level << 1 */
9:	add	w2, w10, w10, lsr #1		/* level * 3 */
	lsr	w1, w0, w2
	and	w1, w1, #7
	cmp	w1, #2
	b.lt	13f				/* no data cache at this level */
	msr	csselr_el1, x10
	isb
	mrs	x1, ccsidr_el1
	and	w2, w1, #7
	add	w2, w2, #4			/* log2(line bytes) */
	ubfx	w4, w1, #3, #10			/* ways - 1 */
	clz	w5, w4
	ubfx	w7, w1, #13, #15		/* sets - 1 */
10:	mov	w9, w4
11:	lsl	w6, w9, w5
	orr	w11, w10, w6
	lsl	w6, w7, w2
	orr	w11, w11, w6
	dc	cisw, x11
	subs	w9, w9, #1
	b.ge	11b
	subs	w7, w7, #1
	b.ge	10b
13:	add	w10, w10, #2
	cmp	w3, w10
	b.gt	9b
14:	dsb	sy
	isb
	ret

	.ltorg

/* AArch32 */
rmr_stub:
	.word	0xe3a01003		/* mov r1, #3 (RMR.RR | AA64) */
	.word	0xee0c1f50		/* mcr p15, 0, r1, c12, c0, 2 (RMR) */
	.word	0xf57ff06f		/* isb */
	.word	0xe320f003		/* wfi: the warm reset happens here */
	.word	0xeafffffd		/* b (wfi) */
	.equ	RMR_STUB_WORDS, (. - rmr_stub) / 4

/* filled in by kexec_tt01 */
	.org	0x800
	.global	bw_params
bw_params:
flag:		.word	0		/* CPU0 sets to 1 once parked */
led_stock:	.word	0		/* LED data value under Android */
kernel_entry:	.quad	0
dtb:		.quad	0
final_base:	.quad	0
nentries:	.quad	0
entries:	.fill	32 * 3, 8, 0	/* { src, dst, len } */

	.org	0xf00
release:	.fill	4, 8, 0		/* spin-table cpu-release-addr, cpu0..3 */
	.org	0x1000
