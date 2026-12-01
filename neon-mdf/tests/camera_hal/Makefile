# Host tests of the camera HAL. Needs only gcc and make: no cross toolchain, no hardware.
DRV := ../../components/driver
RT := ../../components/neon_camera_runtime
ARCH := ../../arch/RISCV/Device/FTEL/FX1/Include
CC ?= gcc
.DEFAULT_GOAL := all
CFLAGS := -I$(RT)/algorithms/isp_3a/include -std=c11 -Wall -Wextra -Wpedantic -Wconversion -Werror -g -O0 -Ihost -Ihost/model -I$(DRV) -I$(RT)/include -I$(ARCH) -I.
BUILD ?= build

PHY_SRC := $(DRV)/phy/neon_phy.c $(DRV)/phy/neon_phy_mipi_dphy.c \
           $(DRV)/phy/platform/fx1/neon_phy_fx1.c $(DRV)/phy/platform/fx1/fx1_csidphy.c
# test_neon_csi.c still uses the replaced neon_mipi link interface and is not
# in TESTS. Camera ownership coverage now uses the session/service MMIO suites.
CSI_SRC := $(DRV)/csi/platform/fx1/neon_csi.c host/csi_mmio.c
ISP_SRC := host/model/host_isp.c host/model/host_isp_caps.c host/model/host_isp_profile.c host/model/host_isp_simulation.c
SESSION_SRC := $(RT)/src/camera_runtime.c $(RT)/src/camera_config.c $(RT)/src/camera_events.c \
  $(RT)/src/camera_scheduler.c $(RT)/src/camera_buffers.c $(RT)/src/camera_history.c $(RT)/src/camera_recovery.c $(RT)/src/camera_profiles.c
CLAIM_SRC := $(DRV)/isp/platform/common/neon_isp_claim.c
TESTS := $(BUILD)/test_camera_pipeline $(BUILD)/test_camera_csi_stream $(BUILD)/test_host_isp_model $(BUILD)/test_ftel_isp_contract $(BUILD)/test_camera_session $(BUILD)/test_fx1_camera_irq $(BUILD)/test_camera_freertos $(BUILD)/test_camera_stats $(BUILD)/test_camera_3a $(BUILD)/test_camera_profiles $(BUILD)/test_camera_controls

$(BUILD)/test_camera_session: test_camera_session.c test_common.h $(SESSION_SRC) $(CLAIM_SRC) $(wildcard $(RT)/include/*.h) $(RT)/src/camera_internal.h $(DRV)/isp/neon_isp_session.h $(DRV)/isp/neon_isp_claim.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_camera_session.c $(SESSION_SRC) $(CLAIM_SRC)

.PHONY: all test fuzz clean
all: $(TESTS)

test: all
	python3 tools/audit_camera_package.py
	@set -e; for t in $(TESTS); do echo "== $$t"; $$t; done

$(BUILD):
	@mkdir -p $(BUILD)

$(BUILD)/test_neon_csi: test_neon_csi.c test_common.h host/csi_mmio.h host/fx1_fw.h $(PHY_SRC) $(CSI_SRC) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_neon_csi.c $(PHY_SRC) $(CSI_SRC)

$(BUILD)/test_host_isp_model: test_host_isp_model.c test_common.h $(ISP_SRC) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_host_isp_model.c $(ISP_SRC)

# Random model-based tests, with address and undefined-behaviour sanitizers. Slower than the unit tests.
FUZZ_FLAGS := -std=c11 -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -Ihost -Ihost/model -I$(DRV) -I$(ARCH)
fuzz: | $(BUILD)
	$(CC) $(FUZZ_FLAGS) -o $(BUILD)/fuzz_host_isp_model fuzz_host_isp_model.c $(ISP_SRC)
	$(CC) $(FUZZ_FLAGS) -o $(BUILD)/fuzz_neon_csi fuzz_neon_csi.c $(PHY_SRC) $(CSI_SRC)
	$(BUILD)/fuzz_host_isp_model 20000
	$(BUILD)/fuzz_neon_csi

clean:
	rm -rf $(BUILD)

# CSR/MAS contract checks with memory-backed MMIO, independent of the VP version.
FTEL := ../../components/driver/isp
FTEL_CONTRACT_SRC := $(FTEL)/common/ftel_isp_common.c $(FTEL)/stats/aec/ftel_isp_aec.c $(FTEL)/io/dma/ftel_isp_dma.c
$(BUILD)/test_ftel_isp_contract: test_ftel_isp_contract.c host/ftel_isp_mmio.h $(FTEL_CONTRACT_SRC) $(wildcard $(FTEL)/common/*.h) $(wildcard $(FTEL)/registers/*.h) $(ARCH)/fx1_isp/fx1_isp_csr.h $(FTEL)/bayer\ domain/ifmt/ftel_isp_ifmt.c $(FTEL)/bayer\ domain/lsc/ftel_isp_lsc.c $(FTEL)/rgb\ domain/ccm/ftel_isp_ccm.c $(FTEL)/yuv\ domain/cnf/ftel_isp_cnf.c | $(BUILD)
	$(CC) -std=c11 -Wall -Wextra -Werror -g -I. -I$(FTEL) -I$(ARCH) -DISP_BASE=0x11000000u \
	  -include host/ftel_isp_mmio.h -ffunction-sections -fdata-sections -Wl,--gc-sections \
	  -o $@ test_ftel_isp_contract.c $(FTEL_CONTRACT_SRC) \
	  "$(FTEL)/bayer domain/ifmt/ftel_isp_ifmt.c" "$(FTEL)/bayer domain/lsc/ftel_isp_lsc.c" \
	  "$(FTEL)/rgb domain/ccm/ftel_isp_ccm.c" "$(FTEL)/yuv domain/cnf/ftel_isp_cnf.c"

FX1_SESSION_HEADERS := $(wildcard $(DRV)/isp/platform/fx1/fx1_isp_*.h) $(ARCH)/fx1_isp/fx1_isp_csr.h $(DRV)/isp/neon_isp_session.h $(wildcard $(RT)/include/*.h)
FX1_IQ_SRC := $(DRV)/isp/platform/fx1/fx1_isp_iq_loader.c $(DRV)/isp/platform/fx1/fx1_isp_iq_tables.c
FX1_SESSION_SRC := $(FX1_IQ_SRC) $(DRV)/isp/platform/fx1/fx1_isp_stats.c $(DRV)/isp/platform/fx1/fx1_isp_irq.c $(DRV)/isp/platform/fx1/fx1_isp_backend.c $(DRV)/isp/platform/fx1/fx1_isp_profile_txn.c
$(BUILD)/test_fx1_camera_irq: test_fx1_camera_irq.c host/isp_runtime_mmio.h $(FX1_SESSION_HEADERS) $(FX1_SESSION_SRC) $(SESSION_SRC) $(CLAIM_SRC) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_fx1_camera_irq.c $(FX1_SESSION_SRC) $(SESSION_SRC) $(CLAIM_SRC)

CAMERA_SERVICE := ../../rtos/services/camera
$(BUILD)/test_camera_freertos: test_camera_freertos.c host/isp_runtime_mmio.h $(wildcard host/freertos/*.h) $(CAMERA_SERVICE)/neon_camera_freertos.c $(CAMERA_SERVICE)/neon_camera_compute_freertos.c $(RT)/src/camera_jobs.c host/fpt_library.c $(CAMERA_SERVICE)/include/neon_camera_freertos.h $(FX1_SESSION_HEADERS) $(FX1_SESSION_SRC) $(SESSION_SRC) $(CLAIM_SRC) | $(BUILD)
	$(CC) -Ihost/freertos $(CFLAGS) -I$(CAMERA_SERVICE)/include -o $@ test_camera_freertos.c $(CAMERA_SERVICE)/neon_camera_compute_freertos.c $(FX1_SESSION_SRC) $(SESSION_SRC) $(CLAIM_SRC) $(RT)/src/camera_jobs.c $(RT)/src/camera_stats.c $(RT)/src/camera_feedback.c $(RT)/src/camera_controls.c $(RT)/algorithms/fpt_3a_adapter.c $(RT)/algorithms/fpt_iq_adapter.c host/fpt_library.c

$(BUILD)/test_camera_stats: test_camera_stats.c $(RT)/src/camera_stats.c $(DRV)/isp/platform/fx1/fx1_isp_stats.c $(DRV)/isp/platform/fx1/fx1_isp_stats.h $(DRV)/isp/neon_isp_stats.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_camera_stats.c $(DRV)/isp/platform/fx1/fx1_isp_stats.c $(RT)/src/camera_stats.c

$(BUILD)/test_camera_3a: test_camera_3a.c $(RT)/algorithms/fpt_3a_adapter.c $(RT)/include/neon_camera_3a.h $(RT)/src/camera_stats.c $(RT)/include/neon_camera_stats.h | $(BUILD)
	$(CC) $(CFLAGS) -I$(RT)/algorithms -I$(RT)/algorithms/isp_3a/include -o $@ test_camera_3a.c $(RT)/algorithms/fpt_3a_adapter.c $(RT)/src/camera_stats.c

$(BUILD)/test_camera_profiles: test_camera_profiles.c $(RT)/src/camera_profiles.c $(RT)/include/neon_camera_profiles.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_camera_profiles.c $(RT)/src/camera_profiles.c

$(BUILD)/test_camera_controls: test_camera_controls.c $(RT)/src/camera_controls.c $(RT)/include/neon_camera_controls.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_camera_controls.c $(RT)/src/camera_controls.c

$(BUILD)/test_camera_csi_stream: test_camera_csi_stream.c $(PHY_SRC) $(CSI_SRC) $(DRV)/csi/neon_csi.h | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_camera_csi_stream.c $(PHY_SRC) $(CSI_SRC)

PIPELINE_SRC := $(RT)/src/camera_jobs.c $(RT)/src/camera_stats.c $(RT)/algorithms/fpt_3a_adapter.c $(RT)/algorithms/fpt_iq_adapter.c host/fpt_library.c
$(BUILD)/test_camera_pipeline: test_camera_pipeline.c $(PIPELINE_SRC) $(wildcard $(RT)/include/*.h) | $(BUILD)
	$(CC) $(CFLAGS) -o $@ test_camera_pipeline.c $(PIPELINE_SRC)
