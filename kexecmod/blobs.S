	.section .rodata
	.global zimage_data
	.global zimage_data_end
zimage_data:
	.incbin "kexecmod/payload/zImage"
zimage_data_end:

	.global dtb_data
	.global dtb_data_end
dtb_data:
	.incbin "kexecmod/payload/hi3798cv200-tt01.dtb"
dtb_data_end:

/*
 * Physical trampoline, entered from soft_restart() with MMU and caches off.
 * Copies the zImage (with appended DTB) to tramp_dst in low RAM first:
 * AUTO_ZRELADDR derives PHYS_OFFSET from where the zImage runs
 * (pc & 0xf8000000), so running it below 128 MiB lets the new kernel use
 * all RAM from 0 instead of discarding everything below its load address.
 * Literals are patched by core.c.
 */
	.arm
	.balign 4
	.global tramp_start, tramp_end, tramp_src, tramp_dst, tramp_len, tramp_dtb
tramp_start:
	ldr	r4, tramp_src
	ldr	r5, tramp_dst
	ldr	r6, tramp_len
1:	ldr	r7, [r4], #4
	str	r7, [r5], #4
	subs	r6, r6, #4
	bgt	1b
	mov	r0, #0
	mvn	r1, #0			@ DT boot, no machine number
	ldr	r2, tramp_dtb
	ldr	pc, tramp_dst
tramp_src:	.word 0
tramp_dst:	.word 0
tramp_len:	.word 0
tramp_dtb:	.word 0
tramp_end:
