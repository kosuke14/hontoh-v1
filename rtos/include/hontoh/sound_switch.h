#ifndef HONTOH_SOUND_SWITCH_H
#define HONTOH_SOUND_SWITCH_H

/*
 * Output detection for the TempoTec V1 (stock sa_sound_switch.ko +
 * sa_earpods_adc.ko, ported to a polling API).
 *
 * The V1 detects a plugged headset with SADC channel 1 (the mic line
 * bias; the stock switch parameters are adc_min=0, adc_max=3300 mV,
 * adc_range_state=1).  On the actual V1 the node reads 1 with the
 * sockets empty and a plug pulls it out of range to 0 (the player's
 * sysinfo flag headset_switch_idle_one: 1 = nothing plugged, other =
 * plug present).  There is no separate line-out detector on this board
 * (the 3.5 mm jack doubles as line-out; "Balance Lineout En" is a
 * HBC3000 route setting, see hbc3000.h) -- *lineout is always 0.
 *
 * A wired remote (Apple EarPods style) puts its buttons on SADC
 * channel 2, powered by the aldo4 regulator (stock sea_pwr_name);
 * stock voltage windows: play/pause 0..10 mV, volume up 100..300 mV,
 * volume down 400..600 mV.
 *
 * Call the poll functions periodically (the stock modules poll every
 * 50-200 ms).  The SADC runs one conversion at a time; a -1 return can
 * mean "busy, retry later" when another driver (keys.c) samples it.
 */

/* Plugged state of the outputs after the stock three-read debounce.
 * Returns 0 (state written) or <0 on an ADC error. */
int x1600_sound_detect(int *headphone, int *lineout);

/* Wired-remote button currently held: 0 play/pause, 1 volume up,
 * 2 volume down, -1 none, -2 ADC error.  Powers the mic (aldo4) while
 * a headset is reported plugged. */
int x1600_sound_earpods_key(void);

#endif /* HONTOH_SOUND_SWITCH_H */
