// Host checks for the X1600E overclock planning math and crash guard.
// The register writes themselves are hardware-only; these tests pin the PLL
// encoding (from the vendor X1600 U-Boot SDK) and the boot-time rollback.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/system/device/cpuclock.c"

int main(void) {
	// APLL 1200 MHz: M=50, N=1, OD1=1, OD0=1.
	uint32_t oc_apcr = pll_register_value(OVERCLOCK_PLL_M, OVERCLOCK_PLL_N, OVERCLOCK_PLL_OD1,
										  OVERCLOCK_PLL_OD0);
	assert(oc_apcr == 0x032049C1u);
	assert(pll_rate_hz(oc_apcr) == 1200000000u);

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
	// After the overclock: same mux/divider layout, APLL 1200 MHz.
	assert(cpu_rate_hz(stock_cpccr, oc_apcr, mpcr_1400) == 1200000000u);
	// L2C /2 keeps the cache at 600 MHz, below the SDK's 650 MHz limit.
	assert(1200000000u / (((stock_cpccr >> 4) & 0xf) + 1) == 600000000u);

	// Crash guard: a saved overclock with a still-pending trial is reverted
	// without touching the hardware (even without /dev/mem in the host).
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

	// Nothing saved: stays off and no trial is armed.
	cpuclock_apply_saved_setting();
	assert(config_get_int("system", "cpu_overclock", 1) == 0);
	assert(config_get_int("system", "cpu_overclock_trial", 1) == 0);
	assert(!cpuclock_overclock_active());

	unlink(path);
	rmdir(dir);
	puts("PASS cpuclock: X1600E PLL encoding, stock/overclock frequencies and boot rollback");
	return 0;
}
