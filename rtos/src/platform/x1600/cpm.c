/*
 * X1600E CPM: clock gates and bus rates.
 *
 * Gate polarity: CLKGRn bit set = clock stopped. Gate bit 0..31 lives in
 * CLKGR0, 32..63 in CLKGR1 (clk-x1600.c GATE entries).
 */
#include "hontoh/platform.h"
#include "x1600_regs.h"

void x1600_cpm_enable_gate(uint32_t gate_bit)
{
    uint32_t reg = (gate_bit < 32u) ? X1600_CPMCLKGR0 : X1600_CPMCLKGR1;
    uint32_t msk = 1u << (gate_bit & 31u);

    x1600_wr32(reg, x1600_rd32(reg) & ~msk);
}

void x1600_cpm_disable_gate(uint32_t gate_bit)
{
    uint32_t reg = (gate_bit < 32u) ? X1600_CPMCLKGR0 : X1600_CPMCLKGR1;
    uint32_t msk = 1u << (gate_bit & 31u);

    x1600_wr32(reg, x1600_rd32(reg) | msk);
}

/* PLL rate from CPxPCR, raw M/N/OD1/OD0 fields (u-boot clk.c pll_get_rate,
 * kernel clk-pll-v2.c ingenic_v2_pll_recalc_rate). */
static uint32_t x1600_pll_hz(uint32_t pcr)
{
    uint32_t m, n, od1, od0;

    m   = (pcr >> X1600_PLL_M_SFT) & X1600_PLL_M_MSK;
    n   = (pcr >> X1600_PLL_N_SFT) & X1600_PLL_N_MSK;
    od1 = (pcr >> X1600_PLL_OD1_SFT) & X1600_PLL_OD1_MSK;
    od0 = (pcr >> X1600_PLL_OD0_SFT) & X1600_PLL_OD0_MSK;

    if (n == 0u || od1 == 0u || od0 == 0u)
        return 0u;

    return (X1600_EXTAL_HZ / (od1 * od0) / n) * m;
}

/* APB = mux_ahb2 / (APB_DIV + 1); in the SDK both div_ahb2 and div_apb
 * hang directly off mux_ahb2 (clk-x1600.c), so AHB2 does not divide APB. */
uint32_t x1600_cpm_apb_hz(void)
{
    uint32_t cpccr = x1600_rd32(X1600_CPCCR);
    uint32_t src, apb_div;

    switch ((cpccr >> X1600_CPCCR_AHB2_SEL_SFT) & 0x3u) {
    case 1u:
        switch ((cpccr >> X1600_CPCCR_SCLKA_SEL_SFT) & 0x3u) {
        case 1u:
            src = X1600_EXTAL_HZ;
            break;
        case 2u:
            src = x1600_pll_hz(x1600_rd32(X1600_CPAPCR));
            break;
        default:
            return 0u; /* sclka stopped */
        }
        break;
    case 2u:
        src = x1600_pll_hz(x1600_rd32(X1600_CPMPCR));
        break;
    default:
        return 0u; /* AHB2 stopped */
    }

    apb_div = ((cpccr >> X1600_CPCCR_APB_DIV_SFT) & 0xFu) + 1u;

    return src / apb_div;
}

/* 24 MHz crystal, fixed on X1600E (stock dts ext clock-frequency). */
uint32_t x1600_cpm_ext_hz(void)
{
    return X1600_EXTAL_HZ;
}
