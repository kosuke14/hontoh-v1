#ifndef HONTOH_HBC3000_H
#define HONTOH_HBC3000_H

#include <stdint.h>

/*
 * HBC3000 clock hub / sound switching (Gowin GW1N FPGA between the X1600
 * AIC and the CS43198 DACs) for the TempoTec V1.
 *
 * The FPGA makes the audio clocks from its two crystals (22.5792 and
 * 24.576 MHz), is the I2S master (the AIC runs as slave), unpacks DoP
 * into DSD and drives the analogue output switches through its GPO pins.
 * Its configuration is a Gowin bitstream loaded over bit-banged JTAG
 * (PA28 TMS, PA29 TDO, PA30 TDI, PA31 TCK); once loaded the same pins
 * carry the 3-wire control SPI (sdo=TDI, clk=TCK, cs=TMS) and TDO works
 * as the run line ("reset"): low stops the clocks, high runs them.
 *
 * Sources: compas-kernel kit/boards/r3proii/modules/sa_sound_hbc3000/
 * sa_sound_hbc3000.c (register/clock protocol, JTAG flow), the stock V1
 * loader root/module_driver/sa_sound_hbc3000.sh (pins and options:
 * jtag_io_as_spi_io=1, tdo_as_reset=1, xtal_delay_power_down=1, power
 * PA14) and the stock x1600_tempotec_v1_sound_card.ko (codec type 4 =
 * CS43198, DAC_PWR_EN PA11, route GPOs 0x1c/0x14, V1 GPO0 table with
 * pin 0x14 which the r3proii module does not have).
 *
 * Firmware: the bitstream is FS_data of the stock sa_sound_hbc3000.ko
 * (V1: 44032 bytes at file offset 0x4030).  It is linked as
 *
 *     const uint8_t  hbc3000_fw[44032] = { ... };
 *     const uint32_t hbc3000_fw_len = 44032;
 *
 * which overrides the weak defaults in hbc3000.c (extraction:
 * dd if=sa_sound_hbc3000.ko bs=1 skip=$((0x4030)) count=44032 of=fw.bin).
 * Without it the hub cannot be programmed and every stream start fails
 * with a clock timeout, exactly as before this driver existed.
 *
 * All calls are blocking (the JTAG load takes a few hundred ms).  The
 * driver only touches GPIOs through hontoh/platform.h helpers and waits
 * with x1600_ost_now_us(); no other register access, no kseg1 aliases.
 *
 * Internal driver API (used by drivers/audio.c and drivers/
 * sound_switch.c); not meaningful without the audio.c integration.
 */

/* Rate modes of x1600_hbc3000_set_samplerate() (low bits of the clock
 * word; 1 is used internally when S/PDIF mode is selected). */
#define HBC3000_MODE_PCM    0
#define HBC3000_MODE_SPDIF  1
#define HBC3000_MODE_DOP    2   /* the FPGA unpacks DoP into DSD */

/* Codec types of x1600_hbc3000_set_codec_type() (clock table select). */
#define HBC3000_CODEC_CS43198 4

/* Output routes of x1600_hbc3000_output_route() (the sound card's
 * "Output Port Switch" values). */
#define HBC3000_ROUTE_NONE     0
#define HBC3000_ROUTE_LINEOUT  1
#define HBC3000_ROUTE_HP       2
#define HBC3000_ROUTE_BALANCED 3
#define HBC3000_ROUTE_SPDIF    4

/* The bitstream and its length; weak empty defaults in hbc3000.c. */
extern const uint8_t  hbc3000_fw[];
extern const uint32_t hbc3000_fw_len;

/* Pin setup and firmware cache; unlike the stock module this does not
 * power/program the FPGA (that happens on the first start, because the
 * power-off erases the SRAM configuration anyway). */
int x1600_hbc3000_init(void);

/* Power the FPGA and load its configuration unless the user code shows
 * it is already there (up to three tries with a power cycle between
 * them, like the stock module).  Leaves the run line low. */
int x1600_hbc3000_enable(void);
int x1600_hbc3000_disable(void);        /* power off, configuration lost */

/* The run line (TDO): high = clocks run, low = stopped. */
int x1600_hbc3000_start(void);
int x1600_hbc3000_stop(void);

/* Clocks for a rate; mode 0 PCM, 2 DoP.  Returns the crystal select bit
 * used (1 = the 24.576 MHz family) or -1 when the table lacks the rate.
 * Stops the run line while switching and leaves it stopped; both
 * crystals are on afterwards, the unused one is powered down later with
 * x1600_hbc3000_set_power_down() (stock xtal_delay_power_down=1). */
int x1600_hbc3000_set_samplerate(uint32_t rate, int mode);

int x1600_hbc3000_set_codec_type(int type); /* returns the stored type */
int x1600_hbc3000_set_spdif_mode(int spdif);

/* Power-down bits of the misc register: 0 the module, 1 the 22.5792 MHz
 * crystal, 2 the 24.576 MHz crystal, 3 the loaded bit, 4 all four. */
int x1600_hbc3000_set_power_down(int module, int down);

/* The crystal a rate uses, in x1600_hbc3000_set_power_down() numbering
 * (stock playback_xtal(): 2 for the 44.1 kHz family, 1 for the rest). */
int x1600_hbc3000_xtal_index(uint32_t rate);

/* One GPO pin of the FPGA by its pin number (a pin in neither group is
 * ignored, like the stock module). */
int x1600_hbc3000_set_gpo(int gpo, int value);

/* CS43198 DAC power line (PA11, stock DAC_PWR_EN).  dac_power_cycle()
 * is the stock dac_power_up(): low for 2 ms, then high. */
int x1600_hbc3000_dac_power(int on);
int x1600_hbc3000_dac_power_cycle(void);

/* The sound card's route write: outputs 1..3 power the hub and the DAC
 * and set the output switches (identical on the V1 for all three),
 * S/PDIF and 0 power everything down.  Call it while no stream runs:
 * the DAC power cycle erases the CS43198 registers (the next
 * configure() rewrites them, like the stock card). */
void x1600_hbc3000_output_route(int route);

#endif /* HONTOH_HBC3000_H */
