#ifndef CPUCLOCK_H
#define CPUCLOCK_H

#include <stdbool.h>

// CPU clock control for the Ingenic X1600E (TempoTec Variations V1 / HiBy R1).
//
// The stock firmware leaves Linux's cpufreq subsystem unbuilt and runs the
// XBurst core from APLL at 800 MHz. The SoC and its SDK support 1.2 GHz (the
// highest operating point in the stock device tree), so the Developer options
// page offers an explicit, off-by-default overclock. It is applied at player
// startup by switching the CPM clock tree from 800 MHz to 1.2 GHz; a restart is
// required, and a failed boot is rolled back on the next start.
//
// Configuration: [system] cpu_overclock = 1 (default 0).

// Applies the saved overclock setting for this boot. Call once at startup,
// after the configuration has been loaded and before audio/UI start. Also
// implements the crash guard: if a previous overclocked start did not reach
// confirmation (cpuclock_confirm_tick), the setting is switched back off.
void cpuclock_apply_saved_setting(void);

// Marks an enabled overclock as stable after the player has stayed up for a
// few seconds. Cheap to call from the main loop; does nothing when no trial is
// pending.
void cpuclock_confirm_tick(void);

// Switches the CPU to 1.2 GHz for this boot. On devices without /dev/mem
// access, or if the PLL or bus switch times out, it returns false and leaves
// (or restores) the stock clock.
bool cpuclock_enable_overclock(void);

// True when the CPU is currently running at the 1.2 GHz overclock this boot.
bool cpuclock_overclock_active(void);

#endif /* CPUCLOCK_H */
