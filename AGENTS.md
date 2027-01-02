# Hontoh V1 project instructions

Before building, flashing, or changing boot/hardware behaviour, read
`rtos/docs/V1_BOOT_SPEC.md` (authoritative, verified facts from the actual
TempoTec V1 cloner package). In particular:

- V1 NAND partitions: kernel `0x80000` (5 MiB), rootfs `0x580000` (45 MiB),
  kernel2 `0x3280000` (5 MiB), rootfs2 `0x3780000` (**24 MiB**), ota
  `0x4f80000` (512 KiB).
- Normal boot is the on-NAND SPL direct-booting a legacy uImage with
  `ih_os=5`, load/entry `0x80F00000`; it reads the whole uImage to
  `ih_load-64` and jumps to `ih_ep`. Stage-1 is linked at `0x80F00000`.
- Stage-1 must find the HONTOHAS1 archive at `0x580000` or `0x3780000`
  (skipping bad blocks), not `0x900000`.
- Rootfs archive must fit the 24 MiB rootfs2 slot (`<= 0x1800000`).
- V1 console UART is UART2 PB0/PB1 at **3,000,000 baud** 8N1.

Keep this file and `rtos/docs/V1_BOOT_SPEC.md` in sync with new verified
hardware/boot facts.
