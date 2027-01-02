# Hontoh RTOS - bare-metal build of the Hontoh player (sonix-player).
#
# Cross-builds the full player application (sonix-player/src, LVGL, the
# vendored E-AC-3 decoder) against the Hontoh RTOS runtime: portable µITRON
# kernel core + pthread compatibility + X1600 port + platform/drivers/FatFs
# VFS + freestanding libc, plus the bare-metal POSIX/libc glue in this
# directory (glue_*.c).  The result is one freestanding ELF linked at
# 0x80F00000 with the same script as the RTOS foundation image:
#
#   make                       -> ../build-player/hontoh-player.elf (+ .bin)
#   make link                  -> link only what is built (shows unresolved)
#   make count                 -> object inventory (app / lvgl / ec3 / rtos)
#   make sizes                 -> section/symbol size report of the ELF
#   make clean
#
# Linked with rtos/link.player.ld (the player image is ~30 MB and needs the
# 48 MiB region, TLS template sections and heap-range ASSERT; the foundation
# build keeps rtos/link.x1600.ld).
#
# sonix-player sources are compiled, never modified.  src/gb (C++, Gearboy)
# is built with the cross g++ against the minimal C++ runtime in this
# directory (cxx_runtime.cpp + cxx/ headers) - no libstdc++ is linked.
#
# No libc / libm / libpthread / libdl / libasound is linked.  Unresolved
# symbols are the inventory of remaining porting work; do not stub them to
# force a link (see PLAYER_PORT.md for the collected list).

CROSS ?= /home/ubuntu/sonix-tron-am-v1/sonix-player/rockbox-toolchain/bin/mipsel-rockbox-linux-gnu-
CC      := $(CROSS)gcc
CXX     := $(CROSS)g++
OBJCOPY := $(CROSS)objcopy
READELF := $(CROSS)readelf
NM      := $(CROSS)nm

RTOS   := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
RTOS   := $(patsubst %/player,%,$(RTOS))
REPO   := $(abspath $(RTOS)/..)
PLAYER := $(REPO)/sonix-player
KERNEL := $(REPO)/kernel
BUILD  := $(RTOS)/build-player

# -O2 by default; `make OPT=-O0 DEBUG=1` gives a debuggable image.
OPT ?= -O2
ifneq ($(DEBUG),)
OPT := -O0
endif

# MIPS32r2, little-endian, no PIC/GOT, freestanding - the RTOS foundation
# flags (see ../Makefile).  Hard-float headers, hard-float code, like the
# stock player target build.
ARCHFLAGS := -march=mips32r2 -mno-madd4 -mno-abicalls -fno-pic -G0
CFLAGS    := $(ARCHFLAGS) $(OPT) -std=gnu11 -Wall \
	     -ffreestanding -nostdlib \
	     -ffunction-sections -fdata-sections \
	     -fno-asynchronous-unwind-tables -fno-unwind-tables
# Gearboy C++ units: the same base flags via the cross g++, plus Gearboy's
# own upstream switches (sonix-player/src/gb/README.md) and -nostdinc++ so
# the minimal C++ headers in cxx/ replace the toolchain's libstdc++ (whose
# locale/wide-char machinery has no freestanding backing here).  No -std
# switch: the stock player target build uses the compiler default too.
GB_CXXFLAGS := $(ARCHFLAGS) $(OPT) \
	       -ffreestanding -nostdlib -nostdinc++ \
	       -ffunction-sections -fdata-sections \
	       -fno-asynchronous-unwind-tables -fno-unwind-tables \
	       -fno-exceptions -fno-rtti \
	       -DGEARBOY_DISABLE_DISASSEMBLER -Wno-attributes \
	       -I$(RTOS)/player/cxx
ASFLAGS   := $(ARCHFLAGS)
LDFLAGS   := $(ARCHFLAGS) -nostdlib -static \
	     -Wl,-T,$(RTOS)/link.player.ld \
	     -Wl,--gc-sections \
	     -Wl,--wrap=gb_core_create \
	     -Wl,--wrap=gb_core_destroy \
	     -Wl,--wrap=FT_New_Face \
	     -Wl,--wrap=gb_core_load_file \
	     -Wl,--wrap=gb_core_rom_name \
	     -Wl,--wrap=gb_core_is_color \
	     -Wl,--wrap=gb_core_load_ram \
	     -Wl,--wrap=gb_core_save_ram \
	     -Wl,--wrap=gb_core_save_state \
	     -Wl,--wrap=gb_core_load_state \
	     -Wl,--wrap=gb_core_set_keys \
	     -Wl,--wrap=gb_core_set_sample_rate \
	     -Wl,--wrap=gb_core_run_frame \
	     -Wl,--wrap=gb_core_set_dmg_palette \
	     -Wl,--wrap=gb_core_set_color_correction \
	     -Wl,--wrap=gb_core_set_bootroms \
	     -Wl,--wrap=gb_core_build \
	     -Wl,-Map,$(BUILD)/hontoh-player.map
# libgcc only: 64-bit shifts/divides and int<->float conversion helpers
# the kernel's runtime does not provide (printf.c carries __udivdi3/
# __umoddi3 already).  No libc/libm/libpthread/libdl/libasound; no
# libstdc++ either - the C++ runtime for Gearboy is cxx_runtime.cpp.
LIBS      := -lgcc

# --- includes -------------------------------------------------------------

KERNEL_INC := -I$(KERNEL)/include -I$(KERNEL)/port
APP_INC    := -I$(PLAYER) -I$(PLAYER)/lvgl -I$(PLAYER)/lvgl/src \
	      -I$(PLAYER)/freetype-target/include \
	      -I$(PLAYER)/freetype-target/include/freetype2 \
	      -I$(PLAYER)/audio-target/include \
	      -I$(PLAYER)/audio-target/include/opus \
	      -I$(KERNEL)/include -I$(KERNEL)/port -I$(KERNEL)/compat \
	      -I$(KERNEL)/boards \
	      -I$(RTOS)/include -I$(RTOS)/third_party/fatfs
RTOS_INC   := $(KERNEL_INC) -I$(RTOS)/include -I$(RTOS)/third_party/fatfs

# Application units: the µITRON pthread shim shadows <pthread.h>, the forced
# compat headers replace glibc's precision/time helpers, HONTOH_RTOS selects
# bare-metal paths in shared code (see kernel/compat/tron_pthread.c) and
# HONTOH_NO_BOARD_DRIVERS keeps Linux /sys|/dev board code out.
APP_CPPFLAGS := -DLV_CONF_INCLUDE_SIMPLE=1 -DGB_CORE=1 \
		-DHONTOH_RTOS=1 -DHONTOH_NO_BOARD_DRIVERS=1 \
		$(APP_INC) \
		-include $(KERNEL)/compat/tron_prec.h \
		-include $(KERNEL)/compat/tron_time.h
# The OpenSSL-API shim header (openssl_mbedtls_shim.h) lives with its
# sources; src/system/net/tls.c includes it under HONTOH_RTOS.
APP_CPPFLAGS += -I$(RTOS)/src/net

# The vendored E-AC-3 decoder keeps its own include roots (FFmpeg compat
# headers shadow generic names), exactly as in sonix-player/Makefile.
EC3_DIR    := $(PLAYER)/src/system/decode/ec3
EC3_CFLAGS := -DHAVE_AV_CONFIG_H -DUSE_FIXED=1 \
	      -I$(EC3_DIR)/ffmpeg -I$(EC3_DIR)/ffmpeg/libavutil

# Kernel core / BSP units (no compat shadow headers on kernel core, as in
# both existing builds).
KERNEL_CORE_CPPFLAGS := $(KERNEL_INC) -I$(RTOS)/include -I$(RTOS)/third_party/fatfs
KERNEL_COMPAT_CPPFLAGS := -D_BITS_PTHREADTYPES_COMMON_H=1 -DHONTOH_RTOS=1 \
			  -I$(KERNEL)/include -I$(KERNEL)/port -I$(KERNEL)/compat \
			  -include $(KERNEL)/compat/tron_prec.h \
			  -include $(KERNEL)/compat/tron_time.h
KERNEL_BOARD_CPPFLAGS := -I$(KERNEL)/boards -DHONTOH_BOARD_ID=1

# Gearboy defines/includes, like the C app objects: the HONTOH_* selects and
# the forced compat headers, plus Gearboy's own include roots (its sources
# include each other by short name, as upstream).
GB_CPPFLAGS := -DGB_CORE=1 -DHONTOH_RTOS=1 -DHONTOH_NO_BOARD_DRIVERS=1 \
	       -I$(PLAYER) -I$(PLAYER)/src/gb/core -I$(PLAYER)/src/gb/miniz \
	       -include $(KERNEL)/compat/tron_prec.h \
	       -include $(KERNEL)/compat/tron_time.h

# --- sources ---------------------------------------------------------------

# Player application (everything except the EC3 tree and the src/gb C++
# core, which is a separate later pass).
APP_SRCS := $(shell find $(PLAYER)/src -name '*.c' -not -path '$(PLAYER)/src/system/decode/ec3/*')
EC3_SRCS := $(EC3_DIR)/ec3dec.c $(addprefix $(EC3_DIR)/ffmpeg/,\
	ac3.c ac3_parser.c ac3dec.c ac3dec_data.c ac3dsp.c ac3tab.c \
	bswapdsp.c compat_impl.c crc.c eac3_data.c fixed_dsp.c float_dsp.c \
	fmtconvert.c kbdwin.c lfg.c mathtables.c md5.c parser_stub.c reverse.c \
	tx.c tx_int32.c tx_stub.c vlc.c)
LVGL_SRCS := $(shell find $(PLAYER)/lvgl/src -type f -name '*.c')

# Gearboy core: every C++ unit under src/gb (the facade gbcore.cpp plus
# upstream Gearboy).  The miniz stand-in (src/gb/miniz/miniz.c) is already
# built as an app C object; it provides the CRC32/zip-stub the core links.
GB_SRCS := $(sort $(shell find $(PLAYER)/src/gb -name '*.cpp'))

# The native C++ runtime and its entry wrappers (this directory).
CXX_RUNTIME_SRC := $(RTOS)/player/cxx_runtime.cpp
CXX_WRAP_SRC    := $(RTOS)/player/cxx_wrap.c

# Kernel + board objects for the RTOS build.
KERNEL_SRCS_C := $(KERNEL)/src/tron_kernel.c \
		 $(KERNEL)/compat/tron_pthread.c \
		 $(KERNEL)/boards/board.c \
		 $(KERNEL)/boards/tempotec_v1.c

# RTOS runtime objects (foundation build minus main.c/selftest.c/board_v1.c).
RTOS_SRCS_C := $(RTOS)/src/port/tron_port_x1600.c \
	       $(sort $(wildcard $(RTOS)/src/platform/x1600/*.c)) \
	       $(sort $(wildcard $(RTOS)/src/drivers/*.c)) \
	       $(sort $(wildcard $(RTOS)/src/fs/*.c)) \
	       $(RTOS)/third_party/fatfs/ff.c \
	       $(RTOS)/third_party/fatfs/ffunicode.c \
	       $(sort $(wildcard $(RTOS)/src/runtime/*.c)) \
	       $(RTOS)/src/libc_min.c

# The two patsubst below must stay disjoint: the generic $(RTOS)/%.c rule
# also matches third_party/fatfs/*.c and would list ff.o/ffunicode.o twice
# (ld "multiple definition" against itself).
RTOS_OBJS   := $(patsubst $(RTOS)/src/%.c,$(BUILD)/rtos/src/%.o,$(filter $(RTOS)/src/%.c,$(RTOS_SRCS_C))) \
	       $(patsubst $(RTOS)/third_party/%.c,$(BUILD)/rtos/third_party/%.o,$(filter $(RTOS)/third_party/%.c,$(RTOS_SRCS_C)))

# Bare-metal POSIX/libc glue (this directory).
GLUE_SRCS := $(sort $(wildcard $(RTOS)/player/glue_*.c))

# Vendored mbedTLS 3.6.8 LTS (Apache-2.0, rtos/third_party/mbedtls; see
# rtos/docs/TLS.md): the TLS library behind the OpenSSL-API shim.  Every
# library/*.c is compiled; disabled features compile to empty objects and
# --gc-sections drops what the image does not reach.  The config lives at
# third_party/mbedtls/include/mbedtls/mbedtls_config.h (replaces upstream's).
MBEDTLS_SRCS_C := $(sort $(wildcard $(RTOS)/third_party/mbedtls/library/*.c))
MBEDTLS_OBJS   := $(patsubst $(RTOS)/third_party/mbedtls/library/%.c,\
		  $(BUILD)/rtos/third_party/mbedtls/library/%.o,$(MBEDTLS_SRCS_C))
# kernel/compat shadows <pthread.h> (MBEDTLS_THREADING_PTHREAD): the pthread
# that exists in this image is the µITRON shim, so the library must compile
# against it exactly like the app does.  -D_BITS_PTHREADTYPES_COMMON_H is
# tron_prec.h's guard (it stops the sysroot glibc headers from defining
# their own pthread types first); the -D form avoids forcing a header into
# third-party translation units.
MBEDTLS_INC    := -I$(KERNEL)/compat -D_BITS_PTHREADTYPES_COMMON_H=1 \
		  -I$(RTOS)/third_party/mbedtls/include

# The OpenSSL-subset shim (mbedTLS-backed, used by src/system/net/tls.c
# under HONTOH_RTOS) plus its entropy source and the generated CA bundle.
# Explicit per-file list, NOT a wildcard: rtos/src/net may also carry other
# agents' files (e.g. the lwIP net_stack.c) that are built elsewhere.
TLS_SHIM_SRCS_C := $(RTOS)/src/net/openssl_mbedtls_shim.c \
		   $(RTOS)/src/net/hontoh_entropy.c \
		   $(RTOS)/src/net/ca_bundle.c
TLS_SHIM_OBJS   := $(patsubst $(RTOS)/src/net/%.c,\
		   $(BUILD)/rtos/src/net/%.o,$(TLS_SHIM_SRCS_C))

# Vendored lwIP 2.2.1 (BSD-3, third_party/lwip; the Hontoh port lives in
# third_party/lwip/port).  NO_SYS=0 over the µITRON kernel: one tcpip
# task, sockets via the POSIX glue in player/glue_net.c, the netif
# contract in include/hontoh/netif.h + src/net/net_stack.c.  apps/ and
# the PPP/6LoWPAN netifs are vendored but not built (see docs/NETWORK.md).
LWIP_DIR  := $(RTOS)/third_party/lwip
LWIP_INC  := -I$(LWIP_DIR)/src/include -I$(LWIP_DIR)/port
LWIP_SRCS := $(shell find $(LWIP_DIR)/src -name '*.c' \
	      -not -path '$(LWIP_DIR)/src/apps/*' \
	      -not -path '$(LWIP_DIR)/src/netif/ppp/*' \
	      -not -name 'lowpan6*.c' -not -name 'bridgeif*.c' \
	      -not -name 'zepif.c' -not -name 'slipif.c')
LWIP_OBJS := $(patsubst $(LWIP_DIR)/src/%.c,$(BUILD)/lwip/src/%.o,$(LWIP_SRCS))

# The µITRON sys_arch layer (sem/mbox/mutex/thread/protect over tk_*).
LWIP_SYSARCH_OBJ := $(BUILD)/lwip/port/sys_arch.o

# lwIP stack bring-up / netif glue (lwIP headers needed; player-only).
NET_STACK_OBJ := $(BUILD)/rtos/src/net/net_stack.o

SRCS_S := $(RTOS)/src/startup.S $(RTOS)/src/vector.S

# --- objects ---------------------------------------------------------------

APP_OBJS    := $(patsubst $(PLAYER)/src/%.c,$(BUILD)/app/%.o,$(APP_SRCS))
EC3_OBJS    := $(patsubst $(PLAYER)/src/%.c,$(BUILD)/ec3/%.o,$(EC3_SRCS))
LVGL_OBJS   := $(patsubst $(PLAYER)/lvgl/%.c,$(BUILD)/lvgl/%.o,$(LVGL_SRCS))
KERNEL_OBJS := $(patsubst $(KERNEL)/%.c,$(BUILD)/kernel/%.o,$(KERNEL_SRCS_C))
GLUE_OBJS   := $(patsubst $(RTOS)/player/%.c,$(BUILD)/glue/%.o,$(GLUE_SRCS))
OBJS_S      := $(patsubst $(RTOS)/src/%.S,$(BUILD)/src/%.o,$(SRCS_S))
GB_OBJS     := $(patsubst $(PLAYER)/src/%.cpp,$(BUILD)/gb/%.o,$(GB_SRCS)) \
	       $(BUILD)/gb/cxx_runtime.o $(BUILD)/gb/cxx_wrap.o

OBJS := $(OBJS_S) $(KERNEL_OBJS) $(RTOS_OBJS) $(NET_STACK_OBJ) $(GLUE_OBJS) \
	$(MBEDTLS_OBJS) $(TLS_SHIM_OBJS) $(LWIP_OBJS) $(LWIP_SYSARCH_OBJ) \
	$(APP_OBJS) $(EC3_OBJS) $(LVGL_OBJS) $(GB_OBJS)

# Static libraries prebuilt for the mipsel target (Linux/glibc hosts; the
# unresolved symbols they add are part of the inventory, not hidden).
LIB_FREETYPE := $(PLAYER)/freetype-target/lib/libfreetype.a
AUDIO_LIBS   := $(PLAYER)/audio-target/lib/libopusfile.a \
		$(PLAYER)/audio-target/lib/libopus.a \
		$(PLAYER)/audio-target/lib/libogg.a \
		$(PLAYER)/audio-target/lib/libwavpack.a
OPENJOC_LIB  := $(PLAYER)/openjoc/libopenjoc_capi.a
PREBUILT_LIBS := $(wildcard $(LIB_FREETYPE) $(AUDIO_LIBS) $(OPENJOC_LIB))
ifneq ($(wildcard $(OPENJOC_LIB)),)
APP_CPPFLAGS += -DSONIX_HAVE_OPENJOC=1
endif

# The generated streamkeys key header (no key file -> STREAMKEYS_KEY_LEN 0,
# same content rule as sonix-player/Makefile).
STREAMKEYS_KEY_H := $(PLAYER)/build_gen/streamkeys_key.h
$(BUILD)/app/system/streaming/streamkeys.o: $(STREAMKEYS_KEY_H)

ELF := $(BUILD)/hontoh-player.elf
BIN := $(BUILD)/hontoh-player.bin

.DEFAULT_GOAL := all
.PHONY: all link count sizes clean

all: $(ELF) $(BIN)
	@$(READELF) -h $(ELF) | grep -E 'Class:|Machine:|Entry point'
	@$(CROSS)size $(ELF)
	@echo "-- TLS/heap symbols (link.player.ld) --"
	@$(NM) $(ELF) | grep -E ' (_tls_start|_tls_filesz|_tls_memsz|_heap_start|_heap_end|_stack_top|_end)$$' || true

# Link only: always re-runs so an unresolved-symbol inventory is fresh.
link: $(OBJS) $(PREBUILT_LIBS)
	$(CC) $(LDFLAGS) -o $(BUILD)/hontoh-player.elf $(OBJS) $(PREBUILT_LIBS) $(LIBS)

# Section sizes + placement + the TLS/heap geometry the port consumes.
sizes: $(ELF)
	@$(CROSS)size $(ELF)
	@$(READELF) -S $(ELF) | grep -E 'Name|\.text|\.rodata|\.data|\.tdata|\.tbss|\.bss'
	@echo "-- symbols --"
	@$(NM) $(ELF) | grep -E ' (_tls_start|_tls_filesz|_tls_memsz|_tls_tbss_start|_heap_start|_heap_end|_stack_top|_end|_bss_start|_bss_end|_exception_vector)$$' || true

count:
	@echo "app   : $(words $(filter-out $(GB_OBJS),$(APP_OBJS)))"
	@echo "ec3   : $(words $(EC3_OBJS))"
	@echo "lvgl  : $(words $(LVGL_OBJS))"
	@echo "gb    : $(words $(GB_OBJS)) (incl. cxx_runtime + cxx_wrap)"
	@echo "kernel: $(words $(KERNEL_OBJS))"
	@echo "rtos  : $(words $(RTOS_OBJS))"
	@echo "glue  : $(words $(GLUE_OBJS))"
	@echo "lwip  : $(words $(LWIP_OBJS)) + sys_arch"
	@echo "mbedtls: $(words $(MBEDTLS_OBJS)) + shim $(words $(TLS_SHIM_OBJS))"

$(STREAMKEYS_KEY_H):
	@mkdir -p $(dir $@)
	@echo '#define STREAMKEYS_KEY_LEN 0' > $@

$(BUILD)/app/%.o: $(PLAYER)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CPPFLAGS) -c $< -o $@

$(BUILD)/ec3/%.o: $(PLAYER)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CPPFLAGS) $(EC3_CFLAGS) -c $< -o $@

$(BUILD)/lvgl/%.o: $(PLAYER)/lvgl/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CPPFLAGS) -c $< -o $@

$(BUILD)/gb/%.o: $(PLAYER)/src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(GB_CXXFLAGS) $(GB_CPPFLAGS) -c $< -o $@

$(BUILD)/gb/cxx_runtime.o: $(CXX_RUNTIME_SRC)
	@mkdir -p $(dir $@)
	$(CXX) $(GB_CXXFLAGS) $(GB_CPPFLAGS) -c $< -o $@

$(BUILD)/gb/cxx_wrap.o: $(CXX_WRAP_SRC)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CPPFLAGS) -c $< -o $@

$(BUILD)/kernel/src/%.o: $(KERNEL)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(KERNEL_CORE_CPPFLAGS) -c $< -o $@

$(BUILD)/kernel/compat/%.o: $(KERNEL)/compat/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(KERNEL_COMPAT_CPPFLAGS) -c $< -o $@

$(BUILD)/kernel/boards/%.o: $(KERNEL)/boards/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(KERNEL_BOARD_CPPFLAGS) -c $< -o $@

$(BUILD)/rtos/src/%.o: $(RTOS)/src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(RTOS_INC) -c $< -o $@

# Vendored mbedTLS: only its own include root (config at
# include/mbedtls/mbedtls_config.h); no RTOS headers needed.
$(BUILD)/rtos/third_party/mbedtls/library/%.o: $(RTOS)/third_party/mbedtls/library/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(MBEDTLS_INC) -c $< -o $@

# Vendored lwIP: its own include root + the Hontoh port (lwipopts.h,
# arch/*, sys_arch.c).  Objects rebuild when the config changes.
$(BUILD)/lwip/src/%.o: $(LWIP_DIR)/src/%.c $(LWIP_DIR)/port/lwipopts.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(LWIP_INC) -c $< -o $@

# sys_arch.c talks to the µITRON kernel and the OST, like the port files.
$(LWIP_SYSARCH_OBJ): $(LWIP_DIR)/port/sys_arch.c $(LWIP_DIR)/port/lwipopts.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(KERNEL_INC) -I$(RTOS)/include $(LWIP_INC) -c $< -o $@

# lwIP netif/stack glue (explicit rule: needs the lwIP include roots,
# which must NOT leak into the generic rtos/player compile flags).
$(NET_STACK_OBJ): $(RTOS)/src/net/net_stack.c $(LWIP_DIR)/port/lwipopts.h \
		  $(RTOS)/include/hontoh/netif.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(RTOS_INC) $(LWIP_INC) -c $< -o $@

# glue_net.c wraps the lwIP socket API; same lwIP include roots, glue
# otherwise built like the rest of the glue (explicit rule so the lwIP
# -I paths stay off every other glue file).
$(BUILD)/glue/glue_net.o: $(RTOS)/player/glue_net.c $(LWIP_DIR)/port/lwipopts.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CPPFLAGS) $(LWIP_INC) -c $< -o $@

# OpenSSL-API shim + entropy + CA bundle.  Explicit rules (not a net/%
# pattern) so other agents' files in rtos/src/net keep their own build path.
# APP_CPPFLAGS (like the glue objects) so <pthread.h> resolves to the
# kernel compat shim, exactly as it does for src/system/net/tls.c.
$(BUILD)/rtos/src/net/openssl_mbedtls_shim.o: $(RTOS)/src/net/openssl_mbedtls_shim.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CPPFLAGS) $(MBEDTLS_INC) -c $< -o $@

$(BUILD)/rtos/src/net/hontoh_entropy.o: $(RTOS)/src/net/hontoh_entropy.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CPPFLAGS) $(MBEDTLS_INC) -c $< -o $@

$(BUILD)/rtos/src/net/ca_bundle.o: $(RTOS)/src/net/ca_bundle.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CPPFLAGS) -c $< -o $@

$(BUILD)/rtos/third_party/%.o: $(RTOS)/third_party/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(RTOS_INC) -c $< -o $@

$(BUILD)/glue/%.o: $(RTOS)/player/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(APP_CPPFLAGS) -c $< -o $@

$(BUILD)/src/%.o: $(RTOS)/src/%.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(ELF): $(OBJS) $(PREBUILT_LIBS) $(RTOS)/link.player.ld
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(PREBUILT_LIBS) $(LIBS)

$(BIN): $(ELF)
	$(OBJCOPY) -O binary $< $@

clean:
	rm -rf $(BUILD)
