/*
 * X1600E Ingenic "inno" USB UTMI PHY bring-up (rtos/src/platform/x1600/).
 *
 * Port of the stock kernel's Ingenic PHY driver (SDK
 * drivers/usb/phy/phy-ingenic-inno.c, of_match entry
 * "ingenic,innophy-x1600" -> usb_phy_x1600_priv / iphy_init(), which is the
 * driver the stock dts otg_new_phy node "ingenic,usbphy-x1600" ends up at
 * through the shared regmap 0x10000000/0x10078000) plus the u-boot
 * x1600 otg_phy_init() (u-boot/arch/mips/cpu/xburst/x1600/clk.c) that runs
 * before the dwc2 core is touched.
 *
 * Register facts (all from those two sources):
 *   - CPM (0x10000000): USBPCR 0x3c, USBRDT 0x40, USBVBFIL 0x44,
 *     USBPCR1 0x48, OPCR 0x24, CLKGR0 0x20 (OTG gate = bit 3, the dwc2
 *     AHB clock; the PHY APB clock is OPCR bit 23 "gate_usbphy",
 *     set-to-disable, per module_drivers clk-x1600.c).
 *   - USBPCR: bit 31 USB_MODE (1 = host, 0 = device), bits 29:28
 *     IDPULLUP, bit 24 VBUSVLDEXT, bit 23 VBUSVLDEXTSEL, bit 22 POR,
 *     bit 20 OTG_DISABLE.
 *   - USBPCR1: bit 29 DP pulldown, bit 28 DM pulldown, bit 21 PORT_RST,
 *     bits 27:26 REFCLKSEL, bits 25:24 REFCLKDIV (left at reset values -
 *     the stock driver never touches them on x1600).
 *   - USBRDT: bit 24 IDDIG_EN (0 = OTG VBUS/ID detection machinery uses the
 *     IDDIG_REG override), bit 23 IDDIG_REG (1 = ID high = B-device =
 *     peripheral).  usb_vbus_connect() in the stock driver programs exactly
 *     IDDIG_EN|IDDIG_REG for the device role.
 *   - OPCR: bit 23 USB PHY clock gate (clear = running), bit 7 USB_SPENDN
 *     (set = PHY not suspended).
 *   - PHY byte registers at 0x10078000 (u-boot PHY_BASE 0xb0078000):
 *     squelch trigger 0x64 bits 6:3 (stock sets 0x8 = 125 mV), and the
 *     x1600 tuning table below, applied verbatim from
 *     usb_phy_x1600_priv.phy_tuning (7 entries - the driver's
 *     phy_tuning_num is 7 even though the table lists 9).
 *
 * The x1600 priv also says phy_remote_wakeup = 1, phy_vbus_detect_ctl = 1
 * and phy_ls_fs_driver_ctl = 1: shutdown may write 0x8 to PHY 0x108
 * (VBUS level detect power down) and clear PHY 0x100 bit 6 (full/low-speed
 * driver at the receiver) - both restored/moot while the clock is gated.
 */

#include <stdint.h>

#include "hontoh/platform.h"
#include "x1600_regs.h"

/* ---- CPM register addresses --------------------------------------------- */

#define CPM_USBPCR		X1600_CPM(0x3Cu)
#define CPM_USBRDT		X1600_CPM(0x40u)
#define CPM_USBVBFIL		X1600_CPM(0x44u)
#define CPM_USBPCR1		X1600_CPM(0x48u)
#define CPM_OPCR		X1600_CPM(0x24u)

/* ---- Bit definitions (u-boot arch-x1600/cpm.h, soc-x1600/cpm.h) --------- */

#define USBPCR_USB_MODE		(1u << 31)
#define USBPCR_IDPULLUP_MSK	(0x3u << 28)
#define USBPCR_POR		(1u << 22)

#define USBPCR1_DPPULLDOWN	(1u << 29)
#define USBPCR1_DMPULLDOWN	(1u << 28)
#define USBPCR1_PORT_RST	(1u << 21)

#define USBRDT_VBFIL_LD_EN	(1u << 25)
#define USBRDT_IDDIG_EN		(1u << 24)
#define USBRDT_IDDIG_REG	(1u << 23)

#define OPCR_USB_SPENDN		(1u << 7)
#define OPCR_USB_PHY_GATE	(1u << 23)

/* ---- PHY byte registers -------------------------------------------------- */

#define X1600_USBPHY_BASE	0x10078000u
#define X1600_USBPHY_KSEG1	X1600_KSEG1(X1600_USBPHY_BASE)

#define PHY_RX_SQU_TRI		0x64u	/* squelch trigger point          */
#define PHY_REG_100		0x100u	/* FS/LS driver enable at receive */
#define PHY_SUSPEND_LPM		0x108u	/* vbus level detect power down   */

static inline uint8_t usbphy_rd8(uint32_t off)
{
	return *(volatile uint8_t *)(X1600_USBPHY_KSEG1 + off);
}

static inline void usbphy_wr8(uint32_t off, uint8_t v)
{
	*(volatile uint8_t *)(X1600_USBPHY_KSEG1 + off) = v;
}

static void usbphy_delay_us(uint32_t us)
{
	uint64_t end = x1600_ost_now_us() + us;

	while (x1600_ost_now_us() < end)
		;
}

/* ---- x1600 inno tuning table (usb_phy_x1600_priv, phy_tuning_num = 7) ---- */

struct inno_tuning {
	uint16_t addr;
	uint8_t msk;
	uint8_t bit_off;
	uint8_t val;
};

static const struct inno_tuning usb_phy_x1600_tuning[7] = {
	/* set 45ohm HS ODT value */
	{ 0x11c, 0x1f, 0, 0x1c },
	/* always enable pre-emphasis */
	{ 0x030, 0x07, 0, 0x07 },
	/* Tx HS pre-emphasize strength */
	{ 0x040, 0x07, 3, 0x07 },
	/* set A session valid reference tuning */
	{ 0x10c, 0x07, 0, 0x05 },
	/* set B session valid reference tuning */
	{ 0x10c, 0x07, 3, 0x05 },
	/* set vbus valid reference tuning */
	{ 0x110, 0x07, 0, 0x05 },
	/* set session end reference tuning */
	{ 0x110, 0x07, 3, 0x05 },
};

/* ---- Init / shutdown ------------------------------------------------------- */

int x1600_usb_phy_ready;

/*
 * Power the UTMI PHY up for device (peripheral) mode and apply the stock
 * x1600 tuning.  The dwc2 AHB clock gate (CLKGR0 bit 3) must already be
 * enabled - usb_dwc2.c does that first, exactly like u-boot's
 * otg_phy_init() enables CPM_CLKGR_OTG before touching the PHY.
 */
int x1600_usb_phy_init(void)
{
	uint32_t v;
	uint32_t i;

	if (x1600_usb_phy_ready)
		return 0;

	/* PHY APB clock: clear the OPCR gate (clk-x1600.c gate_usbphy). */
	v = x1600_rd32(CPM_OPCR);
	v &= ~OPCR_USB_PHY_GATE;
	x1600_wr32(CPM_OPCR, v);

	/* No DP/DM pull-downs while the PHY is being reset (iphy_init). */
	v = x1600_rd32(CPM_USBPCR1);
	v &= ~(USBPCR1_DPPULLDOWN | USBPCR1_DMPULLDOWN);
	x1600_wr32(CPM_USBPCR1, v);

	/* Device mode, IDPULLUP field = 0 (OTG).  iphy_init for
	 * CONFIG_USB_DWC2_PERIPHERAL: usbpcr &= ~USBPCR_USB_MODE | IDPULLUP_OTG
	 * which clears USB_MODE and leaves the IDPULLUP field zero. */
	v = x1600_rd32(CPM_USBPCR);
	v &= ~(USBPCR_USB_MODE | USBPCR_IDPULLUP_MSK);
	x1600_wr32(CPM_USBPCR, v);

	/* POR / port reset dance, timings verbatim from iphy_init():
	 * PORT_RST=1, POR=1, 11 us, POR=0, 11 us, SPENDN=1, 501 us,
	 * PORT_RST=0, 1 us. */
	v = x1600_rd32(CPM_USBPCR1);
	v |= USBPCR1_PORT_RST;
	x1600_wr32(CPM_USBPCR1, v);

	v = x1600_rd32(CPM_USBPCR);
	v |= USBPCR_POR;
	x1600_wr32(CPM_USBPCR, v);
	usbphy_delay_us(11);

	v = x1600_rd32(CPM_USBPCR);
	v &= ~USBPCR_POR;
	x1600_wr32(CPM_USBPCR, v);
	usbphy_delay_us(11);

	v = x1600_rd32(CPM_OPCR);
	v |= OPCR_USB_SPENDN;
	x1600_wr32(CPM_OPCR, v);
	usbphy_delay_us(501);

	v = x1600_rd32(CPM_USBPCR1);
	v &= ~USBPCR1_PORT_RST;
	x1600_wr32(CPM_USBPCR1, v);
	usbphy_delay_us(1);

	/* Stock x1600 iphy_init re-enables the DP/DM pull-downs after the
	 * reset (both device and host paths do this). */
	v = x1600_rd32(CPM_USBPCR1);
	v |= USBPCR1_DPPULLDOWN | USBPCR1_DMPULLDOWN;
	x1600_wr32(CPM_USBPCR1, v);

	/* Squelch trigger 125 mV (PHY_RX_SQU_TRI_125MV << 3). */
	v = usbphy_rd8(PHY_RX_SQU_TRI);
	v &= (uint8_t)~(0xfu << 3);
	v |= (uint8_t)(0x8u << 3);
	usbphy_wr8(PHY_RX_SQU_TRI, v);

	/* Inno tuning table. */
	for (i = 0; i < 7u; i++) {
		const struct inno_tuning *t = &usb_phy_x1600_tuning[i];
		uint8_t reg = usbphy_rd8(t->addr);

		reg &= (uint8_t)~(t->msk << t->bit_off);
		reg |= (uint8_t)(t->val << t->bit_off);
		usbphy_wr8(t->addr, reg);
	}

	/* Force the B-device (peripheral) role: ID interpreted as high, the
	 * same USBRDT write the stock driver's usb_vbus_connect() makes. */
	v = x1600_rd32(CPM_USBRDT);
	v |= USBRDT_IDDIG_EN | USBRDT_IDDIG_REG;
	x1600_wr32(CPM_USBRDT, v);

	x1600_usb_phy_ready = 1;
	return 0;
}

/*
 * Idle the PHY (PHY clock off, driver power down) - used by
 * hontoh_usb_shutdown().  The pull-downs stay (stock shutdown keeps them so
 * the next init only has to redo the reset dance).
 */
void x1600_usb_phy_shutdown(void)
{
	uint32_t v;

	if (!x1600_usb_phy_ready)
		return;

	/* VBUS voltage level detection power down + FS/LS receiver driver
	 * off (iphy_shutdown, x1600 has vbus_detect_ctl and
	 * ls_fs_driver_ctl set). */
	usbphy_wr8(PHY_SUSPEND_LPM, 0x8u);
	v = usbphy_rd8(PHY_REG_100);
	v &= (uint8_t)~(1u << 6);
	usbphy_wr8(PHY_REG_100, v);

	/* PHY suspend + clock gate. */
	v = x1600_rd32(CPM_OPCR);
	v &= ~OPCR_USB_SPENDN;
	v |= OPCR_USB_PHY_GATE;
	x1600_wr32(CPM_OPCR, v);

	x1600_usb_phy_ready = 0;
}

/* DRV_VBUS control (GPC24, stock dts otg_new_phy ingenic,drvvbus-gpio =
 * <gpc 24 0 0>; datasheet ball J12 "DRV_VBUS_PWM3_TCU5_IN1_PC24", Func0 is
 * the DRV_VBUS signal).  Device mode never drives VBUS - the stock kernel
 * writes the GPIO low in usb_vbus_connect() - so this only exists so host
 * mode can use the same pin later. */
void x1600_usb_phy_drvvbus(int on)
{
	x1600_gpio_set_func(X1600_GPIO_PC(24), X1600_GPIO_OUTPUT0, 0);
	x1600_gpio_set_value(X1600_GPIO_PC(24), on ? 1 : 0);
}
