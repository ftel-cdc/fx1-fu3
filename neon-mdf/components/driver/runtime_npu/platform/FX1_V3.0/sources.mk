# Reusable sources of the VP_FX1 runtime and device layer.
# Included by device/VP_FX1_V2.0/Makefile and device/VP_FX1_C910/Makefile.
# Expects FX1_DEV_DIR (pointing to device/VP_FX1_V2.0) and NEON_STUDIO_DIR.

FX1_RUNTIME_CXX_SRCS := \
    $(NEON_STUDIO_DIR)/runtime/loader/ModelLoader.cpp \
    $(NEON_STUDIO_DIR)/runtime/loader/VCoreValidate.cpp \
    $(NEON_STUDIO_DIR)/runtime/executor/Executor.cpp \
    $(NEON_STUDIO_DIR)/runtime/executor/VCoreScheduler.cpp \
    $(NEON_STUDIO_DIR)/runtime/executor/VCoreKernelRegistry.cpp \
    $(NEON_STUDIO_DIR)/runtime/graph/GraphLoader.cpp \
    $(NEON_STUDIO_DIR)/runtime/graph/ArenaPlanner.cpp \
    $(NEON_STUDIO_DIR)/runtime/graph/GraphRunner.cpp \
    $(NEON_STUDIO_DIR)/runtime/graph/PayloadPlan.cpp \
    $(NEON_STUDIO_DIR)/runtime/binder/OperandBinder.cpp \
    $(NEON_STUDIO_DIR)/runtime/capi/NeonCAPI.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/TransposeCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/DWConvCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/DWConvQCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/DWIm2ColCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/Im2ColCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/LutCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/SliceCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/StridedSliceCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/PadCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/ConcatCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/ResizeCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/MaxPoolCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/SoftmaxCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/LayerNormCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/ConstCopyCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/EmbeddingCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/analyse/PerfReport.cpp \
    $(NEON_STUDIO_DIR)/analyse/MeasuredProfiler.cpp \
    $(NEON_STUDIO_DIR)/analyse/DMAProfiler.cpp \
    $(NEON_STUDIO_DIR)/analyse/StaticAnalyzer.cpp \
    $(NEON_STUDIO_DIR)/analyse/MemBWAnalyzer.cpp

ifeq ($(FX1_WITH_COMPILED_KERNELS),1)
FX1_RUNTIME_CXX_SRCS += \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/CompiledKernelCPUFallback.cpp \
    $(NEON_STUDIO_DIR)/runtime/opfallbacks/CompiledKernelRegistry.cpp
endif

FX1_DEVICE_CXX_SRCS := \
    $(FX1_DEV_DIR)/NPUV4Runtime.cpp \
    $(FX1_DEV_DIR)/NPUV4Relocator.cpp \
    $(FX1_DEV_DIR)/hal/NPUV4MMIOWriter.cpp \
    $(FX1_DEV_DIR)/SoftwareRequantFallback.cpp \
    $(FX1_DEV_DIR)/app/FirmwareEval.cpp

ifneq ($(CPU_DIRECT),0)
FX1_DEVICE_CXX_SRCS += \
    $(FX1_DEV_DIR)/CpuDirectExecutor.cpp \
    $(FX1_DEV_DIR)/CpuDirectCoherence.cpp
endif

FX1_DEVICE_C_SRCS := \
    $(FX1_DEV_DIR)/bsp_ext/npu_v4_native_cfg.c \
    $(FX1_DEV_DIR)/bsp_ext/npu_v4_native_driver.c \
    $(FX1_DEV_DIR)/hwsim/fx1_rdu.c \
    $(FX1_DEV_DIR)/hwsim/fx1_vlu.c \
    $(FX1_DEV_DIR)/hwsim/fx1_vpu.c \
    $(FX1_DEV_DIR)/hwsim/fx1_softmax_seq.c \
    $(FX1_DEV_DIR)/hwsim/fx1_layernorm_seq.c
