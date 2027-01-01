/*
 * X1600E GPIO (4 banks PA-PD, 32 pins each; UAE shadow registers).
 *
 * Per SDK soc-x1600/gpio.c: function/pattern writes go to the shadow
 * block at GPIO base + 0x700 and are loaded to the target bank through
 * PZGID2LD; pull-enable registers are written directly to the bank.
 * 5-bit function code: [DEG][INT][MSK][PAT1][PAT0] (soc/gpio.h).
 */
#include "hontoh/platform.h"
#include "x1600_regs.h"

static uint32_t gpio_bank_phys(uint32_t pin)
{
    return X1600_GPIO_BASE + (pin >> 5u) * X1600_GPIO_PORT_OFF;
}

static void gpio_shadow_wr(uint32_t off, uint32_t pins)
{
    x1600_wr32(X1600_GPIO_BASE + X1600_GPIO_SHADOW_OFF + off, pins);
}

static void gpio_shadow_commit(uint32_t bank)
{
    x1600_wr32(X1600_GPIO_BASE + X1600_GPIO_SHADOW_OFF + X1600_PZGID2LD,
               bank);
}

int x1600_gpio_set_func(uint32_t pin, uint32_t function, int pull)
{
    uint32_t bank = pin >> 5u;
    uint32_t phys, pins, func;

    if (pin >= 32u * X1600_GPIO_NR_PORTS || bank >= X1600_GPIO_NR_PORTS)
        return -1;

    phys = gpio_bank_phys(pin);
    pins = 1u << (pin & 31u);
    func = function;

    if ((func & X1600_GPIO_FUNC_FLAG) != 0u) {
        /* Dual-edge select (bit 4) is per bank, no shadow. */
        if ((func & 0x10u) != 0u)
            x1600_wr32(phys + X1600_PXDEGS, pins);
        else
            x1600_wr32(phys + X1600_PXDEGC, pins);

        /* Interrupt/mask/pattern via shadow block. */
        if ((func & 0x08u) != 0u)
            gpio_shadow_wr(X1600_PXINTS, pins);
        else
            gpio_shadow_wr(X1600_PXINTC, pins);

        if ((func & 0x04u) != 0u)
            gpio_shadow_wr(X1600_PXMSKS, pins);
        else
            gpio_shadow_wr(X1600_PXMSKC, pins);

        if ((func & 0x02u) != 0u)
            gpio_shadow_wr(X1600_PXPAT1S, pins);
        else
            gpio_shadow_wr(X1600_PXPAT1C, pins);

        if ((func & 0x01u) != 0u)
            gpio_shadow_wr(X1600_PXPAT0S, pins);
        else
            gpio_shadow_wr(X1600_PXPAT0C, pins);

        /* One group load after all shadow fields are staged (SDK order). */
        gpio_shadow_commit(bank);
    }

    /* Pull enable: X1600 has a single pull (type fixed by the manual). */
    if (pull == X1600_GPIO_PULL_UP)
        x1600_wr32(phys + X1600_PXPENS, pins);
    else
        x1600_wr32(phys + X1600_PXPENC, pins);

    return 0;
}

void x1600_gpio_set_dir(uint32_t pin, int output)
{
    uint32_t bank = pin >> 5u;
    uint32_t pins = 1u << (pin & 31u);

    if (pin >= 32u * X1600_GPIO_NR_PORTS)
        return;

    gpio_shadow_wr(X1600_PXINTC, pins); /* no interrupt */
    gpio_shadow_wr(X1600_PXMSKS, pins); /* irq masked   */
    if (output)
        gpio_shadow_wr(X1600_PXPAT1C, pins); /* PAT1=0: out */
    else
        gpio_shadow_wr(X1600_PXPAT1S, pins); /* PAT1=1: in  */
    gpio_shadow_commit(bank);
}

void x1600_gpio_set_value(uint32_t pin, int value)
{
    uint32_t bank = pin >> 5u;
    uint32_t pins = 1u << (pin & 31u);

    if (pin >= 32u * X1600_GPIO_NR_PORTS)
        return;

    gpio_shadow_wr(value ? X1600_PXPAT0S : X1600_PXPAT0C, pins);
    gpio_shadow_commit(bank);
}

int x1600_gpio_get_value(uint32_t pin)
{
    if (pin >= 32u * X1600_GPIO_NR_PORTS)
        return -1;

    return (x1600_rd32(gpio_bank_phys(pin) + X1600_PXPIN) >>
            (pin & 31u)) & 1u;
}
