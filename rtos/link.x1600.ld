/*
 * Hontoh RTOS - Ingenic X1600E bare-metal linker script.
 *
 * U-Boot legacy uImage loads the payload at physical 0x80F00000 and jumps to
 * 0x80F00000 (kseg0 cached alias).  Layout:
 *
 *   0x80F00000  .text.boot   _start (ELF entry == load address)
 *   0x80F10000  .vector      4 KiB-aligned exception vector page
 *                            (CP0 EBase points here; general handler at +0x180)
 *   ...         .text/.rodata/.data, then .bss (NOLOAD)
 *
 * Stack: the boot/main stack grows down from _stack_top = 0x83F00000
 * (64 MiB RAM spans kseg0 0x80000000..0x84000000; the image is tiny, nothing
 * else lives near the top).  Task stacks come from a static pool inside .bss.
 */

OUTPUT_ARCH(mips)
ENTRY(_start)

/* The image itself lives in the first MiB above the load address; the boot
 * stack and any scratch space live higher up in the 64 MiB of RAM.
 *
 * Virtual addresses (what the code runs at) are kseg0 0x80F00000..; the
 * load addresses (LMA) are the matching physical addresses 0x00F00000..
 * via the `ramload` region.  U-Boot boots the raw .bin (bytes identical
 * either way); ELF-based loaders (QEMU) get correct p_paddr values. */
MEMORY
{
	ram (rwx)     : ORIGIN = 0x80F00000, LENGTH = 0x1000000
}

_stack_top = 0x83F00000;

SECTIONS
{
	. = 0x80F00000;

	.text.boot : AT(ADDR(.text.boot) - 0x80000000) {
		KEEP(*(.text.boot))
	} > ram

	/* Exception vector page: 4 KiB aligned (VMA), this address goes into
	 * CP0 EBase (reg 15 sel 1).  Handler slots used with Status.IV = 0:
	 *   +0x100  cache error, +0x180  general exception / interrupt. */
	.vector ALIGN(0x1000) : AT(ADDR(.vector) - 0x80000000) {
		_exception_vector = .;
		KEEP(*(.vector))
	} > ram

	.text : AT(ADDR(.text) - 0x80000000) {
		_stext = .;
		*(.text .text.*)
		_etext = .;
	} > ram

	.rodata : AT(ADDR(.rodata) - 0x80000000) {
		*(.rodata .rodata.*)
		*(.srodata .srodata.*)
	} > ram

	.data : AT(ADDR(.data) - 0x80000000) {
		_sdata = .;
		*(.data .data.*)
		*(.sdata .sdata.*)
		_edata = .;
	} > ram

	/* Thread-local storage template (per-task blocks are heap copies
	 * built by the port from _tls_start/_tls_filesz/_tls_memsz).  .tbss
	 * takes no file space and GNU ld does not advance the location
	 * counter past it, so .bss below shares its virtual range - the
	 * .tbss VMA itself is never accessed at run time. */
	.tdata : AT(ADDR(.tdata) - 0x80000000) {
		_tls_start = .;
		*(.tdata .tdata.* .gnu.linkonce.td.*)
	} > ram

	.tbss : {
		*(.tbss .tbss.* .gnu.linkonce.tb.*)
		*(.tcommon)
	} > ram

	_tls_filesz = SIZEOF(.tdata);
	_tls_memsz = SIZEOF(.tdata) + SIZEOF(.tbss);

	.bss (NOLOAD) : {
		_bss_start = .;
		*(.sbss .sbss.*)
		*(.bss .bss.*)
		*(COMMON)
		. = ALIGN(8);
		_bss_end = .;
	} > ram

	. = ALIGN(8);
	_end = .;

	/* Dynamic heap for the freestanding runtime: starts right after the
	 * image (.bss included) and grows up to 0x83A00000, leaving 5 MiB
	 * below _stack_top (0x83F00000) for the boot/main stack. */
	_heap_start = ALIGN(_end, 16);
	_heap_end = 0x83A00000;

	/* $gp is unused for addressing (-G0 -mno-abicalls) but the ABI still
	 * expects a sane value in the callee-saved register. */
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
