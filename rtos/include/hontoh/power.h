#ifndef HONTOH_POWER_H
#define HONTOH_POWER_H

#include <stdint.h>

struct hontoh_battery {
	int present;
	int charging;
	int usb_online;
	int percent;            /* 0..100 */
	uint32_t voltage_mv;
	int current_ma;         /* positive = charging */
	int temp_c;
};

int hontoh_power_init(void);

/* AXP2101 regulators (names: "dcdc1".."dcdc4", "rtcldo", "aldo1".."aldo4",
 * "bldo1".."bldo2", "dldo1".."dldo2"). */
int hontoh_power_regulator_enable(const char *name, int enable);
int hontoh_power_regulator_set_voltage(const char *name, uint32_t mv);

int hontoh_power_battery_read(struct hontoh_battery *out);
int hontoh_power_charger_set_limit(uint32_t voltage_mv, uint32_t current_ma);

/* Power the SoC off through the AXP2101 (COMM_CFG bit 0).  Returns 0 when
 * the PMIC accepted the command (the supply should drop immediately) and
 * -1 when it did not respond / is not initialised. */
int hontoh_power_off(void);

#endif /* HONTOH_POWER_H */
