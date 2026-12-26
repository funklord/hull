/* malta.ld -- echo_malta.c's: in the Malta's RAM by KSEG0, past where qemu
 * puts its own start-up code and the arguments; and initrd_mt7628.c's, the
 * LinkIt's RAM being where the Malta's is. */
ENTRY(start)
SECTIONS
{
	. = 0x80100000;
	.text : { *(.start) *(.text*) *(.rodata*) }
	.data : { *(.data*) *(.sdata*) }
	.bss : { *(.bss*) *(.sbss*) *(COMMON) }
	/DISCARD/ : { *(.comment) *(.note*) *(.pdr) *(.reginfo) *(.MIPS.abiflags) }
}
