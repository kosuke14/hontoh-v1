# Hontoh RTOS stage-1 loader build (X1600E, linked at 0x80F00000).
#
#   make -C rtos/loader            -> build/stage1.elf, build/stage1.bin,
#                                     build/stage1.uImage
#
# stage1.bin is the loader linked at 0x80F00000 and wrapped as an
# uncompressed legacy Linux uImage (load/entry 0x80F00000).  The V1 SPL
# direct-boots it from the selected kernel slot (reads the whole uImage to
# ih_load-64 and jumps to ih_ep).  The loader then inflates the gzip player
# from the HONTOHAS1 NAND archive to 0x81000000 and jumps to it.
CROSS ?= /home/ubuntu/sonix-tron-am-v1/sonix-player/rockbox-toolchain/bin/mipsel-rockbox-linux-gnu-
CC      := $(CROSS)gcc
OBJCOPY := $(CROSS)objcopy
READELF := $(CROSS)readelf

RTOS  := $(patsubst %/,%,$(dir $(abspath $(lastword $(MAKEFILE_LIST)))))
RTOS  := $(patsubst %/loader,%,$(RTOS))
REPO  := $(abspath $(RTOS)/..)
BUILD := $(RTOS)/loader/build

ARCHFLAGS := -march=mips32r2 -mno-madd4 -mno-abicalls -fno-pic -G0
CFLAGS    := $(ARCHFLAGS) -O2 -std=gnu11 -Wall -Wextra -ffreestanding -nostdlib \
	     -fno-asynchronous-unwind-tables -fno-unwind-tables \
	     -ffunction-sections -fdata-sections
LDFLAGS   := $(ARCHFLAGS) -nostdlib -static -Wl,-T,$(RTOS)/loader/loader.ld \
	     -Wl,--gc-sections -Wl,-Map,$(BUILD)/stage1.map
INCLUDES  := -I$(RTOS)/include -I$(REPO)/kernel/include -I$(REPO)/kernel/port \
	     -I$(REPO)/sonix-player/src/system/image

SRCS_C := stage1.c \
	  $(RTOS)/src/platform/x1600/init.c \
	  $(RTOS)/src/platform/x1600/cpm.c \
	  $(RTOS)/src/platform/x1600/gpio.c \
	  $(RTOS)/src/platform/x1600/uart.c \
	  $(RTOS)/src/platform/x1600/ost.c \
	  $(RTOS)/src/platform/x1600/intc.c \
	  $(RTOS)/src/platform/x1600/i2c.c \
	  $(RTOS)/src/platform/x1600/i2c_gpio.c \
	  $(RTOS)/src/platform/x1600/pwm.c \
	  $(RTOS)/src/platform/x1600/lcd.c \
	  $(RTOS)/src/platform/x1600/sfc_nand.c \
	  $(RTOS)/src/drivers/axp2101.c \
	  $(RTOS)/src/drivers/cw2015.c \
	  $(RTOS)/src/drivers/backlight.c \
	  $(RTOS)/src/drivers/st7789.c \
	  $(RTOS)/src/port/tron_port_x1600.c \
	  $(RTOS)/src/fs/assetfs.c \
	  $(RTOS)/src/libc_min.c \
	  $(RTOS)/src/runtime/heap.c \
	  $(RTOS)/src/runtime/string2.c \
	  $(RTOS)/src/runtime/stdlib2.c \
	  $(RTOS)/src/runtime/errno.c \
	  $(REPO)/sonix-player/src/system/image/tinfl.c
SRCS_S := $(RTOS)/src/startup.S $(RTOS)/src/vector.S

OBJS := $(patsubst %.c,$(BUILD)/%.o,$(notdir $(SRCS_C))) \
	$(patsubst %.S,$(BUILD)/%.o,$(notdir $(SRCS_S)))
# non-unique basenames? all distinct (init,cpm,gpio,uart,ost,intc,sfc_nand,
# tron_port_x1600,assetfs,libc_min,heap,string2,stdlib2,errno,tinfl,stage1).
vpath %.c $(sort $(dir $(SRCS_C)))
vpath %.S $(sort $(dir $(SRCS_S)))

ELF := $(BUILD)/stage1.elf
BIN := $(BUILD)/stage1.bin
UIMG := $(BUILD)/stage1.uImage

.DEFAULT_GOAL := all
.PHONY: all clean

all: $(UIMG)
	@$(READELF) -h $(ELF) | grep -E 'Class:|Machine:|Entry point'

$(BUILD)/%.o: %.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

$(BUILD)/%.o: %.S
	@mkdir -p $(BUILD)
	$(CC) $(ARCHFLAGS) -c $< -o $@

$(ELF): $(OBJS) $(RTOS)/loader/loader.ld
	@mkdir -p $(BUILD)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) -lgcc

$(BIN): $(ELF)
	$(OBJCOPY) -O binary $< $@

$(UIMG): $(BIN) $(RTOS)/tools/mk_stage1_image.py
	python3 $(RTOS)/tools/mk_stage1_image.py --loader $(BIN) \
		--out-bin $(BUILD)/stage1.payload.bin --out-uimage $@
	python3 $(RTOS)/tools/check_rtos_image.py $@ --max-size 4194304 \
		--expect-entry 0x80F00000 --expect-load 0x80F00000

clean:
	rm -rf $(BUILD)
