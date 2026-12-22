	.section .rodata
	.balign 8
	.global bootwrap_start, bootwrap_end
bootwrap_start:
	.incbin "bootwrap.bin"
bootwrap_end:
