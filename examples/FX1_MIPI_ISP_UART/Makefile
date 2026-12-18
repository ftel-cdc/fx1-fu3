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
IMX274_TIMING_MODE ?= 0
MIPI_CSI2_BASE ?= 0x08100000u
MIPI_KEEP_RESIDENT ?= 0
HOST_PYTHON ?= /usr/bin/python3
export TMPDIR := $(BUILD)/tmp
export PYTHONDONTWRITEBYTECODE := 1
CFLAGS := -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -mno-relax -Os -g -std=c11 -ffreestanding -fno-builtin -fno-pic -fno-pie -msmall-data-limit=0 -ffunction-sections -fdata-sections -Wall -Wextra -Werror -fstack-usage -DIMX274_TIMING_MODE=$(IMX274_TIMING_MODE) -DFX1_MIPI_CSI2_BASE_OVERRIDE=$(MIPI_CSI2_BASE) -DMIPI_KEEP_RESIDENT=$(MIPI_KEEP_RESIDENT) -I$(APP)/src -I$(BUILD) -I$(V)/include -I$(DRV) -I$(ARCH)
DRIVERS := fx1_isp_backend fx1_isp_irq fx1_isp_profile_txn fx1_isp_stats fx1_isp_iq_loader fx1_isp_iq_tables
OBJECTS := $(addprefix $(BUILD)/,main.o port.o profile.o native.o imx274_control.o imx274_init.o mipi_link.o startup.o native_bins.o) $(addprefix $(BUILD)/,$(addsuffix .o,$(DRIVERS)))
LINK_DRIVERS := csi/platform/fx1/neon_csi phy/neon_phy phy/neon_phy_mipi_dphy phy/platform/fx1/fx1_csidphy phy/platform/fx1/neon_phy_fx1
OBJECTS += $(addprefix $(BUILD)/,$(addsuffix .o,$(notdir $(LINK_DRIVERS))))
LIBS := $(V)/lib/fx1/libisp_sdk.a $(V)/lib/fx1/libisp_3a.a $(V)/lib/fx1/libisp_iq.a
# Changing timing mode must invalidate existing objects in this build directory.
.PHONY: sensor-config-force
$(BUILD)/sensor_config: sensor-config-force | $(BUILD)/tmp
	@printf 'IMX274_TIMING_MODE=%s\n' '$(IMX274_TIMING_MODE)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
$(BUILD)/mipi_config: sensor-config-force | $(BUILD)/tmp
	@printf '%s\n%s\n' '$(MIPI_CSI2_BASE)' '$(MIPI_KEEP_RESIDENT)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
$(OBJECTS): $(BUILD)/sensor_config $(BUILD)/mipi_config
.DEFAULT_GOAL := all
.PHONY: all check test
# SDK archives/sources are handed off by build_isp.py full.
all: $(BUILD)/fx1_mipi_isp_uart.bin check
$(BUILD)/tmp:
	mkdir -p $@
$(BUILD)/iq_tables.h: tools/generate_iq.py config/profile.csrw | $(BUILD)/tmp
	/usr/bin/python3 -E -B $< config/profile.csrw $@
$(BUILD)/%.o: src/%.c $(BUILD)/iq_tables.h Makefile
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/%.o: $(ISP)/%.c $(BUILD)/iq_tables.h Makefile
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $< -o $@
define link_driver
$(BUILD)/$(notdir $(1)).o: $(DRV)/$(1).c Makefile | $(BUILD)/tmp
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $$< -o $$@
endef
$(foreach driver,$(LINK_DRIVERS),$(eval $(call link_driver,$(driver))))
$(BUILD)/%.o: src/%.S | $(BUILD)/tmp
	$(RISCV_PREFIX)gcc $(CFLAGS) -c $< -o $@
$(BUILD)/native_bins.o: $(PACKAGE)/fpt.sensormodule.sony_imx274.bin $(PACKAGE)/fpt.tuned.sony_imx274.bin
# Link physical handoff archives directly from the camera runtime component.
$(BUILD)/fx1_mipi_isp_uart.elf: $(OBJECTS) $(LIBS) linker/native_app.ld
	$(RISCV_PREFIX)gcc $(CFLAGS) -nostdlib -nostartfiles -static -Wl,--build-id=none,--no-relax,--gc-sections,-Map,$(BUILD)/fx1_mipi_isp_uart.map -Tlinker/native_app.ld $(OBJECTS) -Wl,--start-group $(LIBS) -lgcc -Wl,--end-group -o $@
$(BUILD)/fx1_mipi_isp_uart.bin: $(BUILD)/fx1_mipi_isp_uart.elf
	$(RISCV_PREFIX)objcopy -O binary $< $@
check: $(BUILD)/fx1_mipi_isp_uart.bin
	/usr/bin/python3 -E -B tools/check_mipi_isp.py $(BUILD) $(RISCV_PREFIX)
	/usr/bin/python3 -E -B tools/audit_layout.py $(BUILD)
-include $(OBJECTS:.o=.d)
# The reference XML is read only by this provenance test, never by firmware builds.
SENSOR_XML ?= $(abspath ../../../isp-rtos-sdk_2_12/sensors/imx274/imx274_sensor.xml)
test: all
	gcc -std=c11 -Wall -Wextra -Werror -DIMX274_INIT_TEST -Isrc tests/init_tests.c src/imx274_init.c -o $(BUILD)/init_tests
	$(HOST_PYTHON) -E -B tests/check_sensor_xml.py $(SENSOR_XML) $(BUILD)/init_tests
	gcc -std=c11 -Wall -Wextra -Werror -Isrc tests/read_tests.c src/imx274_control.c -o $(BUILD)/read_tests
	$(BUILD)/read_tests
	gcc -std=c11 -Wall -Wextra -Werror -DFX1_MIPI_CSI2_BASE_OVERRIDE=$(MIPI_CSI2_BASE) -DMIPI_KEEP_RESIDENT=$(MIPI_KEEP_RESIDENT) -Itests -Isrc -I$(DRV) -I$(ARCH) tests/mipi_tests.c $(addprefix $(DRV)/,$(addsuffix .c,$(LINK_DRIVERS))) -o $(BUILD)/mipi_tests
	$(BUILD)/mipi_tests

	gcc -std=c11 -Wall -Wextra -Werror -DIMX274_TIMING_MODE=$(IMX274_TIMING_MODE) -Isrc -I$(BUILD) -I$(V)/include -I$(DRV) -I$(ARCH) tests/native_iq_tests.c src/native.c src/profile.c src/native_bins.S $(V)/core/isp_bin.c $(V)/algorithms/3a/aec.c $(V)/algorithms/3a/awb.c $(V)/algorithms/3a/stats.c $(V)/algorithms/iq.c $(V)/algorithms/iq_interpolation.c $(ISP)/fx1_isp_iq_loader.c -ffunction-sections -fdata-sections -Wl,--gc-sections -o $(BUILD)/native_iq_tests
	$(BUILD)/native_iq_tests
	gcc -std=c11 -Wall -Wextra -Werror -DIMX274_TIMING_MODE=$(IMX274_TIMING_MODE) -Isrc -I$(BUILD) -I$(V)/include -I$(DRV) -I$(ARCH) tests/dma_tests.c src/imx274_control.c src/native.c src/profile.c src/native_bins.S $(V)/core/isp_bin.c $(V)/algorithms/3a/aec.c $(V)/algorithms/3a/awb.c $(V)/algorithms/3a/stats.c $(V)/algorithms/iq.c $(V)/algorithms/iq_interpolation.c $(ISP)/fx1_isp_iq_loader.c -ffunction-sections -fdata-sections -Wl,--gc-sections -o $(BUILD)/dma_tests
	$(BUILD)/dma_tests
