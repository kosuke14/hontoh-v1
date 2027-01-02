/*
 * Hontoh RTOS stage-1 loader linker script.
 *
 * Stage-1 loader: linked at 0x80F00000 (the V1 SPL kernel load/entry
 * address) and limited to the 1 MiB gap before the player at 0x81000000.
 * It executes from kseg0 there and inflates the gzip player to 0x81000000
 * then flushes both caches and jumps there.  The boot stack lives at
 * 0x83F00000; a private heap at 0x83B00000..0x83E00000 serves the asset
 * table during loading only.
 */
OUTPUT_ARCH(mips)
ENTRY(_start)

MEMORY
{
	loader (rwx) : ORIGIN = 0x80F00000, LENGTH = 0x100000
}

_stack_top = 0x83F00000;

SECTIONS
{
	. = 0x80F00000;

	.text.boot : {
		KEEP(*(.text.boot))
	} > loader

	.vector ALIGN(0x1000) : {
		_exception_vector = .;
		KEEP(*(.vector))
	} > loader

	.text : {
		_stext = .;
		*(.text .text.*)
		_etext = .;
	} > loader

	.rodata : {
		*(.rodata .rodata.*)
		*(.srodata .srodata.*)
	} > loader

	.data : {
		_sdata = .;
		*(.data .data.*)
		*(.sdata .sdata.*)
		_edata = .;
	} > loader

	.tdata : {
		_tls_start = .;
		*(.tdata .tdata.*)
	} > loader

	.tbss : {
		*(.tbss .tbss.*)
	} > loader

	.bss (NOLOAD) : {
		_bss_start = .;
		*(.sbss .sbss.*)
		*(.bss .bss.*)
		*(COMMON)
		. = ALIGN(8);
		_bss_end = .;
	} > loader

	. = ALIGN(8);
	_end = .;
	etext = _etext;
	edata = _edata;
	end = _end;

	_heap_start = 0x83B00000;
	_heap_end = 0x83E00000;
	ASSERT(_end <= 0x81000000, "stage1 loader exceeds the 1 MiB gap before the player")

	_tls_filesz = SIZEOF(.tdata);
	_tls_memsz = SIZEOF(.tdata) + SIZEOF(.tbss);

	_gp = _sdata + 0x7ff0;

	/DISCARD/ : {
		*(.MIPS.abiflags)
		*(.gnu.attributes)
		*(.reginfo)
		*(.pdr)
		*(.mdebug*)
		*(.eh_frame)
		*(.eh_frame_hdr)
		*(.note .note.*)
		*(.comment)
	}
}
