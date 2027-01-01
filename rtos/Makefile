# Hontoh RTOS - Ingenic X1600E bare-metal build.
#
# Cross-builds the portable µITRON kernel (kernel/src/tron_kernel.c) together
# with the MIPS32r2 port, freestanding libc, platform layer and selftest into
# a U-Boot-loadable image:
#
#   make                 -> build/hontoh-rtos.elf + build/hontoh-rtos.bin
#   make check           -> entry/dynamic/undefined-symbol verification
#   make dis             -> disassembly of startup/vector/port for review
#   make clean
#
# The platform layer (rtos/src/platform/x1600/*.c) is required.  For local
# verification before it lands (or under QEMU), point PLATFORM_STUB_DIR at a
# directory containing platform_stubs.c and build with:
#
#   make PLATFORM_STUBS=1 [PLATFORM_STUB_DIR=/tmp/hontoh-rtos-stubs] [QEMU=1]
#
# No stub is ever committed to the repository.  QEMU=1 additionally defines
# PORT_TICK_IP7 (see rtos/docs/PORT.md) and links the *_qemu stub variant.

CROSS ?= /home/ubuntu/sonix-tron-am-v1/sonix-player/rockbox-toolchain/bin/mipsel-rockbox-linux-gnu-
CC      := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
READELF := $(CROSS)readelf
NM      := $(CROSS)nm
OBJDUMP := $(CROSS)objdump

RTOS  := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
REPO  := $(abspath $(RTOS)/..)
BUILD := $(RTOS)/build

KERNEL_INC := -I$(REPO)/kernel/include -I$(REPO)/kernel/port
RTOS_INC   := -I$(RTOS)/include
INCLUDES   := $(KERNEL_INC) $(RTOS_INC) -I$(RTOS)/third_party/fatfs

# MIPS32r2, little-endian, no PIC/GOT, freestanding, no libgcc.
# (No floating point is used anywhere; -msoft-float is omitted because the
# toolchain sysroot only ships hard-float headers. No FP code is generated.)
ARCHFLAGS := -march=mips32r2 -mno-madd4 -mno-abicalls -fno-pic -G0
CFLAGS    := $(ARCHFLAGS) -O2 -g -std=gnu11 -Wall -Wextra \
	     -ffreestanding -nostdlib \
	     -fno-asynchronous-unwind-tables -fno-unwind-tables \
	     -ffunction-sections -fdata-sections
ASFLAGS   := $(ARCHFLAGS)
LDFLAGS   := $(ARCHFLAGS) -nostdlib -static \
	     -Wl,-T,$(RTOS)/link.x1600.ld -Wl,--gc-sections \
	     -Wl,-Map,$(BUILD)/hontoh-rtos.map

ELF := $(BUILD)/hontoh-rtos.elf
BIN := $(BUILD)/hontoh-rtos.bin

# --- platform layer -----------------------------------------------------
# With PLATFORM_STUBS=1 the platform directory is skipped entirely and a
# stub object (from PLATFORM_STUB_DIR, never committed) provides the
# platform.h symbols instead.
PLATFORM_SRCS := $(sort $(wildcard $(RTOS)/src/platform/x1600/*.c))
DRIVER_SRCS   := $(sort $(wildcard $(RTOS)/src/drivers/*.c))
FS_SRCS       := $(sort $(wildcard $(RTOS)/src/fs/*.c)) \
		 $(RTOS)/third_party/fatfs/ff.c \
		 $(RTOS)/third_party/fatfs/ffunicode.c

PLATFORM_STUB_DIR ?= /tmp/hontoh-rtos-stubs
ifeq ($(QEMU),1)
PLATFORM_STUB_FILE := platform_stubs_qemu.c
CPPFLAGS_EXTRA     := -DPORT_TICK_IP7
else
PLATFORM_STUB_FILE := platform_stubs.c
CPPFLAGS_EXTRA     :=
endif

# --- sources ------------------------------------------------------------
ifeq ($(PLATFORM_STUBS),1)
PLATFORM_OBJS :=
DRIVER_OBJS   :=
FS_OBJS       :=
BOARD_SRCS    :=
CPPFLAGS_EXTRA += -DHONTOH_NO_BOARD_DRIVERS=1
else
PLATFORM_OBJS := $(patsubst $(RTOS)/src/platform/%.c,$(BUILD)/rtos/src/platform/%.o,$(PLATFORM_SRCS))
DRIVER_OBJS   := $(patsubst $(RTOS)/src/drivers/%.c,$(BUILD)/rtos/src/drivers/%.o,$(DRIVER_SRCS))
FS_OBJS       := $(patsubst $(RTOS)/%.c,$(BUILD)/rtos/%.o,$(FS_SRCS))
BOARD_SRCS    := $(RTOS)/src/board_v1.c
endif

RUNTIME_SRCS := $(sort $(wildcard $(RTOS)/src/runtime/*.c))

SRCS_C  := $(REPO)/kernel/src/tron_kernel.c \
	   $(RTOS)/src/libc_min.c \
	   $(RTOS)/src/port/tron_port_x1600.c \
	   $(RTOS)/src/main.c \
	   $(RTOS)/tests/selftest.c \
	   $(RUNTIME_SRCS) \
	   $(BOARD_SRCS)
SRCS_S  := $(RTOS)/src/startup.S \
	   $(RTOS)/src/vector.S

SRCS_KERNEL := $(filter $(REPO)/kernel/%,$(SRCS_C))
SRCS_RTOS   := $(filter-out $(REPO)/kernel/%,$(SRCS_C))

OBJS := $(patsubst $(REPO)/kernel/%.c,$(BUILD)/repo/kernel/%.o,$(SRCS_KERNEL)) \
	$(patsubst $(RTOS)/%.c,$(BUILD)/rtos/%.o,$(filter $(RTOS)/%.c,$(SRCS_RTOS))) \
	$(patsubst $(RTOS)/%.S,$(BUILD)/%.o,$(filter %.S,$(SRCS_S))) \
	$(PLATFORM_OBJS) $(DRIVER_OBJS) $(FS_OBJS)

ifeq ($(PLATFORM_STUBS),1)
OBJS += $(BUILD)/stubs.o
STUB_CFLAGS := -I$(PLATFORM_STUB_DIR)
else
ifneq ($(PLATFORM_SRCS),)
STUB_CFLAGS :=
else
$(warning ----------------------------------------------------------------)
$(warning No platform sources found in rtos/src/platform/x1600/ and)
$(warning PLATFORM_STUBS is not set.  The link will fail on x1600_* symbols.)
$(warning For local verification use: make PLATFORM_STUBS=1 PLATFORM_STUB_DIR=/tmp/hontoh-rtos-stubs)
$(warning ----------------------------------------------------------------)
endif
endif

.DEFAULT_GOAL := all
.PHONY: all check dis clean

all: $(ELF) $(BIN)
	@$(READELF) -h $(ELF) | grep -E 'Class:|Machine:|Entry point'

# Object files must rebuild when mode flags change (QEMU/PLATFORM_STUBS);
# make only tracks file dependencies, so stamp the effective flags.
$(BUILD)/.flags: Makefile
	@mkdir -p $(BUILD)
	@printf '%s\n' "$(CPPFLAGS_EXTRA) $(STUB_CFLAGS)" > $@.tmp
	@if ! cmp -s $@.tmp $@; then mv $@.tmp $@; rm -f $(OBJS); \
	 else rm -f $@.tmp; fi

$(BUILD)/repo/%.o: $(REPO)/%.c $(BUILD)/.flags
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD)/rtos/%.o: $(RTOS)/%.c $(BUILD)/.flags
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(INCLUDES) $(CPPFLAGS_EXTRA) $(STUB_CFLAGS) -c $< -o $@

$(BUILD)/%.o: $(RTOS)/%.S
	@mkdir -p $(dir $@)
	$(CC) $(ASFLAGS) -c $< -o $@

$(BUILD)/stubs.o: $(PLATFORM_STUB_DIR)/$(PLATFORM_STUB_FILE) $(BUILD)/.flags
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) $(CPPFLAGS_EXTRA) -c $< -o $@

$(ELF): $(OBJS) $(RTOS)/link.x1600.ld
	$(CC) $(LDFLAGS) -o $@ $(OBJS)

$(BIN): $(ELF)
	$(OBJCOPY) -O binary $< $@

# --- verification -------------------------------------------------------
check: $(ELF)
	@echo "== entry / type =="
	@entry=$$($(READELF) -h $(ELF) | awk '/Entry point/{print $$NF}'); \
	 test "$$entry" = "0x80f00000" && echo "entry 0x80f00000 OK" \
	   || { echo "BAD entry: $$entry"; exit 1; }
	@etype=$$($(READELF) -h $(ELF) | awk '/Type:/{print $$2}'); \
	 test "$$etype" = "EXEC" && echo "type EXEC OK" \
	   || { echo "BAD type: $$etype (dynamic PIE?)"; exit 1; }
	@echo "== dynamic section / NEEDED =="
	@if $(READELF) -d $(ELF) 2>&1 | grep -qiE 'NEEDED|Dynamic section at offset|Shared library'; then \
	   $(READELF) -d $(ELF); echo "BAD: dynamic dependencies present"; exit 1; \
	 else echo "no dynamic section / no NEEDED OK"; fi
	@echo "== no interp/got/plt/dynamic sections =="
	@if $(READELF) -S $(ELF) | grep -qE '\.interp|\.dynamic|\.got|\.plt'; then \
	   $(READELF) -S $(ELF) | grep -E '\.interp|\.dynamic|\.got|\.plt'; \
	   echo "BAD: userspace ELF sections present"; exit 1; \
	 else echo "clean section set OK"; fi
	@echo "== undefined symbols =="
	@undef=$$($(NM) -u $(ELF) | wc -l); \
	 test "$$undef" = "0" && echo "no undefined symbols OK" \
	   || { $(NM) -u $(ELF); echo "BAD: undefined symbols above"; exit 1; }
	@echo "== no POSIX/Linux symbols in symbol table =="
	@if $(NM) $(ELF) | grep -E 'pthread_|syscall\b|socket|mmap|dlopen|clock_gettime|nanosleep|\bfork\b|__libc|__gmon|__syscall|/dev/|/proc/' ; then \
	   echo "BAD: POSIX/Linux symbols present"; exit 1; \
	 else echo "no POSIX/Linux symbols OK"; fi
	@echo "== vector page placement =="
	@$(READELF) -S $(ELF) | grep -E '\.vector|\.text\.boot'
	@va=$$($(READELF) -S $(ELF) | awk '/\.vector/{print $$5}'); \
	 test $$(($$((0x$$va)) % 4096)) = 0 && echo ".vector 4KB-aligned OK" \
	   || { echo "BAD: .vector not 4KB-aligned (0x$$va)"; exit 1; }
	@echo "check: all good"

dis: $(ELF)
	$(OBJDUMP) -d $(ELF) > $(BUILD)/hontoh-rtos.dis
	@echo "disassembly in $(BUILD)/hontoh-rtos.dis"

clean:
	rm -rf $(BUILD)
