#ifndef CPUCLOCK_H
#define CPUCLOCK_H

#include <stdbool.h>

// CPU clock control for the Ingenic X1600E (TempoTec Variations V1 / HiBy R1).
//
// The X1600E is an asymmetric dual-core SoC: the primary XBurst1 core is
// rated at 1.0 GHz (the highest operating point in the stock device tree is
// 1.2 GHz), while the secondary XBurst0 real-time/security core runs at
// 240 MHz and is left untouched. The stock V1/R1 firmware leaves Linux's
// cpufreq subsystem unbuilt and runs the XBurst1 core from APLL at 800 MHz.
// The Developer options page therefore offers an explicit, off-by-default
// overclock of the XBurst1 core to 1.5 GHz -- beyond the SoC's rating, hence
// opt-in only -- with the L2 cache at 500 MHz, under the SDK's 650 MHz limit.
// It is applied at player startup by switching the CPM clock tree from
// 800 MHz to 1.5 GHz; a restart is required, and a boot that hangs or fails
// is rolled back on the next start.
//
// Configuration: [system] cpu_overclock = 1 (default 0).

// Applies the saved overclock setting for this boot. Call once at startup,
// after the configuration has been loaded and before audio/UI start. The
// trial marker is written to the card before the clock switch, so a hang or
// reset during the switch itself is caught at the next start: a previous
// overclocked start that did not reach confirmation (cpuclock_confirm_tick)
// has the setting switched back off.
void cpuclock_apply_saved_setting(void);

// Marks an enabled overclock as stable after the player has stayed up for a
// few seconds. Cheap to call from the main loop; does nothing when no trial is
// pending.
void cpuclock_confirm_tick(void);

// Switches the primary XBurst1 core to 1.5 GHz for this boot (the secondary
// XBurst0 core stays at 240 MHz). On devices without /dev/mem access, or if
// the PLL or bus switch times out, it returns false and leaves (or restores)
// the stock clock.
bool cpuclock_enable_overclock(void);

// True when the CPU is currently running at the 1.5 GHz overclock this boot.
bool cpuclock_overclock_active(void);

#endif /* CPUCLOCK_H */
