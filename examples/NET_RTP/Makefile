# NET_RTP: camera -> H.264 -> RTP/UDP over Ethernet on the FX1 FPGA image
# h264_uart_app_cam_eth (VP1902, FU3 platform). Bare-metal CVA6 (RV32IMC).
#
# This example does not use the neon-mdf CMake target FX1_FPGA: that target is the
# new FX1 platform (UART0 0x040E_0000, XMODEM monitor), while this firmware runs on
# the FU3-based demo PDI (UART0 0x440D_0000, its own BOOT copier at 0x0001_FF00).
# It uses neon-mdf only for the reference MAC driver (eth_drv.c) and FX1 registers.
#
#   make                      build/net_rtp.{elf,img,mem,dump,map}   (fw v5 = BOOT image)
#   make auto                 build/net_rtp_auto.*  plain UDP to AUTO_DEST_IP:AUTO_DEST_PORT without a host
#   make AUTO_DEST_IP=0xFFFFFFFFu auto              broadcast instead
#   make clean
# .img: BOOT image (tools/fx1_eth_stream_ctl.py --boot); .mem: 64 KiB ISRAM init for a PDI.
#
# PLATFORM=cam: the camera_bringup images live-xilinx-isp-h264-eth[-190mhz]
# (Xilinx CSI-2 RX + v_demosaic + v_csc + I420 writer, SISLAB H.264 2.5.4, FTEL MAC).
# UART0 0x040E_0000; the firmware is a UART app at 0xC000_0000 (<= 200 KiB) that the
# resident camera firmware loads ("load", XMODEM) and runs ("run app"); EXIT returns.
#   make PLATFORM=cam         build/cam/net_rtp.{elf,bin,dump,map}  (tools/fx1_app_load.py --detach)
#   make PLATFORM=cam auto    build/cam/net_rtp_auto.*  1080p camera, plain UDP without a host

RISCV_PREFIX ?= $(if $(shell command -v riscv-none-elf-gcc 2>/dev/null),riscv-none-elf-,/opt/riscv-tools/xpack-riscv-none-elf-gcc-14.2.0-3/bin/riscv-none-elf-)
CC      := $(RISCV_PREFIX)gcc
OBJCOPY := $(RISCV_PREFIX)objcopy
OBJDUMP := $(RISCV_PREFIX)objdump
SIZE    := $(RISCV_PREFIX)size
PYTHON  ?= /usr/bin/python3

ROOT  := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
PLATFORM ?= fu3
ifeq ($(PLATFORM),fu3)
BUILD ?= $(ROOT)/build
LINKER    := $(ROOT)/boot/app.ld
STARTUP   := $(ROOT)/boot/startup.S
PLAT_DEFS :=
CC_ARCH   := rv32imc
LD_ARCH   := rv32imc_zicsr
else ifeq ($(PLATFORM),cam)
BUILD ?= $(ROOT)/build/cam
LINKER    := $(ROOT)/boot/app_cam.ld
STARTUP   := $(ROOT)/boot/startup_cam.S
PLAT_DEFS := -DNET_RTP_CAM
CC_ARCH   := rv32imc_zicsr_zifencei
LD_ARCH   := rv32imc_zicsr_zifencei
else
$(error PLATFORM=$(PLATFORM): use fu3 or cam)
endif
MDF   := $(abspath $(ROOT)/../../neon-mdf)
ETH_DRV_DIR := $(MDF)/components/driver/eth/platform/fx1/reference

# UART0 divisor at boot: 100 MHz / (16 * 54) ~= 115740 baud.
UART_DIVISOR   ?= 54
# Autostream destination, host order: 172.27.54.10:5004; 0xFFFFFFFFu = broadcast.
AUTO_DEST_IP   ?= 0xAC1B360Au
AUTO_DEST_PORT ?= 5004u
# Autostream frame rate (fps * 1000).
AUTO_FPS_MILLI ?= 10000u

# Inc/ must come before the neon-mdf include folders: neon-mdf has its own fx1_eth.h.
INCLUDES := -I$(ROOT)/Inc -I$(ETH_DRV_DIR) -I$(MDF)/arch/RISCV/Device/FTEL/FX1/Include
CFLAGS := -march=$(CC_ARCH) -mabi=ilp32 -mno-relax -mcmodel=medany -O2 -g \
	-ffreestanding -fno-builtin -fno-common -fno-pic -fno-pie \
	-msmall-data-limit=0 -ffunction-sections -fdata-sections \
	-Wall -Wextra -Werror -DFX1_UART_DIVISOR=$(UART_DIVISOR) $(PLAT_DEFS) $(INCLUDES)
LDFLAGS := -march=$(LD_ARCH) -mabi=ilp32 -mno-relax -nostdlib -nostartfiles -static \
	-Wl,--build-id=none -Wl,--no-relax -Wl,--gc-sections -Wl,-T,$(LINKER)

SRCS := $(wildcard $(ROOT)/Src/*.c) $(ETH_DRV_DIR)/eth_drv.c
DEPS := $(SRCS) $(wildcard $(ROOT)/Inc/*.h) $(STARTUP) $(LINKER) $(ROOT)/Makefile
DEFS_net_rtp      :=
DEFS_net_rtp_auto := -DFX1_APP_AUTOSTREAM -DFX1_AUTO_DEST_IP=$(AUTO_DEST_IP) -DFX1_AUTO_DEST_PORT=$(AUTO_DEST_PORT) \
	-DFX1_AUTO_FPS_MILLI=$(AUTO_FPS_MILLI)

.PHONY: all auto clean
ifeq ($(PLATFORM),fu3)
all: $(BUILD)/net_rtp.img $(BUILD)/net_rtp.mem $(BUILD)/net_rtp.dump
	@echo "NET_RTP: $(BUILD)/net_rtp.img (BOOT image), .mem (ISRAM)"
auto: $(BUILD)/net_rtp_auto.img $(BUILD)/net_rtp_auto.mem $(BUILD)/net_rtp_auto.dump
	@echo "NET_RTP autostream: $(BUILD)/net_rtp_auto.img, .mem (ISRAM of a PDI)"
else
all: $(BUILD)/net_rtp.bin $(BUILD)/net_rtp.dump
	@$(SIZE) $(BUILD)/net_rtp.elf
	@echo "NET_RTP cam: $(BUILD)/net_rtp.bin ($$(stat -c %s $(BUILD)/net_rtp.bin) bytes), load with tools/fx1_app_load.py"
auto: $(BUILD)/net_rtp_auto.bin $(BUILD)/net_rtp_auto.dump
	@echo "NET_RTP cam autostream: $(BUILD)/net_rtp_auto.bin, load with tools/fx1_app_load.py"
endif

$(BUILD)/%.elf: $(DEPS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) $(DEFS_$*) $(LDFLAGS) -Wl,-Map,$(BUILD)/$*.map $(STARTUP) $(SRCS) -o $@

$(BUILD)/%.bin: $(BUILD)/%.elf
	$(OBJCOPY) -O binary $< $@

$(BUILD)/%.img: $(BUILD)/%.elf          # without the BOOT copier (it stays in ISRAM)
	$(OBJCOPY) -O binary --remove-section=.copier $< $@

$(BUILD)/%.mem: $(BUILD)/%.bin $(ROOT)/tools/bin_to_readmemh.py
	$(PYTHON) $(ROOT)/tools/bin_to_readmemh.py --input $< --output $@ --memory-bytes 65536

$(BUILD)/%.dump: $(BUILD)/%.elf
	$(OBJDUMP) -d -S $< > $@

.PRECIOUS: $(BUILD)/%.elf $(BUILD)/%.bin

clean:
	rm -rf $(BUILD)
