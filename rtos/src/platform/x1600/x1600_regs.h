/*
 * X1600E (Ingenic XBurst2) bare-metal register map.
 *
 * Sources: SDK soc-x1600/include/soc/{base,cpm,ost,gpio}.h,
 * module_drivers/drivers/clk/ingenic-v2/clk-x1600.c,
 * clocksource/ingenic_sysost.c, tty/serial/ingenic_uart.{c,h},
 * irqchip/irq-ingenic.c, pinctrl/soc-x1600/gpio.c.
 */
#ifndef HONTOH_X1600_REGS_H
#define HONTOH_X1600_REGS_H

#include <stdint.h>

/* ---- Physical base addresses (soc/base.h) ----------------------------- */

#define X1600_CPM_BASE      0x10000000u /* Clock/Power Manager          */
#define X1600_INTC_BASE     0x10001000u /* Interrupt controller         */
#define X1600_GPIO_BASE     0x10010000u /* GPIO (4 banks, 0x100 stride) */
#define X1600_UART0_BASE    0x10030000u
#define X1600_UART1_BASE    0x10031000u
#define X1600_UART2_BASE    0x10032000u
#define X1600_UART3_BASE    0x10033000u
#define X1600_OST_BASE      0x12000000u /* System OS timer              */

#define X1600_NR_UART       4u

/* Uncached kseg1 window: phys 0x00000000..0x1fffffff -> 0xa0000000.. */
#define X1600_KSEG1(phys)   (0xA0000000u | ((uint32_t)(phys) & 0x1FFFFFFFu))

static inline volatile uint32_t *x1600_reg32(uint32_t phys)
{
    return (volatile uint32_t *)X1600_KSEG1(phys);
}

static inline uint32_t x1600_rd32(uint32_t phys)
{
    return *x1600_reg32(phys);
}

static inline void x1600_wr32(uint32_t phys, uint32_t v)
{
    *x1600_reg32(phys) = v;
}

/* ---- CPM (clk-x1600.c / soc/cpm.h) ------------------------------------ */

#define X1600_CPM(off)      (X1600_CPM_BASE + (off))

#define X1600_CPCCR         X1600_CPM(0x00u)  /* bus muxes + dividers */
#define X1600_CPAPCR        X1600_CPM(0x10u)  /* APLL control         */
#define X1600_CPMPCR        X1600_CPM(0x14u)  /* MPLL control         */
#define X1600_CPMCLKGR0     X1600_CPM(0x20u)  /* clock gate reg 0     */
#define X1600_CPMOPCR       X1600_CPM(0x24u)
#define X1600_CPMCLKGR1     X1600_CPM(0x28u)  /* clock gate reg 1     */

/* CPCCR: SCLKA_SEL[31:30] 0=stop 1=ext 2=apll; AHB2_SEL[25:24] 0=stop
 * 1=sclka 2=mpll; APB_DIV[19:16], AHB2_DIV[15:12] (field + 1). */
#define X1600_CPCCR_SCLKA_SEL_SFT 30u
#define X1600_CPCCR_AHB2_SEL_SFT  24u
#define X1600_CPCCR_APB_DIV_SFT   16u
#define X1600_CPCCR_AHB2_DIV_SFT  12u

/* PLL (CPxPCR): rate = ext * M / N / OD1 / OD0 with raw field values. */
#define X1600_PLL_M_SFT     20u
#define X1600_PLL_M_MSK     0xFFFu
#define X1600_PLL_N_SFT     14u
#define X1600_PLL_N_MSK     0x3Fu
#define X1600_PLL_OD1_SFT   11u
#define X1600_PLL_OD1_MSK   0x7u
#define X1600_PLL_OD0_SFT   8u
#define X1600_PLL_OD0_MSK   0x7u

/* CLKGRn bit set = clock stopped (CLK_GATE_SET_TO_DISABLE). */
#define X1600_GATE_NEMC     0u   /* CLKGR0 */
#define X1600_GATE_SFC      2u
#define X1600_GATE_MSC0     4u
#define X1600_GATE_I2C0     7u
#define X1600_GATE_I2C1     8u
#define X1600_GATE_UART0    14u
#define X1600_GATE_UART1    15u
#define X1600_GATE_UART2    16u
#define X1600_GATE_TCU      18u  /* watchdog/timer unit (clk-x1600.c) */
#define X1600_GATE_OST      20u  /* src: ext (24 MHz) */
#define X1600_GATE_RTC      27u
#define X1600_GATE_UART3    48u  /* CLKGR1 bit 16 */
#define X1600_GATE_INTC     58u  /* CLKGR1 bit 26 */

#define X1600_EXTAL_HZ      24000000u /* 24 MHz crystal (stock dts) */

/* ---- OST @ 0x12000000 (soc/ost.h, ingenic_sysost.c) ------------------- */

#define X1600_OST(off)      (X1600_OST_BASE + (off))

#define X1600_OST_TCCR      X1600_OST(0x00u)  /* clock control (divs) */
#define X1600_OST_TER       X1600_OST(0x04u)  /* enable status (ro)   */
#define X1600_OST_TCR       X1600_OST(0x08u)  /* counter clear        */
#define X1600_OST_TFR       X1600_OST(0x0Cu)  /* flag (W0C per SDK)   */
#define X1600_OST_TMR       X1600_OST(0x10u)  /* interrupt mask       */
#define X1600_OST_T1DFR     X1600_OST(0x14u)  /* timer1 data full     */
#define X1600_OST_T1CNT     X1600_OST(0x18u)  /* timer1 counter       */
#define X1600_OST_T2CNTH    X1600_OST(0x1Cu)  /* timer2 cnt high      */
#define X1600_OST_T2CNTL    X1600_OST(0x20u)  /* timer2 cnt low       */
#define X1600_OST_TCNT2HBUF X1600_OST(0x24u)  /* high-32 latch buffer */
#define X1600_OST_TESR      X1600_OST(0x34u)  /* enable set           */
#define X1600_OST_TECR      X1600_OST(0x38u)  /* enable clear         */

/* TCCR divider fields: 0=/1 1=/4 2=/16. bits[1:0] timer1, bits[3:2] t2. */
#define X1600_TCCR_DIV_MSK  0x3u
#define X1600_TCCR_DIV1_SFT 0u
#define X1600_TCCR_DIV2_SFT 2u
#define X1600_TCCR_DIV16    2u

#define X1600_TESR_OSTEN1   (1u << 0) /* counter1 (clockevent)  */
#define X1600_TESR_OSTEN2   (1u << 1) /* counter2 (clocksource) */
#define X1600_TCR_OSTCLR1   (1u << 0)
#define X1600_TCR_OSTCLR2   (1u << 1)
#define X1600_TMR_OSTM      (1u << 0) /* match irq mask (1 = masked) */
#define X1600_TFR_OSTM      (1u << 0) /* match flag                  */

/* sys_ost is wired straight to CPU interrupt IP4 (stock dts: interrupts
 * = <4> on the CPU intc); INTC bank 0 is not in the path. */
#define X1600_CPU_IRQ_OST   4u

/* ---- UART (ingenic_uart.h; reg-shift = 2, 32-bit regs) ---------------- */

#define X1600_UART_BASE_N(n) (X1600_UART0_BASE + ((n) * 0x1000u))

/* Byte offsets (register index * 4). */
#define X1600_UART_RX       0x00u  /* RBR / THR / DLL (DLAB=1) */
#define X1600_UART_IER      0x04u  /* IER / DLM (DLAB=1)       */
#define X1600_UART_FCR      0x08u  /* IIR / FCR                */
#define X1600_UART_LCR      0x0Cu
#define X1600_UART_MCR      0x10u
#define X1600_UART_LSR      0x14u
#define X1600_UART_MSR      0x18u
#define X1600_UART_SCR      0x1Cu  /* scratch: U-Boot leaves 0xa9 */
#define X1600_UART_UMR      0x24u  /* samples per bit (UME mode)  */
#define X1600_UART_UACR     0x28u  /* fractional correction       */

#define X1600_LSR_DR        0x01u  /* data ready              */
#define X1600_LSR_THRE      0x20u  /* tx holding empty        */
#define X1600_LSR_TEMT      0x40u  /* tx shift reg (TSR) empty */

#define X1600_LCR_DLAB      0x80u
#define X1600_LCR_8N1       0x03u
#define X1600_FCR_FIFO      0x01u
#define X1600_FCR_CLR_RCVR  0x02u
#define X1600_FCR_CLR_XMIT  0x04u
#define X1600_FCR_UME       0x10u  /* Ingenic UMR sample mode */

#define X1600_UBOOT_SCR     0xA9u  /* U-Boot console marker    */

/* ---- GPIO (soc-x1600/gpio.c) ------------------------------------------ */

#define X1600_GPIO_PORT_OFF 0x100u
#define X1600_GPIO_SHADOW_OFF 0x700u
#define X1600_GPIO_NR_PORTS 4u

/* Bank register offsets (Px = per bank). */
#define X1600_PXPIN         0x00u  /* pin level (ro)        */
#define X1600_PXINTS        0x14u  /* interrupt set         */
#define X1600_PXINTC        0x18u  /* interrupt clear       */
#define X1600_PXMSKS        0x24u  /* irq mask set          */
#define X1600_PXMSKC        0x28u  /* irq mask clear        */
#define X1600_PXPAT1S       0x34u  /* pattern1 set          */
#define X1600_PXPAT1C       0x38u  /* pattern1 clear        */
#define X1600_PXPAT0S       0x44u  /* pattern0 set          */
#define X1600_PXPAT0C       0x48u  /* pattern0 clear        */
#define X1600_PXDEGS        0x74u  /* dual-edge set (bank)  */
#define X1600_PXDEGC        0x78u  /* dual-edge clear (bank)*/
#define X1600_PXPENS        0x84u  /* pull enable set       */
#define X1600_PXPENC        0x88u  /* pull enable clear     */
#define X1600_PZGID2LD      0xF0u  /* shadow: select bank   */

/* 5-bit UAE function code: [DEG][INT][MSK][PAT1][PAT0]. */
#define X1600_GPIO_FUNC_0   0x0100u /* device function 0        */
#define X1600_GPIO_FUNC_1   0x0101u
#define X1600_GPIO_FUNC_2   0x0102u
#define X1600_GPIO_FUNC_3   0x0103u
#define X1600_GPIO_OUTPUT0  0x0104u /* gpio out, level 0        */
#define X1600_GPIO_OUTPUT1  0x0105u /* gpio out, level 1        */
#define X1600_GPIO_INPUT    0x0106u /* gpio input               */
#define X1600_GPIO_FUNC_FLAG 0x0100u

#define X1600_GPIO_PULL_NONE 0      /* high-Z                   */
#define X1600_GPIO_PULL_UP   1      /* X1600: pull enabled      */

/* Global pin numbers: PA 0-31, PB 32-63, PC 64-95, PD 96-127. */
#define X1600_GPIO_PA(n)    ((0u * 32u) + (n))
#define X1600_GPIO_PB(n)    ((1u * 32u) + (n))
#define X1600_GPIO_PC(n)    ((2u * 32u) + (n))
#define X1600_GPIO_PD(n)    ((3u * 32u) + (n))

/* ---- INTC (irq-ingenic.c, 0x20 stride per 32-irq bank) ---------------- */

#define X1600_INTC_ISR      0x00u
#define X1600_INTC_IMR      0x04u
#define X1600_INTC_IMSR     0x08u  /* mask set    */
#define X1600_INTC_IMCR     0x0Cu  /* mask clear  */
#define X1600_INTC_IPR      0x10u  /* pending     */
#define X1600_INTC_BANK_OFF 0x20u

#endif /* HONTOH_X1600_REGS_H */
