# Build the MDF NEONGRF runtime for VP_FX1_V2.0. The model and optional RGB
# frame are independent ELF PT_LOAD segments at BLOB and CDC_RAW_IN0.
.DEFAULT_GOAL := all
HERE := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
APP_ROOT := $(HERE)
SDK_ROOT := $(abspath $(HERE)/../..)
FX1_V2_BSP_ROOT := $(APP_ROOT)/firmware_support/FX1_V2.0
RUNTIME_ROOT := $(SDK_ROOT)/neon-mdf/components/neon_runtime
NPU_ROOT := $(SDK_ROOT)/neon-mdf/components/driver/runtime_npu
DRIVER_ROOT := $(NPU_ROOT)/platform/FX1_V2.0
MODEL_NSM ?= $(APP_ROOT)/models/yolov8n_full_integer_quant.nsm
RUNTIME_INPUT_RGB ?=
OUT_DIR ?= $(APP_ROOT)/build/$(if $(strip $(RUNTIME_INPUT_RGB)),FX1_V2_RUNTIME_ISP_RGB,FX1_V2_RUNTIME)
OBJ_DIR := $(OUT_DIR)/obj
PYTHON3 ?= python3

CROSS ?= $(shell command -v riscv-none-elf-gcc >/dev/null 2>&1 && echo riscv-none-elf- || echo $(HOME)/tools/riscv/xpack-riscv-none-elf-gcc-15.2.0-1/bin/riscv-none-elf-)
CC := $(CROSS)gcc
CXX := $(CROSS)g++
OBJDUMP := $(CROSS)objdump
OBJCOPY := $(CROSS)objcopy

FREERTOS := $(FX1_V2_BSP_ROOT)/third_party/FreeRTOS-Kernel
PORT_DIR := $(FREERTOS)/portable/GCC/RISC-V
CHIP_EXT := $(PORT_DIR)/chip_specific_extensions/RISCV_MTIME_CLINT_no_extensions
ARCH := -march=rv32imac_zicsr -mabi=ilp32
INCLUDES := -I$(APP_ROOT) -I$(APP_ROOT)/include -I$(RUNTIME_ROOT) -I$(RUNTIME_ROOT)/runtime/include \
  -I$(RUNTIME_ROOT)/third_party/dlpack/include -I$(RUNTIME_ROOT)/analyse \
  -I$(SDK_ROOT)/neon-mdf/components/ftel_isp \
  -I$(NPU_ROOT) -I$(DRIVER_ROOT) \
  -I$(FX1_V2_BSP_ROOT) -I$(FX1_V2_BSP_ROOT)/include -I$(FX1_V2_BSP_ROOT)/common/include \
  -I$(FREERTOS)/include -I$(PORT_DIR) -I$(CHIP_EXT) \
  -I$(SDK_ROOT)/neon-mdf/arch/RISCV/Device/FTEL/FX1/Include
CFLAGS := $(ARCH) -Os -g -ffreestanding -fno-builtin -nostdlib -fno-pic \
  -ffunction-sections -fdata-sections -MMD -MP -Wall -Wextra $(INCLUDES)
CXXFLAGS := $(filter-out -ffreestanding,$(CFLAGS)) -std=c++17 -fno-exceptions -fno-rtti \
  -fno-threadsafe-statics -fno-use-cxa-atexit -Wno-unused-parameter \
  -DNEON_RUNTIME_NO_FILESYSTEM=1 -DNEON_RUNTIME_EXPLICIT_CPU_FALLBACK_REGISTRATION=1

MODEL_BYTES := $(shell wc -c < "$(MODEL_NSM)" 2>/dev/null || echo 0)
MODEL_KEY := $(notdir $(basename $(MODEL_NSM)))
MODEL_ASM := $(OBJ_DIR)/model_blob_$(MODEL_KEY).S
MODEL_OBJ := $(OBJ_DIR)/model_blob_$(MODEL_KEY).o
RUNTIME_INPUT_OBJ :=
ifneq ($(strip $(RUNTIME_INPUT_RGB)),)
RUNTIME_INPUT_ASM := $(OBJ_DIR)/runtime_input_rgb888.S
RUNTIME_INPUT_OBJ := $(OBJ_DIR)/runtime_input_rgb888.o
CXXFLAGS += -DNEON_RUNTIME_INPUT_ELF_PRELOAD=1

$(RUNTIME_INPUT_ASM): $(RUNTIME_INPUT_RGB) $(APP_ROOT)/tools/embed_runtime_input.py
	@mkdir -p $(OBJ_DIR)
	$(PYTHON3) $(APP_ROOT)/tools/embed_runtime_input.py --input "$(abspath $(RUNTIME_INPUT_RGB))" --output "$@"

$(RUNTIME_INPUT_OBJ): $(RUNTIME_INPUT_ASM)
	$(CC) $(CFLAGS) -c $< -o $@
endif

RUNTIME_CPP := \
  $(RUNTIME_ROOT)/runtime/loader/ModelLoader.cpp \
  $(RUNTIME_ROOT)/runtime/executor/Executor.cpp \
  $(RUNTIME_ROOT)/runtime/graph/GraphLoader.cpp \
  $(RUNTIME_ROOT)/runtime/graph/ArenaPlanner.cpp \
  $(RUNTIME_ROOT)/runtime/graph/GraphRunner.cpp \
  $(RUNTIME_ROOT)/runtime/binder/OperandBinder.cpp \
  $(RUNTIME_ROOT)/runtime/capi/NeonCAPI.cpp \
  $(RUNTIME_ROOT)/analyse/StaticAnalyzer.cpp \
  $(RUNTIME_ROOT)/analyse/PerfReport.cpp \
  $(RUNTIME_ROOT)/analyse/MeasuredProfiler.cpp \
  $(RUNTIME_ROOT)/analyse/DMAProfiler.cpp
FALLBACK_CPP := \
  $(RUNTIME_ROOT)/runtime/opfallbacks/TransposeCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/DWConvCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/DWIm2ColCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/Im2ColCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/LutCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/SliceCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/StridedSliceCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/PadCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/ConcatCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/ResizeCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/MaxPoolCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/SoftmaxCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/LayerNormCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/ConstCopyCPUFallback.cpp \
  $(RUNTIME_ROOT)/runtime/opfallbacks/EmbeddingCPUFallback.cpp
NPU_DRIVER_CPP := \
  $(DRIVER_ROOT)/NPUV4Runtime.cpp \
  $(DRIVER_ROOT)/NPUV4Relocator.cpp \
  $(DRIVER_ROOT)/SoftwareRequantFallback.cpp
CPP_SRCS := $(APP_ROOT)/main.cpp $(APP_ROOT)/src/RuntimeInputProvider.cpp \
  $(APP_ROOT)/src/RuntimePreprocess.cpp $(RUNTIME_CPP) $(FALLBACK_CPP) $(NPU_DRIVER_CPP)
C_SRCS := \
  $(FREERTOS)/tasks.c $(FREERTOS)/list.c $(FREERTOS)/queue.c \
  $(FREERTOS)/portable/MemMang/heap_4.c $(PORT_DIR)/port.c \
  $(FX1_V2_BSP_ROOT)/bsp/uart.c $(FX1_V2_BSP_ROOT)/bsp/plic.c $(FX1_V2_BSP_ROOT)/src/libc_min.c \
  $(DRIVER_ROOT)/bsp_ext/npu_v4_native_cfg.c \
  $(DRIVER_ROOT)/bsp_ext/npu_v4_native_driver.c
ASM_SRCS := $(FX1_V2_BSP_ROOT)/startup/start.S $(PORT_DIR)/portASM.S
CPP_OBJS := $(addprefix $(OBJ_DIR)/,$(notdir $(CPP_SRCS:.cpp=.o)))
C_OBJS := $(addprefix $(OBJ_DIR)/,$(notdir $(C_SRCS:.c=.o)))
ASM_OBJS := $(addprefix $(OBJ_DIR)/,$(notdir $(ASM_SRCS:.S=.o)))

TARGET := $(OUT_DIR)/neon_graph_vp_v2.elf
MAP := $(OUT_DIR)/neon_graph_vp_v2.map
LINKER_SCRIPT := $(FX1_V2_BSP_ROOT)/linker.ld

define make_cpp_rule
$(OBJ_DIR)/$(notdir $(basename $(1))).o: $(1)
	@mkdir -p $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) -c $$< -o $$@
endef
$(foreach src,$(CPP_SRCS),$(eval $(call make_cpp_rule,$(src))))

define make_c_rule
$(OBJ_DIR)/$(notdir $(basename $(1))).o: $(1)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $$< -o $$@
endef
$(foreach src,$(C_SRCS),$(eval $(call make_c_rule,$(src))))

define make_asm_rule
$(OBJ_DIR)/$(notdir $(basename $(1))).o: $(1)
	@mkdir -p $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $$< -o $$@
endef
$(foreach src,$(ASM_SRCS),$(eval $(call make_asm_rule,$(src))))

$(MODEL_ASM): $(MODEL_NSM) $(APP_ROOT)/tools/embed_runtime_model.py
	@mkdir -p $(OBJ_DIR)
	$(PYTHON3) $(APP_ROOT)/tools/embed_runtime_model.py --model "$(abspath $(MODEL_NSM))" --output "$@"

$(MODEL_OBJ): $(MODEL_ASM)
	$(CC) $(CFLAGS) -c $< -o $@

all: check-model $(TARGET)

$(TARGET): $(CPP_OBJS) $(C_OBJS) $(ASM_OBJS) $(MODEL_OBJ) $(RUNTIME_INPUT_OBJ) $(LINKER_SCRIPT)
	@mkdir -p $(OUT_DIR)
	$(CXX) $(ARCH) -nostdlib -nostartfiles -Wl,--gc-sections,-Map,$(MAP) \
	  -T$(LINKER_SCRIPT) $(ASM_OBJS) $(C_OBJS) $(CPP_OBJS) $(MODEL_OBJ) $(RUNTIME_INPUT_OBJ) \
	  -Wl,--start-group -lstdc++ -lm -lc -lnosys -lgcc -Wl,--end-group -o $@
	$(OBJDUMP) -h -t $@ > $(OUT_DIR)/neon_graph_vp_v2.sections.txt
	$(OBJCOPY) -O binary $@ $(OUT_DIR)/neon_graph_vp_v2.bin
	@echo "Built VP_FX1_V2.0 firmware: $@"
	@echo "Model ELF PT_LOAD: $(MODEL_NSM) ($(MODEL_BYTES) bytes at BLOB 0x8C000000)"
	@if [ -n "$(RUNTIME_INPUT_RGB)" ]; then echo "RGB ELF PT_LOAD: $(RUNTIME_INPUT_RGB) at CDC_RAW_IN0 0x81000000"; \
	  else echo "Runtime input payload not embedded; set RUNTIME_INPUT_RGB for inference"; fi

run: check-model check-input $(TARGET)
	NEON_FX1_V2_OUT_DIR=$(OUT_DIR) NEON_MODEL_NSM=$(abspath $(MODEL_NSM)) \
	  NEON_RUNTIME_INPUT_RGB="$(RUNTIME_INPUT_RGB)" $(PYTHON3) $(APP_ROOT)/run_vp.py

check-model:
	@test -f "$(MODEL_NSM)" || { echo "Missing model .nsm: $(MODEL_NSM)" >&2; exit 2; }
	@test "$(MODEL_BYTES)" -gt 0 -a "$(MODEL_BYTES)" -le 50331648 || { \
	  echo "Model .nsm must fit in the 48 MiB V2 BLOB: $(MODEL_NSM) ($(MODEL_BYTES) bytes)" >&2; exit 2; }

check-input:
	@test -n "$(RUNTIME_INPUT_RGB)" || { echo "Set RUNTIME_INPUT_RGB to a 640x640x3 RGB888 frame" >&2; exit 2; }
	@test -f "$(RUNTIME_INPUT_RGB)" || { echo "Missing RGB888 input: $(RUNTIME_INPUT_RGB)" >&2; exit 2; }
	@test "$$(wc -c < "$(RUNTIME_INPUT_RGB)")" -eq 1228800 || { \
	  echo "RGB888 input must contain exactly 1228800 bytes: $(RUNTIME_INPUT_RGB)" >&2; exit 2; }

clean:
	rm -rf $(OUT_DIR)

.PHONY: all run clean check-model check-input
-include $(CPP_OBJS:.o=.d) $(C_OBJS:.o=.d) $(ASM_OBJS:.o=.d)
