/* Entry wrappers for the Gearboy C facade (see cxx_runtime.cpp).
 *
 * The player's C startup has no C++ awareness and -nostdlib links no
 * crtbegin, so the .init_array global constructors of the src/gb objects
 * (static std::string constants and similar) must run before the first
 * use.  The Makefile links with --wrap for every gb_core_* symbol; these
 * __wrap_* definitions run the constructors once and then call through to
 * the real function.  Constructors allocate and register through the same
 * runtime, so hontoh_cxx_init() is a no-op from the second call on. */

#include <stdint.h>

typedef struct gb_core gb_core_t;

void hontoh_cxx_init(void);

void *__real_gb_core_create(void);
void __real_gb_core_destroy(gb_core_t *wrap);
int __real_gb_core_load_file(gb_core_t *wrap, const char *path, int force_dmg);
const char *__real_gb_core_rom_name(gb_core_t *wrap);
int __real_gb_core_is_color(gb_core_t *wrap);
void __real_gb_core_load_ram(gb_core_t *wrap, const char *dir);
void __real_gb_core_save_ram(gb_core_t *wrap, const char *dir);
int __real_gb_core_save_state(gb_core_t *wrap, const char *dir, int index);
int __real_gb_core_load_state(gb_core_t *wrap, const char *dir, int index);
void __real_gb_core_set_keys(gb_core_t *wrap, uint16_t mask);
void __real_gb_core_set_sample_rate(gb_core_t *wrap, int rate);
void __real_gb_core_run_frame(gb_core_t *wrap, uint16_t *pixels, int16_t *audio,
	int *audio_samples);
void __real_gb_core_set_dmg_palette(gb_core_t *wrap, const uint8_t colors[4][3]);
void __real_gb_core_set_color_correction(gb_core_t *wrap, int enabled);
int __real_gb_core_set_bootroms(gb_core_t *wrap, const char *dmg_path, const char *cgb_path);
const char *__real_gb_core_build(void);

void *__wrap_gb_core_create(void)
{
	hontoh_cxx_init();
	return __real_gb_core_create();
}

void __wrap_gb_core_destroy(gb_core_t *wrap)
{
	hontoh_cxx_init();
	__real_gb_core_destroy(wrap);
}

int __wrap_gb_core_load_file(gb_core_t *wrap, const char *path, int force_dmg)
{
	hontoh_cxx_init();
	return __real_gb_core_load_file(wrap, path, force_dmg);
}

const char *__wrap_gb_core_rom_name(gb_core_t *wrap)
{
	hontoh_cxx_init();
	return __real_gb_core_rom_name(wrap);
}

int __wrap_gb_core_is_color(gb_core_t *wrap)
{
	hontoh_cxx_init();
	return __real_gb_core_is_color(wrap);
}

void __wrap_gb_core_load_ram(gb_core_t *wrap, const char *dir)
{
	hontoh_cxx_init();
	__real_gb_core_load_ram(wrap, dir);
}

void __wrap_gb_core_save_ram(gb_core_t *wrap, const char *dir)
{
	hontoh_cxx_init();
	__real_gb_core_save_ram(wrap, dir);
}

int __wrap_gb_core_save_state(gb_core_t *wrap, const char *dir, int index)
{
	hontoh_cxx_init();
	return __real_gb_core_save_state(wrap, dir, index);
}

int __wrap_gb_core_load_state(gb_core_t *wrap, const char *dir, int index)
{
	hontoh_cxx_init();
	return __real_gb_core_load_state(wrap, dir, index);
}

void __wrap_gb_core_set_keys(gb_core_t *wrap, uint16_t mask)
{
	hontoh_cxx_init();
	__real_gb_core_set_keys(wrap, mask);
}

void __wrap_gb_core_set_sample_rate(gb_core_t *wrap, int rate)
{
	hontoh_cxx_init();
	__real_gb_core_set_sample_rate(wrap, rate);
}

void __wrap_gb_core_run_frame(gb_core_t *wrap, uint16_t *pixels, int16_t *audio,
	int *audio_samples)
{
	hontoh_cxx_init();
	__real_gb_core_run_frame(wrap, pixels, audio, audio_samples);
}

void __wrap_gb_core_set_dmg_palette(gb_core_t *wrap, const uint8_t colors[4][3])
{
	hontoh_cxx_init();
	__real_gb_core_set_dmg_palette(wrap, colors);
}

void __wrap_gb_core_set_color_correction(gb_core_t *wrap, int enabled)
{
	hontoh_cxx_init();
	__real_gb_core_set_color_correction(wrap, enabled);
}

int __wrap_gb_core_set_bootroms(gb_core_t *wrap, const char *dmg_path, const char *cgb_path)
{
	hontoh_cxx_init();
	return __real_gb_core_set_bootroms(wrap, dmg_path, cgb_path);
}

const char *__wrap_gb_core_build(void)
{
	hontoh_cxx_init();
	return __real_gb_core_build();
}
