APP := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
MDF := $(abspath $(APP)/../../neon-mdf)
DRV := $(MDF)/components/driver
ISP := $(DRV)/isp/platform/fx1
ARCH := $(MDF)/arch/RISCV/Device/FTEL/FX1/Include
BUILD ?= $(APP)/build
RISCV_PREFIX ?= /opt/riscv-tools/xpack-riscv-none-elf-gcc-14.2.0-3/bin/riscv-none-elf-
PYTHON ?= /usr/bin/python3
export PYTHONDONTWRITEBYTECODE := 1
export TMPDIR := $(BUILD)/tmp
CFLAGS := -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -mno-relax  -Os -g -std=c11 -ffreestanding -fno-builtin -fno-pic -fno-pie -msmall-data-limit=0  -ffunction-sections -fdata-sections -Wall -Wextra -Werror -fstack-usage  -I$(APP) -I$(BUILD) -I$(DRV) -I$(ARCH)
SOURCES := main.c port.c profile.c
DRIVERS := fx1_isp_backend fx1_isp_irq fx1_isp_profile_txn fx1_isp_stats fx1_isp_iq_loader fx1_isp_iq_tables
OBJECTS := $(addprefix $(BUILD)/,$(SOURCES:.c=.o)) $(addprefix $(BUILD)/,$(addsuffix .o,$(DRIVERS))) $(BUILD)/startup.o
.DEFAULT_GOAL := all
.PHONY: all check test
all: $(BUILD)/fx1_isp_fpga_uart.bin check
$(BUILD):
	mkdir -p $(BUILD)/tmp
$(BUILD)/iq_tables.h: generate_iq.py ../FX1_ISP_Image/profile/profile.csrw | $(BUILD)
	$(PYTHON) -B $< $(APP)/../FX1_ISP_Image/profile/profile.csrw $@
$(BUILD)/%.o: $(APP)/%.c $(BUILD)/iq_tables.h
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/%.o: $(ISP)/%.c $(BUILD)/iq_tables.h
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/startup.o: startup.S | $(BUILD)
	$(RISCV_PREFIX)gcc $(CFLAGS) -c $< -o $@
$(BUILD)/fx1_isp_fpga_uart.elf: $(OBJECTS) uart_app.ld
	$(RISCV_PREFIX)gcc $(CFLAGS) -nostdlib -nostartfiles -static  -Wl,--build-id=none,--no-relax,--gc-sections,-Map,$(BUILD)/fx1_isp_fpga_uart.map  -T$(APP)/uart_app.ld $(OBJECTS) -lgcc -o $@
$(BUILD)/fx1_isp_fpga_uart.bin: $(BUILD)/fx1_isp_fpga_uart.elf
	$(RISCV_PREFIX)objcopy -O binary $< $@
check: $(BUILD)/fx1_isp_fpga_uart.bin
	$(PYTHON) -B check_build.py $(BUILD) $(RISCV_PREFIX)
test: all
	gcc -std=c11 -Wall -Wextra -Werror -I$(APP) -I$(DRV) -I$(ARCH) capture_meta_tests.c -o $(BUILD)/capture_meta_tests
	$(BUILD)/capture_meta_tests
	gcc -std=c11 -Wall -Wextra -Werror -I$(APP) -I$(DRV) -I$(ARCH) -I$(BUILD)  tests.c profile.c $(ISP)/fx1_isp_iq_loader.c -ffunction-sections -Wl,--gc-sections -o $(BUILD)/test_control
	$(BUILD)/test_control
	$(PYTHON) -B -m unittest discover -s $(APP) -p 'test_*.py'
-include $(OBJECTS:.o=.d)

.PHONY: native native-test
native:
	$(MAKE) -f Makefile.native all
native-test:
	$(MAKE) -f Makefile.native test
