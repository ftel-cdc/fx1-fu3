# Invoked from the application directory; all SDK inputs are receiver-local.
APP := $(CURDIR)
MDF := $(abspath ../../neon-mdf)
DRV := $(MDF)/components/driver
ISP := $(DRV)/isp/platform/fx1
ARCH := $(MDF)/arch/RISCV/Device/FTEL/FX1/Include
COMPONENT := $(MDF)/components/neon_camera_runtime
V := $(COMPONENT)/algorithms/isp_3a
PACKAGE := $(COMPONENT)/tuning/imx274
BUILD ?= $(APP)/build/native-200k
RISCV_PREFIX ?= /opt/riscv-tools/xpack-riscv-none-elf-gcc-14.2.0-3/bin/riscv-none-elf-
HOST_PYTHON ?= /usr/bin/python3
export TMPDIR := $(BUILD)/tmp
export PYTHONDONTWRITEBYTECODE := 1
CFLAGS := -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -mno-relax -Os -g -std=c11 -ffreestanding -fno-builtin -fno-pic -fno-pie -msmall-data-limit=0 -ffunction-sections -fdata-sections -Wall -Wextra -Werror -fstack-usage -I$(APP)/src -I$(BUILD) -I$(V)/include -I$(DRV) -I$(ARCH)
DRIVERS := fx1_isp_backend fx1_isp_irq fx1_isp_profile_txn fx1_isp_stats fx1_isp_iq_loader fx1_isp_iq_tables
OBJECTS := $(addprefix $(BUILD)/,main.o port.o profile.o native.o startup.o native_bins.o) $(addprefix $(BUILD)/,$(addsuffix .o,$(DRIVERS)))
LIBS := $(V)/lib/fx1/libisp_sdk.a $(V)/lib/fx1/libisp_3a.a $(V)/lib/fx1/libisp_iq.a
.DEFAULT_GOAL := all
.PHONY: all check test
# Existing SDK archives are read-only link inputs.
all: $(BUILD)/fx1_isp_ddr_lowlight.bin check
$(BUILD)/tmp:
	mkdir -p $@
$(BUILD)/iq_tables.h: tools/generate_iq.py config/profile.csrw | $(BUILD)/tmp
	/usr/bin/python3 -E -B $< config/profile.csrw $@
$(BUILD)/%.o: src/%.c $(BUILD)/iq_tables.h Makefile
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/%.o: $(ISP)/%.c $(BUILD)/iq_tables.h Makefile
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/%.o: src/%.S | $(BUILD)/tmp
	$(RISCV_PREFIX)gcc $(CFLAGS) -c $< -o $@
$(BUILD)/native_bins.o: $(PACKAGE)/fpt.sensormodule.sony_imx274.bin $(PACKAGE)/fpt.tuned.sony_imx274.bin
# Link physical handoff archives directly from the camera runtime component.
$(BUILD)/fx1_isp_ddr_lowlight.elf: $(OBJECTS) $(LIBS) linker/native_app.ld
	$(RISCV_PREFIX)gcc $(CFLAGS) -nostdlib -nostartfiles -static -Wl,--build-id=none,--no-relax,--gc-sections,-Map,$(BUILD)/fx1_isp_ddr_lowlight.map -Tlinker/native_app.ld $(OBJECTS) -Wl,--start-group $(LIBS) -lgcc -Wl,--end-group -o $@
$(BUILD)/fx1_isp_ddr_lowlight.bin: $(BUILD)/fx1_isp_ddr_lowlight.elf
	$(RISCV_PREFIX)objcopy -O binary $< $@
check: $(BUILD)/fx1_isp_ddr_lowlight.bin
	$(HOST_PYTHON) -B tools/check_build.py $(BUILD) $(RISCV_PREFIX)
-include $(OBJECTS:.o=.d)
test: all
	gcc -std=c11 -g -Wall -Wextra -Werror -I$(APP)/src -I$(V)/include -I$(DRV) -I$(ARCH) -I$(BUILD) tests/native_tests.c src/native.c src/native_bins.S src/profile.c $(V)/core/isp_bin.c $(V)/algorithms/3a/aec.c $(V)/algorithms/3a/awb.c $(V)/algorithms/3a/stats.c $(V)/algorithms/iq.c $(V)/algorithms/iq_interpolation.c $(ISP)/fx1_isp_iq_loader.c -ffunction-sections -fdata-sections -Wl,--gc-sections -o $(BUILD)/native_tests
	$(BUILD)/native_tests
	gcc -std=c11 -g -Wall -Wextra -Werror -I$(APP)/src -I$(V)/include -I$(DRV) -I$(ARCH) -I$(BUILD) tests/firmware_tests.c src/native.c src/native_bins.S src/profile.c $(V)/core/isp_bin.c $(V)/algorithms/3a/aec.c $(V)/algorithms/3a/awb.c $(V)/algorithms/3a/stats.c $(V)/algorithms/iq.c $(V)/algorithms/iq_interpolation.c $(ISP)/fx1_isp_iq_loader.c -ffunction-sections -fdata-sections -Wl,--gc-sections -o $(BUILD)/firmware_tests
	$(BUILD)/firmware_tests
	$(HOST_PYTHON) -B -m unittest discover -s tests -p 'test_*.py'
