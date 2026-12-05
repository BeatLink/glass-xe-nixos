/* The UI font (a TrueType file) linked into the binary; FONT_PATH comes from the Makefile. */
	.section .rodata
	.global glass_font_ttf
	.global glass_font_ttf_end
	.balign 4
glass_font_ttf:
	.incbin FONT_PATH
glass_font_ttf_end:
	.section .note.GNU-stack,"",%progbits
