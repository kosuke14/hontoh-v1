/*
 * Hontoh RTOS stage-1 loader linker script.
 *
 * The loader executes from 0x83800000 after the 128-byte trampoline at
 * 0x80F00000 copies it there.  The player will later occupy
 * 0x80F00000..~0x82D00000, so the loader sits above it and below the boot
 * stack (0x83F00000).  A private heap at 0x83B00000..0x83E00000 serves the
 * asset table during loading only.
 */
OUTPUT_ARCH(mips)
ENTRY(_start)

MEMORY
{
	loader (rwx) : ORIGIN = 0x83800000, LENGTH = 0x180000
}

_stack_top = 0x83F00000;

SECTIONS
{
	. = 0x83800000;

	.text.boot : {
		KEEP(*(.text.boot))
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
	ASSERT(_end <= _heap_start, "stage1 loader overlaps its heap")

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
