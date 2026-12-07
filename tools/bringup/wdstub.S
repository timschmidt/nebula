// Stub arm64 "kernel": arms the SoC watchdog (15 s) and spins.  See docs/bringup.md.
// clang --target=aarch64-linux-gnu -c wdstub.S && ld.lld --image-base=0 -Ttext=0 -e _start wdstub.o -o wdstub.elf
// llvm-objcopy -O binary wdstub.elf wdstub.Image
	.text
	.globl _start
_start:
	b	code			// code0
	.word	0			// code1
	.quad	0			// text_offset
	.quad	0x10000			// image_size
	.quad	0xa			// flags: LE, 4K, anywhere
	.quad	0, 0, 0
	.ascii	"ARM\x64"
	.word	0
code:
	ldr	x0, =0xc11098d8		// WDT TCNT: 15000 ticks of 1 ms
	mov	w1, #15000
	str	w1, [x0]
	ldr	x0, =0xc11098dc		// WDT RESET: restart count
	str	wzr, [x0]
	ldr	x0, =0xc11098d0		// WDT CTRL: enable (bit 18)
	ldr	w1, [x0]
	orr	w1, w1, #0x40000		// enable (bit 18)
	orr	w1, w1, #0x2000000		// CLKDIV_EN (bit 25)
	str	w1, [x0]
1:	b	1b
	.ltorg
