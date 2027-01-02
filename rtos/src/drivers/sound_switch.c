/*
 * Output / wired-remote detection for the TempoTec V1 (bare metal).
 *
 * Port of compas-kernel kit/modules/sa_sound_switch/sa_sound_switch.c
 * and kit/modules/sa_earpods_adc/sa_earpods_adc.c with the stock V1
 * loader parameters:
 *
 *   sa_sound_switch.sh: headset on ADC channel 1, adc_min=0,
 *                       adc_max=3300 mV, adc_range_state=1; no other
 *                       detector wired on this board
 *   sa_earpods_adc.sh:  buttons on ADC channel 2, play/pause 0..10 mV,
 *                       volume up 100..300 mV, volume down 400..600 mV,
 *                       mic power regulator "aldo4" (3.3 V per
 *                       axp2101.sh), 50 ms poll cadence
 *
 * Detection logic (stock switch_work_schedule): an ADC reading inside
 * [min, max) means the switch is in adc_range_state, outside means the
 * other state; a state is only reported after it was read three times
 * in a row (debounce, here without the 200 ms timer -- the poll
 * cadence is the caller's).  Mic power follows the debounced headset
 * state, like sa_earpods_adc's earpods_mic_power()/earpods_unplugged().
 *
 * SADC channels are exclusive (rtos/src/platform/x1600/sadc.c: one
 * conversion at a time); keys.c samples channel 0 from its own poll.
 * Channel API prototypes are duplicated here per this phase's
 * convention (no shared private headers).
 */

#include <stdint.h>
#include "hontoh/platform.h"
#include "hontoh/power.h"
#include "hontoh/sound_switch.h"

/* Channel API of rtos/src/platform/x1600/sadc.c. */
int x1600_sadc_init(uint32_t vref_mv);
int x1600_sadc_read_mv(int channel);

/* ---- Stock V1 parameters -------------------------------------------------- */

#define SS_HEADSET_ADC_CH    1
#define SS_HEADSET_ADC_MIN   0u
#define SS_HEADSET_ADC_MAX   3300u
#define SS_HEADSET_IN_RANGE  1      /* stock adc_range_state */

#define SS_EARPODS_ADC_CH    2
#define SS_EARPODS_PP_MIN    0u     /* play/pause  */
#define SS_EARPODS_PP_MAX    10u
#define SS_EARPODS_UP_MIN    100u   /* volume up   */
#define SS_EARPODS_UP_MAX    300u
#define SS_EARPODS_DN_MIN    400u   /* volume down */
#define SS_EARPODS_DN_MAX    600u

#define SS_DEBOUNCE_READS    3      /* stock SASS_DEBOUNCE_READS */
#define SS_ADC_VREF_MV       3300u  /* stock adc_init_value */

/* ---- State ------------------------------------------------------------------ */

static struct {
    int inited;
    int have_read;
    int hp_reported;        /* debounced headset switch state */
    int hp_reads;           /* reads in a row differing from reported */
    int mic_on;             /* aldo4 (earpods mic bias) enabled */
} ss;

/* The microphone of a wired remote is fed from aldo4 (stock
 * sea_pwr_name); stock axp2101.sh programs it to 3.3 V. */
static void ss_mic_power(int on)
{
    if (on == ss.mic_on)
        return;
    if (on) {
        (void)hontoh_power_regulator_set_voltage("aldo4", 3300u);
        (void)hontoh_power_regulator_enable("aldo4", 1);
    } else {
        (void)hontoh_power_regulator_enable("aldo4", 0);
    }
    ss.mic_on = on;
}

/* Raw (undebounced) headset line state, or -1 on an ADC error. */
static int ss_headset_raw(void)
{
    int mv = x1600_sadc_read_mv(SS_HEADSET_ADC_CH);

    if (mv < 0)
        return -1;
    /* Stock range logic: min <= mv < max -> adc_range_state (1), else
     * 0.  On the V1 1 is the empty socket and 0 is plugged (measured,
     * player sysinfo headset_switch_idle_one). */
    if ((uint32_t)mv >= SS_HEADSET_ADC_MIN &&
        (uint32_t)mv < SS_HEADSET_ADC_MAX)
        return SS_HEADSET_IN_RANGE;
    return SS_HEADSET_IN_RANGE == 0 ? 1 : 0;
}

int x1600_sound_detect(int *headphone, int *lineout)
{
    int raw;

    if (!ss.inited) {
        if (x1600_sadc_init(SS_ADC_VREF_MV) != 0)
            return -1;
        ss.inited = 1;
    }

    raw = ss_headset_raw();
    if (raw < 0)
        return -1;

    /* First sample establishes the reported state immediately: the stock
     * kernel module has been polling since module load, long before the
     * player reads the switch node. */
    if (!ss.have_read) {
        ss.hp_reported = raw;
        ss.hp_reads = 0;
        ss.have_read = 1;
        ss_mic_power(ss.hp_reported == 0);  /* V1 switch: 0 = plugged */
    } else if (raw == ss.hp_reported) {
        ss.hp_reads = 0;
    } else if (++ss.hp_reads >= SS_DEBOUNCE_READS) {
        ss.hp_reported = raw;
        ss.hp_reads = 0;
        ss_mic_power(ss.hp_reported == 0);  /* remote mic bias follows */
    }

    if (headphone != 0)
        *headphone = ss.hp_reported;
    if (lineout != 0)
        *lineout = 0;   /* V1: no line-out detector wired (see header) */
    return 0;
}

int x1600_sound_earpods_key(void)
{
    int mv;

    if (!ss.inited) {
        int hp, lo;

        if (x1600_sound_detect(&hp, &lo) != 0)
            return -2;
    }
    if (ss.hp_reported != 0)
        return -1;      /* nothing plugged: no mic, no buttons */

    mv = x1600_sadc_read_mv(SS_EARPODS_ADC_CH);
    if (mv < 0)
        return -2;

    if ((uint32_t)mv < SS_EARPODS_PP_MAX)
        return 0;       /* play/pause */
    if ((uint32_t)mv >= SS_EARPODS_UP_MIN && (uint32_t)mv < SS_EARPODS_UP_MAX)
        return 1;       /* volume up */
    if ((uint32_t)mv >= SS_EARPODS_DN_MIN && (uint32_t)mv < SS_EARPODS_DN_MAX)
        return 2;       /* volume down */
    return -1;
}
