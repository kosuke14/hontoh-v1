#include "cpuclock.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"

// Ingenic X1600E clock generation unit (CPM), physical address 0x10000000.
// The X1600E is asymmetric dual-core: this clock tree drives only the primary
// XBurst1 core; the secondary XBurst0 real-time/security core stays at 240 MHz.
//
// Register layout and the switch sequence are taken from the vendor X1600
// U-Boot SDK (u-boot/arch/mips/cpu/xburst/x1600/{pllsetting.c,
// clk.c,pll_params_creator.c}) and the Linux clk-x1600 driver:
//
//   CPCCR 0x00  clock dividers and source muxes
//               [31:30] sclka source (1=ext, 2=APLL)
//               [29:28] CPU source  (1=sclka, 2=MPLL)
//               [27:26] AHB0 source (1=sclka, 2=MPLL)
//               [25:24] AHB2 source (1=sclka, 2=MPLL)
//               [19:16] APB divisor - 1, [15:12] AHB2 - 1,
//               [11:8] AHB0 - 1, [7:4] L2C - 1, [3:0] CPU - 1
//               [22:20] divider change enable bits (CE_CPU etc.)
//   CPAPCR 0x10 PLL APLL control: [31:20] M, [19:14] N, [13:11] OD1,
//               [10:8] OD0, bit 7 | bit 6 set, bit 3 lock, bit 0 enable.
//               Fout = 24 MHz * M / (N * OD1 * OD0)
//   CPMPCR 0x14 PLL MPLL control (same layout; feeds DDR/peripherals)
//   CPCSR  0xD4 busy/ready flags
//
// Stock boot: APLL = 800 MHz (CPU, L2C = /2), MPLL = 1400 MHz (DDR = /4,
// AHB0/AHB2 = /5, APB = /10). The X1600E's primary XBurst1 core is rated at
// 1.0 GHz (the secondary XBurst0 core is not touched) and the stock OPP table
// tops out at 1.2 GHz; the overclock goes beyond that to 1.5 GHz. It changes
// only APLL and leaves MPLL, DDR, AHB and APB untouched so only the CPU and
// L2 cache speed up (L2C at /3 = 500 MHz, under the SDK's 650 MHz L2 limit).
// The sequence parks the bus dividers on the 24 MHz crystal first, which is
// how the vendor bootloader safely reprograms a PLL on this SoC.

#define CPM_PHYS_BASE 0x10000000UL
#define CPM_MAP_SIZE 0x1000U

#define CPM_CPCCR 0x00U
#define CPM_CPAPCR 0x10U
#define CPM_CPMPCR 0x14U
#define CPM_CPCSR 0xD4U

#define CPCCR_DIV_MASK 0x000FFFFFU
#define CPCCR_DIV_PRESERVE 0x000FFF00U // AHB0/AHB2/APB dividers
#define CPCCR_CE_MASK 0x00700000U
#define CPCCR_L2DIV_SHIFT 4
#define CPCCR_CPUDIV_SHIFT 0
#define CPCCR_SEL_SRC_SHIFT 30
#define CPCCR_SEL_CPU_SHIFT 28
#define CPCCR_SEL_H0_SHIFT 26
#define CPCCR_SEL_H2_SHIFT 24
#define CPCCR_PARK_VALUE 0x55700000U

#define CPXPCR_M_SHIFT 20
#define CPXPCR_N_SHIFT 14
#define CPXPCR_OD1_SHIFT 11
#define CPXPCR_OD0_SHIFT 8
#define CPXPCR_LOCK (1U << 3)
#define CPXPCR_ENABLE (1U << 0)
#define CPXPCR_DEFAULT_BITS ((1U << 7) | (1U << 6))

#define X1600_EXT_HZ 24000000ULL
// X1600E operating points: 1.0 GHz per the Ingenic/Lumissil datasheet (some
// marketing material says up to 1.2 GHz), 1.2 GHz as the top OPP in the stock
// device tree, 800 MHz as what the stock V1/R1 firmware actually runs, and
// the beyond-spec target this module offers.
#define X1600_RATED_HZ 1000000000ULL
#define X1600_TOP_OPP_HZ 1200000000ULL
#define X1600_STOCK_HZ 800000000ULL
#define X1600_OVERCLOCK_HZ 1500000000ULL

// APLL 1500 MHz: M=125, N=2, OD1=1, OD0=1 -> 24 MHz * 125 / (2*1*1). FREF is
// 12 MHz and FVCO 1500 MHz, both inside the SDK U-Boot PLL limits (FREF
// 1-800 MHz, FVCO 600-2400 MHz).
#define OVERCLOCK_PLL_M 125U
#define OVERCLOCK_PLL_N 2U
#define OVERCLOCK_PLL_OD1 1U
#define OVERCLOCK_PLL_OD0 1U

// L2C at CPU/3 = 500 MHz at 1.5 GHz, under the SDK's 650 MHz L2 limit
// (U-Boot MAX_L2_CLK). CPCCR divider fields hold (divisor - 1).
#define OVERCLOCK_L2DIV 2U

#define CPUCLOCK_WAIT_MS 150

#define CPUCLOCK_TRIAL_CONFIRM_MS 10000

static bool overclock_active;
static bool trial_pending;
static uint64_t trial_started_ms;

// The hardware switch itself, behind a pointer so host tests can stand in for
// it instead of opening /dev/mem; the default is the real thing.
static bool (*overclock_switch)(void) = cpuclock_enable_overclock;

static uint64_t mono_ms(void) {
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static uint32_t cpm_read(volatile uint32_t *cpm, uint32_t offset) { return cpm[offset / 4U]; }

static void cpm_write(volatile uint32_t *cpm, uint32_t offset, uint32_t value) {
	cpm[offset / 4U] = value;
	__sync_synchronize();
}

static bool wait_mask(volatile uint32_t *cpm, uint32_t offset, uint32_t mask, uint32_t want,
					  uint32_t timeout_ms) {
	uint64_t deadline = mono_ms() + timeout_ms;
	while ((cpm_read(cpm, offset) & mask) != want) {
		if (mono_ms() >= deadline) {
			return false;
		}
		usleep(100);
	}
	return true;
}

static uint32_t pll_rate_hz(uint32_t reg) {
	uint32_t m = (reg >> CPXPCR_M_SHIFT) & 0xfffU;
	uint32_t n = (reg >> CPXPCR_N_SHIFT) & 0x3fU;
	uint32_t od1 = (reg >> CPXPCR_OD1_SHIFT) & 0x7U;
	uint32_t od0 = (reg >> CPXPCR_OD0_SHIFT) & 0x7U;
	if (!m || !n || !od1 || !od0) {
		return 0;
	}
	return (uint32_t)(X1600_EXT_HZ * (uint64_t)m / ((uint64_t)n * od1 * od0));
}

static uint32_t pll_register_value(uint32_t m, uint32_t n, uint32_t od1, uint32_t od0) {
	return ((m & 0xfffU) << CPXPCR_M_SHIFT) | ((n & 0x3fU) << CPXPCR_N_SHIFT) |
		   ((od1 & 0x7U) << CPXPCR_OD1_SHIFT) | ((od0 & 0x7U) << CPXPCR_OD0_SHIFT) |
		   CPXPCR_DEFAULT_BITS | CPXPCR_ENABLE;
}

static uint32_t cpu_rate_hz(uint32_t cpccr, uint32_t cpapcr, uint32_t cpmpcr) {
	uint32_t sclka_sel = (cpccr >> CPCCR_SEL_SRC_SHIFT) & 3U;
	uint32_t sclka = sclka_sel == 2U ? pll_rate_hz(cpapcr) : sclka_sel == 1U ? (uint32_t)X1600_EXT_HZ : 0U;
	uint32_t cpu_sel = (cpccr >> CPCCR_SEL_CPU_SHIFT) & 3U;
	uint32_t base = cpu_sel == 1U ? sclka : cpu_sel == 2U ? pll_rate_hz(cpmpcr) : 0U;
	return base / ((cpccr & 0xfU) + 1U);
}

// Divider word for the overclock target: CPU /1, L2C /3, with the stock
// AHB0/AHB2/APB dividers carried over unchanged.
static uint32_t overclock_dividers(uint32_t orig_cpccr) {
	return (orig_cpccr & CPCCR_DIV_PRESERVE) | (OVERCLOCK_L2DIV << CPCCR_L2DIV_SHIFT);
}

// True when the clocks are already exactly at the overclock target: sclka on
// APLL, CPU from sclka /1, L2C /3 and APLL programmed for 1.5 GHz. The exact
// comparison matters: a 1.2 GHz APLL (the stock top OPP, or the target of
// older firmware) does not count and must be reprogrammed.
static bool overclock_already_active(uint32_t cpccr, uint32_t cpapcr) {
	uint32_t sclka_sel = (cpccr >> CPCCR_SEL_SRC_SHIFT) & 3U;
	uint32_t cpu_sel = (cpccr >> CPCCR_SEL_CPU_SHIFT) & 3U;
	uint32_t cdiv = (cpccr >> CPCCR_CPUDIV_SHIFT) & 0xfU;
	uint32_t l2div = (cpccr >> CPCCR_L2DIV_SHIFT) & 0xfU;
	return sclka_sel == 2U && cpu_sel == 1U && cdiv == 0U && l2div == OVERCLOCK_L2DIV &&
		   pll_rate_hz(cpapcr) == (uint32_t)X1600_OVERCLOCK_HZ;
}

// Restores the saved CPCCR after a failed switch. The caller has already put
// the APLL register back; if the bus was parked on ext this brings it back to
// the original dividers and sources.
static void restore_cpccr(volatile uint32_t *cpm, uint32_t orig_cpccr) {
	uint32_t divs = orig_cpccr & CPCCR_DIV_MASK;
	cpm_write(cpm, CPM_CPCCR, CPCCR_PARK_VALUE | divs);
	wait_mask(cpm, CPM_CPCSR, 0x7U, 0x0U, CPUCLOCK_WAIT_MS);
	cpm_write(cpm, CPM_CPCCR, orig_cpccr & ~CPCCR_CE_MASK);
	wait_mask(cpm, CPM_CPCSR, 0xf0000000U, 0xf0000000U, CPUCLOCK_WAIT_MS);
}

// Programs APLL to 1500 MHz and switches the CPU/L2 clock onto it. Returns
// false with the original clocks restored if any PLL lock or bus switch times
// out. `cpm` points to the mapped CPM register page.
static bool program_overclock(volatile uint32_t *cpm, uint64_t *before_hz, uint64_t *after_hz) {
	uint32_t orig_cpccr = cpm_read(cpm, CPM_CPCCR);
	uint32_t orig_cpapcr = cpm_read(cpm, CPM_CPAPCR);
	uint32_t cpmpcr = cpm_read(cpm, CPM_CPMPCR);

	*before_hz = cpu_rate_hz(orig_cpccr, orig_cpapcr, cpmpcr);
	*after_hz = *before_hz;

	// AHB0/AHB2 must stay on MPLL: changing APLL must not change the bus
	// clocks. On the stock V1/R1 they are both sourced from MPLL (2).
	uint32_t h0_sel = (orig_cpccr >> CPCCR_SEL_H0_SHIFT) & 3U;
	uint32_t h2_sel = (orig_cpccr >> CPCCR_SEL_H2_SHIFT) & 3U;
	if (h0_sel != 2U || h2_sel != 2U) {
		fprintf(stderr, "cpuclock: AHB source is not MPLL (h0=%u h2=%u); not overclocking\n", h0_sel,
				h2_sel);
		return false;
	}

	// Already at the target and wired correctly: nothing to do.
	if (overclock_already_active(orig_cpccr, orig_cpapcr)) {
		overclock_active = true;
		return true;
	}

	// 1. Park the system clocks on the 24 MHz external clock, as U-Boot does
	//    before touching a PLL.
	cpm_write(cpm, CPM_CPCCR, CPCCR_PARK_VALUE);
	if (!wait_mask(cpm, CPM_CPCSR, 0xf0000007U, 0xf0000000U, CPUCLOCK_WAIT_MS)) {
		fprintf(stderr, "cpuclock: could not park clocks before overclock\n");
		restore_cpccr(cpm, orig_cpccr);
		return false;
	}

	// 2. Reprogram APLL to 1500 MHz.
	cpm_write(cpm, CPM_CPAPCR, orig_cpapcr & ~CPXPCR_ENABLE);
	uint32_t target_pll = pll_register_value(OVERCLOCK_PLL_M, OVERCLOCK_PLL_N, OVERCLOCK_PLL_OD1,
											 OVERCLOCK_PLL_OD0);
	cpm_write(cpm, CPM_CPAPCR, target_pll);
	if (!wait_mask(cpm, CPM_CPAPCR, CPXPCR_LOCK, CPXPCR_LOCK, CPUCLOCK_WAIT_MS)) {
		fprintf(stderr, "cpuclock: APLL did not lock at 1500 MHz; restoring stock clock\n");
		cpm_write(cpm, CPM_CPAPCR, orig_cpapcr & ~CPXPCR_ENABLE);
		cpm_write(cpm, CPM_CPAPCR, orig_cpapcr);
		wait_mask(cpm, CPM_CPAPCR, CPXPCR_LOCK, CPXPCR_LOCK, CPUCLOCK_WAIT_MS);
		restore_cpccr(cpm, orig_cpccr);
		return false;
	}

	// 3. CPU /1 (=1500 MHz), L2C /3 (=500 MHz, under the 650 MHz limit),
	//    keeping the stock AHB0/AHB2/APB dividers.
	uint32_t divs = overclock_dividers(orig_cpccr);
	cpm_write(cpm, CPM_CPCCR, CPCCR_PARK_VALUE | divs);
	if (!wait_mask(cpm, CPM_CPCSR, 0x7U, 0x0U, CPUCLOCK_WAIT_MS)) {
		fprintf(stderr, "cpuclock: divider change timed out; restoring stock clock\n");
		cpm_write(cpm, CPM_CPAPCR, orig_cpapcr & ~CPXPCR_ENABLE);
		cpm_write(cpm, CPM_CPAPCR, orig_cpapcr);
		wait_mask(cpm, CPM_CPAPCR, CPXPCR_LOCK, CPXPCR_LOCK, CPUCLOCK_WAIT_MS);
		restore_cpccr(cpm, orig_cpccr);
		return false;
	}

	// 4. Source sclka from APLL, CPU from sclka, leave AHB0/AHB2 on MPLL.
	uint32_t mux = (2U << CPCCR_SEL_SRC_SHIFT) | (1U << CPCCR_SEL_CPU_SHIFT) |
				   (orig_cpccr & ((3U << CPCCR_SEL_H0_SHIFT) | (3U << CPCCR_SEL_H2_SHIFT)));
	uint32_t final_cpccr = mux | divs;
	cpm_write(cpm, CPM_CPCCR, final_cpccr);
	if (!wait_mask(cpm, CPM_CPCSR, 0xf0000000U, 0xf0000000U, CPUCLOCK_WAIT_MS)) {
		fprintf(stderr, "cpuclock: clock switch timed out; restoring stock clock\n");
		cpm_write(cpm, CPM_CPAPCR, orig_cpapcr & ~CPXPCR_ENABLE);
		cpm_write(cpm, CPM_CPAPCR, orig_cpapcr);
		wait_mask(cpm, CPM_CPAPCR, CPXPCR_LOCK, CPXPCR_LOCK, CPUCLOCK_WAIT_MS);
		restore_cpccr(cpm, orig_cpccr);
		return false;
	}

	uint32_t new_cpccr = cpm_read(cpm, CPM_CPCCR);
	uint32_t new_cpapcr = cpm_read(cpm, CPM_CPAPCR);
	uint32_t new_cpmpcr = cpm_read(cpm, CPM_CPMPCR);
	*after_hz = cpu_rate_hz(new_cpccr, new_cpapcr, new_cpmpcr);
	if (*after_hz < X1600_OVERCLOCK_HZ) {
		fprintf(stderr, "cpuclock: overclock did not take (%llu Hz); restoring stock clock\n",
				(unsigned long long)*after_hz);
		cpm_write(cpm, CPM_CPAPCR, orig_cpapcr & ~CPXPCR_ENABLE);
		cpm_write(cpm, CPM_CPAPCR, orig_cpapcr);
		wait_mask(cpm, CPM_CPAPCR, CPXPCR_LOCK, CPXPCR_LOCK, CPUCLOCK_WAIT_MS);
		restore_cpccr(cpm, orig_cpccr);
		*after_hz = *before_hz;
		return false;
	}
	overclock_active = true;
	return true;
}

bool cpuclock_enable_overclock(void) {
	int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "cpuclock: /dev/mem unavailable (%s); leaving stock clock\n", strerror(errno));
		return false;
	}
	void *map = mmap(NULL, CPM_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)CPM_PHYS_BASE);
	close(fd);
	if (map == MAP_FAILED) {
		fprintf(stderr, "cpuclock: cannot map CPM (%s); leaving stock clock\n", strerror(errno));
		return false;
	}

	uint64_t before = 0, after = 0;
	bool ok = program_overclock((volatile uint32_t *)map, &before, &after);
	munmap(map, CPM_MAP_SIZE);
	if (ok) {
		printf("cpuclock: CPU %llu MHz -> %llu MHz (X1600E overclock)\n", (unsigned long long)(before / 1000000ULL),
			   (unsigned long long)(after / 1000000ULL));
	} else if (before) {
		printf("cpuclock: CPU stays at %llu MHz\n", (unsigned long long)(before / 1000000ULL));
	}
	return ok;
}

bool cpuclock_overclock_active(void) { return overclock_active; }

void cpuclock_apply_saved_setting(void) {
	// Crash guard: a previous overclocked boot that stopped before the
	// confirmation window is treated as unstable and disabled.
	if (config_get_int("system", "cpu_overclock_trial", 0) != 0) {
		fprintf(stderr, "cpuclock: previous overclock did not reach confirmation; disabling it\n");
		config_set_int("system", "cpu_overclock", 0);
		config_set_int("system", "cpu_overclock_trial", 0);
		config_save();
		overclock_active = false;
		return;
	}

	if (config_get_int("system", "cpu_overclock", 0) == 0) {
		overclock_active = false;
		return;
	}

	// Mark the trial on the card BEFORE touching any clock: if the switch
	// itself hangs or resets the device, the next start must find the marker
	// and stay on the stock clock instead of trying the overclock again.
	config_set_int("system", "cpu_overclock_trial", 1);
	config_save();

	if (!overclock_switch()) {
		// The hardware path refused or timed out and put the stock clocks
		// back, so a hang later in this boot is not the overclock's doing:
		// clear the marker again.
		trial_pending = false;
		config_set_int("system", "cpu_overclock_trial", 0);
		config_save();
		overclock_active = false;
		return;
	}

	// The clocks are on the overclock and the marker is on the card. If the
	// device locks or resets before the timer below fires, the next start
	// turns it off.
	trial_pending = true;
	trial_started_ms = mono_ms();
}

void cpuclock_confirm_tick(void) {
	if (!trial_pending) {
		return;
	}
	if (mono_ms() - trial_started_ms < CPUCLOCK_TRIAL_CONFIRM_MS) {
		return;
	}
	trial_pending = false;
	config_set_int("system", "cpu_overclock_trial", 0);
	config_save();
	printf("cpuclock: overclock confirmed after %d s\n", CPUCLOCK_TRIAL_CONFIRM_MS / 1000);
}
