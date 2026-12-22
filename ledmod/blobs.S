	.section .rodata
	.global led_data
	.global led_data_end
led_data:
	.incbin "ledmod/payload/led.bin"
led_data_end:
