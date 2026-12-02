# h264enc.mk - SISLAB H.264 encoder driver: sources and flags for other projects.
#
#   include /path/to/sdk/video/encode/h264enc.mk
#   SRCS   += $(H264ENC_SRCS) $(H264ENC_HAL_FX1)      # or $(H264ENC_HAL_LINUX)
#   CFLAGS += $(H264ENC_INC)
#
# H264ENC_SRCS      driver core + workarounds + debug (no libc, no malloc)
# H264ENC_HAL_FX1   bare-metal FX1 CVA6 HAL (freestanding)
# H264ENC_HAL_LINUX Linux /dev/uioN + /dev/mem HAL (needs libc/POSIX)
# H264ENC_INC       include path
# H264ENC_HDRS      public headers (for dependencies)
# Flag hints (optional):
# H264ENC_CFLAGS            language level the sources are written for
# H264ENC_CFLAGS_FREESTANDING  for bare-metal builds; such builds must provide
#                           memcpy/memset/memmove/memcmp (GCC may emit calls)
# H264ENC_CFLAGS_RV32_FX1   FX1 CVA6 code generation (as the FX1 firmware)
# H264ENC_CFLAGS_NODEBUG    compile h264enc_debug.c out (inline stubs)
# H264ENC_CFLAGS_NOWA       disable all workarounds at compile time (not
#                           recommended: see h264enc_workaround.h)

H264ENC_DIR := $(patsubst %/,%,$(dir $(lastword $(MAKEFILE_LIST))))

H264ENC_SRCS      := $(H264ENC_DIR)/h264enc.c $(H264ENC_DIR)/h264enc_workaround.c $(H264ENC_DIR)/h264enc_debug.c
H264ENC_HAL_FX1   := $(H264ENC_DIR)/h264enc_hal_fx1.c
H264ENC_HAL_LINUX := $(H264ENC_DIR)/h264enc_hal_linux_uio.c
H264ENC_INC       := -I$(H264ENC_DIR)
H264ENC_HDRS      := $(wildcard $(H264ENC_DIR)/h264enc*.h)

H264ENC_CFLAGS              := -std=c11
H264ENC_CFLAGS_FREESTANDING := -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns
H264ENC_CFLAGS_RV32_FX1     := -march=rv32imc -mabi=ilp32 -mcmodel=medany -mno-relax -fno-common -fno-pic \
                               -fno-pie -msmall-data-limit=0 -ffunction-sections -fdata-sections
H264ENC_CFLAGS_NODEBUG      := -DH264ENC_DEBUG=0
H264ENC_CFLAGS_NOWA         := -DH264ENC_WA1_ENABLE=0 -DH264ENC_WA2_ENABLE=0
