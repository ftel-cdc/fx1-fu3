# SPDX-License-Identifier: Apache-2.0
#
# Out-of-tree build for Neon Studio VP_FX1_V2.0 bare-metal firmware.
# Builds without modifying any files inside fx1_vp/neon_studio/fx1_vp/

PACKAGE_DIR     := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
NEON_STUDIO_DIR := $(abspath $(PACKAGE_DIR)/../..)
VP_SDK_DIR      := $(NEON_STUDIO_DIR)/third_party/fx1/sw/bootloader/sources/VP_FX1_V2.0
LOGGED_DIR      := $(abspath $(NEON_STUDIO_DIR)/../LOGGED)
OUTPUT_DIR      := $(PACKAGE_DIR)/build

RISCV_PREFIX := $(shell which riscv32-xilinx-elf-gcc >/dev/null 2>&1 && echo riscv32-xilinx-elf- || (which riscv-none-elf-gcc >/dev/null 2>&1 && echo riscv-none-elf- || echo /opt/xilinx/2025.2/gnu/riscv/lin/x86_64-oesdk-linux/usr/bin/riscv32-xilinx-elf/riscv32-xilinx-elf-))
CROSS   ?= $(RISCV_PREFIX)
CC      := $(CROSS)gcc
CXX     := $(CROSS)g++
OBJDUMP := $(CROSS)objdump
OBJCOPY := $(CROSS)objcopy

FREERTOS := $(VP_SDK_DIR)/third_party/FreeRTOS-Kernel
PORT_DIR := $(FREERTOS)/portable/GCC/RISC-V
CHIP_EXT := $(PORT_DIR)/chip_specific_extensions/RISCV_MTIME_CLINT_no_extensions

SYSROOT := $(shell [ -d /opt/xilinx/2025.2/gnu/riscv/lin/riscv32-xilinx-elf ] && echo --sysroot=/opt/xilinx/2025.2/gnu/riscv/lin/riscv32-xilinx-elf)

ARCH := -march=rv32imac_zicsr -mabi=ilp32
INCS := -I$(PACKAGE_DIR) \
        -I$(NEON_STUDIO_DIR) \
        -I$(NEON_STUDIO_DIR)/runtime/include \
        -I$(NEON_STUDIO_DIR)/third_party/dlpack/include \
        -I$(VP_SDK_DIR) \
        -I$(VP_SDK_DIR)/include \
        -I$(VP_SDK_DIR)/common/include \
        -I$(FREERTOS)/include \
        -I$(PORT_DIR) \
        -I$(CHIP_EXT)

# Caller hook, e.g. `EXTRA_CXXFLAGS=-DNPU_OBP_PROBE make -j4`. Must stay a
# separate ?= variable appended at the end — CFLAGS/CXXFLAGS below are built
# with := and do not pick up anything set on the command line otherwise.
EXTRA_CFLAGS   ?=
EXTRA_CXXFLAGS ?=

# Dispatch path: native = Native V4.4 Host Interface (SA + OBP + Im2Col)
#                rich   = Rich Instruction queue (software emulator inside the VP)
ifeq ($(NPU_DISPATCH_RICH),1)
NPU_DISPATCH ?= rich
endif
NPU_DISPATCH ?= native
ifeq ($(NPU_DISPATCH),rich)
EXTRA_CXXFLAGS += -DNPU_DISPATCH_RICH
else ifeq ($(NPU_DISPATCH),native)
EXTRA_CXXFLAGS += -DNPU_DISPATCH_NATIVE
else
$(error NPU_DISPATCH must be 'native' or 'rich')
endif

# Legacy V4.7 native dense CONV2D (see toolkit/mlir/LegacyNativeConv.h). 0 = every
# CONV2D arrives as HAS_CONV2D and a dense native CONV2D job is rejected.
NEON_LEGACY_NATIVE_CONV2D ?= 0
EXTRA_CXXFLAGS += -DNEON_LEGACY_NATIVE_CONV2D=$(NEON_LEGACY_NATIVE_CONV2D)


# OBP-A channel indexing. V4.7 lane mode replicates one value across all OC lanes at
# the same ow%4 column whenever the array delivers a zero psum; vector mode is correct.
NPU_OBP_MODE ?= vector
ifeq ($(NPU_OBP_MODE),lane)
EXTRA_CXXFLAGS += -DNPU_OBP_LANE_MODE
else ifneq ($(NPU_OBP_MODE),vector)
$(error NPU_OBP_MODE must be 'vector' or 'lane')
endif

ifeq ($(NPU_DUMP_OUTPUT),1)
EXTRA_CXXFLAGS += -DNPU_DUMP_OUTPUT
endif

# hwsim: C behavioural models of RDU / VLU / VPU (hwsim/). The models are
# always compiled so they cannot bit-rot; only the self-test entry point and
# its ~82 KB of block state are conditional.
ifeq ($(HWSIM_SELFTEST),1)
EXTRA_CFLAGS   += -DFX1_HWSIM_SELFTEST
EXTRA_CXXFLAGS += -DFX1_HWSIM_SELFTEST
endif

# Legacy software padding of HAS_CONV2D inputs (padded copy in the HAS window) instead of the
# hardware PAD_T/L/B/R + PAD_VALUE fields. A/B comparison only: `make HAS_SW_PAD=1 ...`.
ifeq ($(HAS_SW_PAD),1)
EXTRA_CXXFLAGS += -DNEON_HAS_SW_PAD
endif

# CpuDirect executor + coherence (default compiled in; zero impact unless CD_PROGRAM runs)
CPU_DIRECT ?= 1
CD_DMA ?= auto
ifeq ($(CD_DMA),dma1d)
EXTRA_CXXFLAGS += -DNEON_CD_FORCE_DMA1D
endif

# Per-fragment output hashes on UART for host-side localisation (graph_e2e.py --trace)
ifeq ($(NEON_GRAPH_TRACE),1)
EXTRA_CXXFLAGS += -DNEON_GRAPH_TRACE
endif
ifeq ($(NEON_GRAPH_VERIFY),1)
EXTRA_CXXFLAGS += -DNEON_GRAPH_VERIFY
endif
ifeq ($(NEON_GRAPH_DUMP),1)
EXTRA_CXXFLAGS += -DNEON_GRAPH_DUMP
endif
# Runtime weight release (PLAN_RUNTIME_WEIGHT_RELEASE.md): each fragment program / constant is handed
# back right after its last reader ([GraphMem] lines). NEON_GRAPH_RELEASE_POISON=1 also overwrites the
# released bytes with 0xA5, so a stale read changes a [GraphTrace] hash. Needs the model as a writable
# DRAM image in the BLOB region (MODEL_IN_BLOB=1).
ifeq ($(NEON_GRAPH_RELEASE),1)
ifneq ($(MODEL_IN_BLOB),1)
$(error NEON_GRAPH_RELEASE=1 needs MODEL_IN_BLOB=1)
endif
EXTRA_CXXFLAGS += -DNEON_GRAPH_RELEASE
ifeq ($(NEON_GRAPH_RELEASE_POISON),1)
EXTRA_CXXFLAGS += -DNEON_GRAPH_RELEASE_POISON
endif
endif
ifeq ($(NEON_HAS_ATTN_SW_GATHER),1)
EXTRA_CXXFLAGS += -DNEON_HAS_ATTN_SW_GATHER
endif
ifneq ($(NEON_TENSOR_ARENA_BYTES),)
EXTRA_CXXFLAGS += -DNEON_TENSOR_ARENA_BYTES=$(NEON_TENSOR_ARENA_BYTES)
endif

ifneq ($(INPUT_COUNT),)
EXTRA_CXXFLAGS += -DNPU_INPUT_COUNT=$(INPUT_COUNT)
endif
ifneq ($(INPUT_OFFSETS),)
EXTRA_CXXFLAGS += -DNPU_INPUT_OFFSETS=$(INPUT_OFFSETS)
endif

CFLAGS := $(ARCH) $(SYSROOT) -Os -g -ffreestanding -nostdlib -fno-pic -Wall -Wextra \
          -ffunction-sections -fdata-sections -DDEMO_NPU=1 $(INCS) $(EXTRA_CFLAGS)

CXXFLAGS := $(filter-out -ffreestanding,$(CFLAGS)) -std=c++17 \
            -fno-exceptions -fno-rtti -fno-threadsafe-statics \
            -fno-use-cxa-atexit -Wno-unused-parameter $(EXTRA_CXXFLAGS)

# Bật verification mode (tạm thời để test)
# CXXFLAGS += -DNEON_REQUANT_VERIFY

TARGET   := $(OUTPUT_DIR)/freertos_fx1.elf
DIS      := $(OUTPUT_DIR)/freertos_fx1.dis
BIN      := $(OUTPUT_DIR)/freertos_fx1.bin
MAP      := $(OUTPUT_DIR)/freertos_fx1.map
SECTIONS := $(OUTPUT_DIR)/freertos_fx1.sections.txt
ifeq ($(MODEL_IN_BLOB),1)
LD_SCRIPT := $(PACKAGE_DIR)/linker_segment.ld
EXTRA_CXXFLAGS += -DNEON_MODEL_IN_BLOB
CXXFLAGS += -DNEON_MODEL_IN_BLOB
else
LD_SCRIPT := $(VP_SDK_DIR)/linker.ld
endif
LDFLAGS  := -T $(LD_SCRIPT) -Wl,--gc-sections,-Map,$(MAP)

KERNEL_SRCS := $(FREERTOS)/tasks.c $(FREERTOS)/list.c $(FREERTOS)/queue.c \
               $(FREERTOS)/portable/MemMang/heap_4.c $(PORT_DIR)/port.c
ASM_SRCS    := $(VP_SDK_DIR)/startup/start.S $(PORT_DIR)/portASM.S
BSP_SRCS    := $(VP_SDK_DIR)/src/libc_min.c \
               $(VP_SDK_DIR)/bsp/uart.c \
               $(VP_SDK_DIR)/bsp/plic.c \
               $(VP_SDK_DIR)/bsp/npu_v4.c

FX1_DEV_DIR := $(PACKAGE_DIR)
include $(PACKAGE_DIR)/sources.mk

CORE_CXX_SRCS := $(FX1_RUNTIME_CXX_SRCS)
APP_CXX_SRCS  := $(FX1_DEVICE_CXX_SRCS) $(PACKAGE_DIR)/main.cpp
APP_C_SRCS    := $(FX1_DEVICE_C_SRCS)

ifeq ($(HWSIM_SELFTEST),1)
APP_C_SRCS    += $(PACKAGE_DIR)/hwsim/fx1_hwsim_selftest.c
endif

OBJ_DIR := $(OUTPUT_DIR)/obj

KERNEL_OBJS   := $(patsubst $(FREERTOS)/%.c,$(OBJ_DIR)/kernel/%.o,$(KERNEL_SRCS))
BSP_OBJS      := $(patsubst $(VP_SDK_DIR)/%.c,$(OBJ_DIR)/bsp/%.o,$(BSP_SRCS))
CORE_CXX_OBJS := $(patsubst $(NEON_STUDIO_DIR)/%.cpp,$(OBJ_DIR)/neon/%.o,$(CORE_CXX_SRCS))
APP_CXX_OBJS  := $(patsubst $(PACKAGE_DIR)/%.cpp,$(OBJ_DIR)/app/%.o,$(APP_CXX_SRCS))
APP_C_OBJS    := $(patsubst $(PACKAGE_DIR)/%.c,$(OBJ_DIR)/app/%.o,$(APP_C_SRCS))

MODEL_NSM ?= $(firstword $(wildcard $(LOGGED_DIR)/*.nsm $(LOGGED_DIR)/*/*/*/*.nsm $(LOGGED_DIR)/*/*/*.nsm))
MODEL_NPZ ?= $(firstword $(wildcard $(LOGGED_DIR)/*.npz $(LOGGED_DIR)/*/*/*/*.npz $(LOGGED_DIR)/*/*/*.npz))

MODEL_IN_BLOB ?= 0
TEST_INPUT ?= $(abspath $(NEON_STUDIO_DIR)/..)/SCRATCH/test_input.bin
TEST_OUTPUT ?= $(abspath $(NEON_STUDIO_DIR)/..)/SCRATCH/test_output_tflite.bin
TEST_WEIGHTS ?= $(abspath $(NEON_STUDIO_DIR)/..)/SCRATCH/test_weights.bin
FRAG_GOLDEN ?= $(abspath $(NEON_STUDIO_DIR)/..)/SCRATCH/frag_golden.bin

MODEL_NSM_BASENAME := $(if $(MODEL_NSM),$(basename $(notdir $(MODEL_NSM))),default_model)
MODEL_SYMBOL := $(subst -,_,$(subst .,_,$(MODEL_NSM_BASENAME)))
MODEL_NSM_OBJ := $(OBJ_DIR)/$(MODEL_NSM_BASENAME).o
MODEL_NPZ_BASENAME := $(if $(MODEL_NPZ),$(basename $(notdir $(MODEL_NPZ))),default_npz)
MODEL_NPZ_OBJ := $(OBJ_DIR)/$(MODEL_NPZ_BASENAME).o

TEST_INPUT_OBJ := $(OBJ_DIR)/test_input.o
TEST_INPUT_SYM := $(subst -,_,$(subst .,_,$(notdir $(TEST_INPUT))))
TEST_OUTPUT_OBJ := $(OBJ_DIR)/test_output_tflite.o
TEST_OUTPUT_SYM := $(subst -,_,$(subst .,_,$(notdir $(TEST_OUTPUT))))
TEST_WEIGHTS_OBJ := $(OBJ_DIR)/test_weights.o
TEST_WEIGHTS_SYM := $(subst -,_,$(subst .,_,$(notdir $(TEST_WEIGHTS))))
FRAG_GOLDEN_OBJ := $(OBJ_DIR)/frag_golden.o
FRAG_GOLDEN_SYM := $(subst -,_,$(subst .,_,$(notdir $(FRAG_GOLDEN))))

ifeq ($(MODEL_IN_BLOB),1)
ALL_OBJS := $(ASM_SRCS) $(KERNEL_OBJS) $(BSP_OBJS) $(CORE_CXX_OBJS) $(APP_CXX_OBJS) $(APP_C_OBJS) \
            $(MODEL_NSM_OBJ) $(TEST_INPUT_OBJ) $(TEST_OUTPUT_OBJ) $(TEST_WEIGHTS_OBJ)
else
ALL_OBJS := $(ASM_SRCS) $(KERNEL_OBJS) $(BSP_OBJS) $(CORE_CXX_OBJS) $(APP_CXX_OBJS) $(APP_C_OBJS) \
            $(MODEL_NSM_OBJ) $(MODEL_NPZ_OBJ) $(TEST_INPUT_OBJ) $(TEST_OUTPUT_OBJ) $(TEST_WEIGHTS_OBJ)
endif

ifeq ($(NEON_GRAPH_VERIFY),1)
ALL_OBJS += $(FRAG_GOLDEN_OBJ)
endif

# Section for the model AND the test vectors: .segment_blob (BLOB region) when MODEL_IN_BLOB=1.
ifeq ($(MODEL_IN_BLOB),1)
MODEL_NSM_SECTION := .segment_blob
else
MODEL_NSM_SECTION := .rodata
endif
# The model image is writable when the runtime hands its bytes back (NEON_GRAPH_RELEASE=1).
MODEL_NSM_SECFLAGS := alloc,load,readonly,data,contents
ifeq ($(NEON_GRAPH_RELEASE),1)
MODEL_NSM_SECFLAGS := alloc,load,data,contents
endif

all: $(TARGET)

$(MODEL_NSM_OBJ): $(MODEL_NSM)
	@mkdir -p $(dir $@)
	cd $(dir $<) && $(OBJCOPY) -I binary -O elf32-littleriscv -B riscv \
	    --redefine-sym _binary_$(MODEL_SYMBOL)_nsm_start=_binary_model_nsm_start \
	    --redefine-sym _binary_$(MODEL_SYMBOL)_nsm_end=_binary_model_nsm_end \
	    --redefine-sym _binary_$(MODEL_SYMBOL)_nsm_size=_binary_model_nsm_size \
	    --set-section-alignment .data=16 \
	    --set-section-alignment .rodata=16 \
	    --rename-section .data=$(MODEL_NSM_SECTION),$(MODEL_NSM_SECFLAGS) \
	    $(notdir $<) $@

$(TEST_INPUT_OBJ): $(TEST_INPUT)
	@mkdir -p $(dir $@)
	cd $(dir $<) && $(OBJCOPY) -I binary -O elf32-littleriscv -B riscv \
	    --redefine-sym _binary_$(TEST_INPUT_SYM)_start=_binary_test_input_bin_start \
	    --redefine-sym _binary_$(TEST_INPUT_SYM)_end=_binary_test_input_bin_end \
	    --redefine-sym _binary_$(TEST_INPUT_SYM)_size=_binary_test_input_bin_size \
	    --set-section-alignment .data=16 \
	    --set-section-alignment .rodata=16 \
	    --rename-section .data=$(MODEL_NSM_SECTION),alloc,load,readonly,data,contents \
	    $(notdir $<) $@

$(TEST_OUTPUT_OBJ): $(TEST_OUTPUT)
	@mkdir -p $(dir $@)
	cd $(dir $<) && $(OBJCOPY) -I binary -O elf32-littleriscv -B riscv \
	    --redefine-sym _binary_$(TEST_OUTPUT_SYM)_start=_binary_test_output_tflite_bin_start \
	    --redefine-sym _binary_$(TEST_OUTPUT_SYM)_end=_binary_test_output_tflite_bin_end \
	    --redefine-sym _binary_$(TEST_OUTPUT_SYM)_size=_binary_test_output_tflite_bin_size \
	    --set-section-alignment .data=16 \
	    --set-section-alignment .rodata=16 \
	    --rename-section .data=$(MODEL_NSM_SECTION),alloc,load,readonly,data,contents \
	    $(notdir $<) $@

$(FRAG_GOLDEN_OBJ): $(FRAG_GOLDEN)
	@mkdir -p $(dir $@)
	cd $(dir $<) && $(OBJCOPY) -I binary -O elf32-littleriscv -B riscv \
	    --redefine-sym _binary_$(FRAG_GOLDEN_SYM)_start=_binary_frag_golden_bin_start \
	    --redefine-sym _binary_$(FRAG_GOLDEN_SYM)_end=_binary_frag_golden_bin_end \
	    --redefine-sym _binary_$(FRAG_GOLDEN_SYM)_size=_binary_frag_golden_bin_size \
	    --set-section-alignment .data=16 \
	    --set-section-alignment .rodata=16 \
	    --rename-section .data=$(MODEL_NSM_SECTION),alloc,load,readonly,data,contents \
	    $(notdir $<) $@


$(TEST_WEIGHTS_OBJ): $(TEST_WEIGHTS)
	@mkdir -p $(dir $@)
	cd $(dir $<) && $(OBJCOPY) -I binary -O elf32-littleriscv -B riscv \
	    --set-section-alignment .rodata=16 \
	    --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	    $(notdir $<) $@

$(MODEL_NPZ_OBJ): $(MODEL_NPZ)
	@mkdir -p $(dir $@)
	cd $(dir $<) && $(OBJCOPY) -I binary -O elf32-littleriscv -B riscv \
	    --set-section-alignment .rodata=16 \
	    --rename-section .data=.rodata,alloc,load,readonly,data,contents \
	    $(notdir $<) $@

$(OBJ_DIR)/kernel/%.o: $(FREERTOS)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/bsp/%.o: $(VP_SDK_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/neon/%.o: $(NEON_STUDIO_DIR)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OBJ_DIR)/app/%.o: $(PACKAGE_DIR)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/app/%.o: $(PACKAGE_DIR)/%.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TARGET): $(ALL_OBJS) $(LD_SCRIPT)
	@mkdir -p $(OUTPUT_DIR)
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(ALL_OBJS) -lstdc++ -lm -lc -lgcc -o $@
	$(OBJDUMP) -d $@ > $(DIS)
	$(OBJCOPY) -O binary $@ $(BIN)
	$(OBJDUMP) -h -t $@ > $(SECTIONS)
	@echo "Build successful: $(TARGET)"

clean:
	rm -rf $(OUTPUT_DIR)

.PHONY: all clean
