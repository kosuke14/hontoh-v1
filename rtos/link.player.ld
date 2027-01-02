/*
 * Hontoh RTOS - Ingenic X1600E bare-metal linker script - FULL PLAYER image.
 *
 * Stage-1 runs at 0x80F00000 (kernel slot); the player is inflated to
 * 0x81000000 so it never overlaps the loader and needs no relocation:
 *
 *   loader: 0x80F00000 .. 0x81000000 (<= 1 MiB)
 *   ram:    0x81000000 .. 0x84000000  (LENGTH 0x3000000 = 48 MiB)
 *   heap:   _heap_start (= _end, 16-aligned) .. 0x83EF0000
 *   stack:  boot/main stack grows down from _stack_top = 0x83FF0000
 *           (1 MiB, 0x83EF0000 .. 0x83FF0000; disjoint from the heap)
 *
 * Thread-local storage: .tdata holds the initialized TLS bytes (part of the
 * load image); .tbss is zero-fill and takes no file space.  GNU ld places the
 * section after .tbss at the location counter from *before* .tbss, so .bss
 * shares the .tbss virtual range - that is fine: the .tbss VMA itself is never
 * accessed.  Per-task TLS blocks are heap copies built from the template
 * (_tls_start/_tls_filesz/_tls_memsz) by the port (tron_port_x1600.c).
 */

OUTPUT_ARCH(mips)
ENTRY(_start)

MEMORY
{
	ram (rwx)     : ORIGIN = 0x81000000, LENGTH = 0x3000000
}

_stack_top = 0x83FF0000;

SECTIONS
{
	. = 0x81000000;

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

	.init_array : AT(ADDR(.init_array) - 0x80000000) {
		__init_array_start = .;
		KEEP(*(.init_array .init_array.*))
		__init_array_end = .;
	} > ram

	.fini_array : AT(ADDR(.fini_array) - 0x80000000) {
		__fini_array_start = .;
		KEEP(*(.fini_array .fini_array.*))
		__fini_array_end = .;
	} > ram

	.tdata : AT(ADDR(.tdata) - 0x80000000) {
		_tls_start = .;
		*(.tdata .tdata.* .gnu.linkonce.td.*)
	} > ram

	.tbss : {
		*(.tbss .tbss.* .gnu.linkonce.tb.*)
		*(.tcommon)
	} > ram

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

	/* glibc-conventional aliases referenced by ported objects (Rust
	 * std bookkeeping, /proc/self/maps consumers): no underscore. */
	etext = _etext;
	edata = _edata;
	end = _end;

	/* Dynamic heap for the freestanding runtime: starts right after the
	 * image (.bss included) and grows up to 0x83EF0000, leaving the full
	 * 1 MiB between 0x83EF0000 and _stack_top (0x83FF0000) for the main
	 * stack without overlapping the heap.  Task stacks and per-task TLS
	 * blocks are malloc'd from here by the port. */
	_heap_start = ALIGN(_end, 16);
	_heap_end = 0x83EF0000;
	ASSERT(_heap_start < _heap_end,
	       "player image does not fit: _heap_start >= _heap_end (image > ~43 MB)")

	/* TLS template geometry consumed by the port (size symbols are
	 * absolute values; the port reads them via the address-as-value
	 * idiom).  memsz = .tdata file bytes + .tbss zero-fill bytes. */
	_tls_filesz = SIZEOF(.tdata);
	_tls_memsz = SIZEOF(.tdata) + SIZEOF(.tbss);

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
