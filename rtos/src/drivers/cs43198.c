/*
 * CS43198 dual DAC control (TempoTec V1) on bit-banged I2C bus 3.
 *
 * Sources: compas-kernel kit/boards/r3proii/modules/codec_cs43198_dual/
 * codec_cs43198_dual.c (register set, I2C protocol, prepare sequence) and
 * the stock V1 loader (root/module_driver/codec_cs43198_dual.sh: bus 3,
 * pwr/rst/mute gpios all -1 -> the DACs are always powered, no reset or
 * mute line is wired on this board).
 *
 * The two DACs answer at 0x30 (right channel) and 0x33 (left channel).
 * One register write is 5 bytes on the wire: the 24-bit register address
 * MSB first, one zero byte, then the 8-bit value (the compas driver's
 * "address MSB first, a zero byte, the value").
 *
 * Per-stream bring-up (configure) resets nothing on the V1 (no reset
 * gpio) and loads the register set for PCM or DSD, then re-applies the
 * volume.  Volume 0..100 maps linearly onto the 8-bit attenuation
 * registers PCM_VOL_A/B / DSD_VOL_A/B (255 = 0 dB, 0 = silence), exactly
 * the register the stock mixer controls expose.
 *
 * Internal API (single definition here; prototypes duplicated in
 * drivers/audio.c).  Not part of the public hontoh platform contract.
 */

#include <stdint.h>
#include <stddef.h>
#include "hontoh/i2c.h"

#define CS43198_BUS         X1600_I2C_BUS3
#define CS43198_ADDR_RIGHT  0x30u
#define CS43198_ADDR_LEFT   0x33u

/* Registers, 24-bit addresses (codec_cs43198_dual.c). */
#define CS43198_DSD_VOL_B   0x070000u
#define CS43198_DSD_VOL_A   0x070001u
#define CS43198_PCM_FILTER  0x090000u
#define CS43198_PCM_VOL_B   0x090001u
#define CS43198_PCM_VOL_A   0x090002u

#define CS43198_REG_END     0xFFFFFFu

struct cs43198_reg {
    uint32_t reg;
    uint8_t val;
};

/* Loaded on every configure, then patched by the PCM or DSD set below.
 * CS43198_PCM_FILTER follows the Digital Filter control (0x02 = default
 * filter) and the NOS_EN switch in the stock driver; fixed here. */
static const struct cs43198_reg cs43198_default_regs[] = {
    { 0x010006, 0x04 }, { 0x020052, 0x06 }, { 0x01000b, 0x01 },
    { 0x01000c, 0x00 }, { 0x05000a, 0x07 }, { 0x05000b, 0x0f },
    { 0x06000a, 0x07 }, { 0x06000b, 0x0f }, { 0x070000, 0xff },
    { 0x070001, 0xff }, { 0x070004, 0x02 }, { 0x070006, 0x40 },
    { 0x090000, 0x02 }, { 0x090001, 0xff }, { 0x090002, 0xff },
    { 0x090003, 0x90 }, { 0x090004, 0x00 }, { 0x0b0000, 0x06 },
    { 0x080000, 0x31 }, { 0x070002, 0xa0 }, { 0x020000, 0xae },
    { 0x09000a, 0xf0 }, { 0x09000b, 0x0c },
    { CS43198_REG_END, 0x00 },
};

static const struct cs43198_reg cs43198_dsd_regs[] = {
    { 0x180009, 0xd1 }, { 0x18000a, 0x4b }, { 0x18000b, 0xda },
    { 0x18000c, 0x7f }, { 0x18000f, 0xf7 }, { 0x180010, 0x04 },
    { 0x180019, 0xd1 }, { 0x18001a, 0x4b }, { 0x18001b, 0xda },
    { 0x18001c, 0x7f }, { 0x18001f, 0x6d }, { 0x180020, 0x02 },
    { 0x180029, 0xd1 }, { 0x18002a, 0x4b }, { 0x18002b, 0xda },
    { 0x18002c, 0x7f }, { 0x18002f, 0x84 }, { 0x180030, 0x02 },
    { 0x180039, 0xd1 }, { 0x18003a, 0x4b }, { 0x18003b, 0xda },
    { 0x18003c, 0x7f }, { 0x18003f, 0xbf }, { 0x180040, 0x01 },
    { CS43198_REG_END, 0xff },
};

static const struct cs43198_reg cs43198_pcm_regs[] = {
    { 0x180009, 0x2f }, { 0x18000a, 0xb4 }, { 0x18000b, 0x25 },
    { 0x18000c, 0x80 }, { 0x18000f, 0x09 }, { 0x180010, 0xfb },
    { 0x180019, 0x2f }, { 0x18001a, 0xb4 }, { 0x18001b, 0x25 },
    { 0x18001c, 0x80 }, { 0x18001f, 0x93 }, { 0x180020, 0xfd },
    { 0x180029, 0x2f }, { 0x18002a, 0xb4 }, { 0x18002b, 0x25 },
    { 0x18002c, 0x80 }, { 0x18002f, 0x7c }, { 0x180030, 0xfd },
    { 0x180039, 0x2f }, { 0x18003a, 0xb4 }, { 0x18003b, 0x25 },
    { 0x18003c, 0x80 }, { 0x18003f, 0x41 }, { 0x180040, 0xfe },
    { CS43198_REG_END, 0xff },
};

static struct {
    int inited;
    int dsd_en;             /* DSD (DoP) requested for the next configure */
    uint8_t vol;            /* cached attenuation register (255 = 0 dB) */
    int muted;
} cs;

/* Internal API, defined here (see file comment):
 *
 *   int  x1600_cs43198_init(void);
 *   int  x1600_cs43198_configure(uint32_t rate);
 *   int  x1600_cs43198_set_volume(uint8_t percent);
 *   int  x1600_cs43198_set_mute(int mute);
 *   void x1600_cs43198_set_dsd_mode(int en);
 */

/* One register write: address MSB first, a zero byte, the value. */
static int cs_write_reg(uint8_t addr7, uint32_t reg, uint8_t val)
{
    uint8_t buf[5];

    buf[0] = (uint8_t)(reg >> 16);
    buf[1] = (uint8_t)(reg >> 8);
    buf[2] = (uint8_t)reg;
    buf[3] = 0;
    buf[4] = val;
    return x1600_i2c_transfer(CS43198_BUS, addr7, buf, sizeof(buf), 0, 0);
}

/* Left DAC first, the right one's status decides (compas
 * cs43198_write_reg_both). */
static int cs_write_reg_both(uint32_t reg, uint8_t val)
{
    cs_write_reg(CS43198_ADDR_LEFT, reg, val);
    return cs_write_reg(CS43198_ADDR_RIGHT, reg, val);
}

static void cs_write_reg_array(const struct cs43198_reg *r)
{
    for (; r->reg != CS43198_REG_END; r++)
        cs_write_reg_both(r->reg, r->val);
}

/* DRE enable sequence (compas cs43198_dre_enable), always enabled as the
 * stock driver default (dre_enable = 1). */
static void cs_dre_enable(int en)
{
    cs_write_reg_both(0x010010, 0x99);
    if (en) {
        cs_write_reg_both(0x0c0001, 1);
        cs_write_reg_both(0x010010, 0);
        cs_write_reg_both(0x010010, 0x99);
        cs_write_reg_both(0x0c0056, 0x2f);
    } else {
        cs_write_reg_both(0x0c0001, 0);
    }
    cs_write_reg_both(0x010010, 0);
}

/* The speed setting for a PCM rate (compas cs43198_pcm_speed). */
static uint8_t cs_pcm_speed(uint32_t rate)
{
    switch (rate) {
    case 32000u:  return 0;
    case 48000u:  return 2;
    case 88200u:  return 3;
    case 96000u:  return 4;
    case 176400u: return 5;
    case 192000u: return 6;
    case 352800u: return 7;
    case 384000u: return 8;
    default:      return 1; /* 44.1 kHz and anything else */
    }
}

/* Volume attenuation register for a 0..100 percentage. */
static uint8_t cs_vol_reg(uint8_t percent)
{
    uint32_t v = (uint32_t)percent * 255u / 100u;

    if (v > 255u)
        v = 255u;
    return (uint8_t)v;
}

/* Writes the cached volume to all four volume registers of one DAC
 * (compas cs43198_write_left_vol / cs43198_write_right_vol). */
static int cs_write_vol(uint8_t addr7, uint8_t vol)
{
    int ret = 0;

    ret |= cs_write_reg(addr7, CS43198_PCM_VOL_A, vol);
    ret |= cs_write_reg(addr7, CS43198_PCM_VOL_B, vol);
    ret |= cs_write_reg(addr7, CS43198_DSD_VOL_A, vol);
    ret |= cs_write_reg(addr7, CS43198_DSD_VOL_B, vol);
    return ret;
}

int x1600_cs43198_init(void)
{
    if (cs.inited)
        return 0;

    /* 100 kHz is plenty for the handful of register writes per stream and
     * safe for a bit-banged bus. */
    if (x1600_i2c_init(CS43198_BUS, 100000u) != 0)
        return -1;

    cs.dsd_en = 0;
    cs.vol = 255;
    cs.muted = 0;

    /* Probe both DACs with a harmless volume write (0 dB). */
    if (cs_write_vol(CS43198_ADDR_LEFT, 255) != 0)
        return -1;
    if (cs_write_vol(CS43198_ADDR_RIGHT, 255) != 0)
        return -1;

    cs.inited = 1;
    return 0;
}

/* Full register load for a stream at `rate`, PCM or DSD (compas
 * cs43198_dai_prepare without the reset gpio pulse, which the V1 does
 * not wire).  The stock card passes the DoP frame rate when DSD is on;
 * DSD support here is the register-load stub requested for V1. */
int x1600_cs43198_configure(uint32_t rate)
{
    uint8_t speed;

    if (!cs.inited)
        return -1;

    cs_write_reg_array(cs43198_default_regs);

    if (cs.dsd_en) {
        cs_write_reg_array(cs43198_dsd_regs);
        cs_dre_enable(1);
        cs_write_reg(CS43198_ADDR_LEFT, 0x070006, 0x89);
        cs_write_reg(CS43198_ADDR_RIGHT, 0x070006, 0x89);
        /* Speed for the DSD frame rate: 352800 -> 1, 705600 -> 2. */
        speed = (rate == 352800u) ? 1 : (rate == 705600u) ? 2 : 0;
        cs_write_reg_both(0x010006, 0x04);
        cs_write_reg_both(0x070004, (uint8_t)((speed << 2) | 0x12));
        cs_write_reg_both(0x020000, 0xce);
    } else {
        cs_write_reg_array(cs43198_pcm_regs);
        cs_dre_enable(1);
        cs_write_reg(CS43198_ADDR_LEFT, 0x090004, 0);
        cs_write_reg(CS43198_ADDR_RIGHT, 0x090004, 0);
        cs_write_reg_both(0x070004, 0x02);
        cs_write_reg_both(0x01000b, cs_pcm_speed(rate));
    }

    /* Re-apply volume after the register load (compas does the same). */
    if (cs_write_vol(CS43198_ADDR_LEFT, cs.muted ? 0 : cs.vol) != 0)
        return -1;
    if (cs_write_vol(CS43198_ADDR_RIGHT, cs.muted ? 0 : cs.vol) != 0)
        return -1;
    return 0;
}

int x1600_cs43198_set_volume(uint8_t percent)
{
    uint8_t vol;

    if (!cs.inited)
        return -1;
    vol = cs_vol_reg(percent);
    cs.vol = vol;
    if (cs.muted)
        return 0;
    if (cs_write_vol(CS43198_ADDR_LEFT, vol) != 0)
        return -1;
    if (cs_write_vol(CS43198_ADDR_RIGHT, vol) != 0)
        return -1;
    return 0;
}

/* Mute = full attenuation on the volume registers; the stock driver's
 * "Mute Output"/"Soft Mute" controls are no-ops and the V1 has no mute
 * gpio, so the volume register is the only lever. */
int x1600_cs43198_set_mute(int mute)
{
    uint8_t vol;

    if (!cs.inited)
        return -1;
    mute = (mute != 0);
    if (mute == cs.muted)
        return 0;
    cs.muted = mute;
    vol = mute ? 0u : cs.vol;
    if (cs_write_vol(CS43198_ADDR_LEFT, vol) != 0)
        return -1;
    if (cs_write_vol(CS43198_ADDR_RIGHT, vol) != 0)
        return -1;
    return 0;
}

/* Selects the register set loaded by the next configure: 1 = DSD (DoP).
 * Register writes only happen on configure, like the stock driver. */
void x1600_cs43198_set_dsd_mode(int en)
{
    cs.dsd_en = (en != 0);
}
