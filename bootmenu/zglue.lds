OUTPUT_FORMAT("elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
ENTRY(_zglue_base)

SECTIONS
{
	. = 0x0;
	.text : {
		KEEP(*(.text.head))
		*(.text*)
		*(.rodata*)
	}
	/DISCARD/ : {
		*(.comment*)
		*(.note*)
		*(.eh_frame*)
	}
}
