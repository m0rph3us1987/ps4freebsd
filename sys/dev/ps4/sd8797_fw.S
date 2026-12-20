/*
 * Embedded Marvell Avastar 88W8797 (SD8797) uAP/STA WiFi firmware image
 * for PS4 Aeolia SDHCI WiFi bring-up.
 */
	.section .rodata, "a", @progbits
	.align 8
	.globl sd8797_fw_start
	.globl sd8797_fw_end
sd8797_fw_start:
	.incbin "dev/ps4/sd8797_uapsta.bin"
sd8797_fw_end:
