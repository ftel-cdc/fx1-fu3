# RTP_RAW_STREAM: FOX ISP CH2 RGB888 -> RFC 4175 RTP/UDP over Ethernet.
# UART app for the FX1 camera_bringup image xilinx-isp-h264-eth (VP1902, Xilinx
# CSI-2 RX + FOX ISP + SISLAB H.264 + FTEL MAC). Loaded by the resident camera
# firmware: "load" (XMODEM-CRC) then "run app" (tools/fx1_app_load.py does both).
#
#   make                         build/rtp_raw_stream.{elf,bin,dump,map}  app at 0x0001_4000 (48 KiB)
#   make APP=200k                build/200k/...  app at 0xC000_0000 (live-xilinx-isp-200k* images)
#   make RGB_MODE=crop           centred 640x360 crop (1:1 pixels) instead of the scaled full view
#   make RGB_OUTPUTS=ch0ch2      run CH0 (NV12) together with CH2 (shared backpressure)
#   make RGB_CFG=live            write the CH2 configuration with ISP_EN = 1 (first board version)
#   make DEST_IP=0xFFFFFFFFu     broadcast instead of 172.27.54.10
#   make RAW_FRAMES=100u         stop after 100 frames (default: until a UART key)
#   make host-test               packetizer -> UDP 127.0.0.1 -> tools/rtp_raw_recv.py, frames compared
#   make loader-test             tools/fx1_app_load.py -> fake resident firmware on a pty (XMODEM, run, 'q')
#   make clean

RISCV_PREFIX ?= $(if $(shell command -v riscv-none-elf-gcc 2>/dev/null),riscv-none-elf-,/opt/riscv-tools/xpack-riscv-none-elf-gcc-14.2.0-3/bin/riscv-none-elf-)
CC      := $(RISCV_PREFIX)gcc
OBJCOPY := $(RISCV_PREFIX)objcopy
OBJDUMP := $(RISCV_PREFIX)objdump
SIZE    := $(RISCV_PREFIX)size
PYTHON  ?= /usr/bin/python3
HOSTCC  ?= gcc

ROOT  := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
APP   ?= 48k
BUILD ?= $(ROOT)/build$(if $(filter 200k,$(APP)),/200k,)
MDF   := $(abspath $(ROOT)/../../neon-mdf)
ETH_DRV_DIR := $(MDF)/components/driver/eth/platform/fx1/reference
LINKER := $(ROOT)/boot/app_$(APP).ld
ifeq ($(wildcard $(LINKER)),)
$(error APP=$(APP): use 48k or 200k)
endif

# Stream configuration (host byte order for IPs).
DEST_IP    ?= 0xAC1B360Au
DEST_PORT  ?= 5005u
SRC_PORT   ?= 5005u
RAW_FRAMES ?= 0u
PKT_PIXELS ?= 320u
RGB_MODE   ?= scale
DEFS := -DDEST_IP=$(DEST_IP) -DDEST_PORT=$(DEST_PORT) -DSRC_PORT=$(SRC_PORT) \
	-DRAW_FRAMES=$(RAW_FRAMES) -DPKT_PIXELS=$(PKT_PIXELS)
# RGB_OUTPUTS=ch0ch2: CH0 (NV12, resident buffers) runs with CH2. RGB_CFG=live:
# CH2 configured with ISP_EN = 1 (first board version; default idle = driver order).
RGB_OUTPUTS ?= ch2
RGB_CFG     ?= idle
ifeq ($(RGB_OUTPUTS),ch0ch2)
DEFS += -DRGB_WITH_CH0
else ifneq ($(RGB_OUTPUTS),ch2)
$(error RGB_OUTPUTS=$(RGB_OUTPUTS): use ch2 or ch0ch2)
endif
ifeq ($(RGB_CFG),live)
DEFS += -DRGB_CFG_LIVE
else ifneq ($(RGB_CFG),idle)
$(error RGB_CFG=$(RGB_CFG): use idle or live)
endif
ifeq ($(RGB_MODE),crop)
DEFS += -DRGB_CROP
else ifneq ($(RGB_MODE),scale)
$(error RGB_MODE=$(RGB_MODE): use scale or crop)
endif

# Inc/ must come before the neon-mdf include folders: neon-mdf has its own fx1_eth.h.
INCLUDES := -I$(ROOT)/Inc -I$(ETH_DRV_DIR) -I$(MDF)/arch/RISCV/Device/FTEL/FX1/Include
ARCH   := -march=rv32imc_zicsr_zifencei -mabi=ilp32
CFLAGS := $(ARCH) -mno-relax -mcmodel=medany -O2 -g \
	-ffreestanding -fno-builtin -fno-common -fno-pic -fno-pie \
	-msmall-data-limit=0 -ffunction-sections -fdata-sections \
	-Wall -Wextra -Werror $(DEFS) $(INCLUDES)
LDFLAGS := $(ARCH) -mno-relax -nostdlib -nostartfiles -static \
	-Wl,--build-id=none -Wl,--no-relax -Wl,--gc-sections -Wl,-T,$(LINKER)

SRCS := $(wildcard $(ROOT)/Src/*.c) $(ETH_DRV_DIR)/eth_drv.c
DEPS := $(SRCS) $(wildcard $(ROOT)/Inc/*.h) $(ROOT)/boot/startup.S $(LINKER) $(MAKEFILE_LIST)

.PHONY: all clean host-test loader-test
all: $(BUILD)/rtp_raw_stream.bin $(BUILD)/rtp_raw_stream.dump
	@$(SIZE) $(BUILD)/rtp_raw_stream.elf
	@echo "RTP_RAW_STREAM ($(APP), $(RGB_MODE), $(RGB_OUTPUTS), cfg $(RGB_CFG)): $(BUILD)/rtp_raw_stream.bin ($$(stat -c %s $(BUILD)/rtp_raw_stream.bin) bytes), upload with tools/fx1_app_load.py"

$(BUILD)/rtp_raw_stream.elf: $(DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(LDFLAGS) -Wl,-Map,$(BUILD)/rtp_raw_stream.map $(ROOT)/boot/startup.S $(SRCS) -o $@

$(BUILD)/rtp_raw_stream.bin: $(BUILD)/rtp_raw_stream.elf
	$(OBJCOPY) -O binary $< $@

$(BUILD)/rtp_raw_stream.dump: $(BUILD)/rtp_raw_stream.elf
	$(OBJDUMP) -d -S $< > $@

# Host test of the packetizer and the receiver (no board): tests/host_rtp_raw.c
# sends frames of a known pattern through Src/rtp_raw.c to 127.0.0.1, the
# receiver saves them, tests/check_frames.py compares every pixel.
HOST_PORT ?= 15005
host-test:
	@mkdir -p $(BUILD)/host
	$(HOSTCC) -O2 -Wall -Wextra -Werror -I$(ROOT)/Inc -I$(ETH_DRV_DIR) \
		$(ROOT)/tests/host_rtp_raw.c $(ROOT)/Src/rtp_raw.c -o $(BUILD)/host/host_rtp_raw
	rm -rf $(BUILD)/host/frames
	$(PYTHON) $(ROOT)/tools/rtp_raw_recv.py --bind 127.0.0.1 --port $(HOST_PORT) --count 5 \
		--save-dir $(BUILD)/host/frames --save-every 1 --timeout 20 & \
		sleep 1; $(BUILD)/host/host_rtp_raw 127.0.0.1 $(HOST_PORT) 5; wait $$!
	$(PYTHON) $(ROOT)/tests/check_frames.py $(BUILD)/host/frames 5

# Loader test (no board): tools/fx1_app_load.py talks to tests/fake_resident.py,
# which follows the resident firmware (prompt, XMODEM-CRC receiver, run app,
# FX1 APP EXIT) on a pty, and checks the received image byte for byte.
loader-test: $(BUILD)/rtp_raw_stream.bin
	@mkdir -p $(BUILD)/loader
	@: > $(BUILD)/loader/pty
	$(PYTHON) $(ROOT)/tests/fake_resident.py $< > $(BUILD)/loader/pty & \
		for i in $$(seq 50); do [ -s $(BUILD)/loader/pty ] && break; sleep 0.1; done; \
		$(PYTHON) $(ROOT)/tools/fx1_app_load.py --port $$(head -1 $(BUILD)/loader/pty) --bin $< \
			--duration 2 --wait-ready 5 --log-dir $(BUILD)/loader --tag loader_test; rc=$$?; \
		wait $$! && [ $$rc -eq 0 ] && echo "RTP_RAW loader test: PASS" || { echo "RTP_RAW loader test: FAIL"; exit 1; }

clean:
	rm -rf $(ROOT)/build
