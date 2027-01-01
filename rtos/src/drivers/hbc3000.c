/*
 * HBC3000 clock hub / sound switching for the TempoTec V1 (bare metal).
 *
 * Port of compas-kernel kit/boards/r3proii/modules/sa_sound_hbc3000/
 * sa_sound_hbc3000.c (the proven register/clock/JTAG protocol for this
 * FPGA) with the stock V1 loader parameters of
 * root/module_driver/sa_sound_hbc3000.sh:
 *
 *   hbc3000_jtag_io_as_spi_io=1     the control SPI rides on the JTAG
 *                                   pins: sdo = TDI PA30, clk = TCK
 *                                   PA31, cs = TMS PA28
 *   hbc3000_jtag_tdo_as_reset=1     TDO PA29 is the run line ("reset")
 *   hbc3000_power_gpio=PA14         the FPGA's supply
 *   hbc3000_xtal_delay_power_down=1 both crystals run while the clock
 *                                   word switches; the unused one is
 *                                   powered down later (audio.c does
 *                                   it 1 s into a stream, like the
 *                                   stock sound card's delayed work)
 *   hbc3000_jtag_select=-1, share_spi=0, share_spi_cs1=-1
 *                                   no JTAG mux, no shared SPI on V1
 *
 * Verified against the stock modules: sa_sound_hbc3000.ko defaults
 * (osc_type 1, id code GW1N-1, the same dsd_i2s_table_cs43198 and
 * spdif_table entries) and x1600_tempotec_v1_sound_card.ko (codec type
 * 4 = CS43198 at probe, DAC_PWR_EN = PA11, route writes toggle GPO
 * 0x1c and GPO 0x14 with a 10 ms settle).  The V1's GPO0 pin group has
 * seven entries {0x0d..0x12, 0x14} -- the r3proii source lacks 0x14,
 * which the V1 sound card drives, so the group is taken from the stock
 * V1 module's .rodata.
 *
 * The FPGA configuration is the Gowin bitstream in hbc3000_fw /
 * hbc3000_fw_len (FS_data of the stock .ko; V1: 44032 bytes starting
 * with the "GW1N" magic and ending in the 0a 00 00 00 user code record
 * 0x0000763c + 0xff padding -- the layout compas hbc3000_fw_usercode()
 * parses).  Both symbols have weak empty defaults here; a board blob
 * overrides them at link time.
 *
 * Sequencing (stock flow, compacted for a polling bare-metal loop):
 *   init      pins only; the FPGA stays unpowered
 *   start     enable (power + JTAG load) -> set_samplerate (clock word,
 *             run line low) -> start (run line high: BCLK/LRCLK/MCLK
 *             run, the AIC slave soft reset can complete)
 *   +1 s      set_power_down(xtal_index(rate), 1)  [audio.c]
 *   stop      set_power_down(xtal_index(rate), 0) -> run line low
 *
 * Internal API, defined in hontoh/hbc3000.h.  GPIO only, busy waits on
 * x1600_ost_now_us(); no kseg1 access needed (the GPIO helpers do their
 * own register mapping).
 */

#include <stdint.h>
#include <stddef.h>
#include "hontoh/platform.h"
#include "hontoh/hbc3000.h"
#include "../platform/x1600/x1600_regs.h"	/* X1600_GPIO_* pin numbers */

/* ---- Pins (global GPIO numbers, stock V1 loader) ------------------------- */

#define HBC_PIN_TCK         X1600_GPIO_PA(31u)  /* PA31 JTAG TCK / SPI clk */
#define HBC_PIN_TDO         X1600_GPIO_PA(29u)  /* PA29 JTAG TDO / run line */
#define HBC_PIN_TDI         X1600_GPIO_PA(30u)  /* PA30 JTAG TDI / SPI sdo  */
#define HBC_PIN_TMS         X1600_GPIO_PA(28u)  /* PA28 JTAG TMS / SPI cs   */
#define HBC_PIN_POWER       X1600_GPIO_PA(14u)  /* PA14 FPGA supply         */
#define HBC_PIN_DAC_PWR     X1600_GPIO_PA(11u)  /* PA11 CS43198 DAC_PWR_EN  */

/* ---- JTAG / SPI protocol (compas sa_sound_hbc3000.c) ---------------------- */

#define IDCODE_GW1N_1       0x0900281bu
#define IDCODE_GW1N_4       0x0100381bu
#define IDCODE_GW1N_9C      0x1100481bu     /* bit 12 ignored */

#define JTAG_IDCODE         0x11u
#define JTAG_USERCODE       0x13u
#define JTAG_CONFIG_ENABLE  0x15u
#define JTAG_ERASE_SRAM     0x05u
#define JTAG_CONFIG_DISABLE 0x3au
#define JTAG_REPROGRAM      0x3cu
#define JTAG_WRITE_SRAM     0x17u
#define JTAG_NOOP           0x02u

/* Control SPI registers: bits 11-10 of a 12-bit word.  Register 0 (the
 * clock word) needs no prefix. */
#define REG_GPO0            0x400u
#define REG_GPO1            0x800u
#define REG_MISC            0xc00u

#define MISC_MODULE_PD      (1u << 9)
#define MISC_XTAL1_PD       (1u << 8)   /* the 22.5792 MHz crystal */
#define MISC_XTAL2_PD       (1u << 7)   /* the 24.576 MHz crystal */
#define MISC_LOADED         (1u << 6)
#define MISC_CLK_OFF        (1u << 5)

#define PROGRAM_TRIES       3

/* ---- Clock tables ----------------------------------------------------------
 *
 * One entry: rate + fields of the clock word.  reg is bits 11-10 (always
 * 0), xtal bit 9 (1 = the 24.576 MHz crystal), mode bits 8-7, div bits
 * 6-3 (0 /1, 1 /2, 2 /4, 3 /6, 4 /8, 5 x2, 6 /12, 7 x4); the low three
 * bits are the rate mode (0 PCM, 1 S/PDIF, 2 DoP), filled in by
 * hbc_rate_table().  Values copied verbatim from the compas source; the
 * stock V1 sa_sound_hbc3000.ko carries the identical cs43198 and spdif
 * tables (checked byte for byte).  Only the tables this board can reach
 * are ported: codec type 4 (CS43198), the es9xxx default the stock
 * module falls back to, and both S/PDIF tables.
 */

struct hbc3000_rate {
    uint32_t rate;
    uint8_t reg;
    uint8_t xtal;
    uint8_t mode;
    uint8_t div;
};

static const struct hbc3000_rate dsd_i2s_table_cs43198[] = {
    { 32000, 0, 1, 1, 6 }, { 44100, 0, 0, 1, 4 }, { 48000, 0, 1, 1, 4 },
    { 64000, 0, 1, 1, 3 }, { 88200, 0, 0, 1, 2 }, { 96000, 0, 1, 1, 2 },
    { 176400, 0, 0, 1, 1 }, { 192000, 0, 1, 1, 1 }, { 352800, 0, 0, 1, 0 },
    { 384000, 0, 1, 1, 0 }, { 705600, 0, 0, 1, 5 }, { 768000, 0, 1, 1, 5 },
    { 2822400, 0, 0, 0, 4 }, { 5644800, 0, 0, 0, 2 },
    { 11289600, 0, 0, 0, 1 }, { 22579200, 0, 0, 0, 0 },
};

static const struct hbc3000_rate dsd_i2s_table_es9xxx[] = {
    { 32000, 0, 1, 2, 6 }, { 44100, 0, 0, 1, 4 }, { 48000, 0, 1, 1, 4 },
    { 64000, 0, 1, 0, 3 }, { 88200, 0, 0, 0, 2 }, { 96000, 0, 1, 0, 2 },
    { 176400, 0, 0, 0, 1 }, { 192000, 0, 1, 0, 1 }, { 352800, 0, 0, 3, 0 },
    { 384000, 0, 1, 3, 0 }, { 705600, 0, 0, 3, 5 }, { 768000, 0, 1, 3, 5 },
    { 2822400, 0, 0, 0, 4 }, { 5644800, 0, 0, 0, 2 },
    { 11289600, 0, 0, 0, 1 }, { 22579200, 0, 0, 3, 0 },
    { 45158400, 0, 0, 3, 5 },
};

static const struct hbc3000_rate dsd_i2s_table_es9xxx_22M[] = {
    { 32000, 0, 1, 1, 3 }, { 44100, 0, 0, 1, 2 }, { 48000, 0, 1, 1, 2 },
    { 64000, 0, 1, 1, 1 }, { 88200, 0, 0, 1, 1 }, { 96000, 0, 1, 1, 1 },
    { 176400, 0, 0, 1, 0 }, { 192000, 0, 1, 1, 0 }, { 352800, 0, 0, 3, 5 },
    { 384000, 0, 1, 3, 5 }, { 705600, 0, 0, 3, 7 }, { 768000, 0, 1, 3, 7 },
    { 2822400, 0, 0, 1, 2 }, { 5644800, 0, 0, 1, 1 },
    { 11289600, 0, 0, 1, 0 }, { 22579200, 0, 0, 3, 5 },
};

static const struct hbc3000_rate spdif_table[] = {
    { 32000, 0, 1, 2, 6 }, { 44100, 0, 0, 1, 4 }, { 48000, 0, 1, 1, 4 },
    { 88200, 0, 0, 0, 2 }, { 96000, 0, 1, 0, 2 }, { 176400, 0, 0, 0, 1 },
    { 192000, 0, 1, 0, 1 },
};

static const struct hbc3000_rate spdif_table_22M[] = {
    { 32000, 0, 1, 0, 1 }, { 44100, 0, 0, 0, 1 }, { 48000, 0, 1, 0, 1 },
    { 88200, 0, 0, 0, 0 }, { 96000, 0, 1, 0, 0 }, { 176400, 0, 0, 0, 5 },
    { 192000, 0, 1, 0, 5 }, { 352800, 0, 0, 0, 7 }, { 384000, 0, 1, 0, 7 },
    { 705600, 0, 0, 0, 7 }, { 768000, 0, 1, 0, 7 },
};

/* The FPGA pins of the two GPO groups; bit i of the GPOx word drives
 * gpoX_pins[i].  GW1N-1 groups per the stock V1 module (gpo0 has the
 * extra 0x14 the V1 sound card drives); GW1N-9C per compas. */
static const uint8_t hbc_gpo1_pins_gw1n_1[] = {
    0x1b, 0x1c, 0x1d, 0x1e, 0x20, 0x21, 0x22, 0x23
};
static const uint8_t hbc_gpo0_pins_gw1n_1[] = {
    0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x14
};
static const uint8_t hbc_gpo1_pins_gw1n_9c[] = { 0x29 };
static const uint8_t hbc_gpo0_pins_gw1n_9c[] = {
    0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x1b, 0x27, 0x28
};

/* ---- State ------------------------------------------------------------------ */

static struct {
    int inited;             /* pins configured */
    int power;              /* power line level */
    int enabled;            /* configuration loaded */
    int codec_type;         /* 4 = CS43198 on the V1 */
    int osc_type;           /* 1 = 22.5792 + 24.576 MHz crystals */
    int spdif;
    int dsd_mode;           /* low bits for the next clock word (0/2) */
    uint32_t cur_rate;
    int cur_mode;
    uint32_t id_code;       /* as read from the FPGA */
    uint16_t misc_cfg;
    uint16_t gpo_val[2];
    uint32_t fw_len;
    uint32_t usercode;      /* set by the bitstream's 0x0a record */
} hb;

/* Weak firmware defaults: a board blob (FS_data of the stock module)
 * overrides both symbols at link time.  With the defaults the hub
 * cannot be programmed and x1600_hbc3000_enable() fails. */
__attribute__((weak)) const uint8_t  hbc3000_fw[4] = { 0 };
__attribute__((weak)) const uint32_t hbc3000_fw_len = 0u;

/* ---- Small helpers ------------------------------------------------------------ */

static void hbc_us(uint32_t us)
{
    uint64_t t0 = x1600_ost_now_us();

    while ((uint64_t)(x1600_ost_now_us() - t0) < us)
        __asm__ volatile ("nop");
}

static void hbc_power(int on)
{
    if (hb.power != (on != 0)) {
        x1600_gpio_set_value(HBC_PIN_POWER, on);
        hb.power = (on != 0);
    }
}

/* ---- JTAG, bit-banged (compas jtag_*, read on the rising edge) ---------------- */

static void jtag_tms(int tms)
{
    x1600_gpio_set_value(HBC_PIN_TCK, 0);
    x1600_gpio_set_value(HBC_PIN_TMS, tms);
    x1600_gpio_set_value(HBC_PIN_TCK, 1);
}

static void idle_to_shift_dr(void)
{
    jtag_tms(1);
    jtag_tms(0);
    jtag_tms(0);
}

static void run_test(int clocks)
{
    int i;

    for (i = 0; i < clocks; i++) {
        x1600_gpio_set_value(HBC_PIN_TCK, 0);
        x1600_gpio_set_value(HBC_PIN_TCK, 1);
    }
}

static void exit1_to_idle(void)
{
    jtag_tms(1);
    jtag_tms(0);
    run_test(1);
}

/* Test-Logic-Reset, then Run-Test/Idle. */
static void jtag_reset(void)
{
    int i;

    x1600_gpio_set_value(HBC_PIN_TMS, 1);
    for (i = 0; i < 8; i++) {
        x1600_gpio_set_value(HBC_PIN_TCK, 0);
        x1600_gpio_set_value(HBC_PIN_TCK, 1);
    }
    jtag_tms(0);
}

/* An 8-bit instruction, LSB first, from Run-Test/Idle back to it. */
static void jtag_write_inst(uint8_t inst)
{
    int i;

    jtag_tms(1);
    jtag_tms(1);
    jtag_tms(0);
    jtag_tms(0);
    hbc_us(300);
    x1600_gpio_set_value(HBC_PIN_TMS, 0);
    for (i = 0; i < 8; i++) {
        x1600_gpio_set_value(HBC_PIN_TCK, 0);
        if (i == 7)
            x1600_gpio_set_value(HBC_PIN_TMS, 1);
        x1600_gpio_set_value(HBC_PIN_TDI, (int)((inst >> i) & 1u));
        x1600_gpio_set_value(HBC_PIN_TCK, 1);
    }
    hbc_us(500);
    exit1_to_idle();
    hbc_us(300);
    run_test(7);
}

/* A 32-bit register after an instruction, LSB first. */
static uint32_t jtag_read_code(uint8_t inst)
{
    uint32_t code = 0;
    int i;

    jtag_write_inst(inst);
    idle_to_shift_dr();
    for (i = 0; i < 32; i++) {
        x1600_gpio_set_value(HBC_PIN_TCK, 0);
        if (i == 31)
            x1600_gpio_set_value(HBC_PIN_TMS, 1);
        x1600_gpio_set_value(HBC_PIN_TCK, 1);
        if (x1600_gpio_get_value(HBC_PIN_TDO) == 1)
            code |= 1u << i;
    }
    exit1_to_idle();
    return code;
}

/* JTAG for loading (0), control SPI and the run line afterwards (1).
 * V1: no jtag_select mux and no shared-SPI select; with
 * jtag_io_as_spi_io=1 the SPI simply shares the JTAG pins, and TDO
 * becomes the run line. */
static void hbc_set_jtag_io_func(int func)
{
    if (func == 1) {
        x1600_gpio_set_dir(HBC_PIN_TDO, 1);
        x1600_gpio_set_value(HBC_PIN_TDO, 0);
    } else {
        x1600_gpio_set_func(HBC_PIN_TDO, X1600_GPIO_INPUT,
                            X1600_GPIO_PULL_NONE);
    }
}

static int hbc_id_known(uint32_t id)
{
    return id == IDCODE_GW1N_1 || id == IDCODE_GW1N_4 ||
           (id & ~0x1000u) == IDCODE_GW1N_9C;
}

/* Loads the configuration into the FPGA's SRAM, unless its user code
 * shows it is there already.  0 when the FPGA is configured. */
static int hbc_jtag_program_ram(void)
{
    const uint8_t *fw = hbc3000_fw;
    uint32_t id, code, i;
    int last, bit;

    if (hb.fw_len == 0u || hb.fw_len % 256u != 0u)
        return -1;              /* no blob, or not whole 256-byte pages */

    jtag_reset();
    id = jtag_read_code(JTAG_IDCODE);
    if (!hbc_id_known(id))
        return -1;
    hb.id_code = id;

    code = jtag_read_code(JTAG_USERCODE);
    if (hb.usercode != 0u && code == hb.usercode)
        return 0;

    jtag_reset();
    jtag_write_inst(JTAG_REPROGRAM);
    jtag_write_inst(JTAG_REPROGRAM);
    jtag_write_inst(JTAG_CONFIG_ENABLE);
    jtag_write_inst(JTAG_ERASE_SRAM);
    jtag_write_inst(JTAG_ERASE_SRAM);
    jtag_write_inst(JTAG_CONFIG_DISABLE);
    jtag_write_inst(JTAG_CONFIG_ENABLE);
    jtag_write_inst(JTAG_WRITE_SRAM);
    idle_to_shift_dr();
    hbc_us(500);

    /* MSB first; TDI is only written when the bit changes, and once at
     * the start of every 256-byte page (compas). */
    x1600_gpio_set_value(HBC_PIN_TMS, 0);
    last = -1;
    for (i = 0; i < hb.fw_len; i++) {
        uint8_t b = fw[i];

        if ((i % 256u) == 0u)
            last = -1;
        for (bit = 0; bit < 8; bit++) {
            x1600_gpio_set_value(HBC_PIN_TCK, 0);
            if ((int)(b & 0x80u) != last) {
                last = (int)(b & 0x80u);
                x1600_gpio_set_value(HBC_PIN_TDI, last != 0);
            }
            x1600_gpio_set_value(HBC_PIN_TCK, 1);
            b <<= 1;
        }
    }
    hbc_us(500);
    jtag_tms(1);
    jtag_tms(1);
    jtag_tms(0);
    jtag_write_inst(JTAG_CONFIG_DISABLE);
    jtag_write_inst(JTAG_NOOP);
    jtag_reset();

    code = jtag_read_code(JTAG_USERCODE);
    if (hb.usercode == 0u || code == hb.usercode)
        return 0;
    /* The GW1N-1 reports a user code that does not match and works. */
    return (id == IDCODE_GW1N_1) ? 0 : -1;
}

/* ---- The control SPI (12-bit words, MSB first, on the JTAG pins) ---------------- */

static void hbc_spi_write(uint16_t word)
{
    int i;

    x1600_gpio_set_value(HBC_PIN_TDI, 0);
    x1600_gpio_set_value(HBC_PIN_TCK, 0);
    x1600_gpio_set_value(HBC_PIN_TMS, 0);       /* cs assert */
    for (i = 0; i < 12; i++) {
        x1600_gpio_set_value(HBC_PIN_TCK, 0);
        x1600_gpio_set_value(HBC_PIN_TDI, (int)((word >> 11) & 1u));
        word <<= 1;
        x1600_gpio_set_value(HBC_PIN_TCK, 1);
    }
    x1600_gpio_set_value(HBC_PIN_TDI, 0);
    x1600_gpio_set_value(HBC_PIN_TMS, 1);       /* cs release */
}

static void hbc_write_misc(void)
{
    hbc_spi_write((uint16_t)(REG_MISC | hb.misc_cfg));
}

static void hbc_restore_gpo(void)
{
    hbc_spi_write((uint16_t)(REG_GPO0 | hb.gpo_val[0]));
    hbc_spi_write((uint16_t)(REG_GPO1 | hb.gpo_val[1]));
}

/* ---- The user code of the bitstream ---------------------------------------------
 *
 * The configuration's 0x0a command near its end: "0a 00 00 00" and the
 * 32-bit code, followed by 0xff padding (compas hbc3000_fw_usercode).
 */
static uint32_t hbc_fw_usercode(const uint8_t *fw, uint32_t size)
{
    uint32_t from, p;

    if (size < 8u)
        return 0;
    from = (size > 1024u) ? size - 1024u : 0u;
    for (p = size - 8u;; p--) {
        if (fw[p] == 0x0au && fw[p + 1u] == 0u && fw[p + 2u] == 0u &&
            fw[p + 3u] == 0u &&
            (p + 8u == size || fw[p + 8u] == 0xffu))
            return ((uint32_t)fw[p + 4u] << 24) |
                   ((uint32_t)fw[p + 5u] << 16) |
                   ((uint32_t)fw[p + 6u] << 8) |
                   (uint32_t)fw[p + 7u];
        if (p == from)
            break;
    }
    return 0;
}

/* ---- Exported to the sound path (hontoh/hbc3000.h) ------------------------------- */

int x1600_hbc3000_init(void)
{
    if (hb.inited)
        return 0;

    hb.codec_type = 3;          /* stock module default; the card sets 4 */
    hb.osc_type = 1;            /* V1: both crystals fitted */
    hb.cur_rate = 44100;
    hb.cur_mode = HBC3000_MODE_PCM;
    hb.fw_len = hbc3000_fw_len;

    /* Power and the three drive pins low; TDO as input for the IDCODE
     * reads of the first JTAG load. */
    x1600_gpio_set_func(HBC_PIN_POWER, X1600_GPIO_OUTPUT0,
                        X1600_GPIO_PULL_NONE);
    x1600_gpio_set_value(HBC_PIN_POWER, 0);
    hb.power = 0;
    x1600_gpio_set_func(HBC_PIN_TDI, X1600_GPIO_OUTPUT0,
                        X1600_GPIO_PULL_NONE);
    x1600_gpio_set_func(HBC_PIN_TMS, X1600_GPIO_OUTPUT0,
                        X1600_GPIO_PULL_NONE);
    x1600_gpio_set_func(HBC_PIN_TCK, X1600_GPIO_OUTPUT0,
                        X1600_GPIO_PULL_NONE);
    x1600_gpio_set_func(HBC_PIN_TDO, X1600_GPIO_INPUT, X1600_GPIO_PULL_NONE);

    /* DAC_PWR_EN: driven high here, unlike the stock card which parks
     * it low until the first route select -- the bare-metal audio init
     * probes the CS43198s over I2C immediately and there is no deferred
     * codec probe to do it later. */
    x1600_gpio_set_func(HBC_PIN_DAC_PWR, X1600_GPIO_OUTPUT1,
                        X1600_GPIO_PULL_NONE);
    x1600_gpio_set_value(HBC_PIN_DAC_PWR, 1);

    hb.usercode = hbc_fw_usercode(hbc3000_fw, hb.fw_len);
    hb.inited = 1;
    return 0;
}

int x1600_hbc3000_enable(void)
{
    int i, ret = -1;

    if (x1600_hbc3000_init() != 0)
        return -1;

    if (hb.enabled) {
        /* Already loaded: clear the power-down bits only. */
        hb.misc_cfg &= (uint16_t)~(MISC_XTAL2_PD | MISC_XTAL1_PD |
                                   MISC_MODULE_PD | MISC_CLK_OFF);
        hb.misc_cfg |= MISC_LOADED;
        hbc_write_misc();
        return 0;
    }

    if (hb.fw_len == 0u)
        return -1;              /* no bitstream linked: cannot program */

    hbc_power(1);
    hbc_us(50000);
    for (i = 0; i < PROGRAM_TRIES; i++) {
        hbc_set_jtag_io_func(0);
        ret = hbc_jtag_program_ram();
        hbc_set_jtag_io_func(1);
        if (ret == 0)
            break;
        hbc_power(0);
        hbc_us(1000000);
        hbc_power(1);
        hbc_us(50000);
    }
    if (ret != 0) {
        hbc_power(0);
        return -1;
    }

    hbc_restore_gpo();
    hb.misc_cfg &= (uint16_t)~(MISC_XTAL2_PD | MISC_XTAL1_PD |
                               MISC_MODULE_PD);
    hb.misc_cfg |= MISC_LOADED;
    hbc_write_misc();
    x1600_hbc3000_start();
    hbc_us(1000);
    x1600_hbc3000_stop();
    hb.enabled = 1;

    /* Clocks for the cached rate, like compas hbc3000_enable(). */
    (void)x1600_hbc3000_set_samplerate(hb.cur_rate, hb.cur_mode);
    return 0;
}

int x1600_hbc3000_disable(void)
{
    if (!hb.inited)
        return -1;
    hbc_power(0);
    hb.enabled = 0;
    return 0;
}

int x1600_hbc3000_start(void)
{
    if (!hb.inited)
        return -1;
    /* TDO is the run line (stock hbc3000_jtag_tdo_as_reset=1). */
    x1600_gpio_set_dir(HBC_PIN_TDO, 1);
    x1600_gpio_set_value(HBC_PIN_TDO, 1);
    return 0;
}

int x1600_hbc3000_stop(void)
{
    if (!hb.inited)
        return -1;
    x1600_gpio_set_dir(HBC_PIN_TDO, 1);
    x1600_gpio_set_value(HBC_PIN_TDO, 0);
    return 0;
}

/* The clock table of the configured codec, or S/PDIF's; *low is the
 * rate mode for the clock word's low bits (compas hbc3000_rate_table).
 * Only the tables the V1 can reach are ported; unknown codec types use
 * the stock es9xxx fallback. */
static const struct hbc3000_rate *hbc_rate_table(uint32_t *n, int *low)
{
    if (hb.spdif) {
        *low = HBC3000_MODE_SPDIF;
        if (hb.osc_type == 1) {
            *n = sizeof(spdif_table) / sizeof(spdif_table[0]);
            return spdif_table;
        }
        *n = sizeof(spdif_table_22M) / sizeof(spdif_table_22M[0]);
        return spdif_table_22M;
    }

    *low = hb.dsd_mode;
    if (hb.codec_type == HBC3000_CODEC_CS43198) {
        *n = sizeof(dsd_i2s_table_cs43198) / sizeof(dsd_i2s_table_cs43198[0]);
        return dsd_i2s_table_cs43198;
    }
    if (hb.codec_type == 100 || hb.codec_type == 102) {
        *n = sizeof(dsd_i2s_table_es9xxx) / sizeof(dsd_i2s_table_es9xxx[0]);
        return dsd_i2s_table_es9xxx;
    }
    if (hb.osc_type == 1) {
        *n = sizeof(dsd_i2s_table_es9xxx) / sizeof(dsd_i2s_table_es9xxx[0]);
        return dsd_i2s_table_es9xxx;
    }
    *n = sizeof(dsd_i2s_table_es9xxx_22M) / sizeof(dsd_i2s_table_es9xxx_22M[0]);
    return dsd_i2s_table_es9xxx_22M;
}

int x1600_hbc3000_set_samplerate(uint32_t rate, int mode)
{
    const struct hbc3000_rate *t, *e = 0;
    uint32_t n, i;
    uint16_t word;
    int low;

    hb.cur_rate = rate;
    hb.cur_mode = mode;

    t = hbc_rate_table(&n, &low);
    for (i = 0; i < n; i++) {
        if (t[i].rate == rate) {
            e = &t[i];
            break;
        }
    }
    if (e == 0)
        return -1;

    word = (uint16_t)(((uint16_t)(e->reg & 3u) << 10) |
                      ((uint16_t)e->xtal << 9) |
                      ((uint16_t)(e->mode & 3u) << 7) |
                      ((uint16_t)(e->div & 15u) << 3) |
                      (uint16_t)(low & 7u));

    (void)x1600_hbc3000_stop();     /* clocks off while switching */
    /* V1 (xtal_delay_power_down=1): both crystals on for the switch;
     * the unused one is powered down later via set_power_down(). */
    hb.misc_cfg &= (uint16_t)~(MISC_XTAL1_PD | MISC_XTAL2_PD);
    hbc_write_misc();
    hbc_spi_write(word);
    return e->xtal;                 /* 1 = the 24.576 MHz crystal feeds it */
}

int x1600_hbc3000_set_codec_type(int type)
{
    if ((unsigned int)type < 10u || (unsigned int)(type - 100) < 3u)
        hb.codec_type = type;
    return hb.codec_type;
}

int x1600_hbc3000_set_spdif_mode(int spdif)
{
    hb.spdif = (spdif != 0);
    return 0;
}

int x1600_hbc3000_set_power_down(int module, int down)
{
    static const uint16_t bits[] = {
        MISC_MODULE_PD, MISC_XTAL1_PD, MISC_XTAL2_PD, MISC_LOADED,
        (uint16_t)(MISC_MODULE_PD | MISC_XTAL1_PD | MISC_XTAL2_PD |
                   MISC_LOADED),
    };

    if (!hb.inited)
        return -1;
    if ((unsigned int)module >= sizeof(bits) / sizeof(bits[0]))
        return -1;
    if (down)
        hb.misc_cfg |= bits[module];
    else
        hb.misc_cfg &= (uint16_t)~bits[module];
    hbc_write_misc();
    return 0;
}

int x1600_hbc3000_xtal_index(uint32_t rate)
{
    /* Stock playback_xtal(): crystal 2 for the 44.1 kHz family, 1 for
     * the rest (MISC numbering: XTAL1 = 22.5792, XTAL2 = 24.576). */
    return (rate % 44100u != 0u) ? 1 : 2;
}

int x1600_hbc3000_set_gpo(int gpo, int value)
{
    const uint8_t *g0, *g1;
    uint32_t n0, n1, i;

    if (hb.id_code == IDCODE_GW1N_9C) {
        g0 = hbc_gpo0_pins_gw1n_9c;
        n0 = sizeof(hbc_gpo0_pins_gw1n_9c);
        g1 = hbc_gpo1_pins_gw1n_9c;
        n1 = sizeof(hbc_gpo1_pins_gw1n_9c);
    } else {
        g0 = hbc_gpo0_pins_gw1n_1;
        n0 = sizeof(hbc_gpo0_pins_gw1n_1);
        g1 = hbc_gpo1_pins_gw1n_1;
        n1 = sizeof(hbc_gpo1_pins_gw1n_1);
    }

    for (i = 0; i < n0; i++) {
        if (gpo == (int)g0[i]) {
            hb.gpo_val[0] = (uint16_t)((hb.gpo_val[0] & ~(1u << i)) |
                                       (uint16_t)((value != 0) << i));
            if (hb.inited)
                hbc_spi_write((uint16_t)(REG_GPO0 | hb.gpo_val[0]));
            return 0;
        }
    }
    for (i = 0; i < n1; i++) {
        if (gpo == (int)g1[i]) {
            hb.gpo_val[1] = (uint16_t)((hb.gpo_val[1] & ~(1u << i)) |
                                       (uint16_t)((value != 0) << i));
            if (hb.inited)
                hbc_spi_write((uint16_t)(REG_GPO1 | hb.gpo_val[1]));
            return 0;
        }
    }
    return 0;                   /* pin in neither group: ignored, like stock */
}

int x1600_hbc3000_dac_power(int on)
{
    if (!hb.inited)
        return -1;
    x1600_gpio_set_value(HBC_PIN_DAC_PWR, on);
    return 0;
}

/* Powers the CS43198 up from off (stock dac_power_up). */
int x1600_hbc3000_dac_power_cycle(void)
{
    if (!hb.inited)
        return -1;
    x1600_gpio_set_value(HBC_PIN_DAC_PWR, 0);
    hbc_us(2000);
    x1600_gpio_set_value(HBC_PIN_DAC_PWR, 1);
    return 0;
}

/* The stock x1600_tempotec_v1_sound_card codec_board_ot_put(): on the
 * V1 the headset, line-out and 4.4 mm jack share one analogue path, so
 * routes 1..3 run the identical sequence (GPO 0x1c and GPO 0x14 low,
 * 10 ms settle, both high again); S/PDIF and 0 power the hub, the DAC
 * and the switches down.  Every write ends with the run line high,
 * like the stock card's trailing hbc3000_start(). */
void x1600_hbc3000_output_route(int route)
{
    if (!hb.inited)
        return;

    switch (route) {
    case HBC3000_ROUTE_LINEOUT:
    case HBC3000_ROUTE_HP:
    case HBC3000_ROUTE_BALANCED:
        x1600_hbc3000_set_spdif_mode(0);
        (void)x1600_hbc3000_enable();
        (void)x1600_hbc3000_dac_power_cycle();
        x1600_hbc3000_set_gpo(0x1c, 0);
        x1600_hbc3000_set_gpo(0x14, 0);
        hbc_us(10000);
        x1600_hbc3000_set_gpo(0x1c, 1);
        x1600_hbc3000_set_gpo(0x14, 1);
        break;
    case HBC3000_ROUTE_SPDIF:
    default:
        x1600_hbc3000_set_spdif_mode(1);
        (void)x1600_hbc3000_disable();
        x1600_hbc3000_dac_power(0);
        x1600_hbc3000_set_gpo(0x1c, 0);
        x1600_hbc3000_set_gpo(0x14, 0);
        break;
    }
    x1600_hbc3000_start();
}
