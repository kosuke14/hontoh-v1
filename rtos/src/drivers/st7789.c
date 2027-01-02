/*
 * ST7789V 240x320 panel driver (Sonix V1) on the X1600E DPU smart-LCD
 * 8080 8-bit bus.  Implements hontoh/display.h.
 *
 * Panel facts, all taken from the stock V1 rootfs:
 *   - The panel-data module lcd_st7789_8080_8bit.ko carries a 72-entry
 *     command table (st7789_8080_8bit_data_table, extracted from the
 *     .ko .data section; production entry encoding there is
 *     0 = parameter, 1 = command, 2 = udelay) which is reproduced
 *     verbatim below as st7789_init_table.
 *   - MADCTL (0x36) parameter 0x00: portrait 240x320, top-left origin,
 *     top-to-bottom row scan, RGB byte order (no BGR swap, no row/column
 *     exchange).  This matches the stock framebuffer orientation.
 *   - COLMOD 0x3A = 0x05: 16 bits/pixel, RGB565.  Over the 8-bit bus a
 *     pixel is written high byte first (R[4:0]|G[5:3] then G[2:0]|B[4:0]),
 *     which is what the DPU's FMT_EN 565-serialiser produces for the
 *     16-bit framebuffer words the stock RDMA path streams.
 *   - Power-on (module st7789_8080_8bit_power_on): regulators bldo1 and
 *     bldo2 on, CS=1, RD=1, RST=0 for 120 ms, RST=1, CS=0, then the
 *     command table (starting with 0x11 sleep-out + 120 ms delay).
 *   - Full-frame GRAM window pre-programmed by the table: CASET 0..239,
 *     RASET 0..319; per-flush windows re-program 0x2A/0x2B anyway.
 *
 * The framebuffer is a cached static RGB565 buffer; only the CPU touches
 * it (transfers read it directly), so no cache maintenance is needed.
 *
 * Assumption note: pixel data is pushed one 16-bit RGB565 word per
 * DC_SLCD_REG_IF write with DC_SLCD_CFG.FMT_EN set, trusting the DPU to
 * serialise it into two 8-bit bus bytes (the same engine the stock RDMA
 * mode streams framebuffer words through).  If real hardware shows
 * byte-swapped/shifted colours, build with
 * -DHONTOH_ST7789_PIXEL_BYTES=1: pixels are then sent as two explicit
 * raw bytes (high then low) without FMT_EN.
 */
#include <stdint.h>
#include <stddef.h>

#include "hontoh/platform.h"
#include "hontoh/display.h"
#include "hontoh/power.h"
#include "hontoh/backlight.h"

/*
 * Internal low-level interface provided by rtos/src/platform/x1600/lcd.c.
 * Kept as a plain prototype block (no shared private header) so the
 * display driver stays within its two-file scope.
 */
int  x1600_lcd_slcd_init(void);
int  x1600_lcd_slcd_send_cmd(uint8_t cmd);
int  x1600_lcd_slcd_send_prm(uint8_t prm);
int  x1600_lcd_slcd_data_begin(void);
int  x1600_lcd_slcd_pixel(uint16_t px);
void x1600_lcd_slcd_data_end(void);
void x1600_lcd_delay_us(uint32_t us);
void x1600_lcd_delay_ms(uint32_t ms);
void x1600_lcd_panel_gpio_init(void);
void x1600_lcd_panel_cs(int level);
void x1600_lcd_panel_rst(int level);
void x1600_lcd_panel_rd(int level);

/* ---- ST7789 command bytes ------------------------------------------- */

#define ST7789_CMD_SLPIN   0x10u /* sleep in                        */
#define ST7789_CMD_SLPOUT  0x11u /* sleep out                       */
#define ST7789_CMD_INVOFF  0x20u
#define ST7789_CMD_INVON   0x21u /* stock enables inversion         */
#define ST7789_CMD_DISPOFF 0x28u
#define ST7789_CMD_DISPON  0x29u
#define ST7789_CMD_CASET   0x2Au /* column address set              */
#define ST7789_CMD_RASET   0x2Bu /* row address set                 */
#define ST7789_CMD_RAMWR   0x2Cu /* memory write (stock write_gram) */
#define ST7789_CMD_MADCTL  0x36u /* memory data access control      */
#define ST7789_CMD_COLMOD  0x3Au /* interface pixel format          */

/* MADCTL bits (only relevant ones for this panel). */
#define ST7789_MADCTL_MX   0x40u /* column address order            */
#define ST7789_MADCTL_MY   0x80u /* row address order               */
#define ST7789_MADCTL_MV   0x20u /* row/column exchange             */
#define ST7789_MADCTL_ML   0x10u
#define ST7789_MADCTL_BGR  0x08u /* RGB <-> BGR                     */

/* Stock orientation: MADCTL = 0x00 (portrait, normal scan, RGB). */
#define ST7789_MADCTL_V1   0x00u

/* ---- Init table (stock lcd_st7789_8080_8bit.ko, verbatim) ------------ */

enum {
    ST7789_T_CMD  = 0,   /* command byte                        */
    ST7789_T_PRM  = 1,   /* parameter byte for previous command  */
    ST7789_T_WAIT = 2,   /* value = delay in us                  */
};

static const struct st7789_table_entry {
    uint8_t  type;
    uint32_t value;
} st7789_init_table[] = {
    { ST7789_T_CMD, 0x11 },                     /* sleep out            */
    { ST7789_T_WAIT, 120000u },                 /* stock 120 ms delay   */

    { ST7789_T_CMD, 0xB2 },                     /* porch control        */
    { ST7789_T_PRM, 0x0C }, { ST7789_T_PRM, 0x0C },
    { ST7789_T_PRM, 0x00 }, { ST7789_T_PRM, 0x33 },
    { ST7789_T_PRM, 0x33 },

    { ST7789_T_CMD, 0x35 }, { ST7789_T_PRM, 0x00 }, /* TE on, line 0    */

    { ST7789_T_CMD, 0x36 }, { ST7789_T_PRM, ST7789_MADCTL_V1 },

    { ST7789_T_CMD, 0x3A }, { ST7789_T_PRM, 0x05 }, /* RGB565           */

    { ST7789_T_CMD, 0xB7 }, { ST7789_T_PRM, 0x06 }, /* gate control     */
    { ST7789_T_CMD, 0xBB }, { ST7789_T_PRM, 0x20 }, /* VCOM setting     */
    { ST7789_T_CMD, 0xC0 }, { ST7789_T_PRM, 0x2C }, /* LCM control      */
    { ST7789_T_CMD, 0xC2 }, { ST7789_T_PRM, 0x01 }, /* VDV/VRH enable   */
    { ST7789_T_CMD, 0xC3 }, { ST7789_T_PRM, 0x0F }, /* VRH set          */
    { ST7789_T_CMD, 0xC6 }, { ST7789_T_PRM, 0x0F }, /* frame rate 60 Hz */

    { ST7789_T_CMD, 0xD0 },                     /* power control A      */
    { ST7789_T_PRM, 0xA4 }, { ST7789_T_PRM, 0xA1 },
    { ST7789_T_CMD, 0xD6 }, { ST7789_T_PRM, 0xA1 }, /* panel-specific   */

    { ST7789_T_CMD, 0xE0 },                     /* gamma +              */
    { ST7789_T_PRM, 0xF0 }, { ST7789_T_PRM, 0x06 }, { ST7789_T_PRM, 0x0E },
    { ST7789_T_PRM, 0x08 }, { ST7789_T_PRM, 0x09 }, { ST7789_T_PRM, 0x17 },
    { ST7789_T_PRM, 0x37 }, { ST7789_T_PRM, 0x54 }, { ST7789_T_PRM, 0x4C },
    { ST7789_T_PRM, 0x39 }, { ST7789_T_PRM, 0x14 }, { ST7789_T_PRM, 0x12 },
    { ST7789_T_PRM, 0x2F }, { ST7789_T_PRM, 0x34 },

    { ST7789_T_CMD, 0xE1 },                     /* gamma -              */
    { ST7789_T_PRM, 0xF0 }, { ST7789_T_PRM, 0x0F }, { ST7789_T_PRM, 0x14 },
    { ST7789_T_PRM, 0x0C }, { ST7789_T_PRM, 0x0A }, { ST7789_T_PRM, 0x04 },
    { ST7789_T_PRM, 0x37 }, { ST7789_T_PRM, 0x43 }, { ST7789_T_PRM, 0x4C },
    { ST7789_T_PRM, 0x36 }, { ST7789_T_PRM, 0x12 }, { ST7789_T_PRM, 0x14 },
    { ST7789_T_PRM, 0x2D }, { ST7789_T_PRM, 0x36 },

    /* Full-screen GRAM window (stock table values). */
    { ST7789_T_CMD, 0x2A },
    { ST7789_T_PRM, 0x00 }, { ST7789_T_PRM, 0x00 },
    { ST7789_T_PRM, 0x00 }, { ST7789_T_PRM, 0xEF },
    { ST7789_T_CMD, 0x2B },
    { ST7789_T_PRM, 0x00 }, { ST7789_T_PRM, 0x00 },
    { ST7789_T_PRM, 0x01 }, { ST7789_T_PRM, 0x3F },

    { ST7789_T_CMD, 0x21 },                     /* inversion on (stock) */
    { ST7789_T_CMD, 0x29 },                     /* display on           */
};

/* ---- State ----------------------------------------------------------- */

static uint16_t display_fb[HONTOH_SCREEN_WIDTH * HONTOH_SCREEN_HEIGHT]
    __attribute__((aligned(16)));
static int display_ready;

/* ---- Panel power-up -------------------------------------------------- */

/* bldo1/bldo2 feed the panel (stock lcd_regulator_name/lcd_regulator_name1,
 * enabled by lcd_st7789_8080_8bit.ko). */
static int panel_power_on(void)
{
    int ret = 0;

    ret |= hontoh_power_regulator_set_voltage("bldo1", 3300u);
    ret |= hontoh_power_regulator_set_voltage("bldo2", 3300u);
    ret |= hontoh_power_regulator_enable("bldo1", 1);
    ret |= hontoh_power_regulator_enable("bldo2", 1);
    return ret == 0 ? 0 : -1;
}

/* Reset pulse and bus idle levels, as lcd_st7789_8080_8bit_power_on does:
 * CS=1, RD=1, RST low 120 ms, RST high, then CS low to start the command
 * stream.  (A short post-reset settle is added; the ST7789 needs ~5 ms
 * between reset release and sleep-out.) */
static void panel_reset(void)
{
    x1600_lcd_panel_cs(1);
    x1600_lcd_panel_rd(1);
    x1600_lcd_panel_rst(0);
    x1600_lcd_delay_ms(120);
    x1600_lcd_panel_rst(1);
    x1600_lcd_delay_ms(10);
    x1600_lcd_panel_cs(0);
}

static int panel_send_table(void)
{
    uint32_t i;
    int ret = 0;

    for (i = 0; i < sizeof(st7789_init_table) / sizeof(st7789_init_table[0]);
         i++) {
        const struct st7789_table_entry *e = &st7789_init_table[i];

        switch (e->type) {
        case ST7789_T_CMD:
            ret |= x1600_lcd_slcd_send_cmd((uint8_t)e->value);
            break;
        case ST7789_T_PRM:
            ret |= x1600_lcd_slcd_send_prm((uint8_t)e->value);
            break;
        default:
            x1600_lcd_delay_us(e->value);
            break;
        }
    }
    return ret;
}

/* ---- Window addressing ------------------------------------------------ */

static int panel_set_window(uint16_t x0, uint16_t y0, uint16_t x1, uint16_t y1)
{
    int ret = 0;

    ret |= x1600_lcd_slcd_send_cmd(ST7789_CMD_CASET);
    ret |= x1600_lcd_slcd_send_prm((uint8_t)(x0 >> 8));
    ret |= x1600_lcd_slcd_send_prm((uint8_t)(x0 & 0xFFu));
    ret |= x1600_lcd_slcd_send_prm((uint8_t)(x1 >> 8));
    ret |= x1600_lcd_slcd_send_prm((uint8_t)(x1 & 0xFFu));

    ret |= x1600_lcd_slcd_send_cmd(ST7789_CMD_RASET);
    ret |= x1600_lcd_slcd_send_prm((uint8_t)(y0 >> 8));
    ret |= x1600_lcd_slcd_send_prm((uint8_t)(y0 & 0xFFu));
    ret |= x1600_lcd_slcd_send_prm((uint8_t)(y1 >> 8));
    ret |= x1600_lcd_slcd_send_prm((uint8_t)(y1 & 0xFFu));

    ret |= x1600_lcd_slcd_send_cmd(ST7789_CMD_RAMWR);
    return ret;
}

/* ---- display.h API ---------------------------------------------------- */

int x1600_display_init(void)
{
    int ret;

    if (display_ready)
        return 0;

    /* Stage-1 already brought the panel, SLCD and backlight up and marked
     * the handoff word.  Adopt that live panel: do not reset it (the white
     * boot splash stays visible until the first UI frame) and do not depend
     * on the PMIC/I2C answering a second time.  If the panel init itself
     * ran inside this image, display_ready is set below. */
    if (*(volatile uint32_t *)(uintptr_t)HONTOH_DISPLAY_HANDOFF_ADDR ==
        HONTOH_DISPLAY_HANDOFF_MAGIC) {
        display_ready = 1;
        return 0;
    }

    if (panel_power_on() != 0)
        return -1;
    (void)hontoh_backlight_init();

    /* DPU smart-LCD engine: gates, ~5 MHz pixel clock, 8080 8-bit
     * 565 mode, panel bus GPIOs (PA0-7 data, PA25 DC, PA26 WR, PA27 TE
     * as device function; PA24 RD, PB04 CS, PB05 RST as GPIOs). */
    ret = x1600_lcd_slcd_init();
    if (ret != 0)
        return -1;

    panel_reset();
    if (panel_send_table() != 0)
        return -2;

    /* Framebuffer starts black; push it so the panel shows a defined
     * picture (with the stock INVON setting, RAM 0x0000 renders black). */
    for (uint32_t i = 0;
         i < HONTOH_SCREEN_WIDTH * (uint32_t)HONTOH_SCREEN_HEIGHT; i++)
        display_fb[i] = 0x0000u;

    /* Mark ready before flushing: x1600_display_flush_src() ignores
     * requests until the panel is fully initialised. */
    display_ready = 1;
    x1600_display_flush(NULL);
    /* Keep the glass lit from the first panel init; the player's power
     * manager applies the user's saved brightness later. */
    hontoh_backlight_set(100);

    /* Publish the same handoff a later initialisation (or stage-1) would. */
    *(volatile uint32_t *)(uintptr_t)HONTOH_DISPLAY_HANDOFF_ADDR =
        HONTOH_DISPLAY_HANDOFF_MAGIC;
    return 0;
}

uint16_t *x1600_display_fb(void)
{
    return display_fb;
}

uint32_t x1600_display_stride_px(void)
{
    return HONTOH_SCREEN_WIDTH;
}

void x1600_display_flush_src(const uint16_t *fb, const struct hontoh_rect *r)
{
    struct hontoh_rect clip;
    uint16_t x, y;
    const uint16_t *src;

    if (!display_ready || !fb)
        return;

    if (r == NULL) {
        clip.x = 0;
        clip.y = 0;
        clip.w = HONTOH_SCREEN_WIDTH;
        clip.h = HONTOH_SCREEN_HEIGHT;
    } else {
        clip = *r;
    }

    /* Clip against the panel. */
    if (clip.x >= HONTOH_SCREEN_WIDTH || clip.y >= HONTOH_SCREEN_HEIGHT)
        return;
    if (clip.w == 0u || clip.h == 0u)
        return;
    if (clip.x + clip.w > HONTOH_SCREEN_WIDTH)
        clip.w = HONTOH_SCREEN_WIDTH - clip.x;
    if (clip.y + clip.h > HONTOH_SCREEN_HEIGHT)
        clip.h = HONTOH_SCREEN_HEIGHT - clip.y;

    if (panel_set_window(clip.x, clip.y,
                         (uint16_t)(clip.x + clip.w - 1u),
                         (uint16_t)(clip.y + clip.h - 1u)) != 0)
        return;

    if (x1600_lcd_slcd_data_begin() != 0)
        return;

    src = fb + (uint32_t)clip.y * HONTOH_SCREEN_WIDTH + clip.x;
    for (y = 0; y < clip.h; y++) {
        for (x = 0; x < clip.w; x++) {
#if HONTOH_ST7789_PIXEL_BYTES
            /* Fallback byte mode: two explicit raw bytes, high first
             * (ST7789 16-bit write order over the 8-bit bus). */
            if (x1600_lcd_slcd_send_prm((uint8_t)(*src >> 8)) != 0 ||
                x1600_lcd_slcd_send_prm((uint8_t)(*src & 0xFFu)) != 0) {
                x1600_lcd_slcd_data_end();
                return;
            }
            src++;
#else
            if (x1600_lcd_slcd_pixel(*src) != 0) {
                x1600_lcd_slcd_data_end();
                return;
            }
            src++;
#endif
        }
        src += HONTOH_SCREEN_WIDTH - clip.w;
    }

    x1600_lcd_slcd_data_end();
}

void x1600_display_flush(const struct hontoh_rect *r)
{
    x1600_display_flush_src(display_fb, r);
}

void x1600_display_set_backlight(uint8_t percent)
{
    hontoh_backlight_set(percent);
}
