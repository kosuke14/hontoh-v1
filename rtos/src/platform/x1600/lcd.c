/*
 * X1600E display-controller (DPU/LCDC) bring-up for the ST7789V 240x320
 * panel wired as an 8-bit 8080 "smart LCD" (SLCD) on the Sonix V1 board.
 *
 * Hardware path (evidence):
 *   - Stock V1 rootfs loads soc_fb.ko (jzfb/lcdc from
 *     module_driver/soc/x1600/fb/) plus the panel-data module
 *     lcd_st7789_8080_8bit.ko.  The panel module only supplies the
 *     command table and power GPIO/regulators; all bus transfers are
 *     done by the DPU smart-LCD block.
 *   - soc_fb.ko touches DPU registers 0xb305a000 (SLCD_CFG),
 *     0xb305a004 (WR_DUTY), 0xb305a008 (TIMING), 0xb305a00c
 *     (FRM_SIZE), 0xb305a010 (SLOW_TIME), 0xb305a014 (REG_IF) and
 *     polls 0xb305a018 (SLCD_ST bit0 BUSY) -- i.e. the X1600 DPU at
 *     0x13050000 in SLCD mode, register map confirmed by the SDK
 *     fb_stage/dpu_reg.h (DC_SLCD_* @ 0xA000..).
 *   - Stock .sh:  insmod lcd_st7789_8080_8bit.ko gpio_lcd_rst=PB05
 *     gpio_lcd_cs=PB04 gpio_lcd_rd=PA24 lcd_regulator_name="bldo1"
 *     lcd_regulator_name1="bldo2"; power_en unused (-1).
 *   - Stock dts lcd-pins group "smart-lcd-pa-8bit" (funcsel 1) =
 *     PA0..PA7 (data D0..D7) + PA25 (DC/RS) + PA26 (WR) + PA27 (TE)
 *     as DPU device function.  PA24 (RD) is NOT in the device group:
 *     it is a plain GPIO driven by the panel driver (stock module
 *     parameter gpio_lcd_rd=PA24).  CS is likewise a GPIO (PB04):
 *     SLCD_CFG.CS_EN stays 0, exactly as both soc_fb.ko and the SDK
 *     fb_stage code leave it.
 *
 * This file owns the DPU/SLCD register layer, the panel power/reset
 * GPIOs and the LCD pixel clock.  Panel knowledge (init table, window
 * addressing, pixel stream) lives in rtos/src/drivers/st7789.c.
 *
 * All MMIO goes through the kseg1 window (0xA0000000 | phys); no
 * interrupts, no DMA -- command/parameter/pixel transfers are CPU
 * writes to DC_SLCD_REG_IF with BUSY polling, the same primitive the
 * production driver and the SDK fb_stage code use.
 */
#include "hontoh/platform.h"
#include "x1600_regs.h"

/* ---- DPU (LCDC) @ 0x13050000 -- SLCD block offsets (fb_stage
 * dpu_reg.h; verified against soc_fb.ko disassembly) ----------------- */

#define X1600_DPU_BASE          0x13050000u

#define DPU_DC_CTRL             0x2000u /* display-channel control      */
#define DPU_DC_ST               0x2004u /* display-channel status       */
#define DPU_DC_CLR_ST           0x2008u /* W1C status                   */
#define DPU_DC_INTC             0x200cu /* interrupt control            */
#define DPU_DC_INT_FLAG         0x2010u /* pending interrupt flags      */
#define DPU_DC_COM_CFG          0x2014u /* common config; |= 0x30       */
#define DPU_DC_DISP_COM         0x8000u /* display interface common cfg */
#define DPU_DC_SLCD_CFG         0xA000u /* smart-lcd configuration      */
#define DPU_DC_SLCD_WR_DUTY     0xA004u /* WR duty (data/command)       */
#define DPU_DC_SLCD_TIMING      0xA008u /* TAS/TAH                      */
#define DPU_DC_SLCD_FRM_SIZE    0xA00Cu /* frame size (h<<16 | w)       */
#define DPU_DC_SLCD_SLOW_TIME   0xA010u /* TE slow time                 */
#define DPU_DC_SLCD_REG_IF      0xA014u /* command/parameter/data port  */
#define DPU_DC_SLCD_ST          0xA018u /* status, bit0 = BUSY          */

/* DC_SLCD_REG_IF bits [31:30] select what CONTENT [23:0] means.
 * Values confirmed from the soc_fb.ko send loop: command writes OR
 * 0x80000000, parameter writes OR 0x40000000, pixel data writes 0. */
#define SLCD_REG_FLAG_DATA      0x00000000u /* pixel data (DC high)     */
#define SLCD_REG_FLAG_PRM       0x40000000u /* parameter (DC high)      */
#define SLCD_REG_FLAG_CMD       0x80000000u /* command   (DC low)       */
#define SLCD_REG_CONTENT_MSK    0x00FFFFFFu

/* DC_SLCD_CFG bits (fb_stage dpu_reg.h, stock jzfb_blank and compas
 * soc_fb.c).  The V1 ST7789V panel is wired as 8080 type B, so the
 * register value is 0x01100140: DC_DBI_TYPE=010 (8080, bits[25:23]),
 * TE anti-jitter (bit20), WR sample on posedge (bit8), TE polarity
 * (bit6), 565 data format, 8-bit widths, CS by GPIO (0x10000 stays 0),
 * RDY/TE waits off. */
#define SLCD_CFG_CWIDTH_MSK     0x00000007u /* command width (0 = 8b)   */
#define SLCD_CFG_DWIDTH_MSK     0x00000038u /* data width    (0 = 8b)   */
#define SLCD_CFG_TE_DP          0x00000040u /* TE sample polarity       */
#define SLCD_CFG_WR_DP          0x00000100u /* WR sample on posedge     */
#define SLCD_CFG_CS_EN          0x00010000u /* 1 = DPU drives CS (off)  */
#define SLCD_CFG_TE_ANTI_JIT    0x00100000u /* TE anti-jitter (bit20)   */
#define SLCD_CFG_DBI_8080       0x01000000u /* DC_DBI_TYPE = 010        */
#define SLCD_CFG_FMT_EN         0x04000000u /* content = pixel (convert)*/

/* DC_DISP_COM: bits[1:0] IF_SEL = 0b010 for SLCD; bits 5 and 6 are
 * set by both stock jzfb_blank and compas soc_fb.c (0x62 with dither
 * off and no colour dither fields).  Stock writes 0x62, not 0x12. */
#define DPU_DISP_COM_SLCD       0x00000062u

/* ---- CPM: LCD pixel clock ------------------------------------------ */

/* CPM_LPCDR (soc-x1600/cpm.h = 0x64).  div_lcd = bits[7:0] (div = field
 * + 1), CE bit29, busy bit28, stop bit27 (clk-x1600.c DIV entry:
 * shift 0, width 8, busy 28, en 29, stop 27); mux_lcd = bits[31:30]
 * (0 = sclka, 1 = mpll, 2 = epll). */
#define X1600_CPM_LPCDR         X1600_CPM(0x64u)
#define LPCDR_DIV_MSK           0x000000FFu
#define LPCDR_BIT26             0x04000000u /* cleared for this panel   */
#define LPCDR_STOP              (1u << 27)
#define LPCDR_BUSY              (1u << 28)
#define LPCDR_CE                (1u << 29)
#define LPCDR_MUX_MSK           0xC0000000u
#define LPCDR_MUX_MPLL          0x40000000u

#define X1600_GATE_LCD          23u   /* CLKGR0 bit 23 (clk-x1600.c)   */

/* Stock soc_fb.ko wants xres*yres*3 = 230400 Hz for the panel clock;
 * from MPLL the 8-bit divider clamps to parent/256, about 5 MHz.  Run
 * near 5 MHz so the 8080 WR strobe keeps the same wide margin as stock
 * (at 30 MHz it sits on the ST7789V 66 ns write-cycle limit). */
#define LCD_PIXCLK_TARGET_HZ     5000000u
#define LCD_PIXCLK_MIN_HZ        1000000u  /* sanity floor for the PLL */

/* ---- Panel power/control GPIOs (stock lcd_st7789_8080_8bit.sh) ----- */

#define LCD_PIN_RD              X1600_GPIO_PA(24)
#define LCD_PIN_CS              X1600_GPIO_PB(4)
#define LCD_PIN_RST             X1600_GPIO_PB(5)

/* smart-lcd-pa-8bit device-function group: PA0..PA7 data, PA25 DC,
 * PA26 WR, PA27 TE.  funcsel 1 -> UAE code 0x0101 (X1600_GPIO_FUNC_1),
 * pull disabled (soc_fb.ko uses gpio_port_set_func(0, pins, 0x8101)). */
static const uint32_t lcd_slcd_pins[] = {
    X1600_GPIO_PA(0),  X1600_GPIO_PA(1),  X1600_GPIO_PA(2),
    X1600_GPIO_PA(3),  X1600_GPIO_PA(4),  X1600_GPIO_PA(5),
    X1600_GPIO_PA(6),  X1600_GPIO_PA(7),
    X1600_GPIO_PA(25), X1600_GPIO_PA(26), X1600_GPIO_PA(27),
};

/* ---- Small helpers -------------------------------------------------- */

static volatile uint32_t *dpu_reg(uint32_t off)
{
    return x1600_reg32(X1600_DPU_BASE + off);
}

static uint32_t dpu_rd(uint32_t off)
{
    return *dpu_reg(off);
}

static void dpu_wr(uint32_t off, uint32_t v)
{
    *dpu_reg(off) = v;
}

void x1600_lcd_delay_us(uint32_t us)
{
    uint64_t end = x1600_ost_now_us() + us;

    while ((int64_t)(x1600_ost_now_us() - end) < 0)
        ;
}

void x1600_lcd_delay_ms(uint32_t ms)
{
    while (ms--)
        x1600_lcd_delay_us(1000u);
}

/* ---- LCD pixel clock ------------------------------------------------ */

/* MPLL rate from CPMPCR (same raw-field formula as cpm.c). */
static uint32_t lcd_mpll_hz(void)
{
    uint32_t pcr = x1600_rd32(X1600_CPMPCR);
    uint32_t m, n, od1, od0;

    m   = (pcr >> X1600_PLL_M_SFT) & X1600_PLL_M_MSK;
    n   = (pcr >> X1600_PLL_N_SFT) & X1600_PLL_N_MSK;
    od1 = (pcr >> X1600_PLL_OD1_SFT) & X1600_PLL_OD1_MSK;
    od0 = (pcr >> X1600_PLL_OD0_SFT) & X1600_PLL_OD0_MSK;

    if (n == 0u || od1 == 0u || od0 == 0u)
        return 0u;

    return (X1600_EXTAL_HZ / (od1 * od0) / n) * m;
}

/* Program mux_lcd = MPLL and div_lcd for ~5 MHz via the CGU CE
 * protocol (clk-div.c cgu_divider_enable: set CE, clear stop, wait
 * busy, clear CE).  Returns 0, or -1 on a busy timeout. */
static int lcd_pixclk_init(void)
{
    uint32_t parent, div, val;
    uint32_t guard = 1000000u;

    x1600_cpm_enable_gate(X1600_GATE_LCD);

    parent = lcd_mpll_hz();
    if (parent < LCD_PIXCLK_MIN_HZ)
        parent = 1400000000u;   /* CONFIG_SYS_MPLL_FREQ (x1600_base.h) */

    div = parent / LCD_PIXCLK_TARGET_HZ;
    if (div < 1u)
        div = 1u;
    if (div > 256u)
        div = 256u;

    val  = x1600_rd32(X1600_CPM_LPCDR);
    val &= ~LPCDR_DIV_MSK;
    val |= (div - 1u) & LPCDR_DIV_MSK;
    val &= ~LPCDR_MUX_MSK;
    val |= LPCDR_MUX_MPLL;
    val &= ~LPCDR_BIT26;                       /* stock SLCD setting    */
    x1600_wr32(X1600_CPM_LPCDR, val);          /* stage divider + mux   */

    val |= LPCDR_CE;                           /* latch: CE=1, stop=0   */
    val &= ~LPCDR_STOP;
    x1600_wr32(X1600_CPM_LPCDR, val);

    while ((x1600_rd32(X1600_CPM_LPCDR) & LPCDR_BUSY) != 0u)
        if (guard-- == 0u)
            return -1;

    val = x1600_rd32(X1600_CPM_LPCDR);
    val &= ~LPCDR_CE;
    x1600_wr32(X1600_CPM_LPCDR, val);

    return 0;
}

/* ---- Panel power / control GPIOs ------------------------------------ */

void x1600_lcd_panel_gpio_init(void)
{
    uint32_t i;

    for (i = 0u; i < sizeof(lcd_slcd_pins) / sizeof(lcd_slcd_pins[0]); i++)
        x1600_gpio_set_func(lcd_slcd_pins[i], X1600_GPIO_FUNC_1,
                            X1600_GPIO_PULL_NONE);

    /* CS / RST / RD: plain GPIO outputs, idle high (stock module power
     * sequence drives CS=1, RD=1 before the reset pulse). */
    x1600_gpio_set_dir(LCD_PIN_CS, 1);
    x1600_gpio_set_dir(LCD_PIN_RST, 1);
    x1600_gpio_set_dir(LCD_PIN_RD, 1);
    x1600_gpio_set_value(LCD_PIN_CS, 1);
    x1600_gpio_set_value(LCD_PIN_RST, 1);
    x1600_gpio_set_value(LCD_PIN_RD, 1);
}

void x1600_lcd_panel_cs(int level)
{
    x1600_gpio_set_value(LCD_PIN_CS, level ? 1 : 0);
}

void x1600_lcd_panel_rst(int level)
{
    x1600_gpio_set_value(LCD_PIN_RST, level ? 1 : 0);
}

void x1600_lcd_panel_rd(int level)
{
    x1600_gpio_set_value(LCD_PIN_RD, level ? 1 : 0);
}

/* ---- DPU SLCD engine ------------------------------------------------ */

/* Wait until the SLCD bus engine is idle.  Timeout is generous: one
 * 8-bit bus byte takes ~16 pixel clocks (~0.55 us at 30 MHz), the
 * longest single REG_IF transfer is a 24-bit command (3 bytes), so
 * 10 ms covers even a stopped pixel clock.  Returns 0 on idle,
 * -1 on timeout (caller aborts instead of hanging forever). */
int x1600_lcd_slcd_wait_idle(uint32_t timeout_us)
{
    uint64_t end = x1600_ost_now_us() + timeout_us;

    while ((dpu_rd(DPU_DC_SLCD_ST) & 1u) != 0u) {
        if ((int64_t)(x1600_ost_now_us() - end) >= 0)
            return -1;
    }
    return 0;
}

/* Bring the DPU up in smart-LCD (8080, 8-bit, RGB565) mode.  Register
 * values follow stock jzfb_blank / compas soc_fb.c: DISP_COM = 0x62
 * (SLCD interface, bits 5/6 set, dither off), COM_CONFIG |= 0x30,
 * SLCD_CFG = 0x01100140 (DBI type 8080, TE anti-jitter, WR/TE polarity,
 * 8-bit), WR_DUTY/TIMING/SLOW_TIME = 0, frame size 240x320. */
int x1600_lcd_slcd_init(void)
{
    int ret;

    ret = lcd_pixclk_init();
    if (ret != 0)
        return ret;

    x1600_lcd_panel_gpio_init();

    /* Common DPU init exactly as stock jzfb_blank: interrupt control
     * 0x182, clear the pending flags latched in DC_INT_FLAG, set bits
     * 4/5 of DC_COM_CONFIG (0x30).  There is no RDMA/DC_CTRL write in
     * the stock enable path. */
    dpu_wr(DPU_DC_INTC, 0x182u);
    dpu_wr(DPU_DC_CLR_ST, dpu_rd(DPU_DC_INT_FLAG));
    dpu_wr(DPU_DC_COM_CFG, dpu_rd(DPU_DC_COM_CFG) | 0x30u);

    /* Display common config: SLCD interface selected, bits 5 and 6 set
     * as both stock jzfb_blank and the working compas driver do, dither
     * disabled (bit4 clear).  Without bits 5/6 the SLCD bus does not
     * drive the panel. */
    dpu_wr(DPU_DC_DISP_COM, DPU_DISP_COM_SLCD);

    /* Smart-LCD engine: 8-bit command/data width, 8080-type DBI bus
     * (DBI_TYPE=010 as stock programs), TE anti-jitter, 565 pixel
     * format, WR sampled on rising edge, TE polarity matching stock, CS
     * by GPIO, no TE/RDY waits.  WR_DUTY/TIMING = 0 gives minimum-width
     * WR strobes, as programmed by the production driver. */
    dpu_wr(DPU_DC_SLCD_CFG,
           SLCD_CFG_DBI_8080 | SLCD_CFG_TE_ANTI_JIT |
           SLCD_CFG_WR_DP | SLCD_CFG_TE_DP);
    dpu_wr(DPU_DC_SLCD_WR_DUTY, 0u);
    dpu_wr(DPU_DC_SLCD_TIMING, 0u);
    dpu_wr(DPU_DC_SLCD_SLOW_TIME, 0u);
    dpu_wr(DPU_DC_SLCD_FRM_SIZE, (320u << 16) | 240u);

    return 0;
}

/* Send one panel command byte (DC low). */
int x1600_lcd_slcd_send_cmd(uint8_t cmd)
{
    if (x1600_lcd_slcd_wait_idle(10000u) != 0)
        return -1;

    dpu_wr(DPU_DC_SLCD_CFG,
           dpu_rd(DPU_DC_SLCD_CFG) & ~SLCD_CFG_FMT_EN);
    dpu_wr(DPU_DC_SLCD_REG_IF,
           SLCD_REG_FLAG_CMD | ((uint32_t)cmd & SLCD_REG_CONTENT_MSK));
    return 0;
}

/* Send one command parameter byte (DC high, raw byte). */
int x1600_lcd_slcd_send_prm(uint8_t prm)
{
    if (x1600_lcd_slcd_wait_idle(10000u) != 0)
        return -1;

    dpu_wr(DPU_DC_SLCD_CFG,
           dpu_rd(DPU_DC_SLCD_CFG) & ~SLCD_CFG_FMT_EN);
    dpu_wr(DPU_DC_SLCD_REG_IF,
           SLCD_REG_FLAG_PRM | ((uint32_t)prm & SLCD_REG_CONTENT_MSK));
    return 0;
}

/* Switch the engine into pixel-data mode (DC high with colour-format
 * conversion enabled).  Call once after the 0x2C "write RAM" command;
 * each x1600_lcd_slcd_pixel() then streams one RGB565 pixel as two
 * 8-bit bus bytes, exactly like the production RDMA path feeds the
 * same engine from the framebuffer. */
int x1600_lcd_slcd_data_begin(void)
{
    if (x1600_lcd_slcd_wait_idle(10000u) != 0)
        return -1;

    dpu_wr(DPU_DC_SLCD_CFG,
           dpu_rd(DPU_DC_SLCD_CFG) | SLCD_CFG_FMT_EN);
    return 0;
}

/* Push one RGB565 pixel into the SLCD data FIFO.  FMT_EN must already
 * be set (x1600_lcd_slcd_data_begin).  Returns 0 on success, -1 on BUSY
 * timeout so callers can abort the frame instead of paying the timeout
 * once per pixel (a dead/stopped SLCD would otherwise stall for minutes). */
int x1600_lcd_slcd_pixel(uint16_t px)
{
    if (x1600_lcd_slcd_wait_idle(20000u) != 0)
        return -1;

    dpu_wr(DPU_DC_SLCD_REG_IF, SLCD_REG_FLAG_DATA | (uint32_t)px);
    return 0;
}

/* Restore the engine to command/parameter mode after a pixel stream. */
void x1600_lcd_slcd_data_end(void)
{
    (void)x1600_lcd_slcd_wait_idle(100000u);
    dpu_wr(DPU_DC_SLCD_CFG,
           dpu_rd(DPU_DC_SLCD_CFG) & ~SLCD_CFG_FMT_EN);
}
