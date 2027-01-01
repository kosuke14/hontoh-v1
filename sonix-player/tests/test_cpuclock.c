// Host checks for the X1600E overclock planning math and crash guard.
// The register writes themselves are hardware-only; these tests pin the PLL
// encoding (from the vendor X1600 U-Boot SDK), the divider choices and the
// boot-time rollback.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/system/core/config.h"

#include "../src/system/device/cpuclock.c"

// The stand-in for the hardware switch, hung on cpuclock.c's
// overclock_switch pointer: never touches /dev/mem, notes what the trial
// marker looked like when the clock switch was asked for, and answers
// "failed" -- the host has no X1600E CPM to reprogram.
static bool enable_called;
static bool trial_marked_before_switch;
static bool test_enable_overclock(void) {
	enable_called = true;
	trial_marked_before_switch = config_get_int("system", "cpu_overclock_trial", -1) == 1;
	return false;
}

int main(void) {
	// The operating points, as the documentation states them: 1.0 GHz per the
	// Ingenic datasheet, 1.2 GHz as the stock device tree's top OPP, 800 MHz
	// what the stock V1/R1 firmware actually runs, 1.5 GHz the beyond-spec
	// target offered here.
	assert(X1600_RATED_HZ == 1000000000ULL);
	assert(X1600_TOP_OPP_HZ == 1200000000ULL);
	assert(X1600_STOCK_HZ == 800000000ULL);
	assert(X1600_OVERCLOCK_HZ == 1500000000ULL);

	// APLL 1500 MHz: M=125, N=2, OD1=1, OD0=1 -> 24*125/2. FREF is 12 MHz and
	// FVCO 1500 MHz, inside the SDK limits (FREF 1-800 MHz, FVCO 600-2400).
	assert(OVERCLOCK_PLL_M == 125U && OVERCLOCK_PLL_N == 2U);
	assert(OVERCLOCK_PLL_OD1 == 1U && OVERCLOCK_PLL_OD0 == 1U);
	uint32_t oc_apcr = pll_register_value(OVERCLOCK_PLL_M, OVERCLOCK_PLL_N, OVERCLOCK_PLL_OD1,
										  OVERCLOCK_PLL_OD0);
	assert(oc_apcr == 0x07D089C1u);
	assert(pll_rate_hz(oc_apcr) == 1500000000u);

	// Stock V1/R1: APLL 800 MHz (M=100 N=1 OD1=3 OD0=1), MPLL 1400 MHz
	// (M=175 N=3 OD1=1 OD0=1).
	uint32_t apcr_800 = pll_register_value(100, 1, 3, 1);
	uint32_t mpcr_1400 = pll_register_value(175, 3, 1, 1);
	assert(pll_rate_hz(apcr_800) == 800000000u);
	assert(pll_rate_hz(mpcr_1400) == 1400000000u);

	// Stock CPCCR: sclka=APLL, CPU=sclka/1, AHB0/AHB2=MPLL /5, APB /10,
	// L2C /2.
	uint32_t stock_cpccr = (2u << 30) | (1u << 28) | (2u << 26) | (2u << 24) | (1u << 4) |
						   (4u << 8) | (4u << 12) | (9u << 16);
	assert(cpu_rate_hz(stock_cpccr, apcr_800, mpcr_1400) == 800000000u);
	// After the overclock: same mux layout, APLL 1500 MHz -> CPU 1.5 GHz.
	assert(cpu_rate_hz(stock_cpccr, oc_apcr, mpcr_1400) == 1500000000u);

	// The dividers the overclock writes: CPU /1, L2C /3 = 500 MHz at 1.5 GHz,
	// under the SDK's 650 MHz L2 limit, with the stock AHB0/AHB2/APB words
	// carried over.
	uint32_t oc_divs = overclock_dividers(stock_cpccr);
	assert(((oc_divs >> CPCCR_CPUDIV_SHIFT) & 0xfU) == 0U);
	assert(((oc_divs >> CPCCR_L2DIV_SHIFT) & 0xfU) == OVERCLOCK_L2DIV);
	assert(OVERCLOCK_L2DIV == 2U);
	assert(1500000000u / (((oc_divs >> CPCCR_L2DIV_SHIFT) & 0xf) + 1) == 500000000u);
	assert(500000000u < 650000000u);
	assert((oc_divs & CPCCR_DIV_PRESERVE) == (stock_cpccr & CPCCR_DIV_PRESERVE));

	// The "already there" fast path accepts only the exact target: sclka on
	// APLL, CPU from sclka /1, L2C /3 and APLL programmed for 1.5 GHz.
	assert(overclock_already_active(stock_cpccr, apcr_800) == false);
	// Neither the stock top OPP (1.2 GHz) nor the 1.2 GHz target of older
	// firmware (L2 /2) counts: both must be reprogrammed.
	assert(overclock_already_active(stock_cpccr, oc_apcr) == false);
	uint32_t old_oc_cpccr = (stock_cpccr & ~0xffu) | (1u << 4); // L2 /2
	assert(overclock_already_active(old_oc_cpccr, oc_apcr) == false);
	uint32_t oc_cpccr = (stock_cpccr & ~0xffu) | (2u << 4); // L2 /3
	assert(overclock_already_active(oc_cpccr, oc_apcr) == true);

	// Crash guard: a saved overclock with a still-pending trial is reverted
	// without touching the hardware (the stubbed switch is not even asked).
	char dir[] = "/tmp/sonix-cpuclock-XXXXXX";
	assert(mkdtemp(dir));
	char path[256];
	snprintf(path, sizeof(path), "%s/device_config.ini", dir);
	config_init(path);
	config_set_int("system", "cpu_overclock", 1);
	config_set_int("system", "cpu_overclock_trial", 1);
	config_save();
	cpuclock_apply_saved_setting();
	assert(config_get_int("system", "cpu_overclock", 1) == 0);
	assert(config_get_int("system", "cpu_overclock_trial", 1) == 0);
	assert(!cpuclock_overclock_active());
	assert(!enable_called);

	// Nothing saved: stays off and no trial is armed.
	cpuclock_apply_saved_setting();
	assert(config_get_int("system", "cpu_overclock", 1) == 0);
	assert(config_get_int("system", "cpu_overclock_trial", 1) == 0);
	assert(!cpuclock_overclock_active());

	// An overclock to apply arms the trial marker BEFORE the clock switch is
	// asked for, so a hang or reset during the switch itself boots the stock
	// clock next time instead of trying the overclock again; and when the
	// switch fails, the marker is cleared again.
	overclock_switch = test_enable_overclock;
	config_set_int("system", "cpu_overclock", 1);
	config_save();
	cpuclock_apply_saved_setting();
	assert(enable_called);
	assert(trial_marked_before_switch);
	assert(config_get_int("system", "cpu_overclock_trial", 1) == 0);
	assert(config_get_int("system", "cpu_overclock", 1) == 1);
	assert(!cpuclock_overclock_active());

	unlink(path);
	rmdir(dir);
	puts("PASS cpuclock: X1600E PLL encoding, 1.5 GHz overclock math, stock checks and boot rollback");
	return 0;
}
