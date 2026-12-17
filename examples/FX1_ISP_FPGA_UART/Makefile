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
HOST_PYTHON ?= /usr/bin/python3
export TMPDIR := $(BUILD)/tmp
export PYTHONDONTWRITEBYTECODE := 1
CFLAGS := -march=rv32imc_zicsr_zifencei -mabi=ilp32 -mcmodel=medany -mno-relax -Os -g -std=c11 -ffreestanding -fno-builtin -fno-pic -fno-pie -msmall-data-limit=0 -ffunction-sections -fdata-sections -Wall -Wextra -Werror -fstack-usage -DIMX274_TIMING_MODE=$(IMX274_TIMING_MODE) -DFX1_ISP_CH2_RGB_BASE=0xD3400000u -DFX1_ISP_CH2_RGB_SLOT_STRIDE=0x00200000u -I$(APP)/src -I$(BUILD) -I$(V)/include -I$(DRV) -I$(ARCH)
DRIVERS := fx1_isp_backend fx1_isp_irq fx1_isp_profile_txn fx1_isp_stats fx1_isp_iq_loader fx1_isp_iq_tables
OBJECTS := $(addprefix $(BUILD)/,main.o port.o profile.o native.o imx274_control.o startup.o native_bins.o) $(addprefix $(BUILD)/,$(addsuffix .o,$(DRIVERS)))
LIBS := $(V)/lib/fx1/libisp_sdk.a $(V)/lib/fx1/libisp_3a.a $(V)/lib/fx1/libisp_iq.a
# Changing timing mode must invalidate existing objects in this build directory.
.PHONY: sensor-config-force
$(BUILD)/sensor_config: sensor-config-force | $(BUILD)/tmp
	@printf 'IMX274_TIMING_MODE=%s\n' '$(IMX274_TIMING_MODE)' > $@.tmp
	@cmp -s $@.tmp $@ || cp $@.tmp $@
$(OBJECTS): $(BUILD)/sensor_config
.DEFAULT_GOAL := all
.PHONY: all check test
# SDK archives/sources are handed off by build_isp.py full.
all: $(BUILD)/fx1_isp_fpga_uart_native.bin check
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
$(BUILD)/fx1_isp_fpga_uart_native.elf: $(OBJECTS) $(LIBS) linker/native_app.ld
	$(RISCV_PREFIX)gcc $(CFLAGS) -nostdlib -nostartfiles -static -Wl,--build-id=none,--no-relax,--gc-sections,-Map,$(BUILD)/fx1_isp_fpga_uart_native.map -Tlinker/native_app.ld $(OBJECTS) -Wl,--start-group $(LIBS) -lgcc -Wl,--end-group -o $@
$(BUILD)/fx1_isp_fpga_uart_native.bin: $(BUILD)/fx1_isp_fpga_uart_native.elf
	$(RISCV_PREFIX)objcopy -O binary $< $@
check: $(BUILD)/fx1_isp_fpga_uart_native.bin
	/usr/bin/python3 -E -B tools/check_native.py $(BUILD) $(RISCV_PREFIX)
	/usr/bin/python3 -E -B tools/audit_layout.py $(BUILD) $(RISCV_PREFIX)
test: all
	gcc -std=c11 -Wall -Wextra -Werror -I$(APP)/src -DIMX274_TIMING_MODE=0 tests/sensor_tests.c src/imx274_control.c -o $(BUILD)/sensor_tests_0
	$(BUILD)/sensor_tests_0
	gcc -std=c11 -Wall -Wextra -Werror -I$(APP)/src -DIMX274_TIMING_MODE=1 tests/sensor_tests.c src/imx274_control.c -o $(BUILD)/sensor_tests_1
	$(BUILD)/sensor_tests_1
	gcc -std=c11 -Wall -Wextra -Werror -I$(APP)/src -I$(DRV) -I$(ARCH) tests/capture_meta_tests.c -o $(BUILD)/capture_meta_tests
	$(BUILD)/capture_meta_tests
	gcc -DIMX274_TIMING_MODE=$(IMX274_TIMING_MODE) -std=c11 -g -Wall -Wextra -Werror -I$(APP)/src -I$(V)/include -I$(DRV) -I$(ARCH) -I$(BUILD) tests/native_tests.c src/native.c src/imx274_control.c src/native_bins.S src/profile.c $(V)/core/isp_bin.c $(V)/algorithms/3a/aec.c $(V)/algorithms/3a/awb.c $(V)/algorithms/3a/stats.c $(V)/algorithms/iq.c $(V)/algorithms/iq_interpolation.c $(ISP)/fx1_isp_iq_loader.c -ffunction-sections -fdata-sections -Wl,--gc-sections -o $(BUILD)/native_tests
	$(BUILD)/native_tests
	gcc -DIMX274_TIMING_MODE=$(IMX274_TIMING_MODE) -std=c11 -g -Wall -Wextra -Werror -I$(APP)/src -I$(V)/include -I$(DRV) -I$(ARCH) -I$(BUILD) tests/native_owner_tests.c src/native.c src/imx274_control.c src/native_bins.S src/profile.c $(V)/core/isp_bin.c $(V)/algorithms/3a/aec.c $(V)/algorithms/3a/awb.c $(V)/algorithms/3a/stats.c $(V)/algorithms/iq.c $(V)/algorithms/iq_interpolation.c $(ISP)/fx1_isp_iq_loader.c -ffunction-sections -fdata-sections -Wl,--gc-sections -o $(BUILD)/native_owner_tests
	$(BUILD)/native_owner_tests
	gcc -DIMX274_TIMING_MODE=$(IMX274_TIMING_MODE) -std=c11 -g -Wall -Wextra -Werror -I$(APP)/src -I$(V)/include -I$(DRV) -I$(ARCH) -I$(BUILD) tests/native_stream_tests.c src/native.c src/imx274_control.c src/native_bins.S src/profile.c $(V)/core/isp_bin.c $(V)/algorithms/3a/aec.c $(V)/algorithms/3a/awb.c $(V)/algorithms/3a/stats.c $(V)/algorithms/iq.c $(V)/algorithms/iq_interpolation.c $(ISP)/fx1_isp_iq_loader.c -ffunction-sections -fdata-sections -Wl,--gc-sections -o $(BUILD)/native_stream_tests
	$(BUILD)/native_stream_tests
	gcc -DIMX274_TIMING_MODE=$(IMX274_TIMING_MODE) -std=c11 -g -Wall -Wextra -Werror -I$(APP)/src -I$(V)/include -I$(DRV) -I$(ARCH) -I$(BUILD) -I$(MDF)/tests/camera_hal tests/native_live_tests.c src/native.c src/imx274_control.c src/native_bins.S src/profile.c $(V)/core/isp_bin.c $(V)/algorithms/3a/aec.c $(V)/algorithms/3a/awb.c $(V)/algorithms/3a/stats.c $(V)/algorithms/iq.c $(V)/algorithms/iq_interpolation.c $(addprefix $(ISP)/,$(addsuffix .c,$(DRIVERS))) $(DRV)/isp/platform/common/neon_isp_claim.c -ffunction-sections -fdata-sections -Wl,--gc-sections -o $(BUILD)/native_live_tests
	$(BUILD)/native_live_tests
	gcc -O2 -fno-builtin -std=c11 -Wall -Wextra -Werror -I$(APP)/src tests/memory_tests.c -o $(BUILD)/memory_tests
	$(BUILD)/memory_tests
	gcc -std=c11 -Wall -Wextra -Werror -I$(APP)/src -I$(DRV) -I$(ARCH) -I$(BUILD) tests/tests.c src/profile.c $(ISP)/fx1_isp_iq_loader.c -ffunction-sections -Wl,--gc-sections -o $(BUILD)/test_control
	$(BUILD)/test_control
	$(HOST_PYTHON) -B -m unittest discover -s tests -p 'test_*.py'
-include $(OBJECTS:.o=.d)

# Independent read-only sensor probe: deliberately absent from OBJECTS/all.
PROBE_OBJECTS := $(addprefix $(BUILD)/,probe_main.o probe_iic.o probe_port.o probe_startup.o)
.PHONY: probe probe-check probe-test
$(BUILD)/probe_main.o: src/imx274_probe.c src/imx274_probe_iic.h src/port.h Makefile | $(BUILD)/tmp
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/probe_iic.o: src/imx274_probe_iic.c src/imx274_probe_iic.h Makefile | $(BUILD)/tmp
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/probe_port.o: src/port.c src/port.h src/app_memory.h Makefile | $(BUILD)/tmp
	$(RISCV_PREFIX)gcc $(CFLAGS) -MMD -MP -c $< -o $@
$(BUILD)/probe_startup.o: src/startup.S | $(BUILD)/tmp
	$(RISCV_PREFIX)gcc $(CFLAGS) -c $< -o $@
$(BUILD)/imx274_probe.elf: $(PROBE_OBJECTS) linker/native_app.ld
	$(RISCV_PREFIX)gcc $(CFLAGS) -nostdlib -nostartfiles -static -Wl,--build-id=none,--no-relax,--gc-sections,-Map,$(BUILD)/imx274_probe.map -Tlinker/native_app.ld $(PROBE_OBJECTS) -lgcc -o $@
$(BUILD)/imx274_probe.bin: $(BUILD)/imx274_probe.elf
	$(RISCV_PREFIX)objcopy -O binary $< $@
probe: probe-check probe-test
probe-check: $(BUILD)/imx274_probe.bin
	$(HOST_PYTHON) -E -B tools/check_probe.py $(BUILD) $(RISCV_PREFIX)
probe-test: | $(BUILD)/tmp
	gcc -std=c11 -Wall -Wextra -Werror -I$(APP)/src tests/probe_tests.c src/imx274_probe_iic.c -o $(BUILD)/probe_tests
	$(BUILD)/probe_tests
test: probe-test
-include $(PROBE_OBJECTS:.o=.d)
