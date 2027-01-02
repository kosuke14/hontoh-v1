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
- V1 display: ST7789V on the DPU smart-LCD bus; `SLCD_CFG = 0x01100140`
  (DBI type 010 (8080), TE anti-jitter, WR_DP, TE_DP; DISP_COM = 0x62 (bits 5/6 set, IF_SEL=2, dither off)), stock panel pixel clock ~5 MHz from MPLL.
  Stage-1/panel rails come from AXP2101 bldo1/bldo2.
- AXP2101 CV table (REG64h): 1=4.00, 2=4.10, 3=4.20, 4=4.35, 5=4.40 V
  (stock 4400 mV selects 5 = 4.40 V); stock charge current 480 mA,
  precharge 100 mA, termination 100 mA. Power-off is COMM_CFG bit 0.
- Stage-1 hands the live ST7789 panel to the player via magic `HDM1` at
  `0x80FFFFF0`; the player must not reset/reinit an already-live panel.
- X1600E L1 D/I caches are 16 KiB, 32-byte lines; the port trap frame must
  preserve CP1 (32 x 32-bit FPRs + FCSR) because the player is hard-float.
- V1 headset switch node reads **1 with sockets empty, 0 plugged**
  (player `headset_switch_idle_one`), SADC ch1; wired remote buttons are
  on SADC ch2 with `earpods_adc` input device and aldo4 mic bias.
- On-device OTA: write `ota:kernel2` to the `ota` partition
  (`0x4f80000`, mtd5) and reboot to enter stock Recovery (kernel2/rootfs2).

Keep this file and `rtos/docs/V1_BOOT_SPEC.md` in sync with new verified
hardware/boot facts.
