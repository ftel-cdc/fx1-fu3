# Build and run RUNTIME_NPU_APP only on the packaged VP_FX1_V3.0.
.DEFAULT_GOAL := all

APP_ROOT := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
BUILD_DIR := $(APP_ROOT)/build/FX1_V3_RUNTIME
MODEL_NSM ?= $(APP_ROOT)/models/yolov8n_full_integer_quant.nsm
RUNTIME_INPUT_RGB ?= /home/balv/workspace/vp_neon/result/runtime_input_rgb888.bin
PYTHON3 ?= python3
CMAKE ?= cmake

.PHONY: all configure run clean

all: configure
	$(CMAKE) --build --preset FX1_V3 --target runtime_npu_app

configure:
	$(CMAKE) --preset FX1_V3 \
	  -DNEON_MODEL_NSM="$(MODEL_NSM)" \
	  -DRUNTIME_INPUT_RGB="$(RUNTIME_INPUT_RGB)"

run: all
	$(PYTHON3) "$(APP_ROOT)/run_vp.py" \
	  --firmware "$(BUILD_DIR)/runtime_npu_app.elf" \
	  --model "$(MODEL_NSM)" \
	  --input-rgb "$(RUNTIME_INPUT_RGB)"

clean:
	rm -rf "$(BUILD_DIR)"
